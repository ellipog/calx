// What a function depends on besides what it's given: the clock, chance, files and so on. `calx
// effects` lists it, `@deterministic` and `@effects(...)` limit it, and `calx test --affected` runs a
// test that has any each time.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "check.h"
#include "emit.h"

namespace calx {

enum Effect : std::uint16_t {
    fx_clock = 1 << 0,
    fx_random = 1 << 1,
    fx_files = 1 << 2,
    fx_network = 1 << 3,
    fx_environment = 1 << 4,
    fx_processes = 1 << 5,
    fx_globals = 1 << 6,
    fx_threads = 1 << 7,
    fx_terminal = 1 << 8,
    fx_native = 1 << 9,
    fx_addresses = 1 << 10,
    // Only in `@effects`: whatever the services it's given do.
    fx_given = 1 << 11,
};
constexpr int kEffects = 11;

// The name `@effects` knows it by, such as `clock`, and what a function that has it does.
std::string_view effect_name(int bit);
std::string_view effect_words(int bit);
// The effect `name` is, or 0.
std::uint16_t effect_named(std::string_view name);

// One effect a function has, and how it comes to it: the function itself, then each it goes through,
// to the one that has the effect. `ends` says what that does, when no function's name does.
struct EffectPath {
    int bit = 0;
    std::vector<const Item*> through;
    std::string ends;
};

class Effects {
public:
    // `limits_count` is whether the time a check may take, such as one of std.model's, counts as reading
    // the clock. It can change what a check that ran out of it says, but not that a test passed.
    // `library` is whether it's a library that's built, whose `@export` functions another program calls.
    Effects(const Program& program, const Names& names, Reach& reach, bool limits_count, bool library);

    // What `f` depends on, each effect with a shortest way to it. With `given`, whatever it does only
    // through the services and functions it's given doesn't count.
    // `dead` is set for an instance that no program can call: one the checker made for a closure in a
    // generic function's definition, which is only checked, and has no C.
    std::vector<EffectPath> of(const Item* f, bool given, bool& dead) { return of(f, given, dead, nullptr); }

    // A function's name as code writes it: `std.time.now`, `Clock.wait`, or where a closure is.
    std::string name(const Item* f) const;
    std::string module_of(const Item* f) const;
    // Whether `f` is a C function the program declares itself, and not the standard library.
    bool foreign(const Item* f) const;

private:
    struct Own {
        std::uint16_t bits = 0;
        std::string what[kEffects];
        // The types of the `fn(...)`s it calls, and of the `dyn`s, with which of their functions.
        std::vector<std::pair<const Type*, std::uint32_t>> values;
    };
    // With `handed`, those are the types it's given, and otherwise the ones it's generic over.
    std::vector<EffectPath> of(const Item* f, bool given, bool& dead, const std::unordered_set<const Type*>* handed);
    const Own& own(const Item* f);
    bool is_panic(const Type* t) const;
    bool holds_panic(const Type* t, std::unordered_set<const Type*>& looked) const;
    std::uint16_t c_function(const Item* f) const;

    const Program& prog_;
    const Names& names_;
    Reach& reach_;
    bool limits_count_;
    // The program's own C functions, any of which can be made an `unsafe fn(...)` value.
    std::vector<const Item*> c_functions_;
    std::unordered_set<const Item*> emitted_;
    // The `fn(...)`s and `dyn`s that can come from outside the program: what the one that uses a
    // library gives it, and what's found in a library that's opened.
    std::unordered_set<const Type*> foreign_;
    std::unordered_map<const Item*, Own> own_;
};

// Whether a function in one of these says what it may depend on, so `check_effects` has something to do.
bool says_effects(const std::vector<Module*>& modules);

// Reports each function that has an effect its `@deterministic` or `@effects` doesn't allow.
void check_effects(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                   Diagnostics& diags);

// `calx effects`: each function of the main module, and what it depends on.
std::string list_effects(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                         bool json);

}  // namespace calx
