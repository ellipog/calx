// The methods, functions and constants built into the compiler, as an editor shows them: `push` on
// a list, `i32.parse`. The checker matches them by name where they're called, so what they take and
// do is written down here for `calx lsp`, in the words of docs/reference/.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "types.h"

namespace calx {

struct BuiltinName {
    std::string_view name;
    std::string_view signature;  // `push(x: T)`, with the type's `T`, `K` and `V`
    std::string_view doc;        // Markdown
};

// What a value of type `t` has, or with `on_type`, what the type itself does, as `i32.MAX`.
std::vector<BuiltinName> builtin_members(const Type* t, bool on_type);

// `println` and the other functions every module has.
const std::vector<BuiltinName>& builtin_functions();

// The names of the built-in types, `i32` to `SlotMap`, and what each is.
const std::vector<BuiltinName>& builtin_types();

// `signature` with the types of `t` in place of `T`, `K` and `V`.
std::string builtin_signature(std::string_view signature, const Type* t);

}  // namespace calx
