#include "affected.h"

#include <algorithm>
#include <filesystem>
#include <unordered_set>

#include "effects.h"
#include "toolchain.h"

namespace calx {

namespace {

constexpr std::string_view kFirstLine = "calx tests 1";
// Enough to go back and forth between a few versions of the code.
constexpr std::size_t kKeepPasses = 8;
constexpr std::size_t kKeepTests = 20000;
constexpr std::size_t kKeepParts = 200000;
constexpr std::size_t kKeepFiles = 1024;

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
        if (words[0] == "setup" && words.size() == 2) {
            setup = words[1];
        } else if (words[0] == "test" && words.size() >= 3) {
            Test& t = tests[std::string(words[1])];
            t.last_passed = words[2] == "passed";
            for (std::size_t i = 3; i < words.size(); i++) t.fingerprints.emplace_back(words[i]);
        } else if (words[0] == "part" && words.size() == 3) {
            parts[std::string(words[1])] = words[2];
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
    std::erase(t.fingerprints, fingerprint);
    if (passed && !fingerprint.empty()) t.fingerprints.push_back(fingerprint);
    if (t.fingerprints.size() > kKeepPasses) t.fingerprints.erase(t.fingerprints.begin());
}

bool TestRecord::save() const {
    std::string text(kFirstLine);
    text += "\nsetup\t" + setup + "\n";
    // Sorted, so the same results give the same file.
    std::vector<std::string> lines;
    if (tests.size() <= kKeepTests) {
        for (const auto& [name, t] : tests) {
            std::string line = "test\t" + name + (t.last_passed ? "\tpassed" : "\tfailed");
            for (const std::string& f : t.fingerprints) line += "\t" + f;
            lines.push_back(std::move(line));
        }
    }
    // Without them, a plan only can't name what changed.
    if (parts.size() <= kKeepParts) {
        for (const auto& [name, hash] : parts) lines.push_back("part\t" + name + "\t" + hash);
    }
    std::sort(lines.begin(), lines.end());
    for (const std::string& line : lines) text += line + "\n";
    text += hash_hex({std::string_view(text)}) + "\n";
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::path(path_).parent_path();
    std::filesystem::create_directories(dir, ec);
    if (!write_file_atomic(path_, text)) return false;
    // One for each file of tests, so those of files that are gone go in time. A test without one runs.
    trim_cache(dir.string(), kKeepFiles, std::uintmax_t{64} << 20);
    return true;
}

std::vector<TestPlan> plan_tests(const Program& program, const Sources& sources, const Names& names,
                                 const EmitOptions& options, const std::string& setup, bool remembers, TestRecord& record) {
    Reach reach(program, sources, names, options);
    Effects effects(program, names, reach, false);
    std::unordered_map<std::string, std::string> parts;
    std::vector<TestPlan> plans;
    for (const Item* test : program.tests) {
        TestPlan plan;
        std::string name(names.text(test->name));
        // Everything it reaches, each once.
        struct Part {
            std::string key;
            const Item* item;
            const std::string* hash;
        };
        std::vector<Part> all;
        std::unordered_set<const void*> seen;
        std::vector<const Reached*> work;
        auto add = [&](const Reached& r, std::string key, const Item* item) {
            all.push_back({std::move(key), item, &r.hash});
            work.push_back(&r);
        };
        seen.insert(test);
        add(reach.fn(test), std::string(test->c_name), test);
        for (std::size_t i = 0; i < work.size(); i++) {
            const Reached* r = work[i];
            for (const Item* f : r->fns) {
                if (seen.insert(f).second) add(reach.fn(f), std::string(f->c_name), f);
            }
            for (const Item* c : r->consts) {
                if (seen.insert(c).second) add(reach.constant(c), std::string(c->c_name), c);
            }
            for (const Type* t : r->types) {
                if (seen.insert(t).second) add(reach.type(t), "type " + std::string(t->name), nullptr);
            }
        }
        // What a C function does isn't in the hash, though what its declaration says it depends on is known.
        const Item* c_code = nullptr;
        for (const Part& p : all) {
            if (p.item && p.item->is_extern && p.item->effects_said && !c_code) c_code = p.item;
        }
        bool dead;
        std::vector<EffectPath> depends = effects.of(test, false, dead);
        if (depends.empty() && !dead && c_code) {
            plan.why = "it always runs, as it uses C code, which can change unseen (`" + effects.name(c_code) + "`)";
        } else if (!depends.empty() || dead) {
            plan.why = "it always runs, as it can ";
            plan.why += dead ? "come to code that has no C" : effect_words(depends[0].bit);
            for (std::size_t i = 1; !dead && i < depends[0].through.size(); i++) {
                plan.why += (i == 1 ? " (`" : " > `") + effects.name(depends[0].through[i]) + "`";
                if (i + 1 == depends[0].through.size() || effects.module_of(depends[0].through[i]).rfind("std.", 0) == 0) {
                    plan.why += ")";
                    break;
                }
            }
        } else {
            std::vector<std::string> hashes = {setup};
            for (const Part& p : all) hashes.push_back(p.key + "=" + *p.hash);
            plan.fingerprint = hash_all(std::move(hashes));
            auto before = record.tests.find(name);
            if (record.passed(name, plan.fingerprint)) {
                plan.run = false;
                plan.why = "it passed with all it uses as it is now";
            } else if (before == record.tests.end()) {
                plan.why = remembers ? "it hasn't run before" : "earlier runs don't count";
            } else if (!before->second.last_passed) {
                plan.why = "it failed the last time";
            } else if (record.setup != setup) {
                plan.why = "the compiler, the runtime or how the tests run has changed";
            } else {
                // What's in the program's own code first, then the standard library's and the types.
                std::string first;
                int best = 3;
                std::size_t count = 0;
                for (const Part& p : all) {
                    auto was = record.parts.find(p.key);
                    if (was != record.parts.end() && was->second == *p.hash) continue;
                    count++;
                    std::string shown = p.item ? p.item->kind == ItemKind::fn ? effects.name(p.item) : std::string(names.text(p.item->name))
                                               : p.key.substr(5);
                    int rank = !p.item ? 1 : effects.module_of(p.item).rfind("std.", 0) == 0 || p.item->is_closure ? 2 : 0;
                    if (rank < best) {
                        best = rank;
                        first = (p.item && p.item->is_closure ? shown : "`" + shown + "`") + (was == record.parts.end() ? " is new" : " changed");
                    }
                }
                if (count > 1) first += ", and " + std::to_string(count - 1) + " more";
                plan.why = count ? first : "something it uses changed since it last passed";
            }
        }
        for (const Part& p : all) parts[p.key] = *p.hash;
        plans.push_back(std::move(plan));
    }
    std::unordered_set<std::string_view> there;
    for (const Item* test : program.tests) there.insert(names.text(test->name));
    std::erase_if(record.tests, [&](const auto& t) { return !there.count(t.first); });
    record.setup = setup;
    record.parts = std::move(parts);
    return plans;
}

}  // namespace calx
