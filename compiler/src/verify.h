#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace calx {

// `calx verify`: what each check std.model and std.schedule made in a file's tests came to. A proof
// is told apart from a check that held as far as it went, from one that ran out of what it was
// allowed, and from one that couldn't be made, and only proofs end with status 0.
class Verify {
  public:
    Verify(std::string file, bool json, std::string run_id) : file_(std::move(file)), json_(json), run_id_(std::move(run_id)) {}

    // Tells of one test, from how it ended and what it wrote.
    // `late`, if it isn't 0, is how many seconds it had when it was ended.
    void add(const std::string& test, int status, const std::string& output, double ms, unsigned late);

    // Tells of all of them, and gives the status to end with: 0 if every check was a proof, 1 if a rule
    // is broken or a test failed, and 3 if nothing failed but something wasn't proved.
    int finish(double ms);

    static bool answered;  // whether `finish` was reached, so the file built and its tests ran

  private:
    enum Result { verified, bounded, inconclusive, unsupported, failed, kResults };
    void line(Result r, const std::string& test, const std::string& says);
    // Adds what the answer of a check rests on to `rests_`, each once.
    void rests_on(const std::string& verdict);

    std::string file_;
    bool json_;
    std::string run_id_;
    std::size_t counts_[kResults] = {};
    std::vector<std::string> rests_;
    std::size_t others_ = 0;  // tests that passed, and check nothing in every state or order
};

}  // namespace calx
