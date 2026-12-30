// `calx analyze`: where a program allocates, copies, waits for other threads and uses its stack,
// and which of its loops clang couldn't make vectors of, each at its place in the source.
#pragma once

#include <string>
#include <vector>

#include "check.h"
#include "emit.h"
#include "source.h"
#include "toolchain.h"

namespace calx {

struct AnalyzeOptions {
    std::string input;                // the program, as given
    std::string cpu;                  // clang's flag for the processor, or "" for the default
    bool json = false;
    bool all = false;                 // the standard library's and other packages' code too
    std::string own;                  // the folder of the program's own package, or "" without a calx.toml
    std::vector<std::string> others;  // the folders of the packages the program depends on
};

// Prints what it finds in a checked program, whose C is `files`, and returns the exit status:
// 0 whatever it finds, and 1 if clang can't compile the C.
int analyze(const Program& program, const Sources& sources, const Names& names, const std::vector<CFile>& files,
            const Toolchain& tc, const AnalyzeOptions& options);

// Removes what runs that were stopped left in the cache.
void trim_analyses(const std::string& cache);

}  // namespace calx
