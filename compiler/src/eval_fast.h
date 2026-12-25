// Fast in-process evaluator for `calx eval` (runs pure Calx expressions and small scripts
// directly in ~1 ms without invoking clang or lld, falling back transparently to native
// compilation for anything outside its verified subset or on any runtime panic).
#pragma once

#include "check.h"
#include "source.h"

namespace calx {

// Attempts to evaluate `program.main` directly in-process. If evaluation completes cleanly
// without hitting unsupported features, panics, or the step budget, flushes buffered stdout/stderr
// and returns true (with exit code in `out_status`). Otherwise prints nothing and returns false so
// the caller can fall back to native compilation.
bool try_fast_eval(const Program& program, const Sources& sources, const Names& names, int& out_status);

}  // namespace calx
