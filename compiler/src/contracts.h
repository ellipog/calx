// The contracts a function can be held to: `@no_alloc`, `@no_blocking`, `@no_hidden_copies`, `@bounded`,
// `@no_panic` and `@realtime`. They're checked on the C the emitter writes for the function and for
// everything it reaches, so what no line of the source shows, such as a list that grows or a value that's
// dropped, counts too. What isn't known is refused. docs/reference/contracts.md says what each one means.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "check.h"
#include "emit.h"

namespace calx {

enum Contract : std::uint16_t {
    ct_no_alloc = 1 << 0,
    ct_no_blocking = 1 << 1,
    ct_no_hidden_copies = 1 << 2,
    ct_bounded = 1 << 3,
    ct_no_panic = 1 << 4,
    ct_realtime = 1 << 5,
    // Only in `@assume`, on a C function: what else it does, which its callers have too.
    ct_copies = 1 << 6,
    ct_copies_on_device = 1 << 7,
    ct_reads_back = 1 << 8,
    ct_transfers = 1 << 9,
};
constexpr int kContracts = 6;
constexpr int kAssumptions = 10;

// The name code knows it by, such as `no_alloc`; the contract `name` is, among the first `count`, or 0.
std::string_view contract_name(int bit);
std::uint16_t contract_named(std::string_view name, int count = kContracts);
// Whether an attribute of this name says what a function may do, here or in effects.h. A build that
// checks only part of a program doesn't see all that such a function reaches.
bool limits_function(std::string_view attribute);

// What a piece of the emitter's C calls, each once: a function's name, `->vt->m0` for a function in the
// table of a `dyn`, and what's called when that's a value, such as `(f)`. What's only called on the way to
// a panic doesn't count.
std::vector<std::string> c_calls(std::string_view c);

struct RuntimeRow {
    std::string_view does;
    std::string_view names;  // with spaces between
};
struct TemplateRow {
    std::string_view file;
    std::string_view ends;
    std::string_view does;
    bool drops;
    bool copies;
};
const std::vector<RuntimeRow>& runtime_rows();
const std::vector<TemplateRow>& template_rows();

// Reports each place that breaks a contract. A program without one takes no time here.
void check_contracts(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                     Diagnostics& diags);

// `calx effects --contracts`: what each function of the main module can do, and for those with a
// contract, what was checked, what's assumed of C functions, and what's up to the system.
std::string list_contracts(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                           bool json);
// `calx effects --runtime`: the table of the runtime's functions.
std::string list_runtime();

}  // namespace calx
