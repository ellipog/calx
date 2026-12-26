// Finds the indexes of a loop that one test before it can stand for: `for i in a..b` whose body is
// plain arithmetic on elements at `i * 4 + 2`, `row + i` and the like. clang takes a check out of a
// loop only where the index is `i` itself, and doesn't make vector code of one that's left.
#pragma once

#include <cstdint>
#include <vector>

#include "ast.h"

namespace calx {

// An index that grows with the loop's variable: `per * i + plus`, and `times` each of `terms`, which
// stay as they are for the whole loop. Nothing in it is taken away, so it's greatest on the last turn.
struct StridedIndex {
    const Expr* index = nullptr;  // `xs[..]`
    std::uint64_t per = 0;
    std::uint64_t plus = 0;
    struct Term {
        Expr* value;
        std::uint64_t times;
    };
    std::vector<Term> terms;
};

// Every index in the body of `s` that's checked as it runs, or none if one of them isn't such an
// index, if they're all `i` itself, which clang sees to, or if the body does anything that could
// change a list's length.
std::vector<StridedIndex> strided_indexes(const Stmt* s);

}  // namespace calx
