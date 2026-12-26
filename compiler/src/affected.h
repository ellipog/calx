// `calx test --affected`: which of a file's tests can give something else than they last did. A test's
// fingerprint covers the C of everything it can reach, the runtime, the compiler and how it's run. One
// that passed with the same fingerprint isn't run again, and one that depends on anything else, such as
// the clock or a file, always is.
#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "check.h"
#include "emit.h"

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

    // Whether this test passed with that fingerprint, among the last few it passed with.
    bool passed(const std::string& test, const std::string& fingerprint) const;
    void note(const std::string& test, const std::string& fingerprint, bool passed);
    bool save() const;

    struct Test {
        bool last_passed = false;
        std::vector<std::string> fingerprints;  // the newest last
    };
    std::unordered_map<std::string, Test> tests;
    std::string setup;                                   // of the last run
    std::unordered_map<std::string, std::string> parts;  // each function's, constant's and type's hash then

private:
    std::string path_;
};

// Says for each test whether it has to run, and why. `setup` is a hash of what isn't in the program:
// the runtime, the compiler, its options and what the tests were asked to do. `remembers` is whether `record` has what earlier
// runs found, which `--no-cache` leaves out. It takes the hash
// of each part of the program, which the next plan names those that changed by.
std::vector<TestPlan> plan_tests(const Program& program, const Sources& sources, const Names& names,
                                 const EmitOptions& options, const std::string& setup, bool remembers,
                                 TestRecord& record);

}  // namespace calx
