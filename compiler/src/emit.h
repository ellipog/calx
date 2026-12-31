// The C emitter: a checked program to C files, one per module, which include only the runtime's header.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "check.h"

namespace calx {

struct EmitOptions {
    bool line_directives = true;  // `#line`, so debuggers and profilers show Calx lines (P3.10)
    bool library = false;         // a library, which takes the program's runtime and lists its exports (D123)
    bool tests = false;           // `calx test`: a `main` that runs the test it's asked for (CLX-87)
    bool staticlib = false;       // a static or C-ABI shared library, whose `@export_c` functions catch its panics (CLX-407)
    bool plugin = false;          // a standalone C-ABI plugin exporting `calx_plugin_info` (CLX-620)
    bool release = false;         // release build: enable statement-expression codegen that relies on -O2 stack coloring (CLX-604)
    bool fuel = false;            // `--fuel`: a tick at each loop turn and function entry, for std.plugin (CLX-6)
    bool plugin_stack = false;    // `--plugin-stack`: the entry stack check without ticks (CLX-624)
    bool plugin_interrupt = false;
    bool wasm32 = false;          // wasm32 target: 32-bit usize, WASM import/export attributes, freestanding hooks (CLX-7)
    bool ptr32 = false;           // 32-bit pointers and usize: wasm32 and armv7-linux (CLX-936)
    std::string calx_version;     // compiler version string stamped into `calx_plugin_info`
    std::string plugin_name;      // package or file name stamped into `calx_plugin_info`
    std::string plugin_version;   // package version (or "") stamped into `calx_plugin_info`
};

// Incremental emission controls and captured unit metadata.
struct IncrementalEmit {
    bool incremental = false;
    // Inputs when `incremental == true`:
    std::unordered_set<const Module*> dirty_modules;
    // For Tier 2 partial sharded modules: maps module -> (fixed shard count k, dirty shard indices).
    std::unordered_map<const Module*, std::pair<std::size_t, std::unordered_set<std::size_t>>> dirty_shards;
    // Which shard each function of those modules is in, by its C name.
    std::unordered_map<std::string, std::size_t> fn_shards;
    // For grouped small modules: maps dirty module -> group CFile name (e.g. "__cx_grp_3.c").
    std::unordered_map<const Module*, std::string> mod_groups;
    std::unordered_set<std::string> cached_shared_gens;
    std::unordered_set<std::string> cached_shared_glue;
    std::unordered_set<std::string> cached_embeds;
    // Private functions the cached objects call from another module's file or a shared one. One that's
    // emitted again keeps external linkage, though nothing emitted with it says so.
    std::unordered_set<std::string> external_fns;
    std::unordered_set<const Module*> sharded_modules;  // whose cached objects have every function external
    // Outputs filled by `emit_c` (both full and incremental runs):
    std::vector<std::string> out_shared_gens;
    std::vector<std::string> out_shared_glue;
    std::unordered_map<std::string, std::size_t> out_mod_shards;   // module prefix -> shard count
    std::unordered_map<std::string, std::size_t> out_fn_shards;    // fn c_name -> shard idx
    // For each emitted CFile (parallel to returned vector): owner tag
    // (module prefix for module units, "__grp_<g>", "__gen__", "__glue__", "__inc_gen__", "__inc_glue__", "__embed__").
    std::vector<std::string> out_unit_owner;
    std::unordered_map<std::string, std::vector<std::string>> out_group_members;  // "__grp_<g>" -> member prefixes
    std::unordered_map<std::string, std::string> out_embed_consts; // embed CFile name -> const c_name
    std::vector<std::string> out_external_fns;  // what this run adds to `external_fns`
    // A function this run calls that cached objects omitted or kept `static`, so only a full build can
    // link it. `emit_c` returns no files then.
    std::string out_needs_full;
};

// One C file of a program: a module's functions and what they need (D75).
struct CFile {
    std::string name;  // after the module, as in `geo_shapes.c`
    std::string text;
};

// The C files for a checked program, one per module that has functions, the main module last.
std::vector<CFile> emit_c(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                          IncrementalEmit* incr = nullptr);

// What a function, a constant or a type uses, straight from what its C names, so nothing it calls is
// left out: not a `drop`, nor the `cmp` of a type it sorts, nor what a table of a `dyn` holds. A type
// comes with all of its own but its `Display`, which only what prints one uses. Each is worked out when
// it's first asked for.
struct Reached {
    std::string hash;                  // of its own C, or how it's laid out, and of the names below
    std::string c_name;                // a type's name in C, which no other type has
    std::vector<const Item*> fns;      // it calls these, or makes values of them
    std::vector<const Item*> consts;
    std::vector<const Type*> types;
    std::vector<const Type*> shown;    // the types it prints with a function of their own
    std::vector<const Type*> compared; // the types it compares, orders or hashes with one, a table's keys among them
};
class Reach {
public:
    Reach(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options);
    ~Reach();
    const Reached& fn(const Item* f);
    const Reached& constant(const Item* c);
    const Reached& type(const Type* t);
    const Reached& shown(const Type* t);  // what printing a `t` uses

