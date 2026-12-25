// The parser: tokens to a syntax tree.
#pragma once

#include <vector>

#include "ast.h"
#include "lexer.h"
#include "source.h"

namespace calx {

struct ParseContext {
    const Sources& sources;
    Names& names;
    Arena& arena;
    Diagnostics& diags;
    // If set, where each token the parser takes as a binary operator starts, for `calx fmt`, which
    // spaces `a < b` but not `List<i32>`.
    std::vector<std::uint32_t>* binary_ops = nullptr;
    bool wasm32 = false;
};

// A function body skipped during `parse_file_skip_bodies`, with the byte range `[begin, end)`
// covering its `{ ... }` block in the source file.
struct SkippedBody {
    Item* fn = nullptr;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
};

// Skipped bodies of one file, for `parse_deferred_bodies`.
struct DeferredFile {
    ParseContext ctx;
    std::uint32_t file_id = 0;
    std::vector<SkippedBody> bodies;
};

// Parses one file. Syntax errors are reported to `ctx.diags`. The parser recovers at the next
// statement or item, so one run reports more than the first error. A large file's functions are
// parsed on threads of their own, or left in `later` when that's set, as it is on a thread that
// parses one of many files, so no more run at once than `job_count()`.
Module* parse_file(ParseContext ctx, std::uint32_t file_id, std::vector<SkippedBody>* later = nullptr);

// Parses declarations of `file_id`, skipping function bodies according to `skip` and recording
// each skipped body's byte span in `skipped`.
Module* parse_file_skip_bodies(ParseContext ctx, std::uint32_t file_id, BodySkip skip,
                               std::vector<SkippedBody>& skipped);

// Lexes and parses each skipped function body of `files` (in parallel when there are many), filling
// `b.fn->body`. The first file's arena adopts the threads' arenas, and each file's diagnostics its
// own, in order.
void parse_deferred_bodies(const std::vector<DeferredFile>& files);

}  // namespace calx
