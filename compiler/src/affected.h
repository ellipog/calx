// `calx test --affected`: which of a file's tests can give something else than they last did. A test's
// fingerprint covers the C of everything it can reach, the runtime, the compiler and how it's run. One
// that passed with the same fingerprint isn't run again, and one that depends on anything else, such as
// the clock or a file, always is.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "check.h"
#include "emit.h"
#include "toolchain.h"

namespace calx {

struct TestPlan {
    bool run = true;
    std::string why;          // after the test's name: "`tick` changed"
    std::string fingerprint;  // "" for one that's always run
};

// What earlier runs of a file's tests left, in one file of the build cache.
class TestRecord {
public:
    // Reads it. One that's damaged, or from another version of the format, is as good as none, and
    // `trouble` says so.
    TestRecord(std::string path, std::string& trouble);

    struct Test {
        bool last_passed = false;
        std::uint64_t version = 0;              // of the program it last ran with, or was left out with
        std::vector<std::string> fingerprints;  // the newest last
    };

    // Whether this test passed with that fingerprint, among the last few it passed with.
    bool passed(const std::string& test, const std::string& fingerprint) const;
    void note(const std::string& test, const std::string& fingerprint, bool passed);
    bool save() const;

    // Takes the program's parts as they are now, each with its hash, and what isn't there any more
    // goes. A run that finds them as the last one did is of the same version.
    void take(const std::unordered_map<std::string, std::string>& now);
    // How a part was when `test` last ran.
    enum class Was { same, changed, absent };
    Was part_was(const Test& test, const std::string& part, const std::string& hash) const;

    std::unordered_map<std::string, Test> tests;
    std::uint64_t version = 0;  // of the program, which goes up when a part of it changes
    // Each function's, constant's and type's hash in the last few versions it changed in, the newest last.
    std::unordered_map<std::string, std::vector<std::pair<std::uint64_t, std::string>>> parts;

private:
    std::string path_;
};

// The C that isn't Calx's own: what a calx.toml lists under `[c]`, and the libraries the program links.
struct ForeignCode {
    std::string hash;    // of the C files, their headers and options, and the libraries' files
    std::string unseen;  // a library whose file wasn't found, so nothing says when it changes, or ""
};

ForeignCode foreign_code(Target target, const Linking& linking);

// Says for each test whether it has to run, and why. `setup` is a hash of what isn't in the program:
// the runtime, the compiler, its options and what the tests were asked to do. `foreign` can matter only
// to a test that reaches a C function the program declares. `remembers` is whether `record` has what
// earlier runs found, which `--no-cache` leaves out. The record takes the hash of each part of the
// program, which the next plan names those that changed by.
std::vector<TestPlan> plan_tests(const Program& program, const Sources& sources, const Names& names,
                                 const EmitOptions& options, const std::string& setup, const ForeignCode& foreign,
                                 bool remembers, TestRecord& record);

}  // namespace calx
