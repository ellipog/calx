#include "verify.h"

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <vector>

#include "source.h"
#include "term.h"
#include "toolchain.h"

namespace calx {

namespace {

// The text of a string in a line of JSON, from just after its first quote, and leaves `at` at its last.
std::string text_at(const std::string& line, std::size_t& at) {
    std::string out;
    for (; at < line.size() && line[at] != '"'; at++) {
        if (line[at] != '\\' || at + 1 >= line.size()) {
            out += line[at];
            continue;
        }
        char c = line[++at];
        out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
    }
    return out;
}

// The text a field of a line of JSON holds, as std.check.cases writes one.
std::string text_field(const std::string& line, std::string_view key) {
    std::size_t at = line.find("\"" + std::string(key) + "\":\"");
    if (at == std::string::npos) return "";
    at += key.size() + 4;
    return text_at(line, at);
}

constexpr std::string_view kNames[] = {"verified", "bounded", "inconclusive", "unsupported", "failed"};

// `verdict` is the line of a check, or empty for a test that ended without one.
const char* next_step(int result, const std::string& verdict) {
    bool of_model = text_field(verdict, "kind") == "model";
    switch (result) {
        case 1:
            if (!of_model) return "check with `every_schedule` and without `turns` to try every order";
            return verdict.find("\"keep\":null") == std::string::npos ? "leave out `depth` and `keep` to look at every state and at what's owed"
                                                                      : "leave out `depth` to look at every state";
        case 2: return "raise the limit it ran out of, or make what's checked smaller";
        case 3:
            return of_model ? "change what it says the check can't work with, such as a `==` that leaves something out"
                            : "leave out of the check what its order can't be chosen for";
        case 4:
            return text_field(verdict, "again").empty() ? "look at the steps the test prints, and mend the first that shouldn't be, or add the one that's missing"
                                                        : "run it again with the command it gives, and mend the first step that shouldn't be";
        default: return "";
    }
}

}  // namespace

void Verify::line(Result r, const std::string& test, const std::string& says) {
    const term::Caps& c = term::out();
    std::string word(r == inconclusive ? "no answer" : kNames[r]);
    word.resize(11, ' ');
    if (c.color) word = r == verified ? term::good(c, word) : r == failed ? term::bad(c, word) : term::accent(c, word);
    std::printf("%s  %s: %s\n", word.c_str(), test.c_str(), says.c_str());
}

void Verify::rests_on(const std::string& verdict) {
    constexpr std::string_view kField = "\"assumes\":[";
    std::size_t at = verdict.find(kField);
    if (at == std::string::npos) return;
    for (at += kField.size(); at < verdict.size() && verdict[at] != ']'; at++) {
        if (verdict[at] != '"') continue;
        std::string one = text_at(verdict, ++at);
        if (std::find(rests_.begin(), rests_.end(), one) == rests_.end()) rests_.push_back(std::move(one));
    }
}

void Verify::add(const std::string& test, int status, const std::string& output, double ms, unsigned late) {
    // std.check.cases.tell labels each result with this run and test. Tests can print
    // anything, including earlier reports. The marker is visible to test code.
    const std::string marker = "verdict[" + run_id_ + "/" + test + "]: {";
    std::vector<std::string> verdicts;
    std::string rest;
    for (std::size_t at = 0; at < output.size();) {
        std::size_t end = std::min(output.find('\n', at), output.size());
        std::string l = output.substr(at, end - at);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        // A test can have left its last line unfinished.
        std::size_t frame = l.find(marker);
        at = end + 1;
        if (frame != std::string::npos && l.back() == '}') {
            verdicts.push_back(l.substr(frame + marker.size() - 1));
            if (frame == 0) continue;
            l.resize(frame);
        }
        if (l.rfind("note: ", 0) != 0 || status != 0) rest += l + "\n";
    }
    bool told = false;  // whether a verdict says why the test failed
    std::size_t n = 0;
    for (const std::string& v : verdicts) {
        n++;
        std::string result = text_field(v, "result");
        int r = 0;
        while (r < kResults && kNames[r] != result) r++;
        if (r == kResults) r = inconclusive;
        counts_[r]++;
        told = told || r >= inconclusive;
        std::string name = verdicts.size() > 1 ? test + " (" + std::to_string(n) + ")" : test;
        if (json_) {
            // What std.check.cases wrote, between what's known here.
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"check\":%zu,%s,\"next\":%s}\n", json_string(file_).c_str(),
                        json_string(test).c_str(), n, v.substr(1, v.size() - 2).c_str(),
                        json_string(next_step(r, v)).c_str());
        } else {
            line(static_cast<Result>(r), name, text_field(v, "says"));
            if (r <= bounded) rests_on(v);
        }
    }
    bool failed_here = status != 0 && !told && !late;
    if (failed_here) counts_[failed]++;
    if (late) counts_[inconclusive]++;
    std::string late_says = "ran out of time: still running after " + std::to_string(late) + " s";
    if (status == 0 && verdicts.empty()) others_++;
    if (json_) {
        if (late) {
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"kind\":\"test\",\"result\":\"inconclusive\",\"says\":%s,\"next\":%s}\n",
                        json_string(file_).c_str(), json_string(test).c_str(), json_string(late_says).c_str(), json_string(next_step(inconclusive, "")).c_str());
        } else if (failed_here || verdicts.empty()) {
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"kind\":\"test\",\"result\":\"%s\",\"status\":%d}\n", json_string(file_).c_str(),
                        json_string(test).c_str(), status ? "failed" : "tested", status);
        }
        if (status != 0) {
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"status\":%d,\"ms\":%.1f,\"output\":%s}\n", json_string(file_).c_str(),
                        json_string(test).c_str(), status, ms, json_string(rest).c_str());
        }
    } else {
        if (late) line(inconclusive, test, late_says);
        else if (failed_here) line(failed, test, status < 0 ? exit_text(status) : "the test ended with status " + std::to_string(status));
        else if (verdicts.empty()) std::printf("tested       %s: it checks nothing in every state or every order\n", test.c_str());
        for (std::size_t at = 0; status != 0 && at < rest.size();) {
            std::size_t end = std::min(rest.find('\n', at), rest.size());
            std::printf("    %s\n", rest.substr(at, end - at).c_str());
            at = end + 1;
        }
    }
    std::fflush(stdout);
}

