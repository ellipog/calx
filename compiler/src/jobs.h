// How many threads, and programs such as clang, the compiler runs at once (CLX-372).
#pragma once

#include <cstddef>
#include <string>

namespace calx {

// The environment variable `name` when it's a number from 1 up, and otherwise 0.
std::size_t jobs_in(const char* name);

// Puts `--jobs N` in `CALX_JOBS`, which the programs calx runs see too. False when `n` isn't a
// number from 1 up.
bool set_jobs(const std::string& n);

// The processors this process may use: those of its affinity on Linux and Windows, as `taskset`
// and `start /affinity` set it, and every one on macOS, which has none.
unsigned processors();

// How many to run at once: the lesser of `processors()` and `CALX_JOBS`.
unsigned job_count();

}  // namespace calx
