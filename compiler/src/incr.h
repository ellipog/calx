// Incremental frontend cache: per-module stripped interface stubs, declaration hashes, and
// compiled object manifests so small edits only re-check and re-emit the changed module (or
// changed shard of a large module) and its transitive dependents.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "check.h"
#include "emit.h"
#include "parser.h"
#include "record.h"
#include "toolchain.h"

namespace calx {

constexpr std::size_t kLargeModuleBytes = 64 * 1024;

struct IncrUnit {
    std::string name;          // C file name, e.g. `server_network__s3.c`
    std::string obj_path;
    std::string content_hash;
    std::uint64_t rt_mask = 0;
};

struct IncrFnEntry {
    std::string fn_name;       // unqualified name (sanity check)
    std::string c_name;
    std::uint32_t start_line = 0;
    std::string body_hash;
    std::uint32_t shard_idx = 0;
    std::vector<std::string> used_refs;
};

struct IncrImportEdge {
    std::string path;          // dotted import path as written in the module
    std::uint32_t target = 0;  // index into IncrManifest::modules
};

struct IncrModule {
    std::string module_name;   // dotted name, e.g. `server.network`
    std::string prefix;        // C prefix, e.g. `server_network`
    std::string path;          // path as loaded (for diagnostics / stack traces)
    std::string abs_path;      // absolute path on disk
    Stamp stamp;               // {0, -1, false} if written within kRacy window (verify via content_hash)
    std::string content_hash;
    std::string pub_interface_hash;
    std::string local_decl_hash;
    std::uint32_t stub_offset = 0;
    std::uint32_t stub_len = 0;
    std::uint32_t gen_stub_offset = 0;
    std::uint32_t gen_stub_len = 0;
    bool is_attr_closure = false;
    bool has_attrs = false;
    std::vector<IncrImportEdge> imports;
    std::uint32_t shard_count = 1;
    std::vector<IncrUnit> units;         // module units / shards
    std::vector<IncrFnEntry> fn_entries; // populated for large modules (> kLargeModuleBytes)
    std::vector<std::string> linked_libs;
    std::vector<std::string> linked_frameworks;
};

struct IncrWatchedFile {
    std::string path;
    Stamp stamp;
    std::string content_hash;  // populated only when stamp was within kRacy window
};

struct IncrManifest {
    bool check_only = false;
    bool had_c_exports = false;
    // An attribute asked for an item to be named elsewhere (CLX-713), which only a check of the
    // whole program, with the answers that ask, can tell.
    bool has_requirements = false;
    std::string exports_sig_hash;
    std::string expand_answer;
    std::vector<std::string> tests;
    std::vector<IncrWatchedFile> watched_files;
    std::vector<IncrWatchedFile> watched_folders;
    std::vector<std::string> missing_files;
    std::vector<std::string> library_folders;
    // What the packages' calx.toml files say (CLX-371, CLX-414), which an incremental build doesn't
    // read again: what they compile and link, without its `headers`, and the program's own package,
    // with no name if it has none. A change to a calx.toml makes a full build.
    Linking packages;
    ProgramInfo info;
    std::vector<IncrModule> modules;  // non-builtin modules in DFS post-order
    // Shared generic, glue, and embed units across the program (for build/run/test).
    std::vector<IncrUnit> shared_units;
    std::vector<std::string> shared_gen_names;
    std::vector<std::string> shared_glue_names;
    std::vector<std::string> external_fn_names;  // functions needed across files, including reachable std functions
    std::vector<std::pair<std::string, IncrUnit>> embed_units;  // (const c_name, unit)
    // Populated on load from `<path>.stubs`.
    std::string stubs_blob;
};

// Where the incremental manifest is kept for the build described by `key` (same key vector as
// `record_path`, plus `tc_identity` for builds).
std::string incr_manifest_path(const std::string& cache, const std::vector<std::string_view>& key);

// Loads manifest + stubs pack from disk. Returns false if missing, corrupt, or version-mismatched.
bool load_incr_manifest(const std::string& path, IncrManifest& out);

// Saves manifest + stubs pack atomically. Pass `write_stubs = false` when `stubs_blob` is unchanged.
bool save_incr_manifest(const std::string& path, const IncrManifest& m, bool write_stubs = true);

// Strips non-generic function bodies (in `skipped`, sorted by `begin`) to `{}` and drops `//`
// non-doc comments while preserving `///` doc comments and all declarations/generics verbatim.
std::string extract_stub_text(std::string_view src, const std::vector<SkippedBody>& skipped);

// Computes `pub_interface_hash` and `local_decl_hash` for a parsed module skeleton (whose
// non-generic bodies are listed in `skipped`).
void compute_decl_hashes(const Module* m, const Names& names, std::string_view src,
                         const std::vector<SkippedBody>& skipped, std::string_view gen_stub,
                         std::string& out_pub_hash, std::string& out_local_hash,
                         std::string* out_stub = nullptr);

// Computes a stable hash of a `--lib` program's `@export` signatures.
std::string exports_sig_hash(const Program& prog);

// Returns true if any item in `m` carries a non-builtin `@attribute` use or `@attribute` def.
bool module_has_library_attrs(const Module* m, const Names& names);

// Builds an `IncrManifest` from a completed full check or build run.
IncrManifest build_incr_manifest(
    const Program& prog,
    const Sources& sources,
    const Names& names,
    bool check_only,
    std::int64_t build_start,
    const std::string& expand_answer,
    const std::unordered_set<const Module*>& attr_closure_mods,
    const std::unordered_map<const Module*, std::string>& generated_by_mod,
    const std::vector<std::string>& watched_files,
    const std::vector<std::string>& watched_folders,
    const std::vector<std::string>& missing_files,
    const std::vector<std::string>& library_folders,
    const IncrementalCheck& incr_check,
    const IncrementalEmit* incr_emit,
    const std::vector<CFile>* c_files,
    const BuildResult* build_res,
    std::string_view os_name);

// Result of planning an incremental run against an existing `IncrManifest`.
struct IncrPlan {
    bool valid = false;
    bool any_changed = false;
    std::string fallback_reason;
    std::vector<std::size_t> dirty_indices;  // indices into manifest.modules
    std::unordered_set<std::size_t> dirty_set;
    // Per changed module index: raw file text read during validation + content hash + new stamp.
    std::unordered_map<std::size_t, std::string> changed_texts;
    std::unordered_map<std::size_t, std::string> changed_hashes;
    std::unordered_map<std::size_t, Stamp> changed_stamps;
    // Tier 2 partial dirty modules (large files with pure body edits):
    // maps module index -> set of dirty shard indices (for build) or empty for fn-only check.
    struct PartialInfo {
        bool is_partial = false;
        std::unordered_set<std::size_t> dirty_shards;
        std::unordered_set<std::size_t> dirty_fn_positions;  // index in skipped vector
        std::unordered_set<std::string> seeded_used_names;
        std::vector<IncrFnEntry> updated_fn_entries;
    };
    std::unordered_map<std::size_t, PartialInfo> partial;
    std::unordered_map<std::size_t, std::string> new_pub_hashes;
    std::unordered_map<std::size_t, std::string> new_local_hashes;
    std::unordered_map<std::size_t, std::string> new_stub_texts;
    // Clean `.o` files to pass directly to `build_program(..., prebuilt)` (build/run/test only).
    std::vector<PrebuiltUnit> prebuilt_units;
    std::unordered_set<std::string> cached_shared_gens;
    std::unordered_set<std::string> cached_shared_glue;
    std::unordered_set<std::string> cached_embeds;
    // Clean modules' `@link` libs/frameworks to union with dirty modules' links.
    std::vector<std::string> clean_linked_libs;
    std::vector<std::string> clean_linked_frameworks;
};

// Validates global inputs, stats/hashes module files, classifies dirty modules & Tier 2 partial
// shards, and verifies cached `.o` files exist. Returns `plan.valid == false` to fall back to a
// full check/build cleanly.
IncrPlan plan_incremental(const IncrManifest& manifest, bool check_only,
                          const std::string* stdin_path = nullptr,
                          const std::string* stdin_text = nullptr);

// Loads `std.core` + clean stubs + dirty modules (including Tier 2 partial body parsing) into
// `sources`/`arena` in exact DFS post-order with all `import` pointers wired.
bool load_incremental_modules(const IncrManifest& manifest, const IncrPlan& plan,
                              ParseContext ctx, Sources& sources,
                              std::vector<Module*>& out_modules,
                              IncrementalCheck& out_incr_check,
                              IncrementalEmit* out_incr_emit);

// Updates `manifest` in place from an incremental check or build, for `save_incr_manifest` once it
// has succeeded, whose `write_stubs` is `stubs_changed`. Returns false if it isn't to be saved.
bool update_incr_manifest(
    IncrManifest& manifest,
    const IncrPlan& plan,
    const Program& prog,
    const Sources& sources,
    const Names& names,
    const std::vector<Module*>& loaded_modules,
    std::int64_t build_start,
    const IncrementalCheck& incr_check,
    const IncrementalEmit* incr_emit,
    const std::vector<CFile>* c_files,
    const BuildResult* build_res,
    std::string_view os_name,
    bool& stubs_changed);

}  // namespace calx
