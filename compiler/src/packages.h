// Packages (CLX-370): a folder with a `calx.toml` giving its name, version and dependencies, by
// local path or by git URL, which calx.lock pins to commits. A dependency's modules are found
// under its own folder, and a program imports them under the dependency's name: module `x.y` of
// package `spar` is `spar.x.y`, and its file `spar.calx` is `spar`.
#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "source.h"
#include "target.h"

namespace calx {

// CLX-371: what a calx.toml's `[c]` table, or `[c.windows]`, `[c.linux]`, `[c.macos]` or
// `[c.ios]`, says the package compiles and links: its C, C++ and Objective-C files, compiled with
// the build's clang, with the folders their headers are in and the macros they're given, and the
// libraries and frameworks it links. Paths are whole, from the package's folder.
struct CBuild {
    std::vector<std::string> sources;
    std::vector<std::string> include;       // `-I`
    std::vector<std::string> define;        // `-D`: `NAME` or `NAME=VALUE`
    std::vector<std::string> flags;         // more of clang's options for its files, such as `-std=c++17`
    std::vector<std::string> libraries;     // `-l`
    std::vector<std::string> frameworks;    // macOS and iOS
    std::vector<std::string> library_path;  // `-L`
    std::vector<std::string> pkg_config;    // names `pkg-config` gives the compile and link options of
};

struct Package {
    std::string name;
    std::string version;
    // What a Windows program built from it says it is, in its version resource, if calx.toml
    // gives them (CLX-414). Only the main package's are read.
    std::string description, company, copyright;
    // CLX-620: module names or prefixes explicitly blessed to use `unsafe` and `extern` under
    // `--safe-only` / `--plugin` (e.g. SDK ABI glue modules). Only the main package's are used.
    std::vector<std::string> allow_unsafe_modules;
    // The folder its calx.toml is in, where its modules are found: as a path from the current
    // folder when it's under it, and otherwise whole.
    std::string dir;
    // How it was found, for messages: `../util`, or `https://host/spar.git` at tag `v1.0.0`.
    std::string source;
    std::map<std::string, std::size_t> deps;  // each dependency's name, and its index
    // CLX-371: its `[c]` table, for every system, and each system's own, by its name.
    CBuild c;
    std::map<std::string, CBuild> c_os;
};

// CLX-968: what a `--sealed` build takes from where. A file's package is the one whose folder it's
// really in, links followed, since the source being built chooses its modules' names, its
// dependencies' names and where they point.
struct Sealing {
    bool on = false;
    std::vector<std::string> trusted;  // `--trust-package`: the packages' folders, as `real_folder` gives them

    // Whether `folder`, a package's, is one the command names.
    bool trusts(const std::string& folder) const;
};

// `path` with links followed, and on Windows its letters' case as the disk has it, with `/`s.
std::string real_folder(const std::string& path);

// Whether `inner` is `outer` or under it, both from `real_folder`.
bool real_within(const std::string& inner, const std::string& outer);

struct PackageSet {
    // The packages, the one whose calx.toml was found first. Empty when there's no calx.toml.
    std::vector<Package> packages;
    // Each place a calx.toml was looked for and none was, and each file this wrote, calx.lock,
    // for the build's record (CLX-242). The calx.toml and calx.lock files read are in Sources.
    std::vector<std::string> missing;
    std::vector<std::string> written;
    std::string lock;  // the main package's calx.lock, whether it's there or not

    bool any() const { return !packages.empty(); }
    // The package of that name, or -1.
    int find(const std::string& name) const;
};

// Looks for the calx.toml nearest `from`, a folder, in it and the folders above it, and reads it
// and the packages it depends on, directly or not. A git dependency calx.lock pins is used from the
// cache as it is, with no git at all; one it doesn't, or a commit not yet fetched, is fetched with
// `git` from PATH, and calx.lock is written with what it was pinned to. Errors, such as a missing
// field, a path that isn't there or two packages of one name, go to `diags`. With no calx.toml,
// `out` is left with no packages and nothing is an error. When `sealing` is on, a package it doesn't
// trust can't have a `[c]` table, a dependency from git, or one outside the main package's folder.
void load_packages(Sources& sources, Diagnostics& diags, const std::string& from, PackageSet& out, const Sealing& sealing = {});

// CLX-371: adds to `out` what the packages' `[c]` tables give for `os`, each system's table after
// the one for all: the files to compile with their options, the headers in the packages' own folders
// that they may include, and the libraries, frameworks and folders to link with, with what
// `pkg-config` gives for the names they list. Returns false with the reason in `error` if
// pkg-config can't give it.
struct Linking;
bool package_linking(const PackageSet& set, Os os, Linking& out, std::string& error);

// CLX-371: the language clang compiles a file with the extension `ext` in, as its `-x` names it:
// `c`, `c++`, `objective-c` or `objective-c++`; "" for any other.
std::string c_language(const std::string& ext);

// The headers in the folders `linking` names, and those that these and the C the packages compile
// include by a path in quotes: what can change with that C.
std::vector<std::string> package_headers(const Linking& linking);

}  // namespace calx