    // The function at each place of the table of each type that's made a `dyn` anywhere in the program.
    struct Table {
        const Type* dyn;
        std::vector<Item*> fns;
    };
    const std::vector<Table>& tables();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unordered_map<const void*, std::unique_ptr<Reached>> known_;
    std::unordered_map<const Type*, std::unique_ptr<Reached>> known_shown_;
    std::unique_ptr<std::vector<Table>> tables_;  // null until they're asked for
};

// The C of some functions and of all they call, for contracts.cpp to read: what the emitter writes for
// each, and for the types they use. It isn't what gets compiled, but it's written by the same code.
struct Lowered {
    // Where in the source a call in the C comes from: the innermost expression whose C has it, or else
    // the local that's dropped, or the statement.
    struct Spot {
        const Expr* expr = nullptr;
        const Local* local = nullptr;
        const Stmt* stmt = nullptr;
        const Type* copied = nullptr;  // under "(copy)": the type of what's copied whole there
    };
    struct Fn {
        const Item* item = nullptr;
        std::string text;  // its `parallel for` bodies as functions, then itself
        std::unordered_map<std::string, std::vector<Spot>> spots;  // by the name `c_calls` has for the call
    };
    std::vector<Fn> fns;
    std::vector<const Item*> c_fns;    // the C functions they call
    std::vector<const Item*> dead;     // closures of instances that are only checked, which have no C
    std::string glue;                  // drops, copies, tables, sorts, and the tables of `dyn`s
    std::unordered_map<std::string, const Type*> types;  // by the part of a glue function's name
};
Lowered lower(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
              const std::vector<Item*>& roots);
// Whether the parts a call such as `s.split(",")` gives are views of the text rather than copies.
bool parts_are_views(const Expr* e);

// CLX-334, CLX-390, CLX-620: the C header of a static library, C-ABI shared library, or plugin
// named `name`, declaring `calx_init`, `calx_shutdown`, panic hooks, (for plugins)
// `calx_plugin_info`, and each function the program exports with `@export_c`, in C's own types.
enum class CHeaderKind { staticlib, cdylib, plugin };
// How C lays out a type an `@repr(c)` struct can hold, or such a struct, with the offset of each of
// its fields: each after the one before, at the next multiple of its own alignment.
struct CLayout {
    std::uint64_t size = 0;
    std::uint64_t align = 1;
    std::vector<std::uint64_t> offsets;
};
CLayout c_layout(const Type* t, std::uint64_t pointer_bytes);

std::string c_header(const Program& program, const Names& names, const std::string& name,
                     CHeaderKind kind = CHeaderKind::staticlib);

}  // namespace calx
