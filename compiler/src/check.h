// The type checker: resolves names, gives every expression a type, and enforces the language's
// rules, including the strictness rules of D63.
#pragma once

#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ast.h"
#include "source.h"
#include "target.h"
#include "types.h"

namespace calx {

// The name of a constant in a C header for `name`: `LOW_POWER` for `LowPower`, `APP_MODE` for `app_mode`.
std::string c_constant(std::string_view name);

// What a name already is in C or C++, so nothing in a library's header can be called it.
enum class CWord {
    none,
    c,     // a word of C's, `main`, or a macro that clang and gcc have of themselves
    cpp,   // one of C++'s alone, which C can use
    type,  // a type or a macro of `<stdint.h>`'s, `<stddef.h>`'s or `<stdbool.h>`'s, which each header includes
};
CWord c_word_kind(std::string_view name);

struct CheckContext {
    const Sources& sources;
    Names& names;
    Arena& arena;
    Diagnostics& diags;
    Types& types;
};

// The derived properties a struct or an enum can write its own of, in `Program::hand`'s order.
enum Property : int { prop_equal, prop_display, prop_hash, prop_order, prop_java_hash };
constexpr int kProps = 5;

// What the emitter needs, once a program has checked without errors.
struct Program {
    std::vector<Module*> modules;  // each after the modules it imports, so the main module is last
    std::vector<Type*> type_order; // the types emitted, each after the types it holds by value
    std::vector<Item*> fns;        // every function with a body: the written ones, then the instances
    std::vector<Item*> consts;     // constants the emitter defines in C: the floats
    // For each `Property`, the types that write their own and the function that does it: `eq`,
    // `show`, `hash`, `cmp` or `java_hash`, or its instance for a generic type (D102).
    std::unordered_map<const Type*, Item*> hand[kProps];
    const Type* hasher = nullptr;  // `std.core`'s `Hasher`, what a hand-written `hash` adds to
    Item* caller_from = nullptr;   // `std.core`'s, which makes `caller()`'s `Caller` (CLX-175)
    Item* panic_caught = nullptr;  // `std.panic`'s `caught`, which makes the `Panic` `isolate` gives (CLX-535)
    Item* panic_type = nullptr;           // `std.panic`'s `Panic`, whose `trace` is symbolized lazily (CLX-673)
    std::uint32_t panic_trace_field = 0;  // `Panic.trace`'s field index, looked up by name
    std::uint32_t panic_raw_field = 0;    // `Panic.raw_trace`'s field index, looked up by name
    Item* plugin_stopped = nullptr;  // `std.plugin`'s `stop_of`, which makes the `Stop` a plugin's call gives (CLX-74)
    // The keys of `JavaHashMap` and `JavaHashSet` with `Order`, which a tree bin sorts by (D105).
    std::unordered_set<const Type*> java_ordered;
    Item* main = nullptr;
    // D123: the functions marked `@export`, each with its type as a function value, which is what
    // a library lists them with.
    struct Export {
        Item* fn;
        Type* type;
    };
    std::vector<Export> exports;
    // CLX-333, CLX-334: the functions marked `@export_c`, which C calls by their `export_name`, in
    // the order the modules have them. A static library's header declares them.
    std::vector<Item*> c_exports;
    // The `@repr(c)` structs those functions take or give pointers to, for a library's header, each
    // after the ones it holds.
    std::vector<Item*> c_structs;
    // The `@repr(c)` enums of a library with such functions, whose numbers its header has by name.
    std::vector<Item*> c_enums;
    // CLX-736: the main module's function marked `@on_load`, which a static or shared library runs
    // as it's loaded, after starting its runtime, or null.
    Item* on_load = nullptr;
    // CLX-87: the functions marked `@test` in the main module, in the order they're written,
    // which `calx test` runs.
    std::vector<Item*> tests;
    // CLX-331: each `@link` on an `extern` block or C function: the C library or macOS framework
    // the program links when it calls one of those functions, on every system or the one `os` names.
    struct Link {
        const Item* item;        // the `extern` block, or the C function
        std::string_view name;   // `mpv` for `-lmpv`, or the framework's name
        bool framework = false;  // `@link(framework: "Cocoa")`
        std::string_view os;     // "" for every system
    };
    std::vector<Link> links;
    // CLX-7: optional host imports on wasm32 (`calx_panic`, `calx_write`, `calx_random`), hooked
    // into the freestanding wasm32 runtime when declared.
    Item* wasm_panic_import = nullptr;
    Item* wasm_write_import = nullptr;
    Item* wasm_random_import = nullptr;
    // CLX-620: true if any non-`std`, non-blessed module used `unsafe`, `extern`, or raw pointer types.
    bool uses_unsafe = false;
};

// CLX-331: the libraries and frameworks a program's `@link`s name for `os`, in the order the
// modules have them, each once, for those whose functions it calls.
struct LinkedLibraries {
    std::vector<std::string> libraries;
    std::vector<std::string> frameworks;
};
LinkedLibraries linked_libraries(const Program& program, std::string_view os);

// Incremental checking state passed into `check_program`.
struct IncrementalCheck {
    bool incremental = false;
    // Tier 2 partial dirty modules: names & c_names referenced by skipped (unchanged) functions,
    // seeded as `used = true` before `check_unused_items()`.
    std::unordered_map<const Module*, std::unordered_set<std::string>> seeded_used_names;
    // Filled by `check_program` for large modules requested in `capture_used_refs_for`:
    // maps `fn->c_name` -> list of local item/import/method names used inside that function's body.
    std::unordered_set<const Module*> capture_used_refs_for;
    std::unordered_map<std::string, std::vector<std::string>> fn_used_refs;
};

// A name that could be written at an editor's cursor.
struct Candidate {
    enum class Kind : std::uint8_t {
        local, parameter, function, method, field, struct_, enum_, variant, interface, constant, alias, type_parameter, module,
    };
    Kind kind;
    std::string name;
    std::string detail;          // a value's type, or a method's signature with this value's types in it
    const Item* item = nullptr;  // what it names, or the enum a variant is of
    std::string_view doc;        // a field's or a variant's
};

// What the language server asks the checker (`calx lsp`): what could be written where `marker` is.
// The server puts that name in the text at the cursor, and where the checker comes to it, it fills
// in the rest and gives the marker no type.
struct Completion {
    enum class Place : std::uint8_t {
        none,    // the checker never came to the marker: the code around it doesn't parse
        value,   // `x`, where a value or a statement goes
        type,    // `let v: x`
        bound,   // `T: x`, where an interface goes
        member,  // `v.x`, on a value of type `on`
        name,    // `T.x`, `fs.x`, `Shape { x }` or a pattern: only the names in `found`
    };
    Name marker;
    Place place = Place::none;
    const Type* on = nullptr;     // member: the value's type, which can have methods the compiler has built in
    const Type* named = nullptr;  // name: the type before the `.`
    std::vector<Candidate> found;
};

// Checking rules for the program kind and safety policy.
struct CheckOptions {
    bool need_main = true;
    bool library = false;         // `--lib`: Calx library (`@export`)
    bool c_library = false;       // `--staticlib`, `--cdylib`, `--plugin`: C-ABI library (`@export_c`)
    const char* c_library_kind = "static library";  // for diagnostics: "static library", "shared library", or "plugin"
    bool plugin = false;          // `--plugin`, which has no `@on_load` (CLX-736)
    bool safe_only = false;       // `--safe-only` (default for `--plugin`): forbid `unsafe`/`extern` outside `std` and blessed modules
    bool sealed = false;          // `--sealed`: no `embed`, `unsafe` or `extern` in a module that's `untrusted` (CLX-968)
    std::vector<std::string> allow_unsafe_modules;  // blessed SDK ABI glue module names or prefixes
    Target target = kHost;        // `--target`: target OS and architecture (CLX-7)
    Completion* completion = nullptr;  // `calx lsp`: what an editor asks for, or null
};

// Checks a program: its modules, from `load_program`, as one. With `need_main`, the main module
// must have `fn main()`. A `library` has none, and exports at least one function (D123), as a
// `c_library` does with `@export_c` (CLX-334, CLX-390, CLX-620). Errors go to `ctx.diags`.
void check_program(CheckContext ctx, const std::vector<Module*>& modules, Program& program, const CheckOptions& options,
                   IncrementalCheck* incr = nullptr);

inline void check_program(CheckContext ctx, const std::vector<Module*>& modules, Program& program, bool need_main,
                          bool library = false, bool c_library = false, IncrementalCheck* incr = nullptr,
                          Target target = kHost) {
    CheckOptions opt;
    opt.need_main = need_main;
    opt.library = library;
    opt.c_library = c_library;
    opt.target = target;
    check_program(ctx, modules, program, opt, incr);
}

}  // namespace calx