bool Verify::answered = false;

int Verify::finish(double ms) {
    answered = true;
    std::size_t unproved = counts_[bounded] + counts_[inconclusive] + counts_[unsupported];
    std::size_t checks = counts_[verified] + unproved + counts_[failed];
    int status = counts_[failed] ? 1 : unproved || !counts_[verified] ? 3 : 0;
    if (json_) {
        std::printf("{\"schema\":1,\"verified\":%zu,\"bounded\":%zu,\"inconclusive\":%zu,\"unsupported\":%zu,\"failed\":%zu,\"tested\":%zu,"
                    "\"proved\":%s,\"ms\":%.1f}\n", counts_[verified], counts_[bounded], counts_[inconclusive], counts_[unsupported],
                    counts_[failed], others_, status == 0 ? "true" : "false", ms);
        return status;
    }
    std::string all = std::to_string(counts_[verified]) + " verified, " + std::to_string(counts_[bounded]) + " bounded, " +
                      std::to_string(counts_[inconclusive]) + " without an answer, " + std::to_string(counts_[unsupported]) +
                      " unsupported, " + std::to_string(counts_[failed]) + " failed";
    std::printf("%s (%.2f s)\n", all.c_str(), ms / 1000.0);
    if (!rests_.empty()) std::printf("What holds rests on this:\n");
    for (const std::string& one : rests_) std::printf("    %s\n", one.c_str());
    if (checks == 0) {
        std::fprintf(stderr, "calx: nothing in %s was verified: its tests call neither std.model's `verify` nor std.schedule's `every_schedule`\n",
                     file_.c_str());
    } else if (status == 3) {
        std::fprintf(stderr, "calx: nothing failed, but not everything was verified, so this ends with status 3\n");
    }
    return status;
}

}  // namespace calx
