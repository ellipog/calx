// The `calx` command.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "affected.h"
#include "analyze.h"
#include "check.h"
#include "contracts.h"
#include "effects.h"
#include "emit.h"
#include "eval_fast.h"
#include "expand.h"
#include "format.h"
#include "incr.h"
#include "jobs.h"
#include "lsp.h"
#include "manage.h"
#include "modules.h"
#include "parser.h"
#include "record.h"
#include "source.h"
#include "target.h"
#include "toolchain.h"
#include "update.h"
#include "doctor.h"
#include "term.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
extern char** environ;
#endif

using namespace calx;

namespace {

// `calx 0.2.0 (3f9c2a1b7d4e, 2026-11-01)` for a release or a nightly, which CI stamps with its
// commit and date, and `calx 0.2.0-dev (built from source)` otherwise.
void print_version() {
    // In a terminal, beside the mark, with where this calx is.
    const term::Caps& c = term::out();
    if (c.color) {
        std::string platform = target_label(kHost);
        std::string built = CALX_COMMIT[0] ? std::string(CALX_COMMIT) + ", " + CALX_DATE : "built from source";
        std::printf("\n%s\n", term::beside_mark(c, {"", "", term::bold(c, "calx ") + term::accent(c, CALX_VERSION),
                                                    term::dim(c, built + " \xC2\xB7 " + platform),
                                                    term::dim(c, self_exe().string()), "", ""})
                                  .c_str());
        return;
    }
    if (CALX_COMMIT[0]) {
        std::printf("calx %s (%s, %s)\n", CALX_VERSION, CALX_COMMIT, CALX_DATE);
    } else {
        std::printf("calx %s (built from source)\n", CALX_VERSION);
    }
}

// The help in a terminal: the mark with the usage beside it, then the commands in groups under
// headings, each with what it takes and what it does, wrapped to the terminal's width. What's in
// backticks is in the accent.
struct HelpRow {
    const char* name;
    const char* takes;
    const char* does;
};

struct HelpGroup {
    const char* title;
    std::vector<HelpRow> rows;
};

const std::vector<HelpGroup>& help_groups() {
    static const std::vector<HelpGroup> groups = {
        {"start", {{"new", "NAME", "start a program: `calx new hello` makes hello/hello.calx; `calx new tidy.calx`, a script"}}},
        {"build and run",
         {{"run", "FILE", "build a program and run it; arguments after `--` go to it"},
          {"build", "FILE", "build a program (`-o` names the output)"},
          {"check", "FILE", "check a program without building it"},
          {"test", "FILE [NAMES]", "run a file's @test functions, as many at once as there are processors; names pick tests"},
          {"replay", "LOG [LOG | FILE]", "say what a log of std.replay holds, where two differ, or whether a program still does the same"},
          {"eval", "CODE", "run code and print its last value: `calx eval \"1 << 20\"`"}}},
        {"tools",
         {{"fmt", "PATHS", "format .calx files, or a folder's (`--check` changes nothing, `--stdin` reads standard input)"},
          {"lsp", "", "tell an editor about a file as it's written: errors, completion, definitions (docs/reference/editors.md)"},
          {"serve", "[FOLDER]", "serve a folder's files over HTTP on this machine (`--port N`, `--bind ADDRESS`)"},
          {"emit-c", "FILE", "print the C a program compiles to (`-o` names a file)"},
          {"expand", "FILE", "print the code a program's attributes generate"},
          {"effects", "FILE", "say what each of a file's functions depends on: the clock, chance, files and so on (`--contracts`: whether it allocates, waits, copies or panics)"},
          {"analyze", "FILE", "list where a program allocates and copies, and which loops clang couldn't make vectors of (`--all`, `--json`)"}}},
        {"calx itself",
         {{"update", "", "install the newest release (`--check`, `--nightly`, `--stable`, `--to V`, `--rollback`)"},
          {"doctor", "", "check that Calx can build and run programs, and say how to fix what's wrong"},
          {"clean", "", "remove the build cache, and say how much room that gave back (`--keep-mb N` keeps N MB of each, used most recently)"},
          {"uninstall", "", "remove Calx, its build cache and its PATH entry (`--yes` doesn't ask)"},
          {"completions", "SHELL", "print completions for bash, zsh, fish or powershell"},
          {"version", "", "print the version, and where this calx is"}}},
        {"options",
         {{"--release", "", "optimize; the default, a debug build, builds fastest"},
          {"--cpu", "LEVEL", "the processor a release build counts on: `x86-64-v2` for one without AVX2"},
          {"--target", "TARGET", "the system to build for, such as `wasm32` or `aarch64-ios` from a Mac; the default is this one"},
          {"--jobs", "N", "use at most N processors; the default is all this process may use"},
          {"--lib", "", "build a library, which a program opens while it runs"},
          {"--staticlib", "", "build a static library and its C header, for a C, C++ or Rust program to link"},
          {"--cdylib", "", "build a C-ABI shared library and its C header, to load dynamically or link"},
          {"--plugin", "", "build a standalone C-ABI plugin (`--safe-only` by default, always with `--fuel`) with `calx_plugin_info` metadata"},
          {"--safe-only", "", "forbid `unsafe` and `extern` outside `std` and blessed SDK glue modules"},
          {"--sealed", "", "build source nobody trusts: `--safe-only`, and no `@attribute` functions, `embed`, C or git of its own"},
          {"--trust-package", "DIR", "with `--sealed`, trust the package in the folder DIR"},
          {"--allow-unsafe", "", "allow `unsafe` and `extern` in a `--plugin` build, stamping `trusted_required = true`"},
          {"--allow-unsafe-module", "MOD", "bless module `MOD` (or prefix) as SDK ABI glue allowed to use `unsafe` under `--safe-only`"},
          {"--xcframework", "", "build a static library for an iPhone and the simulator, in an XCFramework Xcode links"},
          {"--fuel", "", "count a tick at each turn of a loop and each function entered, for std.plugin's budgets"},
          {"--plugin-interrupt", "", "poll the host's interrupt flag at native plugin fuel checks"},
          {"--plugin-stack", "", "check the stack at function entry for std.plugin calls without counting ticks"},
          {"-o", "PATH", "where build and emit-c write"},
          {"-l", "NAME", "link a C library, as `@link` does: `-l mpv` for libmpv"},
          {"-L", "FOLDER", "a folder to look for C libraries in, which `calx run` finds them in as the program starts too"},
          {"--timings", "", "print how long each step took"},
          {"--verbose", "", "print the clang commands"},
          {"--no-line", "", "leave #line directives out of the C"},
          {"--json", "", "errors as JSON lines on standard output, for editors"},
          {"--stdin", "", "read the file from standard input; its path names it in errors"}}},
        {"test options",
         {{"--seed", "N", "make std.check's inputs from another seed, or from a `random` one"},
          {"--inputs", "N", "try each property with N inputs"},
          {"--replay", "INPUT", "run one test with an input a failure printed"},
          {"--save", "", "keep the inputs that fail in FILE.cases, which are tried first from then on"},
          {"--affected", "", "run only the tests that a change since they last passed can matter to"},
          {"--all", "", "run every test, and check what `--affected` would have left out"},
          {"--explain", "", "with either, say why each test runs or doesn't"},
          {"--no-cache", "", "with either, neither use nor keep what earlier runs found"},
          {"--workers", "N", "run each test's `parallel for` loops on N workers"},
          {"--compare", "", "run each test in debug and release, on one worker and on many, and say where they differ"},
          {"--timeout", "N", "end a test that's still running after N seconds, which fails"}}},
    };
    return groups;
}

std::string styled_help(const term::Caps& c) {
    std::string version = CALX_COMMIT[0] ? std::string(CALX_VERSION) : std::string(CALX_VERSION) + ", built from source";
    std::string out = "\n" + term::beside_mark(c, {
        "",
        "",
        term::bold(c, "calx ") + term::dim(c, version),
        term::dim(c, "usage  ") + "calx " + term::accent(c, "<command>") + " [options] <file.calx>",
        "       calx <file.calx> [arguments]" + term::dim(c, "   runs it"),
        "",
        "",
    });
    std::size_t first = 0;
    for (const HelpGroup& g : help_groups()) {
        for (const HelpRow& r : g.rows) first = std::max(first, std::strlen(r.name) + 1 + std::strlen(r.takes));
    }
    int column = 4 + static_cast<int>(first) + 3;
    int room = std::max(30, c.columns - column - 1);
    for (const HelpGroup& g : help_groups()) {
        out += "\n  " + term::heading(c, g.title) + "\n";
        for (const HelpRow& r : g.rows) {
            std::string left = "    " + term::accent(c, r.name) + (*r.takes ? " " + term::dim(c, r.takes) : "");
            std::vector<std::string> lines = term::wrap(r.does, room);
            for (std::size_t i = 0; i < lines.size(); i++) {
                out += term::pad(i == 0 ? left : "", column) + term::code(c, lines[i], false) + "\n";
            }
        }
    }
    out += "\n  " + term::dim(c, "The guide and the reference are at ") + term::accent(c, "https://calxlang.com/docs") + "\n";
    return out;
}

// The help text as it is, or in a terminal laid out as `styled_help` lays it out.
void print_help(std::FILE* to, const term::Caps& c, const char* text) {
    if (!c.color) {
        std::fputs(text, to);
        return;
    }
    std::fputs(styled_help(c).c_str(), to);
}

// The help, on standard output when it's asked for, or on standard error with status 2 when a
// command line was wrong.
int usage(bool asked = false) {
    std::FILE* to = asked ? stdout : stderr;
    print_help(to, asked ? term::out() : term::err(),
        "usage: calx <command> [options] <file.calx>\n"
        "       calx [options] <file.calx> [arguments]   run a program, giving it the arguments\n"
        "\n"
        "commands:\n"
        "  new       start a program: calx new hello makes hello/hello.calx, calx new tidy.calx a script\n"
        "  check     check a program without building it\n"
        "  build     build a program (-o names the output)\n"
        "  run       build a program and run it; arguments after -- go to the program\n"
        "  test      build a file's @test functions and run each, as many at once as there are\n"
        "            processors; names after the file pick the tests whose names hold one\n"
        "  replay    say what a log of std.replay holds, or where it differs from another, or run a\n"
        "            program with it: calx replay LOG [OTHER | FILE.calx [TEST]]\n"
        "  eval      run code given as one argument, and print its last expression's value:\n"
        "            calx eval \"1 << 20\", or calx eval \"let x = 3; x * x\"\n"
        "  emit-c    print the C a program compiles to (-o names a file)\n"
        "  expand    print the code a program's attributes generate\n"
        "  effects   say what each of a file's functions depends on: the clock, chance, files and so on\n"
        "            (--contracts: whether it allocates, waits, copies or panics)\n"
        "  analyze   list where a program allocates, copies and waits, locks taken in different\n"
        "            orders, large stack frames, and which loops clang couldn't make vectors of, with\n"
        "            why (--all takes in the standard library, --json prints it for tools)\n"
        "  fmt       format .calx files in place, or those under a folder (--check changes nothing,\n"
        "            --stdin formats standard input to standard output)\n"
        "  serve     serve a folder's files over HTTP on this machine, as python -m http.server\n"
        "            does: calx serve [folder] [--port N] [--bind ADDRESS]\n"
        "  update    install the newest release (--check, --nightly, --stable, --to V, --rollback)\n"
        "  doctor    check that Calx can build and run programs, and say how to fix what's wrong\n"
        "  clean     remove the build cache, and say how much that freed (--keep-mb N keeps N MB\n"
        "            of compiled files and of programs, used most recently)\n"
        "  uninstall remove Calx, its build cache and its PATH entry (--yes doesn't ask)\n"
        "  completions SHELL\n"
        "            print completions for bash, zsh, fish or powershell\n"
        "  version   print the compiler's version\n"
        "\n"
        "options:\n"
        "  --release   optimize (the default is a debug build, which builds fastest)\n"
        "  --cpu LEVEL the processor a release build counts on: x86-64, x86-64-v2, x86-64-v3 (the\n"
        "            default) or x86-64-v4 on x86; armv8-a or armv8.2-a (the default) on Arm\n"
        "            Linux and Windows. CALX_CPU says the same\n"
        "  --target TARGET\n"
        "            the system to build for: this one, wasm32, or from a Mac aarch64-ios and aarch64-ios-sim\n"
        "  --jobs N    use at most N processors (the default is all this process may use).\n"
        "            CALX_JOBS says the same\n"
        "  --lib       build a library, which a program opens while it runs\n"
        "  --staticlib build a static library, and its C header, for a C, C++ or Rust program to link\n"
        "  --cdylib    build a C-ABI shared library (.so, .dll + .lib, .dylib) and its C header\n"
        "  --plugin    build a standalone C-ABI plugin (--safe-only by default, always with --fuel)\n"
        "              with calx_plugin_info\n"
        "  --safe-only forbid unsafe and extern outside std and blessed SDK glue modules\n"
        "  --sealed    build source nobody trusts: --safe-only, and no @attribute functions, embed,\n"
        "              C or git of its own\n"
        "  --trust-package DIR\n"
        "              with --sealed, trust the package in the folder DIR\n"
        "  --allow-unsafe\n"
        "              permit unsafe and extern in a --plugin build, stamping trusted_required = true\n"
        "  --allow-unsafe-module MOD\n"
        "              bless module MOD (or prefix) to use unsafe/extern under --safe-only\n"
        "  --xcframework\n"
        "            build a static library for an iPhone and the iOS simulator, in an XCFramework\n"
        "            with its header, for an Xcode project to link (on a Mac with Xcode)\n"
        "  --fuel      count a tick at each turn of a loop and each function entered, so a plugin's\n"
        "            call stops when its budget of ticks runs out (std.plugin)\n"
        "  --plugin-interrupt\n"
        "            poll the host's interrupt flag at fuel checks (requires --plugin)\n"
        "  --plugin-stack\n"
        "            check the stack at function entry for std.plugin calls without counting ticks\n"
        "  -o PATH     where build and emit-c write\n"
        "  --timings   print how long each step took\n"
        "  --verbose   print the clang commands\n"
        "  --no-line   leave #line directives out of the C\n"
        "  --json      print errors as JSON lines on standard output, for editors\n"
        "  --stdin     read the file's text from standard input; the path names it in errors\n"
        "\n"
        "test options:\n"
        "  --seed N    make std.check's inputs from another seed, or from a `random` one\n"
        "  --inputs N  try each property with N inputs\n"
        "  --replay INPUT\n"
        "              run one test with an input a failure printed\n"
        "  --save      keep the inputs that fail in FILE.cases, which are tried first from then on\n"
        "  --affected  run only the tests that a change since they last passed can matter to\n"
        "  --all       run every test, and check what `--affected` would have left out\n"
        "  --explain   with either, say why each test runs or doesn't\n"
        "  --no-cache  with either, neither use nor keep what earlier runs found\n"
        "  --workers N run each test's `parallel for` loops on N workers\n"
        "  --compare   run each test in debug and release, on one worker and on many, and say\n"
        "              where they differ\n"
        "  --timeout N end a test that's still running after N seconds, which fails\n");
    return asked ? 0 : 2;
}

struct Options {
    std::string command;
    std::string input;
    std::string output;
    std::vector<std::string> program_args;
    std::vector<std::string> filters;  // `calx test`: the tests to run are those whose names hold one
    BuildMode mode = BuildMode::debug;
    std::string cpu;    // `--cpu`: the processor level a release build counts on, or "" (CLX-381)
    bool cpu_given = false;
    Target target = kHost;  // `--target`: what to build for, the host unless it names another (CLX-409)
    bool target_given = false;
    bool library = false;
    bool staticlib = false;  // `--staticlib`, for a host that isn't Calx (CLX-334)
    bool cdylib = false;     // `--cdylib`, C-ABI shared library (CLX-390)
    bool plugin = false;     // `--plugin`, standalone C-ABI plugin with metadata descriptor (CLX-620)
    bool safe_only = false;  // `--safe-only`, forbid `unsafe`/`extern` outside `std` and blessed modules
    bool allow_unsafe = false;  // `--allow-unsafe`, opt-in for trusted `--plugin` builds
    std::vector<std::string> allow_unsafe_modules;  // `--allow-unsafe-module MOD`
    Sealing sealing;  // `--sealed`, and `--trust-package DIR` (CLX-968)
    bool xcframework = false;  // `--xcframework`: a static library for iOS, both kinds, for Xcode (CLX-408)
    bool fuel = false;  // `--fuel`: a tick at each loop turn and function entry, for std.plugin's budgets (CLX-6)
    bool plugin_stack = false;
    bool plugin_interrupt = false;
    bool timings = false;
    bool verbose = false;
    bool line_directives = true;
    bool json = false;
    bool contracts = false;  // `calx effects --contracts`: what a contract is about, rather than what it depends on
    bool all = false;  // `--all`, for `analyze`: the standard library's code too
    bool stdin_text = false;
    // CLX-331: `-l NAME`, C libraries to link, and `-L FOLDER`, where to look for them, absolute.
    std::vector<std::string> libraries;
    std::vector<std::string> library_folders;
    // `calx test`: how std.check makes its inputs, "" where the command line doesn't say.
    std::string test_seed;
    std::string test_inputs;
    std::string test_replay;
    std::string test_workers;
    std::string test_timeout;  // seconds
    bool test_save = false;
    bool test_compare = false;
    // Which of them run: with `--affected`, those that can give something else than they last did, and
    // with `--all`, every one, which checks that choice. `--explain` says why each does or doesn't.
    bool test_affected = false;
    bool test_all = false;
    bool test_explain = false;
    bool test_no_cache = false;

    bool plans_tests() const { return test_affected || test_all; }

    bool is_clib() const { return staticlib || cdylib || plugin; }
    bool effective_safe_only() const { return safe_only || sealing.on || (plugin && !allow_unsafe); }
};

// `--trust-package DIR` or `--trust-package=DIR` at `argv[i]` (CLX-968): 1 if it was one, 0 if it's
// something else, and 2, the status to stop with, if DIR isn't a package's folder.
int trust_package_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i];
    std::string v;
    if (a.rfind("--trust-package=", 0) == 0) v = a.substr(16);
    else if (a != "--trust-package") return 0;
    else v = i + 1 < argc ? argv[++i] : "";
    if (v.empty() || v[0] == '-') {
        std::fprintf(stderr, "calx: --trust-package takes a package's folder, such as `--trust-package vendor/sdk`\n");
        return 2;
    }
    std::string dir = real_folder(v);
    if (!file_exists(dir + "/calx.toml")) {
        std::fprintf(stderr, "calx: --trust-package takes a package's folder, and there's no calx.toml in %s\n", v.c_str());
        return 2;
    }
    opt.sealing.trusted.push_back(std::move(dir));
    return 1;
}

int allow_unsafe_module_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i];
    std::string v;
    if (a.rfind("--allow-unsafe-module=", 0) == 0) v = a.substr(22);
    else if (a != "--allow-unsafe-module") return 0;
    else v = i + 1 < argc ? argv[++i] : "";
    if (v.empty() || v[0] == '-') {
        std::fprintf(stderr, "calx: --allow-unsafe-module takes a module name or prefix, such as `--allow-unsafe-module sdk.abi`\n");
        return 2;
    }
    opt.allow_unsafe_modules.push_back(std::move(v));
    return 1;
}

// Reads one of `calx test`'s own options at `argv[i]`: 0 if it isn't one, 1 if it's read, 2 after an
// error.
int test_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i];
    for (auto [name, into] : {std::pair{"--save", &opt.test_save}, std::pair{"--affected", &opt.test_affected},
                              std::pair{"--all", &opt.test_all}, std::pair{"--explain", &opt.test_explain},
                              std::pair{"--no-cache", &opt.test_no_cache}, std::pair{"--compare", &opt.test_compare}}) {
        if (a != name) continue;
        *into = true;
        return 1;
    }
    for (auto [name, into, what] : {std::tuple{"--seed", &opt.test_seed, "a whole number of up to 64 bits, or `random`"},
                                    std::tuple{"--inputs", &opt.test_inputs, "how many inputs each property is tried with"},
                                    std::tuple{"--workers", &opt.test_workers, "how many workers `parallel for` has, 1 to 1024"},
                                    std::tuple{"--timeout", &opt.test_timeout, "how many seconds a test may run, 1 to 86400"},
                                    std::tuple{"--replay", &opt.test_replay, "an input a failing test printed"}}) {
        std::string eq = std::string(name) + "=";
        if (a.rfind(eq, 0) == 0) *into = a.substr(eq.size());
        else if (a != name) continue;
        else *into = i + 1 < argc ? argv[++i] : "";
        bool number = !into->empty() && into->size() <= 20 && into->find_first_not_of("0123456789") == std::string::npos;
        std::uint64_t n = 0;
        number = number && std::from_chars(into->data(), into->data() + into->size(), n).ec == std::errc();
        bool good = into == &opt.test_replay ? !into->empty() && (*into)[0] != '-'
                    : into == &opt.test_seed ? number || *into == "random"
                                             : number && into->find_first_not_of('0') != std::string::npos;
        if (into == &opt.test_workers) good = good && into->size() <= 4 && std::stoi(*into) <= 1024;
        if (into == &opt.test_timeout) good = good && into->size() <= 5 && std::stoi(*into) <= 86400;
        if (!good) {
            std::fprintf(stderr, "calx: %s takes %s\n", name, what);
            return 2;
        }
        return 1;
    }
    return 0;
}

// The file beside a test's that keeps the inputs that failed.
std::string cases_file(const std::string& input) {
    std::filesystem::path cases = input;
    cases.replace_extension(".cases");
    return cases.string();
}

// `word` as one word of a command that can be pasted. In double quotes PowerShell, sh and cmd all read
// the same, unless it holds what one of them looks into there, and then in single ones. PowerShell
// takes the curly quotes for the straight ones.
std::string shell_word(const std::string& word) {
    if (word.empty()) return "\"\"";
    if (word.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-./:+=") == std::string::npos) return word;
    auto holds = [&](std::initializer_list<const char*> any) {
        return std::any_of(any.begin(), any.end(), [&](const char* x) { return word.find(x) != std::string::npos; });
    };
    if (!holds({"\"", "$", "`", "!", "\\\\", "\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x9E"}) && word.back() != '\\') return "\"" + word + "\"";
    if (!holds({"'", "\xE2\x80\x98", "\xE2\x80\x99", "\xE2\x80\x9A", "\xE2\x80\x9B"})) return "'" + word + "'";
    // With both it's in pieces, each in the kind that takes it. PowerShell joins them only after a letter
    // or the like that's in neither, so a path that has none at its start is from this folder.
    bool bare = std::isalnum(static_cast<unsigned char>(word[0])) || word[0] == '_' || word[0] == '.' || word[0] == '/';
    std::string out = bare ? word.substr(0, 1) : "./";
    bool twice = false, open = false;  // in double quotes, and in any
    for (std::size_t i = bare ? 1 : 0; i < word.size();) {
        std::size_t n = 1;
        while (i + n < word.size() && (static_cast<unsigned char>(word[i + n]) & 0xC0) == 0x80) n++;
        std::string letter = word.substr(i, n);
        bool single = letter == "'" || letter == "\xE2\x80\x98" || letter == "\xE2\x80\x99" || letter == "\xE2\x80\x9A" || letter == "\xE2\x80\x9B";
        if (!open || single != twice) {
            if (open) out += twice ? '"' : '\'';
            out += single ? '"' : '\'';
            twice = single;
            open = true;
        }
        out += letter;
        i += n;
    }
    return open ? out + (twice ? '"' : '\'') : out;
}

// The command that runs this file's tests in the same way, up to the name of one.
std::string test_command(const Options& opt) {
    std::string c = "calx test";
    auto add = [&](const std::string& word) { c += " " + shell_word(word); };
    if (opt.mode == BuildMode::release) add("--release");
    if (opt.fuel) add("--fuel");
    if (opt.plugin_stack) add("--plugin-stack");
    if (opt.cpu_given) add("--cpu"), add(opt.cpu);
    for (const std::string& l : opt.libraries) add("-l"), add(l);
    for (std::string f : opt.library_folders) {
        // Windows PowerShell hands a program `"C:\my libs\"`, whose last quote is then one of the name's.
        while (f.size() > 3 && (f.back() == '\\' || f.back() == '/')) f.pop_back();
        add("-L"), add(f);
    }
    if (!opt.test_workers.empty()) add("--workers"), add(opt.test_workers);
    add(opt.input);
    return c;
}

// Tells the tests how they were asked to run, which std.check reads, and `mark`, which begins each
// line std.check prints for `calx test`, so nothing a test prints itself is taken for one.
void set_test_environment(const Options& opt, const std::string& mark) {
    std::string seed = opt.test_seed;
    if (seed == "random") {
        std::random_device rd;
        seed = std::to_string((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
    }
    auto put = [](const char* name, const std::string& value) {
        // One that isn't given is taken out, as a test can run `calx test` itself.
        if (value.empty()) unset_environment(name);
        else set_environment(name, value);
    };
    put("CALX_TEST_SEED", seed);
    put("CALX_TEST_INPUTS", opt.test_inputs);
    put("CALX_TEST_WORKERS", opt.test_workers);
    put("CALX_TEST_TIMEOUT", opt.test_timeout);
    put("CALX_TEST_REPLAY", opt.test_replay);
    put("CALX_TEST_SAVE", opt.test_save ? "1" : "");
    put("CALX_TEST_COMMAND", test_command(opt));
    // Absolute, as a test can go to another folder first.
    std::error_code ec;
    std::filesystem::path cases = std::filesystem::absolute(cases_file(opt.input), ec);
    put("CALX_TEST_CASES", ec ? cases_file(opt.input) : cases.string());
    put("CALX_TEST_CASES_NAME", cases_file(opt.input));
    put("CALX_TEST_MARK", mark);
}

CheckOptions check_options_for(const Options& opt, const PackageSet* packages) {
    CheckOptions co;
    co.need_main = opt.command != "check" && opt.command != "test" && opt.command != "effects";
    co.library = opt.library;
    co.c_library = opt.is_clib();
    co.c_library_kind = opt.plugin ? "plugin" : opt.cdylib ? "shared library" : "static library";
    co.plugin = opt.plugin;
    co.safe_only = opt.effective_safe_only();
    co.sealed = opt.sealing.on;
    co.allow_unsafe_modules = opt.allow_unsafe_modules;
    co.target = opt.target;
    if (packages && packages->any()) {
        for (const std::string& m : packages->packages[0].allow_unsafe_modules) {
            co.allow_unsafe_modules.push_back(m);
        }
    }
    return co;
}

EmitOptions emit_options_for(const Options& opt) {
    EmitOptions eo;
    eo.line_directives = opt.line_directives;
    eo.library = opt.library;
    eo.tests = opt.command == "test";
    eo.staticlib = opt.is_clib();
    eo.plugin = opt.plugin;
    eo.release = opt.mode == BuildMode::release;
    eo.fuel = opt.fuel;
    eo.plugin_stack = opt.plugin_stack;
    eo.plugin_interrupt = opt.plugin_interrupt;
    eo.wasm32 = is_wasm(opt.target);
    eo.ptr32 = is_32bit(opt.target);
    eo.calx_version = CALX_VERSION;
    return eo;
}

// `-l NAME` or `-lNAME`, and `-L FOLDER` or `-LFOLDER`, at `argv[i]`, put in `opt` (CLX-331): 1 if it
// was one, 0 if it's something else, and 2, the status to stop with, if it names nothing.
int link_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i];
    if (a.size() < 2 || a[0] != '-' || (a[1] != 'l' && a[1] != 'L')) return 0;
    bool folder = a[1] == 'L';
    std::string v = a.size() > 2 ? a.substr(2) : i + 1 < argc ? argv[++i] : "";
    if (v.empty() || v[0] == '-') {
        std::fprintf(stderr, folder ? "calx: -L takes a folder to look for C libraries in, such as `-L vendor/lib`\n"
                                    : "calx: -l takes a C library to link, such as `-l mpv` for libmpv\n");
        return 2;
    }
    if (folder) opt.library_folders.push_back(absolute_path(v));
    else opt.libraries.push_back(v);
    return 1;
}

double ms(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// `--cpu LEVEL` or `--cpu=LEVEL` at `argv[i]`, its level put in `opt` (CLX-381): 1 if it was one, 0 if
// it's something else, and 2, the status to stop with, if it has no level.
int cpu_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i];
    if (a.rfind("--cpu=", 0) == 0) opt.cpu = a.substr(6);
    else if (a != "--cpu") return 0;
    else opt.cpu = i + 1 < argc ? argv[++i] : "";
    if (opt.cpu.empty()) {
        std::fprintf(stderr, "calx: --cpu takes the processor level a release build counts on, such as `--cpu %s`\n",
                     kHost.arch == Arch::x86_64 ? "x86-64-v2" : cpu_levels(kHost)[0]);
        return 2;
    }
    opt.cpu_given = true;
    return 1;
}

// `--jobs N` or `--jobs=N` at `argv[i]` (CLX-372): 1 if it was one, 0 if it's something else, and 2,
// the status to stop with, if it isn't a number from 1 up.
int jobs_option(int argc, char** argv, int& i) {
    std::string a = argv[i], n;
    if (a.rfind("--jobs=", 0) == 0) n = a.substr(7);
    else if (a != "--jobs") return 0;
    else n = i + 1 < argc ? argv[++i] : "";
    if (set_jobs(n)) return 1;
    std::fprintf(stderr, "calx: --jobs takes how many processors to use at most, a number from 1 up, such as `--jobs 2`\n");
    return 2;
}

// `--target TARGET` or `--target=TARGET` at `argv[i]`, its target put in `opt` (CLX-409): 1 if it
// was one, 0 if it's something else, and 2, the status to stop with, if it names no target, or
// one this calx can't build for.
int target_option(int argc, char** argv, int& i, Options& opt) {
    std::string a = argv[i], name;
    if (a.rfind("--target=", 0) == 0) name = a.substr(9);
    else if (a != "--target") return 0;
    else name = i + 1 < argc ? argv[++i] : "";
    if (name.empty()) {
        std::fprintf(stderr, "calx: --target takes the system to build for, such as `--target aarch64-ios`\n");
        return 2;
    }
    std::string why;
    if (!parse_target(name, opt.target, why) || !can_build(kHost, opt.target, why)) {
        std::fprintf(stderr, "calx: %s\n", why.c_str());
        return 2;
    }
    opt.target_given = true;
    return 1;
}

bool is_command(const std::string& c) {
    return c == "check" || c == "build" || c == "run" || c == "test" || c == "eval" || c == "emit-c" || c == "expand" ||
           c == "effects" || c == "analyze";
}

// `calx [options] file.calx args...` is `calx run [options] file.calx -- args...`, as `python
// script.py args` is: options before the file are calx's, and everything after it is the
// program's, untouched, so a script's own `--release` or `-o` reaches it. It's what a `#!` line
// runs. The file is one that ends in `.calx`, or any that's there, for a script without the
// extension. 0 when it's set up, or the status to stop with.
int direct_run(int argc, char** argv, Options& opt) {
    int i = 1;
    for (; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--release") {
            opt.mode = BuildMode::release;
        } else if (a == "--fuel") {
            opt.fuel = true;
        } else if (a == "--plugin-stack") {
            opt.plugin_stack = true;
        } else if (a == "--timings") {
            opt.timings = true;
        } else if (int got = cpu_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (int got = jobs_option(argc, argv, i)) {
            if (got == 2) return 2;
        } else if (a == "--verbose") {
            opt.verbose = true;
        } else if (int got = link_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "calx: %s isn't an option for running a file; the options before one are --release, --cpu, --jobs, -l, -L, --fuel, --plugin-stack, --timings and --verbose\n", a.c_str());
            return 2;
        } else {
            break;
        }
    }
    if (i == argc) return usage();
    std::string file = argv[i];
    std::error_code ec;
    bool there = std::filesystem::is_regular_file(long_path(file), ec);
    if (!there && std::filesystem::path(file).extension() != ".calx") {
        std::fprintf(stderr, "calx: `%s` isn't a command, or a file to run\n\n", file.c_str());
        usage();
        return 2;
    }
    opt.command = "run";
    opt.input = file;
    for (int j = i + 1; j < argc; j++) opt.program_args.push_back(argv[j]);
    return 0;
}

// Adds the inputs that failed, a line each, to the file `calx test` tries them from.
bool save_cases(const std::string& path, const std::vector<std::string>& lines) {
    std::string had, more;
    std::error_code ec;
    if (!read_file(path, had) && std::filesystem::exists(long_path(path), ec)) return false;
    if (had.empty()) more = "# Inputs that failed once, which `calx test` tries first. `calx test --save` adds them.\n";
    else if (had.back() != '\n') more = "\n";
    std::size_t none = more.size();
    for (const std::string& line : lines) {
        if (("\n" + had + more).find("\n" + line + "\n") == std::string::npos) more += line + "\n";
    }
    if (more.size() == none) return true;
    // Only added to, so another run that ends at once keeps what it adds.
    std::ofstream out(long_path(path), std::ios::binary | std::ios::app);
    out << more << std::flush;
    return out.good();
}

// Whether `save_cases` can, without changing a thing: tests that still run may be reading the file.
bool can_save_cases(const std::string& path) {
    std::error_code ec;
    if (std::filesystem::exists(long_path(path), ec)) return static_cast<bool>(std::ofstream(long_path(path), std::ios::app | std::ios::binary));
    std::string probe = path + ".tmp" + unique_stamp();
    bool made = static_cast<bool>(std::ofstream(long_path(probe), std::ios::binary));
    std::filesystem::remove(long_path(probe), ec);
    return made;
}

// The tests the command line picks, by their places in `names`, or none and `status`, once it has said
// what's wrong.
std::vector<std::size_t> pick_tests(const std::vector<std::string>& names, const Options& opt, int& status) {
    const std::vector<std::string>& filters = opt.filters;
    // An input is one test's, so that's the one whose name is the filter, or the only one that holds it.
    bool one = !opt.test_replay.empty();
    status = 1;
    std::vector<std::size_t> chosen;
    for (std::size_t i = 0; i < names.size(); i++) {
        bool picked = filters.empty();
        for (const std::string& f : filters) picked = picked || names[i].find(f) != std::string::npos;
        if (picked) chosen.push_back(i);
    }
    if (chosen.empty()) {
        std::string list;
        for (const std::string& f : filters) list += (list.empty() ? "`" : ", `") + f + "`";
        std::fprintf(stderr, "calx: no test's name holds %s\n", list.c_str());
        return {};
    }
    if (one && chosen.size() > 1) {
        std::vector<std::size_t> exact;
        for (std::size_t k : chosen) {
            if (filters.size() == 1 && names[k] == filters[0]) exact.push_back(k);
        }
        if (exact.size() != 1) {
            std::fprintf(stderr, "calx: --replay is for one test; name it after the file\n");
            status = 2;
            return {};
        }
        chosen = exact;
    }
    return chosen;
}

// `,"output_bytes":"..."`, in hexadecimal, for output that isn't UTF-8 and so isn't all in `"output"`.
std::string raw_bytes(const std::string& output) {
    if (utf8_error(output) == std::string_view::npos) return {};
    std::string s = ",\"output_bytes\":\"";
    for (unsigned char c : output) {
        s += "0123456789abcdef"[c >> 4];
        s += "0123456789abcdef"[c & 15];
    }
    return s + "\"";
}

// Where `file` declares the function `name`, as `FILE:LINE:COLUMN`, or nothing.
std::string place_of(const std::string& file, const std::string& name) {
    std::string text;
    if (!read_file(file, text)) return {};
    std::size_t number = 0;
    for (std::size_t from = 0; from < text.size(); number++) {
        std::size_t end = std::min(text.find('\n', from), text.size());
        std::string_view line = std::string_view(text).substr(from, end - from);
        from = end + 1;
        std::size_t at = line.find("fn " + name + "(");
        if (at == std::string_view::npos || line.substr(0, at).find("//") != std::string_view::npos) continue;
        return file + ":" + std::to_string(number + 1) + ":" + std::to_string(at + 4);
    }
    return {};
}

// What the test `name` wrote of how it failed that `--json` gives in fields of their own. std.check, std.model
// and std.schedule write `NAME fails ...:`, what it failed with under that, four spaces in, and then why,
// two in, with where. A panic says why and where too, but of these three's own.
std::string failure_fields(const std::string& file, const std::string& name, const std::string& output) {
    std::string again, seed, input, at, says;
    auto number = [](std::string_view s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos; };
    auto placed = [&](std::string_view s) {
        std::size_t c = s.rfind(':'), l = c == std::string_view::npos || c == 0 ? c : s.rfind(':', c - 1);
        return l != std::string_view::npos && l > 0 && number(s.substr(c + 1)) && number(s.substr(l + 1, c - l - 1));
    };
    enum { before, in_input, after } where = before;
    for (std::size_t from = 0; from < output.size();) {
        std::size_t end = std::min(output.find('\n', from), output.size());
        std::string line = output.substr(from, end - from);
        from = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (where != in_input && line.rfind(name + " ", 0) == 0 && line.back() == ':') {
            std::string_view said = std::string_view(line).substr(name.size() + 1);
            for (std::string_view how : {"fails ", "failed ", "breaks "}) {
                if (said.substr(0, how.size()) == how) where = in_input, input.clear();
            }
        } else if (where == in_input && line.rfind("    ", 0) != 0) {
            where = after;
            if (line.rfind("  ", 0) != 0) continue;
            says = line.substr(2);
            std::size_t place = says.rfind(", at ");
            if (place != std::string::npos && placed(std::string_view(says).substr(place + 5))) {
                at = says.substr(place + 5);
                says.resize(place);
            } else if (says.size() > 1 && says[0] == '`') {
                // A property that isn't true, whose place is given without its column.
                std::size_t end = says.find('`', 1);
                std::string_view rest = end == std::string::npos ? std::string_view() : std::string_view(says).substr(end);
                if (rest == "` is false" || rest.rfind("` is false, at ", 0) == 0) {
                    at = place_of(file, says.substr(1, end - 1));
                    if (at.empty() && rest.size() > 15) at = rest.substr(15);
                    says.resize(end + 10);
                }
            }
        } else if (where == in_input) {
            input += (input.empty() ? "" : "\n") + line.substr(4);
        } else if (where == after && line.rfind("  to run it again: ", 0) == 0) {
            again = line.substr(19);
        } else if (where == after && line.rfind("  made smaller ", 0) == 0) {
            std::size_t s = line.rfind(", seed ");
            if (s != std::string::npos && number(std::string_view(line).substr(s + 7))) seed = line.substr(s + 7);
        } else if (where == before && line.rfind("panic at ", 0) == 0) {
            // The last there is, as a test can isolate one.
            std::size_t why = line.find(": ", 9);
            if (why == std::string::npos) continue;
            at = line.substr(9, why - 9);
            says = line.substr(why + 2);
        } else if (where == before && line.rfind("panic: ", 0) == 0) {
            at.clear();
            says = line.substr(7);
        }
    }
    std::string out;
    for (const auto& [field, text] : {std::pair{"says", &says}, std::pair{"at", &at}, std::pair{"input", &input}, std::pair{"seed", &seed},
                                      std::pair{"again", &again}}) {
        if (!text->empty()) out += ",\"" + std::string(field) + "\":" + json_string(*text);
    }
    return out;
}

// What `--affected` and `--all` go by: a plan for each test, and what earlier runs left.
struct Selection {
    std::vector<TestPlan> plans;
    std::unique_ptr<TestRecord> record;
};

// CLX-87: report tests in source order. Each panic or crash fails only its own test.
int run_tests(const std::string& exe, const std::vector<std::string>& names, const Options& opt, const std::string& mark,
              Selection* sel) {
    std::vector<std::string> to_save;
    auto t0 = std::chrono::steady_clock::now();
    int status = 0;
    std::vector<std::size_t> chosen = pick_tests(names, opt, status);
    if (chosen.empty()) return status;
    std::size_t unchanged = 0;
    if (sel) {
        if (opt.test_explain && !opt.json) {
            for (std::size_t k : chosen) {
                const TestPlan& plan = sel->plans[k];
                std::printf("%s  %s: %s\n", plan.run ? "run " : opt.test_all ? "all " : "skip", names[k].c_str(), plan.why.c_str());
            }
            std::fflush(stdout);
        }
        if (!opt.test_all) {
            for (std::size_t k : chosen) {
                if (!sel->plans[k].run && opt.json) {
                    std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"result\":\"unchanged\",\"why\":%s,\"fingerprint\":%s}\n",
                                json_string(opt.input).c_str(), json_string(names[k]).c_str(), json_string(sel->plans[k].why).c_str(),
                                json_string(sel->plans[k].fingerprint).c_str());
                }
            }
            unchanged = std::erase_if(chosen, [&](std::size_t k) { return !sel->plans[k].run; });
        }
    }
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::path(cache_dir()) / "tests" / unique_stamp();
    bool need_dir = true;
    const unsigned time_allowed = opt.test_timeout.empty() ? 0 : static_cast<unsigned>(std::stoi(opt.test_timeout));
    // One process for each when they're timed, since what ends one would end those after it.
    bool use_batched = chosen.size() > 4 && !time_allowed;
#if !defined(_WIN32) && defined(__linux__)
    if (use_batched) need_dir = false;
#endif
    if (need_dir && !chosen.empty()) std::filesystem::create_directories(dir, ec);
    struct Result {
        bool done = false;
        int status = 0;
        std::string output;
        double ms = 0;
        bool late = false;  // ended by `--timeout`
    };
    std::vector<Result> results(chosen.size());
    std::mutex mu;
    std::condition_variable ready;
    std::atomic<std::size_t> next{0};
    auto work = [&](std::size_t worker_id) {
#ifdef _WIN32
        if (use_batched) {
            // Adaptive ramp-up: worker 0 starts immediately and handles fast suites in a single
            // process (~10 ms for 200 tests); extra workers join after a brief pause only if work
            // remains, giving full multi-core parallelism for slow tests without paying 24x
            // process-spawn latency on fast unit suites.
            if (worker_id > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(worker_id <= 3 ? 4 : 12));
                if (next.load(std::memory_order_relaxed) >= chosen.size()) return;
            }
            auto read_all_h = [](HANDLE h) -> std::string {
                std::string out;
                LARGE_INTEGER zero{};
                SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
                char buf[4096];
                for (;;) {
                    DWORD n = 0;
                    if (!ReadFile(h, buf, sizeof buf, &n, nullptr) || n == 0) break;
                    out.append(buf, n);
                }
                return out;
            };
            std::filesystem::path out_path = long_path((dir / ("w" + std::to_string(worker_id) + ".txt")).string());
            SECURITY_ATTRIBUTES sa_file{sizeof sa_file, nullptr, FALSE};
            HANDLE out_h = CreateFileW(out_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa_file, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (out_h != INVALID_HANDLE_VALUE) {
                HANDLE proc = nullptr, req_w = INVALID_HANDLE_VALUE, rep_r = INVALID_HANDLE_VALUE;
                auto stop_worker = [&]() -> int {
                    int status = 0;
                    if (req_w != INVALID_HANDLE_VALUE) { CloseHandle(req_w); req_w = INVALID_HANDLE_VALUE; }
                    if (rep_r != INVALID_HANDLE_VALUE) { CloseHandle(rep_r); rep_r = INVALID_HANDLE_VALUE; }
                    if (proc) {
                        WaitForSingleObject(proc, INFINITE);
                        DWORD code = 1;
                        GetExitCodeProcess(proc, &code);
                        CloseHandle(proc);
                        proc = nullptr;
                        status = static_cast<int>(code);
                    }
                    return status;
                };
                auto start_worker = [&]() -> bool {
                    SECURITY_ATTRIBUTES sa_inh{sizeof sa_inh, nullptr, TRUE};
                    HANDLE req_r = INVALID_HANDLE_VALUE, rw = INVALID_HANDLE_VALUE;
                    HANDLE rr = INVALID_HANDLE_VALUE, rep_w = INVALID_HANDLE_VALUE;
                    if (!CreatePipe(&req_r, &rw, &sa_inh, 0)) return false;
                    if (!CreatePipe(&rr, &rep_w, &sa_inh, 0)) {
                        CloseHandle(req_r); CloseHandle(rw);
                        return false;
                    }
                    SetHandleInformation(rw, HANDLE_FLAG_INHERIT, 0);
                    SetHandleInformation(rr, HANDLE_FLAG_INHERIT, 0);
                    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa_inh,
                                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    HANDLE child_out = INVALID_HANDLE_VALUE;
                    DuplicateHandle(GetCurrentProcess(), out_h, GetCurrentProcess(), &child_out, 0, TRUE,
                                    DUPLICATE_SAME_ACCESS);
                    HANDLE inherit_list[4];
                    DWORD inherit_n = 0;
                    inherit_list[inherit_n++] = req_r;
                    inherit_list[inherit_n++] = rep_w;
                    if (nul_in != INVALID_HANDLE_VALUE) inherit_list[inherit_n++] = nul_in;
                    if (child_out != INVALID_HANDLE_VALUE) inherit_list[inherit_n++] = child_out;

                    SIZE_T attr_size = 0;
                    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
                    std::vector<std::byte> attr_buf(attr_size);
                    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
                    bool has_attr = attr_size > 0 && InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) &&
                                    UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                              inherit_list, inherit_n * sizeof(HANDLE), nullptr, nullptr);

                    std::string arg = "--calx-test-worker=" + std::to_string(reinterpret_cast<std::uintptr_t>(req_r)) +
                                      "," + std::to_string(reinterpret_cast<std::uintptr_t>(rep_w));
                    std::wstring app = long_path(exe).wstring();
                    std::wstring cmd = L"\"" + app + L"\" " + std::wstring(arg.begin(), arg.end());
                    STARTUPINFOEXW si{};
                    si.StartupInfo.cb = has_attr ? sizeof si : sizeof(STARTUPINFOW);
                    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                    si.StartupInfo.hStdInput = nul_in != INVALID_HANDLE_VALUE ? nul_in : GetStdHandle(STD_INPUT_HANDLE);
                    si.StartupInfo.hStdOutput = child_out != INVALID_HANDLE_VALUE ? child_out : GetStdHandle(STD_OUTPUT_HANDLE);
                    si.StartupInfo.hStdError = si.StartupInfo.hStdOutput;
                    if (has_attr) si.lpAttributeList = attr_list;
                    PROCESS_INFORMATION pi{};
                    BOOL ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                             has_attr ? EXTENDED_STARTUPINFO_PRESENT : 0, nullptr, nullptr,
                                             &si.StartupInfo, &pi);
                    if (has_attr) DeleteProcThreadAttributeList(attr_list);
                    CloseHandle(req_r);
                    CloseHandle(rep_w);
                    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
                    if (child_out != INVALID_HANDLE_VALUE) CloseHandle(child_out);
                    if (!ok) {
                        CloseHandle(rw);
                        CloseHandle(rr);
                        return false;
                    }
                    CloseHandle(pi.hThread);
                    proc = pi.hProcess;
                    req_w = rw;
                    rep_r = rr;
                    return true;
                };
                for (;;) {
                    std::size_t k = next++;
                    if (k >= chosen.size()) break;
                    if (!proc && !start_worker()) {
                        std::lock_guard<std::mutex> lock(mu);
                        results[k] = Result{true, -1, {}, 0};
                        ready.notify_all();
                        continue;
                    }
                    LARGE_INTEGER fsz{};
                    if (GetFileSizeEx(out_h, &fsz) && fsz.QuadPart != 0) {
                        LARGE_INTEGER zero{};
                        SetFilePointerEx(out_h, zero, nullptr, FILE_BEGIN);
                        SetEndOfFile(out_h);
                    }
                    auto started = std::chrono::steady_clock::now();
                    std::int64_t idx = static_cast<std::int64_t>(chosen[k]);
                    const char* wp = reinterpret_cast<const char*>(&idx);
                    std::size_t wleft = sizeof idx;
                    bool write_ok = true;
                    while (wleft > 0) {
                        DWORD n = 0;
                        if (!WriteFile(req_w, wp, static_cast<DWORD>(wleft), &n, nullptr) || n == 0) {
                            write_ok = false;
                            break;
                        }
                        wp += n;
                        wleft -= n;
                    }
                    struct Reply {
                        std::int32_t status;
                        std::int32_t recycle;
                        double ms;
                    } rep{};
                    bool read_ok = write_ok;
                    if (read_ok) {
                        char* rp = reinterpret_cast<char*>(&rep);
                        std::size_t rleft = sizeof rep;
                        while (rleft > 0) {
                            DWORD n = 0;
                            if (!ReadFile(rep_r, rp, static_cast<DWORD>(rleft), &n, nullptr) || n == 0) {
                                read_ok = false;
                                break;
                            }
                            rp += n;
                            rleft -= n;
                        }
                    }
                    double took = ms(started);
                    Result res;
                    res.done = true;
                    if (read_ok) {
                        res.status = rep.status;
                        res.ms = rep.ms;
                        res.output = read_all_h(out_h);
                        if (rep.recycle != 0) (void)stop_worker();
                    } else {
                        int st = stop_worker();
                        res.status = st != 0 ? st : 1;
                        res.ms = took;
                        res.output = read_all_h(out_h);
                    }
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        results[k] = std::move(res);
                    }
                    ready.notify_all();
                }
                (void)stop_worker();
                CloseHandle(out_h);
                return;
            }
        }
#endif
#ifndef _WIN32
        if (use_batched) {
            auto make_cloexec_pipe = [](int fds[2]) -> bool {
#ifdef __linux__
                if (::pipe2(fds, O_CLOEXEC) != 0) return false;
#else
                if (::pipe(fds) != 0) return false;
                ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
                ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#endif
                // Keep both ends >= 5 so posix_spawn dup2 to fixed fds 3 and 4 always clears FD_CLOEXEC.
                for (int j = 0; j < 2; j++) {
                    if (fds[j] < 5) {
                        int nfd = ::fcntl(fds[j], F_DUPFD_CLOEXEC, 5);
                        ::close(fds[j]);
                        if (nfd < 0) {
                            ::close(fds[1 - j]);
                            return false;
                        }
                        fds[j] = nfd;
                    }
                }
                return true;
            };
            auto read_all_fd = [](int fd) -> std::string {
                std::string out;
                ::lseek(fd, 0, SEEK_SET);
                char buf[4096];
                for (;;) {
                    ssize_t n = ::read(fd, buf, sizeof buf);
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (n == 0) break;
                    out.append(buf, static_cast<std::size_t>(n));
                }
                return out;
            };
            int out_fd = -1;
#ifdef __linux__
            out_fd = ::memfd_create("calx-test", MFD_CLOEXEC);
#endif
            if (out_fd < 0) {
                std::error_code de;
                std::filesystem::create_directories(dir, de);
                std::string p = (dir / ("w" + std::to_string(worker_id) + ".txt")).string();
                out_fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (out_fd >= 0) ::unlink(p.c_str());
            }
            if (out_fd >= 0 && out_fd < 5) {
                int nfd = ::fcntl(out_fd, F_DUPFD_CLOEXEC, 5);
                ::close(out_fd);
                out_fd = nfd;
            }
            if (out_fd >= 0) {
                pid_t pid = -1;
                int req_w = -1, rep_r = -1;
                auto stop_worker = [&]() -> int {
                    int status = 0;
                    if (req_w >= 0) { ::close(req_w); req_w = -1; }
                    if (rep_r >= 0) { ::close(rep_r); rep_r = -1; }
                    if (pid > 0) {
                        int st = 0;
                        pid_t got;
                        do { got = ::waitpid(pid, &st, 0); } while (got < 0 && errno == EINTR);
                        status = got < 0 ? 1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
                        pid = -1;
                    }
                    return status;
                };
                auto start_worker = [&]() -> bool {
                    int req[2], rep[2];
                    if (!make_cloexec_pipe(req)) return false;
                    if (!make_cloexec_pipe(rep)) {
                        ::close(req[0]); ::close(req[1]);
                        return false;
                    }
                    posix_spawn_file_actions_t fa;
                    posix_spawn_file_actions_init(&fa);
                    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
                    posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
                    posix_spawn_file_actions_adddup2(&fa, out_fd, 2);
                    posix_spawn_file_actions_adddup2(&fa, req[0], 3);
                    posix_spawn_file_actions_adddup2(&fa, rep[1], 4);
                    std::string arg1 = "--calx-test-worker=3,4";
                    char* argv[] = {const_cast<char*>(exe.c_str()), const_cast<char*>(arg1.c_str()), nullptr};
                    pid_t child = -1;
                    int rc = ::posix_spawn(&child, exe.c_str(), &fa, nullptr, argv, environ);
                    posix_spawn_file_actions_destroy(&fa);
                    ::close(req[0]);
                    ::close(rep[1]);
                    if (rc != 0) {
                        ::close(req[1]);
                        ::close(rep[0]);
                        return false;
                    }
                    pid = child;
                    req_w = req[1];
                    rep_r = rep[0];
                    return true;
                };
                for (;;) {
                    std::size_t k = next++;
                    if (k >= chosen.size()) break;
                    if (pid <= 0 && !start_worker()) {
                        std::lock_guard<std::mutex> lock(mu);
                        results[k] = Result{true, -1, {}, 0};
                        ready.notify_all();
                        continue;
                    }
                    (void)::ftruncate(out_fd, 0);
                    (void)::lseek(out_fd, 0, SEEK_SET);
                    auto started = std::chrono::steady_clock::now();
                    std::int64_t idx = static_cast<std::int64_t>(chosen[k]);
                    const char* wp = reinterpret_cast<const char*>(&idx);
                    std::size_t wleft = sizeof idx;
                    bool write_ok = true;
                    while (wleft > 0) {
                        ssize_t n = ::write(req_w, wp, wleft);
                        if (n < 0) {
                            if (errno == EINTR) continue;
                            write_ok = false;
                            break;
                        }
                        wp += n;
                        wleft -= static_cast<std::size_t>(n);
                    }
                    struct Reply {
                        std::int32_t status;
                        std::int32_t recycle;
                        double ms;
                    } rep{};
                    bool read_ok = write_ok;
                    if (read_ok) {
                        char* rp = reinterpret_cast<char*>(&rep);
                        std::size_t rleft = sizeof rep;
                        while (rleft > 0) {
                            ssize_t n = ::read(rep_r, rp, rleft);
                            if (n < 0) {
                                if (errno == EINTR) continue;
                                read_ok = false;
                                break;
                            }
                            if (n == 0) {
                                read_ok = false;
                                break;
                            }
                            rp += n;
                            rleft -= static_cast<std::size_t>(n);
                        }
                    }
                    double took = ms(started);
                    Result res;
                    res.done = true;
                    if (read_ok) {
                        res.status = rep.status;
                        res.ms = rep.ms;
                        res.output = read_all_fd(out_fd);
                        if (rep.recycle != 0) (void)stop_worker();
                    } else {
                        int st = stop_worker();
                        res.status = st != 0 ? st : 1;
                        res.ms = took;
                        res.output = read_all_fd(out_fd);
                    }
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        results[k] = std::move(res);
                    }
                    ready.notify_all();
                }
                (void)stop_worker();
                ::close(out_fd);
                return;
            }
        }
#endif
        (void)worker_id;
        for (;;) {
            std::size_t k = next++;
            if (k >= chosen.size()) return;
            std::string out = (dir / (std::to_string(k) + ".txt")).string();
            auto started = std::chrono::steady_clock::now();
            bool late = false;
            int status = run_test_to_file({exe, "--calx-test=" + std::to_string(chosen[k])}, out, time_allowed, late);
            double took = ms(started);
            std::string text;
            read_file(out, text);
            std::error_code rm;
            std::filesystem::remove(out, rm);
            {
                std::lock_guard<std::mutex> lock(mu);
                results[k] = Result{true, status, std::move(text), took, late};
            }
            ready.notify_all();
        }
    };
    unsigned cores = job_count();
    std::size_t workers = use_batched ? std::min<std::size_t>(cores, std::max<std::size_t>(1, (chosen.size() + 3) / 4))
                                      : std::min<std::size_t>(cores, chosen.size());
    std::vector<std::thread> pool;
#ifndef _WIN32
    if (time_allowed) begin_timed_tests();
#endif
    for (std::size_t w = 0; w < workers; w++) pool.emplace_back(work, w);
    // In a terminal, `✓ name` and `✗ name` with how long each took, the names in a column and
    // the times lined up after them, and while a test takes a while, a status line naming it over
    // a bar of how many have finished.
    const term::Caps& c = term::out();
    int name_width = 0;
    for (std::size_t k : chosen) name_width = std::max(name_width, std::min(48, term::width(names[k])));
    std::size_t passed = 0, failed = 0;
    std::optional<bool> saves;        // whether `--save` can write its file, once a test has something to save
    std::vector<std::string> missed;  // failures `--affected` would have left out
    for (std::size_t k = 0; k < chosen.size(); k++) {
        const std::string& name = names[chosen[k]];
        Result r;
        {
            std::unique_lock<std::mutex> lock(mu);
            if (!results[k].done) {
                // It takes nothing of `mu`, so it can start and stop while this holds it.
                std::optional<term::Status> status;
                if (c.live) {
                    status.emplace("Running " + name + " (" + std::to_string(k + 1) + " of " + std::to_string(chosen.size()) + ")", 2);
                    status->progress(static_cast<double>(k) / static_cast<double>(chosen.size()));
                }
                ready.wait(lock, [&] { return results[k].done; });
            }
            r = std::move(results[k]);
        }
#ifndef _WIN32
        if (time_allowed && timed_tests_interrupted()) break;
#endif
        // An input for another test, or for a check this one no longer makes, tries nothing.
        if (r.status == 0 && !opt.test_replay.empty() && r.output.find(mark + "replay: held") == std::string::npos) {
            r.status = 1;
            r.output += "nothing in it took the input of --replay, so it tested nothing\n";
        }
        if (sel) {
            const TestPlan& plan = sel->plans[chosen[k]];
            if (sel->record) sel->record->note(name, plan.fingerprint, r.status == 0);
            if (!plan.run && r.status != 0) missed.push_back(name);
        }
        // A line std.check wrote for `calx test`, as people read it. What a failing test wrote for
        // `--save` is kept.
        auto unmark = [&](std::string& line) {
            std::size_t own = line.find(mark);
            if (own == std::string::npos) return;
            line.erase(own, mark.size());
            if (opt.test_save && r.status != 0 && line.compare(own, 6, "save: ") == 0) {
                to_save.push_back(line.substr(own + 6));
                if (!saves) saves = can_save_cases(cases_file(opt.input));
                line.replace(own, std::string::npos,
                             (*saves ? "  saved in " : "  not saved, as nothing can be written to ") + cases_file(opt.input));
            }
        };
        if (opt.json) {
            (r.status == 0 ? passed : failed)++;
            std::string output;
            for (std::size_t at = 0; at < r.output.size();) {
                std::size_t end = std::min(r.output.find('\n', at), r.output.size());
                std::string line = r.output.substr(at, end - at);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                unmark(line);
                output += line + "\n";
                at = end + 1;
            }
            std::string planned;
            if (sel) {
                const TestPlan& plan = sel->plans[chosen[k]];
                planned = std::string(",\"affected\":") + (plan.run ? "true" : "false") + ",\"why\":" + json_string(plan.why) +
                          ",\"fingerprint\":" + (plan.fingerprint.empty() ? "null" : json_string(plan.fingerprint));
            }
            char took[32];
            std::snprintf(took, sizeof took, "%.1f", r.ms);
            std::string fields;
            if (r.late) fields = ",\"says\":" + json_string("still running after " + opt.test_timeout + " s");
            else if (r.status != 0) fields = failure_fields(opt.input, name, output);
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"result\":\"%s\",\"status\":%d,\"ms\":%s%s%s%s,\"output\":%s%s}\n",
                        json_string(opt.input).c_str(), json_string(name).c_str(), r.status == 0 ? "passed" : "failed", r.status, took,
                        r.late ? ",\"timeout\":true" : "", planned.c_str(), fields.c_str(),
                        json_string(output).c_str(), raw_bytes(output).c_str());
            std::fflush(stdout);
            continue;
        }
        std::string took;
        if (c.color) {
            std::string t = term::duration(r.ms / 1000.0);
            took = "  " + term::dim(c, std::string(t.size() < 7 ? 7 - t.size() : 0, ' ') + t);
        }
        if (r.status == 0) {
            passed++;
            if (c.color) std::printf("  %s %s%s\n", term::tick(c).c_str(), term::pad(name, name_width).c_str(), took.c_str());
            else std::printf("ok    %s\n", name.c_str());
            // What std.check has to say about a test that passes.
            const std::string note = mark + "note: ";
            for (std::size_t at = 0; (at = r.output.find(note, at)) != std::string::npos;) {
                std::size_t end = std::min(r.output.find('\n', at), r.output.size());
                std::string line = r.output.substr(at, end - at);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                std::printf("      %s\n", line.c_str() + note.size());
                at = end;
            }
        } else {
            failed++;
            std::string why = r.late ? "still running after " + opt.test_timeout + " s" : exit_text(r.status);
            if (c.color) {
                if (r.status == 101) why = "panicked";  // the status a panic ends with
                std::printf("  %s %s%s  %s\n", term::cross(c).c_str(), term::pad(term::bad(c, name), name_width).c_str(),
                            took.c_str(), term::bad(c, why).c_str());
            } else {
                std::printf("FAIL  %s: %s\n", name.c_str(), why.c_str());
            }
            // What it wrote, indented, so each failure reads apart from the next.
            std::string margin = c.color ? "    " + term::dim(c, "\xE2\x94\x82") + " " : "    ";
            std::size_t at = 0;
            while (at < r.output.size()) {
                std::size_t end = r.output.find('\n', at);
                if (end == std::string::npos) end = r.output.size();
                std::string line = r.output.substr(at, end - at);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                unmark(line);
                std::printf("%s%s\n", margin.c_str(), line.c_str());
                at = end + 1;
            }
        }
        if (c.color || r.status != 0) std::fflush(stdout);
    }
    std::fflush(stdout);
    for (std::thread& t : pool) t.join();
    std::filesystem::remove_all(dir, ec);
#ifndef _WIN32
    if (time_allowed) end_timed_tests();
#endif
    if (!to_save.empty() && !save_cases(cases_file(opt.input), to_save)) {
        std::fprintf(stderr, "calx: can't write %s, so nothing was saved\n", cases_file(opt.input).c_str());
    }
    if (sel && sel->record) {
        if (!sel->record->save()) {
            std::fprintf(stderr, "calx: can't keep these results in %s, so `--affected` won't know of them\n", cache_dir().c_str());
        }
        trim_test_files(cache_dir());
    }
    for (const std::string& name : missed) {
        std::fprintf(stderr, "calx: `--affected` would have left out %s, which failed: either it doesn't always give the same, or that's "
                             "a mistake in calx, which is worth reporting\n", name.c_str());
    }
    if (opt.json) {
        std::printf("{\"schema\":1,\"passed\":%zu,\"failed\":%zu,\"unchanged\":%zu,\"ms\":%.1f}\n", passed, failed, unchanged, ms(t0));
        return failed ? 1 : 0;
    }
    if (c.color) {
        // The passes and failures as a bar, green into red, then in words.
        std::string tally = term::ratio(c, {{passed, term::Tone::good}, {failed, term::Tone::bad}}, 24) + "  " +
                            term::good(c, term::bold(c, std::to_string(passed) + " passed")) + "  " +
                            (failed ? term::bad(c, term::bold(c, std::to_string(failed) + " failed")) : term::dim(c, "0 failed"));
        if (unchanged) tally += "  " + term::dim(c, std::to_string(unchanged) + " unchanged");
        std::printf("\n  %s  %s\n", tally.c_str(), term::dim(c, "in " + term::duration(ms(t0) / 1000.0)).c_str());
    } else {
        std::printf("%zu passed, %zu failed%s (%.2f s)\n", passed, failed,
                    unchanged ? (", " + std::to_string(unchanged) + " unchanged").c_str() : "", ms(t0) / 1000.0);
    }
    return failed ? 1 : 0;
}

// Gives the system back the memory a large free leaves with the allocator. glibc keeps what its
// threads' arenas hold; the others give large blocks back themselves.
void release_free_memory() {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

// A program read and checked, with the names, arena and types the checked program points into,
// which emitting it needs. A struct of its own, so `calx eval` can check two forms of its code
// and keep the one that compiles.
struct Front {
    Sources sources;
    Diagnostics diags{sources};
    Names names;
    Arena arena;
    Types types{arena};
    std::string home_error;
    std::string home = find_home(home_error);
    ParseContext pc{sources, names, arena, diags};
    std::unique_ptr<ModuleLoader> loader;
    Program program;
    bool expanded = true;
    std::vector<Expansion> shown;
    std::string expand_answer;
    bool expand_printed = false;
    std::unordered_set<const Module*> attr_closure_mods;
    std::unordered_map<const Module*, std::string> generated_by_mod;
    IncrementalCheck incr_check;

    // Reads `file` and the modules it imports, runs their attributes, since what they generate is
    // checked with the rest (D124), and checks the program.
    // A file's imports can name the packages its calx.toml lists; `calx eval`'s code and `calx
    // serve`'s program have none.
    void check(std::uint32_t file, const Options& opt, bool color, bool packages = false, bool capture_incr = false) {
        bool detail = opt.timings && std::getenv("CALX_TIMINGS_DETAIL") != nullptr;
        auto t0 = std::chrono::steady_clock::now();
        pc.wasm32 = is_wasm(opt.target);
        loader = std::make_unique<ModuleLoader>(pc, sources, home, home_error);
        PackageOptions po;
        po.enabled = packages;
        po.sealing = opt.sealing;
        loader->use_packages(po);
        loader->load(file);
        double load_ms = ms(t0);
        auto t1 = std::chrono::steady_clock::now();
        if (!diags.has_errors()) {
            ExpandOptions xo;
            xo.home = home;
            xo.home_error = home_error;
            xo.calx_version = CALX_VERSION;
            xo.calx_commit = CALX_COMMIT;
            xo.verbose = opt.verbose;
            xo.json = opt.json;
            xo.color = color;
            if (opt.command == "expand") xo.shown = &shown;
            xo.answer_file = &expand_answer;
            xo.printed = &expand_printed;
            xo.sealing = opt.sealing;
            if (capture_incr) {
                xo.closure_modules = &attr_closure_mods;
                xo.generated_by_module = &generated_by_mod;
            }
            expanded = expand_attributes(pc, sources, *loader, xo);
        }
        double expand_ms = ms(t1);
        auto t2 = std::chrono::steady_clock::now();
        std::vector<Module*> modules = loader->modules();
        if (!diags.has_errors() && expanded && opt.command != "expand") {
            if (capture_incr) {
                for (const Module* m : modules) {
                    if (m->builtin || m->file == 0) continue;
                    bool is_std = !m->name.parts.empty() && names.text(m->name.parts[0]) == "std";
                    if (!is_std && sources.file(m->file).text.size() > kLargeModuleBytes) {
                        incr_check.capture_used_refs_for.insert(m);
                    }
                }
            }
            CheckOptions co = check_options_for(opt, &loader->packages());
            check_program(CheckContext{sources, names, arena, diags, types}, modules, program, co,
                          capture_incr ? &incr_check : nullptr);
            // `calx effects` lists what a function does, whether it may or not.
            if (opt.command != "effects") {
                if (!diags.has_errors()) check_effects(program, sources, names, emit_options_for(opt), diags);
                if (!diags.has_errors()) check_contracts(program, sources, names, emit_options_for(opt), diags);
            }
        }
        double check_ms = ms(t2);
        if (detail) {
            std::fprintf(stderr, "  [front] load: %.1f ms, expand: %.1f ms, check: %.1f ms (%zu modules)\n",
                         load_ms, expand_ms, check_ms, modules.size());
        }
    }

    bool ok() const { return !diags.has_errors() && expanded; }
};

// CLX-88: the code `calx eval` was given, taken apart: its imports, the standard modules it names
// without importing them, its statements before the last, and the last, which is printed if it
// has a value.
struct EvalCode {
    std::vector<std::string> imports;
    std::vector<std::string> body;
    std::string last;
    bool printable = false;  // the last statement may be an expression
};

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// How long the character literal at `code[i]`, a `'`, is, or 1 if it has no end.
std::size_t char_literal(const std::string& code, std::size_t i) {
    for (std::size_t j = i + 1; j < code.size() && code[j] != '\n'; j++) {
        if (code[j] == '\\') j++;
        else if (code[j] == '\'') return j + 1 - i;
    }
    return 1;
}

// Whether the raw string that `hashes` close ends at `code[i]`. A `"#` before a `{` is a quote and an
// insertion.
bool raw_ends(const std::string& code, std::size_t i, int hashes) {
    std::size_t n = static_cast<std::size_t>(hashes);
    return code[i] == '"' && code.compare(i + 1, n, std::string(n, '#')) == 0 && (i + 1 + n >= code.size() || code[i + 1 + n] != '{');
}

// The statements of `code`: split at line breaks and at `;`s outside strings, raw strings, characters,
// brackets and comments, trimmed, without the empty ones.
std::vector<std::string> eval_statements(const std::string& code) {
    struct Ctx {
        char kind;      // 'c' code, 's' a string, 'r' a raw string
        int depth;      // in code, the brackets open
        int hashes;     // in a raw string, the `#`s that close it
    };
    std::vector<Ctx> stack = {{'c', 0, 0}};
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        std::size_t a = cur.find_first_not_of(" \t\r");
        std::size_t b = cur.find_last_not_of(" \t\r");
        if (a != std::string::npos) out.push_back(cur.substr(a, b - a + 1));
        cur.clear();
    };
    for (std::size_t i = 0; i < code.size(); i++) {
        char c = code[i];
        Ctx& top = stack.back();
        if (top.kind == 's') {
            cur += c;
            if (c == '\\' && i + 1 < code.size()) {
                cur += code[++i];
            } else if (c == '"') {
                stack.pop_back();
            } else if (c == '{') {
                stack.push_back({'c', 0, 0});
            }
            continue;
        }
        if (top.kind == 'r') {
            cur += c;
            if (raw_ends(code, i, top.hashes)) {
                cur += code.substr(i + 1, top.hashes);
                i += top.hashes;
                stack.pop_back();
            }
            continue;
        }
        if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
            while (i < code.size() && code[i] != '\n') i++;
            i--;
            continue;
        }
        if (c == '#') {
            std::size_t j = i;
            while (j < code.size() && code[j] == '#') j++;
            if (j < code.size() && code[j] == '"') {
                cur += code.substr(i, j - i + 1);
                stack.push_back({'r', 0, static_cast<int>(j - i)});
                i = j;
                continue;
            }
        }
        if (c == '\'') {
            std::size_t n = char_literal(code, i);
            cur += code.substr(i, n);
            i += n - 1;
            continue;
        }
        if (c == '"') {
            cur += c;
            stack.push_back({'s', 0, 0});
            continue;
        }
        if (c == '(' || c == '[' || c == '{') top.depth++;
        if (c == ')' || c == ']' || c == '}') {
            if (top.depth == 0 && stack.size() > 1) {
                cur += c;
                stack.pop_back();  // the end of an interpolation
                continue;
            }
            top.depth--;
        }
        if ((c == ';' || c == '\n') && stack.size() == 1 && top.depth <= 0) {
            flush();
            continue;
        }
        cur += c;
    }
    flush();
    return out;
}

// The code `calx eval` was given, with the text of comments, characters, ordinary strings and raw
// strings replaced by spaces, keeping code inside interpolations. Names mentioned in text don't count
// as uses of a module or a variable.
std::string eval_code_text(const std::string& code) {
    struct Ctx {
        char kind;      // 'c' code, 's' a string, 'r' a raw string
        int depth;      // in code, the brackets open
        int hashes;     // in a raw string, the `#`s that close it
    };
    std::vector<Ctx> stack = {{'c', 0, 0}};
    std::string out = code;
    auto blank = [&](std::size_t i) {
        if (out[i] != '\n') out[i] = ' ';
    };
    for (std::size_t i = 0; i < code.size(); i++) {
        char c = code[i];
        Ctx& top = stack.back();
        if (top.kind == 's') {
            if (c == '\\' && i + 1 < code.size()) {
                blank(i);
                blank(i + 1);
                i++;
            } else if (c == '"') {
                blank(i);
                stack.pop_back();
            } else if (c == '{') {
                // Keep this brace; the expression after it is code.
                stack.push_back({'c', 0, 0});
            } else {
                blank(i);
            }
            continue;
        }
        if (top.kind == 'r') {
            std::size_t n = static_cast<std::size_t>(top.hashes);
            if (raw_ends(code, i, top.hashes)) {
                for (std::size_t k = 0; k <= n; k++) blank(i + k);
                i += n;
                stack.pop_back();
            } else if (c == '#' && code.compare(i, n + 1, std::string(n, '#') + "{") == 0) {
                // `#{...}` is code, or `##{...}` in one that starts with `##"`: past its `{`, as it opens.
                i += n;
                stack.push_back({'c', 0, 0});
            } else {
                blank(i);
            }
            continue;
        }
        if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
            while (i < code.size() && code[i] != '\n') {
                blank(i);
                i++;
            }
            i--;
            continue;
        }
        if (c == '#') {
            std::size_t j = i;
            while (j < code.size() && code[j] == '#') j++;
            if (j < code.size() && code[j] == '"') {
                for (std::size_t k = i; k <= j; k++) blank(k);
                stack.push_back({'r', 0, static_cast<int>(j - i)});
                i = j;
                continue;
            }
        }
        if (c == '\'') {
            std::size_t n = char_literal(code, i);
            for (std::size_t k = 0; k < n; k++) blank(i + k);
            i += n - 1;
            continue;
        }
        if (c == '"') {
            blank(i);
            stack.push_back({'s', 0, 0});
            continue;
        }
        if (c == '(' || c == '[' || c == '{') top.depth++;
        if (c == ')' || c == ']' || c == '}') {
            if (top.depth == 0 && stack.size() > 1) {
                blank(i);
                stack.pop_back();
                continue;
            }
            top.depth--;
        }
    }
    return out;
}

// Takes `code` apart for `calx eval`. A standard module it names, as `math.` in `math.sqrt(2.0)`,
// is imported for it, unless the code imports it or names a variable so.
EvalCode eval_code(const std::string& code, const std::string& home) {
    EvalCode e;
    std::vector<std::string> statements = eval_statements(code);
    for (std::string& s : statements) {
        if (s.rfind("import ", 0) == 0) {
            e.imports.push_back(s);
        } else {
            e.body.push_back(s);
        }
    }
    if (!e.body.empty()) {
        e.last = e.body.back();
        e.body.pop_back();
        static const char* const statements_only[] = {"let ", "var ", "for ", "while ", "loop", "return", "fn ", "struct ", "enum "};
        e.printable = true;
        for (const char* k : statements_only) {
            if (e.last.rfind(k, 0) == 0) e.printable = false;
        }
    }
    if (home.empty()) return e;
    // Fast pre-check: only walk `std/` if the code actually contains `<ident>.<ident_start>`
    // (skipping `..` / `..=` ranges and numeric literals like `1.5`).
    auto has_dotted_ident = [](const std::string& s) -> bool {
        for (std::size_t i = 1; i + 1 < s.size(); i++) {
            if (s[i] != '.') continue;
            unsigned char prev = static_cast<unsigned char>(s[i - 1]);
            unsigned char next = static_cast<unsigned char>(s[i + 1]);
            if ((std::isalpha(prev) || prev == '_') && (std::isalpha(next) || next == '_')) return true;
        }
        return false;
    };
    const std::string clean = eval_code_text(code);
    if (!has_dotted_ident(clean)) return e;
    // Each module's last name, as code names it, and the module: the one nearest `std` where two
    // share a name, as `std.math` and `std.java.math` do.
    std::map<std::string, std::pair<std::size_t, std::string>> modules;
    std::error_code ec;
    std::filesystem::path std_dir = std::filesystem::path(home) / "std";
    for (auto it = std::filesystem::recursive_directory_iterator(std_dir, ec); !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->path().extension() != ".calx") continue;
        std::filesystem::path relative = std::filesystem::relative(it->path(), std_dir, ec);
        relative.replace_extension();
        std::string module = "std";
        std::size_t depth = 0;
        for (const auto& part : relative) {
            module += "." + part.string();
            depth++;
        }
        std::string name = it->path().stem().string();
        auto [at, fresh] = modules.emplace(name, std::make_pair(depth, module));
        if (!fresh && std::make_pair(depth, module) < at->second) at->second = std::make_pair(depth, module);
    }
    for (const auto& [name, found] : modules) {
        // Named as a module: `name.` with no letter, digit, `_` or `.` before it.
        bool named = false;
        for (std::size_t at = clean.find(name + "."); at != std::string::npos; at = clean.find(name + ".", at + 1)) {
            if (at == 0 || (!ident_char(clean[at - 1]) && clean[at - 1] != '.')) named = true;
        }
        if (!named) continue;
        bool taken = false;
        for (const std::string& s : e.imports) {
            taken = taken || (s.size() > name.size() && s.compare(s.size() - name.size() - 1, std::string::npos, "." + name) == 0);
        }
        for (const char* k : {"let ", "var "}) {
            for (const char* after : {" ", "=", ":"}) taken = taken || clean.find(k + name + after) != std::string::npos;
        }
        if (!taken) e.imports.push_back("import " + found.second);
    }
    return e;
}

// The program `calx eval` builds: the imports, then a `main` of the statements, with the last
// printed, if `print`, or as it is.
std::string eval_program(const EvalCode& e, bool print) {
    std::string out;
    for (const std::string& s : e.imports) out += s + "\n";
    out += "fn main() {\n";
    for (const std::string& s : e.body) out += "    " + s + "\n";
    if (!e.last.empty()) {
        if (print && e.printable) {
            out += "    let value = " + e.last + "\n    println(\"{value}\")\n";
        } else {
            out += "    " + e.last + "\n";
        }
    }
    out += "}\n";
    return out;
}

// CLX-167: the program `calx serve` builds, which serves a folder as `python -m http.server`
// does. It takes the folder, the port, the address and whether the port was given, and when
// the port wasn't and 8000 is taken, it tries the next ones up to 8010.
const char* const kServeProgram = R"(import std.env.{args}
import std.http.server.{Server}
import std.process.{exit}

fn main() {
    let a = args()
    let given = a[3] == "1"
    let first = u16.parse(a[1].copy()) ?? 8000
    var port = first
    loop {
        match Server.listen(port, a[2].copy()) {
            ok(s) => {
                var server = s
                server.serve(a[0].copy())
            }
            err(e) => {
                var busy = false
                match e {
                    AddressInUse => busy = true,
                    _ => {}
                }
                if busy and not given and port < 8010 {
                    port += 1
                    continue
                }
                let host = if a[2].is_empty() { String("every address") } else { a[2].copy() }
                if busy and not given {
                    eprintln("calx serve: ports {first} to {port} on {host} are all in use; --port picks another, or 0 any free one")
                } else {
                    eprintln("calx serve: can't listen on {host} port {port}: {e}")
                }
                exit(1)
            }
        }
    }
}
)";

// The program `calx replay` builds. What it does is in std, beside the logs' format, so there's one
// reader of it.
const char* const kReplayProgram = R"(import std.replay.command.{run}

fn main() {
    run()
}
)";

int serve_usage(FILE* to) {
    std::fputs("usage: calx serve [folder] [--port N] [--bind ADDRESS]\n"
               "\n"
               "Serves the folder's files over HTTP, this folder's if none is given, as\n"
               "python -m http.server does, until it's stopped with Ctrl+C.\n"
               "\n"
               "  -p, --port N        the port, 8000 unless given; if 8000 is taken, the next\n"
               "                      free one up to 8010. 0 lets the system pick one\n"
               "  -b, --bind ADDRESS  the address to listen on: 127.0.0.1 unless given, so only\n"
               "                      this machine reaches it. \"\" listens on every address\n",
               to);
    return to == stdout ? 0 : 2;
}

// Reads `calx serve`'s arguments into the arguments of the program it builds, which is built
// optimized, since it serves for as long as it runs. -1 when it's set up, or the status to stop
// with.
int serve_options(const std::vector<std::string>& rest, Options& opt) {
    std::string dir;
    std::string port = "8000";
    std::string host = "127.0.0.1";
    bool given = false;
    for (std::size_t i = 0; i < rest.size(); i++) {
        const std::string& a = rest[i];
        if (a == "--help" || a == "-h") return serve_usage(stdout);
        if ((a == "--port" || a == "-p" || a == "--bind" || a == "-b") && i + 1 == rest.size()) {
            std::fprintf(stderr, "calx serve: %s needs a value after it\n", a.c_str());
            return 2;
        }
        if (a == "--port" || a == "-p") {
            port = rest[++i];
            given = true;
        } else if (a == "--bind" || a == "-b") {
            host = rest[++i];
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "calx serve: unknown option %s\n\n", a.c_str());
            return serve_usage(stderr);
        } else if (dir.empty()) {
            dir = a;
        } else {
            std::fprintf(stderr, "calx serve: it serves one folder, and was given `%s` and `%s`\n", dir.c_str(), a.c_str());
            return 2;
        }
    }
    bool number = !port.empty() && port.size() <= 5 && port.find_first_not_of("0123456789") == std::string::npos;
    if (!number || std::stol(port) > 65535) {
        std::fprintf(stderr, "calx serve: the port is a number from 0 to 65535, not `%s`\n", port.c_str());
        return 2;
    }
    if (dir.empty()) dir = ".";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        std::fprintf(stderr, "calx serve: `%s` isn't a folder\n", dir.c_str());
        return 1;
    }
    opt.mode = BuildMode::release;
    opt.input = "serve";
    opt.program_args = {dir, std::to_string(std::stol(port)), host, given ? "1" : "0"};
    return -1;
}

// CLX-334, CLX-390, CLX-620: the default output path for `calx build` when `-o` isn't given.
std::string build_output_path(const Options& opt) {
    if (!opt.output.empty()) return opt.output;
    std::string out = std::filesystem::path(opt.input).stem().string();
    if (opt.library || opt.plugin) {
        out += library_suffix(opt.target);
    } else if (opt.staticlib) {
        out = staticlib_name(opt.target, out);
    } else if (opt.cdylib) {
        out = cdylib_name(opt.target, out);
    } else {
        out += exe_suffix(opt.target.os);
    }
    return out;
}

// CLX-334, CLX-390, CLX-620: a C-ABI library's stem, which names its header and the header's guard:
// the output's file name without its suffix, or without `lib` too for `.a`/`.so`/`.dylib`, or else
// the input's stem.
std::string clib_stem(const Options& opt) {
    namespace fs = std::filesystem;
    if (opt.output.empty()) return fs::path(opt.input).stem().string();
    fs::path name = fs::path(opt.output).filename();
    std::string stem = name.stem().string();
    std::string ext = name.extension().string();
    if (!opt.plugin && (ext == ".a" || ext == ".so" || ext == ".dylib") && stem.size() > 3 && stem.compare(0, 3, "lib") == 0) {
        stem = stem.substr(3);
    }
    return stem;
}

// Where the record is kept of what a `run`, `build` or `test` of the input read (CLX-242), under a
// key of everything else that decides what it builds: this compiler, the folder it runs in, the
// path as given, which panics show, the command and options, the Calx home, the cache, and the
// environment that finds clang or changes the flags. "" if there's no home.
std::vector<std::string> record_key_strings(const Options& opt) {
    std::string home_error;
    std::string home = find_home(home_error);
    if (home.empty()) return {};
    auto utf8 = [](const std::filesystem::path& p) {
        std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
    };
    std::string self = utf8(self_exe());
    Stamp me = stamp_of(self);
    if (!me.ok) return {};
    std::error_code ec;
    std::string cwd = utf8(std::filesystem::current_path(ec));
    auto env = [](const char* name) {
        const char* v = std::getenv(name);
        return std::string(v ? v : "\x01");  // not set, which is not the same as set to ""
    };
    std::vector<std::string> key = {CALX_VERSION,
                                    self,
                                    std::to_string(me.size),
                                    std::to_string(me.time),
                                    cwd,
                                    opt.input,
                                    opt.command == "check" ? "check" : opt.command == "test" ? "test" : "program",
                                    opt.library ? "library" : opt.staticlib ? "staticlib" : opt.cdylib ? "cdylib" : opt.plugin ? "plugin" : "",
                                    opt.effective_safe_only() ? "safe-only" : opt.allow_unsafe ? "allow-unsafe" : "",
                                    opt.line_directives ? "lines" : "",
                                    opt.fuel ? "fuel" : opt.plugin_stack ? "plugin-stack" : "",
                                    opt.plugin_interrupt ? "plugin-interrupt" : "",
                                    opt.mode == BuildMode::release ? "release" : "debug",
                                    opt.cpu,
                                    target_name(opt.target),
                                    home,
                                    env("PATH"),
                                    env("CALX_CC"),
                                    env("CALX_PROFILE"),
                                    env("CALX_LTO"),
                                    opt.mode == BuildMode::release ? pgo_cache_key(env("CALX_PGO")) : std::string(),
                                    env("CALX_CPU"),
                                    env("SOURCE_DATE_EPOCH"),
                                    env("DEVELOPER_DIR")};  // which Xcode, whose SDKs a build for iOS takes
    if (opt.is_clib()) key.push_back("clib:" + std::filesystem::path(build_output_path(opt)).filename().string());
    for (const std::string& m : opt.allow_unsafe_modules) key.push_back("--allow-unsafe-module=" + m);
    if (opt.sealing.on) key.push_back("--sealed");
    for (const std::string& t : opt.sealing.trusted) key.push_back("--trust-package=" + t);
    for (const std::string& l : opt.libraries) key.push_back("-l" + l);
    for (const std::string& f : opt.library_folders) key.push_back("-L" + f);
    return key;
}

// The file that keeps what `--affected` goes by, for this file's tests in this mode, and a hash of
// everything a test's result can come from that isn't in its program: the compiler, the runtime, the
// environment, and what the tests are asked to do.
std::string test_record_path(const Options& opt) {
    std::string file = absolute_path(opt.input);
    return (std::filesystem::path(cache_dir()) / "affected" /
            (hash_hex({file, opt.mode == BuildMode::release ? "release" : "debug", opt.fuel ? "fuel" : ""}) + ".txt")).string();
}

// Each `CALX_...=value` of the environment, but for where the cache is, and what `calx test` sets or takes
// out itself, which is there when a test runs this.
std::vector<std::string> calx_variables() {
#ifdef _WIN32
    char** all = _environ;
#else
    char** all = environ;
#endif
    std::vector<std::string> found;
    for (; all && *all; all++) {
        std::string_view v = *all;
        if (v.rfind("CALX_", 0) == 0 && v.rfind("CALX_CACHE", 0) != 0 && v.rfind("CALX_TEST_", 0) != 0) found.emplace_back(v);
    }
    std::sort(found.begin(), found.end());
    return found;
}

std::string test_setup(const Options& opt, const Toolchain& tc) {
    std::vector<std::string> key = record_key_strings(opt);
    if (key.empty()) key.push_back(unique_stamp());  // it can't tell which compiler this is, so nothing is as it was
    key.push_back(CALX_COMMIT);
    key.push_back(tc.identity);
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& e : std::filesystem::recursive_directory_iterator(std::filesystem::path(tc.home) / "runtime", ec)) {
        if (e.is_regular_file(ec)) files.push_back(e.path().string());
    }
    files.push_back(cases_file(opt.input));
    std::sort(files.begin(), files.end());
    for (const std::string& f : files) {
        std::string text;
        bool there = read_file(f, text);
        key.push_back(f + (there ? " " + hash_hex({std::string_view(text)}) : " isn't there"));
    }
    for (const std::string& s : {opt.test_seed, opt.test_inputs, opt.test_workers, opt.test_timeout}) key.push_back("test " + s);
    if (opt.test_save) key.push_back("test save");
    // What the runtime takes from the environment, whatever it adds later.
    std::vector<std::string> variables = calx_variables();
    key.insert(key.end(), variables.begin(), variables.end());
    std::vector<std::string_view> parts(key.begin(), key.end());
    return hash_hex(parts);
}

std::string record_for(const Options& opt) {
    std::vector<std::string> key = record_key_strings(opt);
    if (key.empty()) return {};
    std::vector<std::string_view> parts(key.begin(), key.end());
    return record_path(cache_dir(), parts);
}

std::string incr_manifest_for(const Options& opt) {
    const char* no_incr = std::getenv("CALX_NO_INCR");
    if (no_incr && std::string_view(no_incr) == "1") return {};
    std::vector<std::string> key = record_key_strings(opt);
    if (key.empty()) return {};
    std::vector<std::string_view> parts(key.begin(), key.end());
    return incr_manifest_path(cache_dir(), parts);
}

// Says the program `exe` couldn't start, and why, when there's more to say: on Windows, that an
// antivirus stopped it (CLX-414).
void cant_run(const std::string& exe) {
    std::string why = why_not_started();
    std::fprintf(stderr, "calx: can't run %s%s%s\n", exe.c_str(), why.empty() ? "" : ": ", why.c_str());
}

// Where `run`, `test`, `serve` and `replay` start the program `exe` they built (CLX-432): on Windows a path
// of its own for each script, by its full path, and each kind and mode of build, so the
// firewall's answer for it holds when it's built again. It's named for the script, and for its
// folder too when the script is `main`, so the firewall's question says which program asks.
RunPath run_path(const Options& opt, bool ours, const std::string& exe) {
    namespace fs = std::filesystem;
    std::string where = opt.command, name = "calx-" + opt.command;
    if (!ours) {
        std::error_code ec;
        fs::path full = fs::absolute(fs::path(opt.input), ec).lexically_normal();
        where = full.string();
#ifdef _WIN32
        for (char& ch : where) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));  // as Windows matches names
#endif
        name = full.stem().string();
        std::string folder = full.parent_path().filename().string();
        if (name == "main" && !folder.empty()) name = folder + "-" + name;
    }
    const char* kind = opt.command == "test" ? "test" : "program";
    const char* mode = opt.mode == BuildMode::release ? "release" : "debug";
    return RunPath(exe, {"run", where, kind, mode}, name);
}

// What starts a program built for another system, with its path and arguments after it: the
// program CALX_RUNNER names, such as QEMU's `qemu-arm`, or "" if there's none or the program is
// for this one (CLX-936).
std::string runner_of(const Options& opt) {
    const char* v = opt.target == kHost ? nullptr : std::getenv("CALX_RUNNER");
    return v ? v : "";
}

// The value of `"key":"..."` in a line `calx test --json` wrote, or "".
std::string json_field(const std::string& line, std::string_view key) {
    std::size_t at = line.find("\"" + std::string(key) + "\":\"");
    std::string out;
    if (at == std::string::npos) return out;
    for (at += key.size() + 4; at < line.size() && line[at] != '"'; at++) {
        if (line[at] != '\\') {
            out += line[at];
            continue;
        }
        char c = line[++at];
        if (c == 'u') {
            // Only control characters are written so.
            out += static_cast<char>(std::strtoul(line.substr(at + 1, 4).c_str(), nullptr, 16));
            at += 4;
        } else {
            out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
        }
    }
    return out;
}

// A line a failed test wrote, without a place that std.check found by the calls that led there: one with a
// line and no column, as in `panic at t.calx:3: ...`, `..., at t.calx:3` or `..., at t.calx:3, seed 7`, and
// any in the line it ends with, which has a column when the calls didn't say. The others are exact.
std::string without_place(std::string l) {
    // The end of the `:3` at `at`, or `at` if there's none.
    auto number = [&](std::size_t at) {
        std::size_t end = at + 1;
        while (end < l.size() && l[end] >= '0' && l[end] <= '9') end++;
        return at < l.size() && l[at] == ':' && end > at + 1 ? end : at;
    };
    bool panic = l.rfind("panic at ", 0) == 0;
    std::size_t at = panic ? 5 : l.rfind(", at ");
    std::size_t file = at == std::string::npos ? at : l.find(".calx:", at);
    if (file == std::string::npos) return l;
    std::size_t line = number(file + 5), column = number(line);
    if (line == file + 5) return l;
    std::string_view rest = std::string_view(l).substr(column);
    bool last = panic && (rest == ": the property doesn't hold" || rest == ": the property fails only sometimes" ||
                          rest == ": an input can't be made");
    bool whole = panic || rest.empty() || rest.rfind(", seed ", 0) == 0;
    if (whole && (column == line || last)) l.erase(at, column - at);
    return l;
}

// `calx test --compare`: this compiler runs the tests four ways, and each has to give the same in all
// of them. Where a panic came from is left out, since a release build has inlined some of it.
int compare_tests(const Options& opt, int argc, char** argv) {
    namespace fs = std::filesystem;
    struct Way {
        std::string name;
        std::string workers;
        bool release;
    };
    std::string many = std::to_string(std::max(4u, std::min(1024u, std::thread::hardware_concurrency())));
    const Way ways[] = {{"debug with 1 worker", "1", false}, {"debug with " + many + " workers", many, false},
                        {"release with 1 worker", "1", true}, {"release with " + many + " workers", many, true}};
    std::string seed = opt.test_seed;
    if (seed == "random") {
        std::random_device rd;
        seed = std::to_string((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
    }
    std::vector<std::string> names;
    struct Got {
        std::string result;
        std::vector<std::string> lines;
        std::string status;
        std::vector<std::string> compared;  // the lines, as they're compared
    };
    std::unordered_map<std::string, std::vector<Got>> got;
    std::error_code ec;
    fs::path dir = fs::path(cache_dir()) / "tests";
    fs::create_directories(dir, ec);
    for (std::size_t w = 0; w < 4; w++) {
        std::u8string self = self_exe().u8string();
        std::vector<std::string> args = {std::string(self.begin(), self.end()), "test", "--workers", ways[w].workers};
        if (ways[w].release) args.push_back("--release");
        for (int i = 2; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--compare" || a == "--json") continue;
            if (a.rfind("--seed=", 0) == 0) a = "--seed=" + seed;
            args.push_back(a);
            if (a == "--seed" && i + 1 < argc) args.push_back((i++, seed));
        }
        std::vector<std::string> quiet = args;
        quiet.insert(quiet.begin() + 2, "--json");
        std::string out = (dir / (unique_stamp() + ".json")).string();
#ifndef _WIN32
        begin_timed_tests();
#endif
        int status = run_tests_to_file(quiet, out);
        std::string text;
        read_file(out, text);
        fs::remove(out, ec);
#ifndef _WIN32
        end_timed_tests();
#endif
        bool ended = false;
        std::vector<std::string> seen;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t end = std::min(text.find('\n', at), text.size());
            std::string line = text.substr(at, end - at);
            at = end + 1;
            if (line.rfind("{\"schema\":1,\"passed\":", 0) == 0) ended = true;
            if (line.rfind("{\"schema\":1,\"file\":", 0) != 0) continue;
            std::string name = json_field(line, "test");
            Got g{json_field(line, "result"), {}, {}, {}};
            auto code = line.find("\"status\":");
            if (code != std::string::npos) {
                code += 9;
                g.status = line.substr(code, line.find(',', code) - code);
                if (line.find("\"timeout\":true") != std::string::npos) g.status += " (timeout)";
            }
            std::string output = json_field(line, "output");
            if (std::string raw = json_field(line, "output_bytes"); !raw.empty()) {
                output.clear();
                for (std::size_t i = 0; i + 1 < raw.size(); i += 2) {
                    output += static_cast<char>(std::strtoul(raw.substr(i, 2).c_str(), nullptr, 16));
                }
            }
            for (std::size_t o = 0; o < output.size();) {
                std::size_t e = std::min(output.find('\n', o), output.size());
                std::string l = output.substr(o, e - o);
                // The command std.check gives for a failure names the mode and the workers.
                std::size_t command = l.find("to run it again: calx test ");
                if (g.result == "failed" && command != std::string::npos) {
                    for (const std::string& way : {std::string("--release "), "--workers " + ways[w].workers + " "}) {
                        std::size_t there = l.find(way, command);
                        if (there != std::string::npos) l.erase(there, way.size());
                    }
                }
                if (g.result != "failed" || l.rfind("\tat ", 0) != 0) {
                    g.compared.push_back(g.result == "failed" ? without_place(l) : l);
                    g.lines.push_back(std::move(l));
                }
                o = e + 1;
            }
            seen.push_back(name);
            got[name].push_back(std::move(g));
        }
        if (!ended) {
            // It didn't get to the tests: once more, so it says why as it always does.
            if (opt.json) args.insert(args.begin() + 2, "--json");
            int again = run_process(args);
            if (again != 0) return again;
            std::fprintf(stderr, "calx: %s gave no results (exit status %d)\n", ways[w].name.c_str(), status);
            return 1;
        }
        if (seen.empty() || (w && seen != names)) {
            std::fprintf(stderr, "calx: %s didn't give the same list of tests to compare\n", ways[w].name.c_str());
            return 1;
        }
        if (!w) names = std::move(seen);
    }
    std::size_t same = 0, failed = 0, differ = 0;
    for (const std::string& name : names) {
        const std::vector<Got>& all = got[name];
        std::size_t other = 0, line = 0;
        for (std::size_t w = 1; w < all.size() && !other; w++) {
            const auto &one = all[0].compared, &two = all[w].compared;
            if (all[w].result == all[0].result && all[w].status == all[0].status && two == one) continue;
            other = w;
            while (line < one.size() && line < two.size() && one[line] == two[line]) line++;
        }
        auto shown = [&](std::size_t w) {
            if (line < all[w].lines.size()) return all[w].lines[line];
            if (all[0].result == all[other].result && all[0].status != all[other].status) return "exit status " + all[w].status;
            return "nothing more, and it " + all[w].result;
        };
        const char* result = other ? "differs" : all[0].result.c_str();
        (other ? differ : all[0].result == "passed" ? same : failed)++;
        if (opt.json) {
            std::printf("{\"schema\":1,\"file\":%s,\"test\":%s,\"result\":\"%s\"", json_string(opt.input).c_str(), json_string(name).c_str(), result);
            if (other) {
                std::printf(",\"line\":%zu,\"first\":{\"way\":%s,\"gives\":%s},\"second\":{\"way\":%s,\"gives\":%s}", line + 1,
                            json_string(ways[0].name).c_str(), json_string(shown(0)).c_str(), json_string(ways[other].name).c_str(),
                            json_string(shown(other)).c_str());
            }
            if (!other && all[0].result != "passed") {
                std::string output;
                for (const std::string& l : all[0].lines) output += l + "\n";
                std::printf(",\"output\":%s", json_string(output).c_str());
            }
            std::printf("}\n");
        } else if (other) {
            std::printf("DIFF  %s: line %zu\n    %s: %s\n    %s: %s\n", name.c_str(), line + 1, ways[0].name.c_str(), shown(0).c_str(),
                        ways[other].name.c_str(), shown(other).c_str());
        } else if (all[0].result != "passed") {
            std::printf("FAIL  %s, the same every way\n", name.c_str());
            for (const std::string& l : all[0].lines) std::printf("    %s\n", l.c_str());
        } else {
            std::printf("ok    %s\n", name.c_str());
        }
    }
    if (opt.json) std::printf("{\"schema\":1,\"passed\":%zu,\"failed\":%zu,\"differs\":%zu}\n", same, failed, differ);
    else std::printf("%zu passed, %zu failed, %zu differ\n", same, failed, differ);
    return failed || differ ? 1 : 0;
}

// Says that the program `calx run` ran crashed. On Windows no shell does, as one on Linux says
// "Segmentation fault". Ctrl+C, 0xC000013A, isn't a crash.
int ended(int status) {
    if (status < 0 && status != static_cast<int>(0xC000013A)) std::fprintf(stderr, "calx: the program crashed, with %s\n", exit_text(status).c_str());
    return status;
}

// What `run`, `build` and `test` do with the program they built, or found unchanged in the cache,
// `reused` saying which, the build having started at `t0`.
int finish(const Options& opt, bool ours, const std::string& exe, const std::vector<std::string>& tests,
           std::chrono::steady_clock::time_point t0, bool reused, Selection* sel = nullptr) {
    if (opt.command == "build") {
        std::string out = build_output_path(opt);
        std::string why;
        if (!place_build(exe, out, why)) {
            std::fprintf(stderr, "calx: %s\n", why.c_str());
            return 1;
        }
#ifdef _WIN32
        // CLX-390, CLX-620: on Windows, place the DLL's import library beside it (`core.lib` beside `core.dll`).
        if (opt.cdylib || opt.plugin) {
            std::string implib_src = std::filesystem::path(exe).replace_extension(".lib").string();
            if (file_exists(implib_src)) {
                std::string implib_dst = std::filesystem::path(out).replace_extension(".lib").string();
                std::string lib_why;
                if (!place_build(implib_src, implib_dst, lib_why)) {
                    std::fprintf(stderr, "calx: %s\n", lib_why.c_str());
                    return 1;
                }
            }
        }
#endif
        // A C-ABI library's header goes beside it, named for it: `app.h` for `app.lib`, `libapp.a`,
        // `app.dll`, `libapp.so`, or `libapp.dylib` (CLX-334, CLX-390, CLX-620).
        std::string header;
        if (opt.is_clib()) {
            header = (std::filesystem::path(out).parent_path() / (clib_stem(opt) + ".h")).string();
            std::string text, there;
            if (!read_file(exe + ".h", text)) {
                std::fprintf(stderr, "calx: can't read %s.h\n", exe.c_str());
                return 1;
            }
            if ((!read_file(header, there) || there != text) && !write_file_atomic(header, text)) {
                std::fprintf(stderr, "calx: can't write %s\n", header.c_str());
                return 1;
            }
        }
        // In a terminal, what it built and how long that took; nothing otherwise, as before.
        const term::Caps& c = term::err();
        if (c.color) {
            std::string what = std::string(opt.mode == BuildMode::release ? "release" : "debug") +
                               (opt.library     ? " library"
                                : opt.staticlib ? " static library, with " + header
                                : opt.cdylib    ? " shared library, with " + header
                                : opt.plugin    ? " plugin, with " + header
                                                : "");
            std::string how = (reused ? "unchanged, " : "in ") + term::duration(ms(t0) / 1000.0);
            std::error_code size_ec;
            double bytes = static_cast<double>(std::filesystem::file_size(out, size_ec));
            char size[32] = "";
            if (!size_ec) {
                if (bytes < 1024 * 1024) std::snprintf(size, sizeof size, "%.0f KB \xC2\xB7 ", bytes / 1024);
                else std::snprintf(size, sizeof size, "%.1f MB \xC2\xB7 ", bytes / (1024 * 1024));
            }
            std::fprintf(stderr, "%s Built %s  %s\n", term::tick(c).c_str(), term::accent(c, out).c_str(),
                         term::dim(c, what + " \xC2\xB7 " + size + how).c_str());
        }
        return 0;
    }
    // CLX-331: the program runs from the cache, not beside its C libraries, so it finds them
    // where `-L` said they are.
    add_library_folders(opt.library_folders);
    if (opt.command == "eval") {
        std::vector<std::string> run = {exe};
        run.insert(run.end(), opt.program_args.begin(), opt.program_args.end());
        std::fflush(stdout);
        std::fflush(stderr);
        int status = run_last(run, opt.command);
        if (status == kNotStarted) {
            cant_run(exe);
            return 1;
        }
        return ended(status);
    }
    RunPath at = run_path(opt, ours, exe);
    if (opt.verbose) std::fprintf(stderr, "running %s\n", at.path().c_str());
    if (opt.command == "test") {
        set_run_environment(opt.input);
        std::random_device rd;
        const std::string mark = "calx-" + std::to_string(rd()) + "-" + std::to_string(rd()) + " ";
        set_test_environment(opt, mark);
        return run_tests(at.path(), tests, opt, mark, sel);
    }
    std::vector<std::string> run = {at.path()};
    run.insert(run.end(), opt.program_args.begin(), opt.program_args.end());
    std::fflush(stdout);
    std::fflush(stderr);
    // The program sees the file it was built from as its `argv[0]`, as a Python script sees
    // `sys.argv[0]`, rather than the cached program's path, so `std.env.program()` names it.
    // Its full path is `std.env.script()`, as Python's `__file__` is, and this compiler's is in
    // CALX, as Python's `sys.executable` is.
    // `calx replay`'s program starts this compiler, which it finds the same way.
    if (!ours || opt.command == "replay") set_run_environment(opt.input);
    // The runner is argv[0] itself, so it gets its own path there.
    std::string runner = runner_of(opt);
    if (!runner.empty()) run.insert(run.begin(), runner);
    int status = run_last(run, !runner.empty() ? "" : ours ? opt.command : opt.input, &at);
    if (status == kNotStarted) {
        cant_run(at.path());
        return 1;
    }
    return ended(status);
}

// `calx check --batch <manifest> <out>`: runs many independent `calx check` jobs in parallel
// inside one process, returning both text and JSON diagnostics per job without spawning a
// subprocess per file. Manifest lines: `<id>\t<source_path>\t<want_json:0|1>\t<flags>`.
int run_check_batch(const std::string& manifest_path, const std::string& out_path) {
    std::ifstream in(std::filesystem::path(std::u8string(manifest_path.begin(), manifest_path.end())), std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "calx: can't read batch manifest %s\n", manifest_path.c_str());
        return 2;
    }
    struct Job {
        std::string id;
        std::string source;
        bool want_json = false;
        std::vector<std::string> flags;
    };
    std::vector<Job> jobs;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::size_t t1 = line.find('\t');
        std::size_t t2 = t1 == std::string::npos ? std::string::npos : line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        std::size_t t3 = line.find('\t', t2 + 1);
        Job j;
        j.id = line.substr(0, t1);
        j.source = line.substr(t1 + 1, t2 - t1 - 1);
        std::string want = t3 == std::string::npos ? line.substr(t2 + 1) : line.substr(t2 + 1, t3 - t2 - 1);
        j.want_json = want == "1";
        if (t3 != std::string::npos) {
            std::string fl = line.substr(t3 + 1);
            std::size_t p = 0;
            while (p < fl.size()) {
                while (p < fl.size() && fl[p] == ' ') p++;
                if (p >= fl.size()) break;
                std::size_t q = fl.find(' ', p);
                if (q == std::string::npos) q = fl.size();
                j.flags.push_back(fl.substr(p, q - p));
                p = q;
            }
        }
        jobs.push_back(std::move(j));
    }

    struct Result {
        bool fallback = false;
        int status = 0;
        std::uint64_t wall_ns = 0;
        std::string text;
        std::string json;
    };
    std::vector<Result> results(jobs.size());
    std::atomic<std::size_t> next{0};
    unsigned nthreads = std::thread::hardware_concurrency();
    if (nthreads == 0) nthreads = 4;
    if (jobs.size() < nthreads) nthreads = static_cast<unsigned>(jobs.size());
    auto worker = [&] {
        for (;;) {
            std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
            if (idx >= jobs.size()) break;
            const Job& j = jobs[idx];
            Result& r = results[idx];
            auto started = std::chrono::steady_clock::now();
            Options opt;
            opt.command = "check";
            opt.input = j.source;
            bool ok_flags = true;
            for (std::size_t fi = 0; fi < j.flags.size(); fi++) {
                const std::string& f = j.flags[fi];
                if (f == "--lib") opt.library = true;
                else if (f == "--staticlib") opt.staticlib = true;
                else if (f == "--cdylib") opt.cdylib = true;
                else if (f == "--plugin") { opt.plugin = true; opt.fuel = true; }
                else if (f == "--allow-unsafe") opt.allow_unsafe = true;
                else if (f == "--safe-only") opt.safe_only = true;
                else if (f == "--fuel") opt.fuel = true;
                else if (f == "--plugin-stack") opt.plugin_stack = true;
                else if (f == "--plugin-interrupt") opt.plugin_interrupt = true;
                else if (f.rfind("--allow-unsafe-module=", 0) == 0) opt.allow_unsafe_modules.push_back(f.substr(22));
                else if (f == "--allow-unsafe-module" && fi + 1 < j.flags.size()) opt.allow_unsafe_modules.push_back(j.flags[++fi]);
                else if (f == "--target" && fi + 1 < j.flags.size()) {
                    std::string why;
                    if (!parse_target(j.flags[++fi], opt.target, why) || !can_build(kHost, opt.target, why)) {
                        ok_flags = false;
                        break;
                    }
                    opt.target_given = true;
                } else {
                    ok_flags = false;
                    break;
                }
            }
            if (!ok_flags) {
                r.fallback = true;
                continue;
            }
            auto front = std::make_unique<Front>();
            std::uint32_t file = front->sources.load(j.source);
            if (file == 0) {
                r.fallback = true;
                continue;
            }
            // Fall back to subprocess for files that may invoke custom `@` attribute expansion
            // (which compiles and runs an external expansion helper that writes to stdout/stderr).
            const std::string& src_text = front->sources.file(file).text;
            auto may_expand_attr = [&](const std::string& s) -> bool {
                if (j.source.find("attributes") != std::string::npos) return true;
                if (s.find("attr ") != std::string::npos) return true;
                for (std::size_t pos = s.find('@'); pos != std::string::npos; pos = s.find('@', pos + 1)) {
                    std::size_t q = pos + 1;
                    while (q < s.size() && (std::isalnum(static_cast<unsigned char>(s[q])) || s[q] == '_')) q++;
                    if (q == pos + 1) continue;
                    std::string_view aname(s.data() + pos + 1, q - pos - 1);
                    if (aname != "inline" && aname != "noinline" && aname != "cold" && aname != "test" &&
                        aname != "export_c" && aname != "track_caller" && aname != "deprecated" &&
                        aname != "repr" && aname != "link" && aname != "extern") {
                        return true;
                    }
                }
                return false;
            };
            if (may_expand_attr(src_text)) {
                r.fallback = true;
                continue;
            }
            front->check(file, opt, false, true, false);
            if (!front->expanded || front->sources.any_generated()) {
                r.fallback = true;
                continue;
            }
            r.status = front->diags.has_errors() ? 1 : 0;
            r.text = front->diags.format_all(false);
            if (r.status != 0) {
                std::size_t n = front->diags.error_count();
                r.text += std::to_string(n) + (n == 1 ? " error\n" : " errors\n");
            }
            if (j.want_json) r.json = front->diags.format_json();
            auto elapsed = std::chrono::steady_clock::now() - started;
            r.wall_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        }
    };
    std::vector<std::thread> threads;
    for (unsigned t = 1; t < nthreads; t++) threads.emplace_back(worker);
    if (nthreads > 0) worker();
    for (std::thread& t : threads) t.join();

    std::ofstream out(std::filesystem::path(std::u8string(out_path.begin(), out_path.end())), std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "calx: can't write batch output %s\n", out_path.c_str());
        return 2;
    }
    for (std::size_t i = 0; i < jobs.size(); i++) {
        const Result& r = results[i];
        out << "JOB " << jobs[i].id << " " << (r.fallback ? 1 : 0) << " " << r.status << " " << r.wall_ns << " "
            << r.text.size() << " " << r.json.size() << "\n";
        if (!r.text.empty()) out.write(r.text.data(), static_cast<std::streamsize>(r.text.size()));
        if (!r.json.empty()) out.write(r.json.data(), static_cast<std::streamsize>(r.json.size()));
        out << "\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    Options opt;
    opt.command = argv[1];
    if (opt.command == "version" || opt.command == "--version") {
        print_version();
        return 0;
    }
    if (opt.command == "help" || opt.command == "--help" || opt.command == "-h") return usage(true);
    if (opt.command == "update") return run_update(std::vector<std::string>(argv + 2, argv + argc));
    if (opt.command == "doctor") return run_doctor();
    std::vector<std::string> rest(argv + 2, argv + argc);
    if (opt.command == "clean") return run_clean(rest);
    if (opt.command == "uninstall") return run_uninstall(rest);
    if (opt.command == "completions") return run_completions(rest);
    if (opt.command == "new") return run_new(rest);
    if (opt.command == "fmt") return run_fmt(rest);
    if (opt.command == "check" && rest.size() == 3 && rest[0] == "--batch") {
        return run_check_batch(rest[1], rest[2]);
    }
    if (opt.command == "lsp") return run_lsp(rest);
    // Whether the program is one of the compiler's own, so there's no file to read or watch.
    bool ours = opt.command == "serve" || opt.command == "replay";
    if (opt.command == "serve") {
        int status = serve_options(rest, opt);
        if (status >= 0) return status;
    }
    if (opt.command == "replay") {
        opt.input = "replay";
        opt.program_args = rest;
    }
    bool direct = !is_command(opt.command) && !ours;
    if (direct) {
        if (int status = direct_run(argc, argv, opt)) return status;
    }
    for (int i = 2; i < argc && !direct && !ours; i++) {
        std::string a = argv[i];
        if (a == "--") {
            for (int j = i + 1; j < argc; j++) opt.program_args.push_back(argv[j]);
            break;
        } else if (a == "--release") {
            opt.mode = BuildMode::release;
        } else if (a == "--lib") {
            opt.library = true;
        } else if (a == "--xcframework") {
            opt.xcframework = true;
            opt.staticlib = true;
        } else if (a == "--staticlib") {
            opt.staticlib = true;
        } else if (a == "--fuel") {
            opt.fuel = true;
        } else if (a == "--plugin-stack") {
            opt.plugin_stack = true;
        } else if (a == "--cdylib") {
            opt.cdylib = true;
        } else if (a == "--plugin") {
            opt.plugin = true;
        } else if (a == "--plugin-interrupt") {
            opt.plugin_interrupt = true;
        } else if (a == "--safe-only") {
            opt.safe_only = true;
        } else if (a == "--sealed") {
            opt.sealing.on = true;
        } else if (int got = trust_package_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (a == "--allow-unsafe") {
            opt.allow_unsafe = true;
        } else if (int got = allow_unsafe_module_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (a == "--timings") {
            opt.timings = true;
        } else if (a == "--verbose") {
            opt.verbose = true;
        } else if (a == "--no-line") {
            opt.line_directives = false;
        } else if (a == "--json") {
            opt.json = true;
        } else if (a == "--contracts" && opt.command == "effects") {
            opt.contracts = true;
        } else if (a == "--runtime" && opt.command == "effects") {
            std::string list = list_runtime();
            std::fwrite(list.data(), 1, list.size(), stdout);
            return 0;
        } else if (a == "--all" && opt.command == "analyze") {
            opt.all = true;
        } else if (a == "--stdin") {
            opt.stdin_text = true;
        } else if (int got = opt.command == "test" ? test_option(argc, argv, i, opt) : 0) {
            if (got == 2) return 2;
        } else if (int got = cpu_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (int got = target_option(argc, argv, i, opt)) {
            if (got == 2) return 2;
        } else if (int got = jobs_option(argc, argv, i)) {
            if (got == 2) return 2;
        } else if (a == "-o" && i + 1 < argc) {
            opt.output = argv[++i];
        } else if (int got = !(opt.command == "eval" && opt.input.empty()) ? link_option(argc, argv, i, opt) : 0) {
            if (got == 2) return 2;
        } else if (!a.empty() && a[0] == '-' && !(opt.command == "eval" && opt.input.empty())) {
            std::fprintf(stderr, "calx: unknown option %s\n", a.c_str());
            return 2;
        } else if (opt.input.empty()) {
            opt.input = a;
        } else if (opt.command == "test") {
            opt.filters.push_back(a);
        } else if (opt.command == "eval") {
            std::fprintf(stderr, "calx: `calx eval` takes the code as one argument; put it in quotes, and give the program's "
                                 "arguments after --\n");
            return 2;
        } else {
            std::fprintf(stderr, "calx: only one input file is supported for now\n");
            return 2;
        }
    }
    if (opt.input.empty()) return usage();
    if (opt.command == "test") {
        const char* why = opt.test_affected && opt.test_all ? "--all runs every test, and --affected only some; pick one"
                          : (opt.test_explain || opt.test_no_cache) && !opt.plans_tests()
                              ? "--explain and --no-cache go with --affected or --all"
                          : opt.plans_tests() && !opt.test_replay.empty() ? "--replay runs one test, so it doesn't go with --affected or --all"
                                                                          : nullptr;
        if (opt.test_compare) {
            why = opt.mode == BuildMode::release ? "--compare runs the tests in debug and in release, so it doesn't take --release"
                  : !opt.test_workers.empty()    ? "--compare picks how many workers there are, so it doesn't take --workers"
                  : opt.plans_tests()            ? "--compare runs every test, so it doesn't go with --affected or --all"
                  : opt.test_save                ? "--compare keeps no inputs, so it doesn't take --save"
                  : opt.stdin_text               ? "--compare runs the file four times, so it doesn't take --stdin"
                                                 : nullptr;
        }
        if (why) {
            std::fprintf(stderr, "calx: %s\n", why);
            return 2;
        }
        if (opt.test_compare) return compare_tests(opt, argc, argv);
    }
    // The processor level a release build counts on (CLX-381): `--cpu`, or CALX_CPU, or the
    // default. A debug build counts on nothing past the architecture whatever it says, but a level
    // the target hasn't is an error in either, so a typo isn't found only in the release build.
    if (!opt.cpu_given && !is_wasm(opt.target)) {
        const char* v = std::getenv("CALX_CPU");
        opt.cpu = v ? v : "";
    }
    std::string march;
    // An XCFramework checks it for each of its targets as it builds for them.
    if (!opt.cpu.empty() && !opt.xcframework) {
        std::string why;
        march = cpu_flag(opt.target, opt.cpu, why);
        if (march.empty()) {
            std::fprintf(stderr, "calx: %s%s\n", why.c_str(), opt.cpu_given ? "" : " (from CALX_CPU)");
            return 2;
        }
    }
    if (!opt.json) update_notice();
    if (opt.command == "analyze") {
        // What it says is of a release build, and of this system's, whose clang it asks.
        opt.mode = BuildMode::release;
        if (opt.target != kHost) {
            std::fprintf(stderr, "calx: `calx analyze` looks at a program as it's built for this %s; leave out --target\n",
                         target_label(kHost).c_str());
            return 2;
        }
        if (!opt.line_directives) {
            std::fprintf(stderr, "calx: `calx analyze` finds its places by the C's #line directives; leave out --no-line\n");
            return 2;
        }
        if (opt.library || opt.is_clib()) {
            std::fprintf(stderr, "calx: `calx analyze` takes a program, not a library; give it one that calls the library's functions\n");
            return 2;
        }
        const char* unused = !opt.output.empty() ? "-o" : opt.verbose ? "--verbose" : opt.timings ? "--timings" : !opt.libraries.empty() ? "-l"
                             : !opt.library_folders.empty() ? "-L" : nullptr;
        if (unused) {
            std::fprintf(stderr, "calx: `calx analyze` builds no program; leave out %s\n", unused);
            return 2;
        }
    }
    if (opt.library && opt.command == "run") {
        std::fprintf(stderr, "calx: a library doesn't run by itself; build it with `calx build --lib`, and open it from a program\n");
        return 2;
    }
    int lib_kinds = (opt.library ? 1 : 0) + (opt.staticlib ? 1 : 0) + (opt.cdylib ? 1 : 0) + (opt.plugin ? 1 : 0);
    if (lib_kinds > 1) {
        if (opt.staticlib && opt.library && lib_kinds == 2) {
            std::fprintf(stderr, "calx: --lib builds a library Calx programs open, and --staticlib one other programs link; pick one\n");
        } else {
            std::fprintf(stderr, "calx: --lib, --staticlib, --cdylib and --plugin build different kinds of libraries; pick one\n");
        }
        return 2;
    }
    if (opt.plugin_stack && (opt.library || opt.staticlib || opt.cdylib || is_wasm(opt.target))) {
        std::fprintf(stderr, "calx: --plugin-stack needs a native program's std.plugin stack floor; "
                             "build the host with --plugin-stack and its plugins with --plugin\n");
        return 2;
    }
    if (opt.plugin_interrupt && !opt.plugin) {
        std::fprintf(stderr, "calx: --plugin-interrupt requires --plugin\n");
        return 2;
    }
    if (opt.fuel && (opt.library || opt.staticlib || opt.cdylib)) {
        // A `--lib` library reaches the program's runtime through pointers, and the fuel counter
        // is a thread-local variable, which can't be shared across that boundary. A static or
        // shared library has a runtime of its own, whose counter no host sets. A plugin's is bound
        // to its host's through its descriptor (CLX-6, CLX-623).
        std::fprintf(stderr, "calx: --fuel is for programs and `--plugin`, whose runtime takes its host's fuel when the host "
                             "binds it; build the library with `--plugin` to count its ticks against a host's std.plugin budget\n");
        return 2;
    }
    const bool only_builds = opt.command == "build" || opt.command == "check" || opt.command == "emit-c" || opt.command == "effects";
    if (opt.staticlib && !only_builds) {
        std::fprintf(stderr, "calx: a static library doesn't run by itself; build it with `calx build --staticlib`, and link it "
                             "into a program\n");
        return 2;
    }
    if (opt.cdylib && !only_builds) {
        std::fprintf(stderr, "calx: a shared library doesn't run by itself; build it with `calx build --cdylib`, and load or link it "
                             "from a program\n");
        return 2;
    }
    if (opt.plugin && !only_builds) {
        std::fprintf(stderr, "calx: a plugin doesn't run by itself; build it with `calx build --plugin`, and load it from a host\n");
        return 2;
    }
    if (opt.safe_only && opt.allow_unsafe) {
        std::fprintf(stderr, "calx: --safe-only forbids `unsafe` and `extern`, and --allow-unsafe permits them; pick one\n");
        return 2;
    }
    if (opt.sealing.on && (opt.allow_unsafe || !opt.allow_unsafe_modules.empty())) {
        std::fprintf(stderr, "calx: --sealed goes by the package code is from, not its module's name; name the package's folder with "
                             "`--trust-package` in place of `%s`\n", opt.allow_unsafe ? "--allow-unsafe" : "--allow-unsafe-module");
        return 2;
    }
    if (!opt.sealing.trusted.empty() && !opt.sealing.on) {
        std::fprintf(stderr, "calx: --trust-package is for `--sealed` builds; every package is trusted without it\n");
        return 2;
    }
    if (opt.sealing.on && !only_builds && opt.command != "expand" && opt.command != "analyze") {
        std::fprintf(stderr, "calx: --sealed is about what a build does, and `calx %s` runs the program too; use it with `build`, `check`, "
                             "`emit-c`, `effects`, `analyze` or `expand`\n", opt.command.c_str());
        return 2;
    }
    if (opt.allow_unsafe && !opt.plugin) {
        std::fprintf(stderr, "calx: --allow-unsafe is for `--plugin` builds, which enforce `--safe-only` by default\n");
        return 2;
    }
    // CLX-409: what's built for another system runs there, not here, so it's built, or checked.
    // With CALX_RUNNER, `calx run` starts it with that, such as an emulator (CLX-936).
    if (opt.target != kHost && !(opt.command == "run" && !runner_of(opt).empty()) && !only_builds) {
        std::fprintf(stderr, "calx: a program built for %s doesn't run on this %s; build it with `calx build --target %s`%s\n",
                     target_name(opt.target).c_str(), target_label(kHost).c_str(), target_name(opt.target).c_str(),
                     opt.target.os == Os::ios ? ", or `--staticlib` for an app to link" : "");
        return 2;
    }
    // iOS opens no library a program didn't come with, so a program there has every one linked in:
    // a static library, for the app's Xcode project to link (CLX-408).
    if ((opt.library || opt.cdylib || opt.plugin) && opt.target.os == Os::ios) {
        std::fprintf(stderr, "calx: iOS doesn't let a program open a library it didn't come with; build a static library with "
                             "`--staticlib` and link it into the app\n");
        return 2;
    }
    if ((opt.library || opt.staticlib || opt.cdylib || opt.plugin) && is_wasm(opt.target)) {
        const char* flag = opt.library ? "--lib" : opt.staticlib ? "--staticlib" : opt.cdylib ? "--cdylib" : "--plugin";
        std::fprintf(stderr, "calx: wasm32 builds a .wasm module directly; leave out `%s` and export functions with `@export_c`\n",
                     flag);
        return 2;
    }
    // Everything is linked into a program for armv7-linux, which can't open a library (CLX-936).
    if ((opt.library || opt.staticlib || opt.cdylib || opt.plugin) && is_armv7(opt.target)) {
        std::fprintf(stderr, "calx: only programs can be built for armv7-linux so far, not libraries or plugins\n");
        return 2;
    }
    // The wasm32 runtime has no fuel counter, stack floor or std.plugin calls to stop a run with.
    if (opt.fuel && is_wasm(opt.target)) {
        std::fprintf(stderr, "calx: --fuel can't build for wasm32, whose runtime has no std.plugin calls to stop; leave out "
                             "--fuel, and limit the module's time from its host\n");
        return 2;
    }
    // A plugin always counts its ticks, so a host's std.plugin budget stops it as it would the
    // host's own code once the host binds it (CLX-623). `--fuel` with `--plugin` says it again.
    if (opt.plugin) opt.fuel = true;
    // An XCFramework holds a static library for each kind of iOS, built here in turn, so it names
    // its own targets, and takes Xcode, so a Mac (CLX-408).
    if (opt.xcframework) {
        const char* why = opt.command != "build" && opt.command != "check" ? "is built with `calx build --xcframework`"
                          : opt.target_given                               ? "is for an iPhone and the simulator both, so it takes no --target"
                          : kHost.os != Os::macos                         ? "is made with Xcode, so it's built on a Mac"
                                                                          : nullptr;
        if (why) {
            std::fprintf(stderr, "calx: an XCFramework %s\n", why);
            return 2;
        }
    }

    auto t0 = std::chrono::steady_clock::now();
    // CLX-242: a build whose record finds every file it read as it was goes straight to the
    // program it made, which is still in the cache, without reading or checking anything.
    std::int64_t started = stamp_now();
    std::string record;
    // Nothing's checked out around code given on the command line or by an editor (CLX-847). A sealed
    // build doesn't ask, as a repository's own settings can name programs for git to run (CLX-968).
    std::string main_file = opt.command == "eval" || ours || opt.stdin_text || opt.sealing.on ? std::string() : opt.input;
    if ((opt.command == "run" || opt.command == "build" || opt.command == "test" || opt.command == "check") &&
        !opt.stdin_text && !opt.xcframework && (!opt.json || opt.command == "check" || opt.command == "test") && !opt.plans_tests()) {
        record = record_for(opt);
        BuildRecord found;
        if (!record.empty() && load_record(record, found) &&
            (found.checkout.empty() || found.checkout == checkout_of(main_file))) {
            if (opt.command == "check") {
                double check_ms = ms(t0);
                if (opt.timings) std::fprintf(stderr, "check: %.1f ms (cached)\n", check_ms);
                if (!opt.json && term::err().color) {
                    const term::Caps& c = term::err();
                    std::fprintf(stderr, "%s No errors in %s %s\n", term::tick(c).c_str(), term::accent(c, opt.input).c_str(),
                                 term::dim(c, term::duration(check_ms / 1000.0)).c_str());
                }
                return 0;
            }
            if (opt.timings) std::fprintf(stderr, "nothing changed: reused the cached program (%.1f ms)\n", ms(t0));
            opt.library_folders = found.library_folders;
            return finish(opt, ours, found.exe, found.tests, t0, true);
        }
    }
    bool color = term::err().color;
    // In a terminal, a status line while a build takes a while; build_program says which step
    // it's on.
    std::optional<term::Status> building;
    if (!opt.json && (opt.command == "run" || opt.command == "build" || opt.command == "test")) {
        building.emplace("Building " + opt.input);
    }
    auto front = std::make_unique<Front>();
    bool incr_eligible = !ours && !opt.xcframework && !opt.plugin && !opt.effective_safe_only() && !is_wasm(opt.target) &&
                         (opt.command == "check" || opt.command == "build" || opt.command == "run" || opt.command == "test");
    // Which tests a change matters to takes the whole program.
    if (opt.plans_tests()) incr_eligible = false;
    std::string incr_path = incr_eligible ? incr_manifest_for(opt) : std::string();
    IncrManifest incr_manifest;
    IncrPlan incr_plan;
    IncrementalEmit incr_emit;
    std::vector<Module*> inc_modules;
    std::vector<CFile> files;
    double emit_ms = 0;
    bool used_incr = false;
    std::string stdin_buf;
    bool stdin_loaded = false;
    auto read_stdin_once = [&]() -> const std::string& {
        if (!stdin_loaded) {
#ifdef _WIN32
            _setmode(_fileno(stdin), _O_BINARY);
#endif
            stdin_buf.assign((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
            stdin_loaded = true;
        }
        return stdin_buf;
    };

    if (incr_eligible && !incr_path.empty()) {
        bool detail = opt.timings && std::getenv("CALX_TIMINGS_DETAIL") != nullptr;
        auto ti0 = std::chrono::steady_clock::now();
        if (load_incr_manifest(incr_path, incr_manifest)) {
            const std::string* s_text = opt.stdin_text ? &read_stdin_once() : nullptr;
            incr_plan = plan_incremental(incr_manifest, opt.command == "check",
                                         opt.stdin_text ? &opt.input : nullptr, s_text);
            double plan_ms = ms(ti0);
            if (incr_plan.valid) {
                auto ti1 = std::chrono::steady_clock::now();
                bool loaded = load_incremental_modules(incr_manifest, incr_plan, front->pc, front->sources,
                                                       inc_modules, front->incr_check,
                                                       opt.command == "check" ? nullptr : &incr_emit);
                double load_ms = ms(ti1);
                if (loaded) {
                    auto ti2 = std::chrono::steady_clock::now();
                    if (!front->diags.has_errors()) {
                        CheckOptions co = check_options_for(opt, nullptr);
                        check_program(CheckContext{front->sources, front->names, front->arena, front->diags, front->types},
                                      inc_modules, front->program, co, &front->incr_check);
                    }
                    double chk_ms = ms(ti2);
                    bool sig_flipped = opt.command != "check" && !front->diags.has_errors() &&
                                       ((!front->program.c_exports.empty()) != incr_manifest.had_c_exports ||
                                        exports_sig_hash(front->program) != incr_manifest.exports_sig_hash);
                    // The C is made here, as only that finds a call to a function a cached object has
                    // `static`, which takes a full build to link.
                    bool emits = opt.command != "check" && !front->diags.has_errors() && !sig_flipped;
                    if (emits) {
                        auto ti3 = std::chrono::steady_clock::now();
                        files = emit_c(front->program, front->sources, front->names, emit_options_for(opt), &incr_emit);
                        emit_ms = ms(ti3);
                    }
                    if (sig_flipped || !incr_emit.out_needs_full.empty()) {
                        if (detail && !sig_flipped) {
                            std::fprintf(stderr, "  [incr] fallback: a cached object has its own %s\n", incr_emit.out_needs_full.c_str());
                        }
                        front = std::make_unique<Front>();
                        incr_emit = IncrementalEmit{};
                        inc_modules.clear();
                        emit_ms = 0;
                    } else {
                        used_incr = true;
                        if (detail) {
                            std::fprintf(stderr, "  [incr] plan: %.1f ms, load: %.1f ms, check: %.1f ms (%zu dirty, %zu partial / %zu mods)\n",
                                         plan_ms, load_ms, chk_ms, incr_plan.dirty_indices.size(), incr_plan.partial.size(),
                                         incr_manifest.modules.size());
                        }
                    }
                } else {
                    if (detail) std::fprintf(stderr, "  [incr] fallback: load_incremental_modules failed\n");
                    front = std::make_unique<Front>();
                    incr_emit = IncrementalEmit{};
                    inc_modules.clear();
                }
            } else if (detail && !incr_plan.fallback_reason.empty()) {
                std::fprintf(stderr, "  [incr] fallback (%.1f ms): %s\n", plan_ms, incr_plan.fallback_reason.c_str());
            }
        }
    }

    if (!used_incr) {
        if (opt.command == "eval") {
            // The code's last statement is printed if it has a value. If the program that prints it
            // doesn't compile, the code as it is may: its last statement is a call that returns
            // nothing, or an assignment.
            EvalCode code = eval_code(opt.input, front->home);
            front->check(front->sources.add("eval", eval_program(code, true)), opt, color);
            if (!front->ok() && code.printable) {
                auto plain = std::make_unique<Front>();
                plain->check(plain->sources.add("eval", eval_program(code, false)), opt, color);
                if (plain->ok()) front = std::move(plain);
            }
        } else if (ours) {
            front->check(front->sources.add(opt.command, opt.command == "serve" ? kServeProgram : kReplayProgram), opt, color);
        } else {
            std::uint32_t file;
            if (opt.stdin_text) {
                // An editor's unsaved text, checked as if it were the file.
                file = front->sources.add(opt.input, read_stdin_once());
            } else {
                file = front->sources.load(opt.input);
            }
            if (file == 0) {
                std::fprintf(stderr, "calx: can't read %s\n", opt.input.c_str());
                return 1;
            }
            front->check(file, opt, color, true, !incr_path.empty() && !opt.stdin_text);
        }
    }
    Sources& sources = front->sources;
    Diagnostics& diags = front->diags;
    Names& names = front->names;
    Program& program = front->program;
    bool expanded = front->expanded;
    std::vector<Expansion>& shown = front->shown;
    if (opt.json) {
        diags.print_json(stdout);
        std::fflush(stdout);
        if (diags.has_errors() || !expanded) return 1;
    }
    if (!diags.all().empty() || !expanded) building.reset();  // off the screen before they're printed
    if (diags.has_errors()) {
        diags.print(stderr, color);
        std::size_t n = diags.error_count();
        std::string count = std::to_string(n) + (n == 1 ? " error" : " errors");
        if (color) count = term::cross(term::err()) + " " + term::bad(term::err(), term::bold(term::err(), count));
        std::fprintf(stderr, "%s\n", count.c_str());
        return 1;
    }
    if (!expanded) return 1;
    if (!opt.json) diags.print(stderr, color);
    if (opt.command == "expand") {
        if (shown.empty()) std::printf("// %s uses no attributes that generate code\n", opt.input.c_str());
        for (std::size_t i = 0; i < shown.size(); i++) {
            std::printf("%s// %s, in %s\n%s", i ? "\n" : "", shown[i].what.c_str(), shown[i].path.c_str(),
                        shown[i].code.c_str());
        }
        return 0;
    }
    if (opt.command == "effects") {
        std::string list = opt.contracts ? list_contracts(program, sources, names, emit_options_for(opt), opt.json)
                                         : list_effects(program, sources, names, emit_options_for(opt), opt.json);
        std::fwrite(list.data(), 1, list.size(), stdout);
        return 0;
    }
    double front_ms = ms(t0) - emit_ms;
    std::vector<std::string> tests;
    for (const Item* t : program.tests) tests.emplace_back(names.text(t->name));
    if (opt.command == "test" && tests.empty()) {
        std::fprintf(stderr, "calx: %s has no tests; a test is a function marked `@test`\n", opt.input.c_str());
        return 1;
    }
    if (opt.command == "check") {
        if (used_incr) {
            if (!opt.stdin_text && diags.all().empty() && !incr_path.empty()) {
                bool stubs_changed = false;
                if (update_incr_manifest(incr_manifest, incr_plan, program, sources, names, inc_modules, started,
                                         front->incr_check, nullptr, nullptr, nullptr, os_name(opt.target.os),
                                         stubs_changed)) {
                    save_incr_manifest(incr_path, incr_manifest, stubs_changed);
                }
                if (!record.empty()) {
                    BuildRecord made;
                    made.check_only = true;
                    for (const IncrModule& im : incr_manifest.modules) made.files.push_back(im.abs_path);
                    for (const IncrWatchedFile& wf : incr_manifest.watched_files) made.files.push_back(wf.path);
                    for (const IncrWatchedFile& wd : incr_manifest.watched_folders) made.folders.push_back(wd.path);
                    made.missing = incr_manifest.missing_files;
                    if (!incr_manifest.expand_answer.empty()) made.cache_files.push_back(incr_manifest.expand_answer);
                    for (std::vector<std::string>* v : {&made.files, &made.folders}) {
                        std::sort(v->begin(), v->end());
                        v->erase(std::unique(v->begin(), v->end()), v->end());
                    }
                    save_record(record, made, started);
                }
            }
        } else if (!record.empty() && !front->expand_printed && (!sources.any_generated() || !front->expand_answer.empty()) &&
                   diags.all().empty()) {
            BuildRecord made;
            made.check_only = true;
            std::vector<std::string> watched;
            std::unordered_set<std::string> mod_paths;
            for (const Module* m : program.modules) {
                if (!m->builtin && m->file > 0) mod_paths.insert(absolute_path(sources.file(m->file).path));
            }
            for (const std::string& f : sources.loaded()) {
                std::string ap = absolute_path(f);
                made.files.push_back(ap);
                if (!mod_paths.count(ap)) watched.push_back(std::move(ap));
            }
            for (const std::string& d : front->loader->folders()) made.folders.push_back(absolute_path(d));
            const PackageSet& packages = front->loader->packages();
            for (const std::string& f : packages.missing) made.missing.push_back(absolute_path(f));
            for (const std::string& f : packages.written) made.files.push_back(absolute_path(f));
            if (packages.any() && !file_exists(packages.lock)) made.missing.push_back(absolute_path(packages.lock));
            for (const std::string& f : packages.written) watched.push_back(absolute_path(f));
            for (const Module* m : program.modules) {
                for (const Item* c : m->items) {
                    if (!c->embed_file.empty()) {
                        std::string ap = absolute_path(std::string(c->embed_file));
                        made.files.push_back(ap);
                        watched.push_back(std::move(ap));
                    }
                }
            }
            if (!front->expand_answer.empty()) made.cache_files.push_back(absolute_path(front->expand_answer));
            for (std::vector<std::string>* v : {&made.files, &made.folders, &watched}) {
                std::sort(v->begin(), v->end());
                v->erase(std::unique(v->begin(), v->end()), v->end());
            }
            save_record(record, made, started);
            if (!incr_path.empty() && !opt.stdin_text) {
                std::size_t user_mods = 0, real_mods = 0;
                bool any_large = false;
                for (const Module* m : program.modules) {
                    if (m->builtin) continue;
                    real_mods++;
                    bool is_std = !m->name.parts.empty() && names.text(m->name.parts[0]) == "std";
                    if (!is_std) {
                        user_mods++;
                        if (m->file > 0 && sources.file(m->file).text.size() > kLargeModuleBytes) any_large = true;
                    }
                }
                if (user_mods >= 2 || any_large || real_mods >= 32) {
                    IncrManifest built_m = build_incr_manifest(
                        program, sources, names, true, started,
                        front->expand_answer.empty() ? std::string() : absolute_path(front->expand_answer),
                        front->attr_closure_mods, front->generated_by_mod,
                        watched, made.folders, made.missing, {}, front->incr_check,
                        nullptr, nullptr, nullptr, os_name(opt.target.os));
                    save_incr_manifest(incr_path, built_m);
                }
            }
        }
        if (opt.timings) std::fprintf(stderr, "check: %.1f ms\n", front_ms);
        // In a terminal, a word that it's fine; nothing otherwise, as before.
        if (color && !opt.json) {
            const term::Caps& c = term::err();
            std::fprintf(stderr, "%s No errors in %s %s\n", term::tick(c).c_str(), term::accent(c, opt.input).c_str(),
                         term::dim(c, term::duration(front_ms / 1000.0)).c_str());
        }
        return 0;
    }

    if (opt.command == "eval" && !opt.verbose && opt.libraries.empty() && opt.library_folders.empty()) {
        int eval_status = 0;
        if (try_fast_eval(program, sources, names, eval_status)) {
            if (opt.timings) std::fprintf(stderr, "front end: %.1f ms, fast eval: %.1f ms\n", front_ms, ms(t0) - front_ms);
            (void)front.release();
            return eval_status;
        }
    }

    // What a Windows program says it is, in its version resource (CLX-414), and what a `--plugin`
    // stamps into `calx_plugin_info` (CLX-620): its package's name and version from calx.toml, or
    // else its file's name.
    ProgramInfo info;
    if (!used_incr && front->loader && front->loader->packages().any()) {
        const Package& p = front->loader->packages().packages[0];
        info = {p.name, p.version, p.description, p.company, p.copyright};
    } else if (used_incr && !incr_manifest.info.name.empty()) {
        info = incr_manifest.info;
    } else {
        info.name = opt.is_clib() ? clib_stem(opt) : std::filesystem::path(opt.input).stem().string();
    }

    if (!used_incr) {
        auto t1 = std::chrono::steady_clock::now();
        EmitOptions eo = emit_options_for(opt);
        eo.plugin_name = info.name;
        eo.plugin_version = info.version;
        bool track_emit = !incr_path.empty() && !opt.stdin_text && !front->expand_printed && diags.all().empty();
        files = emit_c(program, sources, names, eo, track_emit ? &incr_emit : nullptr);
        emit_ms = ms(t1);
    }
    if (opt.command == "emit-c") {
        // One module's C goes to the output as it is. With several, each starts with a line
        // naming its file, or `-o` names a folder to write them in.
        if (opt.output.empty()) {
            for (const CFile& f : files) {
                if (files.size() > 1) std::printf("// ---- %s\n", f.name.c_str());
                std::fwrite(f.text.data(), 1, f.text.size(), stdout);
            }
        } else if (files.size() == 1) {
            std::error_code ec;
            std::filesystem::path parent = std::filesystem::path(opt.output).parent_path();
            if (!parent.empty()) std::filesystem::create_directories(long_path(parent.string()), ec);
            if (!write_file_atomic(opt.output, files[0].text)) {
                std::fprintf(stderr, "calx: can't write %s\n", opt.output.c_str());
                return 1;
            }
        } else {
            std::error_code ec;
            std::filesystem::create_directories(long_path(opt.output), ec);
            for (const CFile& f : files) {
                std::string path = (std::filesystem::path(opt.output) / f.name).string();
                if (!write_file_atomic(path, f.text)) {
                    std::fprintf(stderr, "calx: can't write %s\n", path.c_str());
                    return 1;
                }
            }
        }
        return 0;
    }

    Toolchain tc;
    tc.target = opt.target;
    std::string error;
    if (!find_toolchain(tc, error)) {
        std::fprintf(stderr, "calx: %s\n", error.c_str());
        return 1;
    }
    if (opt.command == "analyze") {
        AnalyzeOptions ao;
        ao.input = opt.input;
        ao.cpu = march;
        ao.json = opt.json;
        ao.all = opt.all;
        if (front->loader) {
            const std::vector<Package>& packages = front->loader->packages().packages;
            if (!packages.empty()) ao.own = packages[0].dir;
            for (std::size_t i = 1; i < packages.size(); i++) ao.others.push_back(packages[i].dir);
        }
        return analyze(program, sources, names, files, tc, ao);
    }
    std::vector<std::string> c_sources;
    for (CFile& f : files) c_sources.push_back(std::move(f.text));
    // CLX-334, CLX-390, CLX-620: a C-ABI library's C header, kept beside it in the cache, which
    // `finish` puts beside the library, as a build found unchanged does too.
    CHeaderKind header_kind = opt.plugin ? CHeaderKind::plugin : opt.cdylib ? CHeaderKind::cdylib : CHeaderKind::staticlib;
    std::string header = opt.is_clib() ? c_header(program, names, clib_stem(opt), header_kind) : std::string();
    // What the build read, for its record: each source file, each folder an import looked
    // through, each file a constant embeds, and any cached attribute expansion answer.
    BuildRecord made;
    std::vector<std::string> watched_non_mod;
    if (used_incr) {
        if (!record.empty() && diags.all().empty()) {
            for (const IncrModule& im : incr_manifest.modules) made.files.push_back(im.abs_path);
            for (const IncrWatchedFile& wf : incr_manifest.watched_files) made.files.push_back(wf.path);
            for (const IncrWatchedFile& wd : incr_manifest.watched_folders) made.folders.push_back(wd.path);
            made.missing = incr_manifest.missing_files;
            if (!incr_manifest.expand_answer.empty()) made.cache_files.push_back(incr_manifest.expand_answer);
            made.tests = tests;
        } else {
            record.clear();
        }
    } else if (!record.empty() && !front->expand_printed && (!sources.any_generated() || !front->expand_answer.empty()) &&
               diags.all().empty()) {
        std::unordered_set<std::string> mod_paths;
        for (const Module* m : program.modules) {
            if (!m->builtin && m->file > 0) mod_paths.insert(absolute_path(sources.file(m->file).path));
        }
        for (const std::string& f : sources.loaded()) {
            std::string ap = absolute_path(f);
            made.files.push_back(ap);
            if (!mod_paths.count(ap)) watched_non_mod.push_back(std::move(ap));
        }
        for (const std::string& d : front->loader->folders()) made.folders.push_back(absolute_path(d));
        // Each place a calx.toml was looked for and wasn't, since one added there would be the
        // program's, and calx.lock if this build wrote it (CLX-370).
        const PackageSet& packages = front->loader->packages();
        for (const std::string& f : packages.missing) made.missing.push_back(absolute_path(f));
        for (const std::string& f : packages.written) {
            std::string ap = absolute_path(f);
            made.files.push_back(ap);
            watched_non_mod.push_back(std::move(ap));
        }
        if (packages.any() && !file_exists(packages.lock)) made.missing.push_back(absolute_path(packages.lock));
        // Every constant's, used or not, since the checker checks each one's size.
        for (const Module* m : program.modules) {
            for (const Item* c : m->items) {
                if (!c->embed_file.empty()) {
                    std::string ap = absolute_path(std::string(c->embed_file));
                    made.files.push_back(ap);
                    watched_non_mod.push_back(std::move(ap));
                }
            }
        }
        if (!front->expand_answer.empty()) made.cache_files.push_back(absolute_path(front->expand_answer));
        made.tests = tests;
    } else {
        record.clear();
    }
    // CLX-331: the C libraries the program links, from its `@link`s and `-l`, and where `-L` says
    // to look for them.
    Linking linking, from_packages;
    {
        LinkedLibraries named = linked_libraries(program, os_name(opt.target.os));
        linking.libraries = std::move(named.libraries);
        linking.frameworks = std::move(named.frameworks);
        if (used_incr) {
            for (const std::string& l : incr_plan.clean_linked_libs) {
                if (std::find(linking.libraries.begin(), linking.libraries.end(), l) == linking.libraries.end()) {
                    linking.libraries.push_back(l);
                }
            }
            for (const std::string& fw : incr_plan.clean_linked_frameworks) {
                if (std::find(linking.frameworks.begin(), linking.frameworks.end(), fw) == linking.frameworks.end()) {
                    linking.frameworks.push_back(fw);
                }
            }
        }
        for (const std::string& l : opt.libraries) {
            if (std::find(linking.libraries.begin(), linking.libraries.end(), l) == linking.libraries.end()) {
                linking.libraries.push_back(l);
            }
        }
        linking.folders = used_incr ? incr_manifest.library_folders : opt.library_folders;
        // CLX-371: and the C, C++ and libraries the packages' calx.toml files list under [c].
        if (used_incr) {
            from_packages = incr_manifest.packages;
            from_packages.headers = package_headers(from_packages);
        } else if (front->loader) {
            std::string why;
            if (!package_linking(front->loader->packages(), opt.target.os, from_packages, why)) {
                building.reset();
                std::fprintf(stderr, "calx: %s\n", why.c_str());
                return 1;
            }
        }
        auto add_new = [](std::vector<std::string>& to, const std::vector<std::string>& from) {
            for (const std::string& s : from) {
                if (std::find(to.begin(), to.end(), s) == to.end()) to.push_back(s);
            }
        };
        add_new(linking.libraries, from_packages.libraries);
        add_new(linking.frameworks, from_packages.frameworks);
        add_new(linking.folders, from_packages.folders);
        linking.sources = from_packages.sources;
        linking.headers = from_packages.headers;
        linking.link_options = from_packages.link_options;
        opt.library_folders = linking.folders;
        made.library_folders = linking.folders;
    }
    Selection selection;
    if (opt.command == "test" && opt.plans_tests()) {
        int status = 0;
        std::vector<std::size_t> chosen = pick_tests(tests, opt, status);
        if (chosen.empty()) return status;
        std::string trouble;
        auto kept = std::make_unique<TestRecord>(test_record_path(opt), trouble);
        if (opt.test_no_cache) {
            kept->tests.clear();
            trouble.clear();
        }
        if (!trouble.empty()) std::fprintf(stderr, "calx: %s\n", trouble.c_str());
        selection.plans = plan_tests(program, sources, names, emit_options_for(opt), test_setup(opt, tc), foreign_code(opt.target, linking),
                                     !opt.test_no_cache, *kept);
        // A `random` seed is another one each time, so nothing that passed says it would again.
        if (opt.test_seed == "random") {
            for (TestPlan& p : selection.plans) p = TestPlan{true, "the seed is another each time", ""};
        }
        // It's built with nothing to run too, since clang and the linker can still refuse it.
        if (!opt.test_no_cache) selection.record = std::move(kept);
    }
    // CLX-408: an XCFramework is a static library for an iPhone and one for the simulator, each
    // built as `--target` would build it, from the same C, put together with the header.
    if (opt.xcframework) {
        const Target kinds[2] = {{Os::ios, Arch::aarch64, false}, {Os::ios, Arch::aarch64, true}};
        std::string built[2];
        bool reused = true;
        for (int i = 0; i < 2; i++) {
            std::string why, level = opt.cpu.empty() ? "" : cpu_flag(kinds[i], opt.cpu, why);
            if (!why.empty()) {
                building.reset();
                std::fprintf(stderr, "calx: %s%s\n", why.c_str(), opt.cpu_given ? "" : " (from CALX_CPU)");
                return 2;
            }
            Toolchain t;
            t.target = kinds[i];
            if (!find_toolchain(t, error)) {
                building.reset();
                std::fprintf(stderr, "calx: %s\n", error.c_str());
                return 1;
            }
            BuildResult r = build_program(t, c_sources, opt.mode, BuildKind::staticlib, opt.verbose, level, {}, linking, {}, "", {},
                                          BuiltFrom{CALX_VERSION, CALX_COMMIT, main_file});
            if (!r.ok) return 1;
            built[i] = r.exe;
            reused = reused && r.reused;
        }
        std::string out = opt.output.empty() ? std::filesystem::path(opt.input).stem().string() + ".xcframework" : opt.output;
        term::step("Making the XCFramework");
        bool made = make_xcframework(tc, built[0], built[1], header, clib_stem(opt), out, opt.verbose);
        building.reset();
        if (!made) return 1;
        const term::Caps& c = term::err();
        if (c.color) {
            std::string what = std::string(opt.mode == BuildMode::release ? "release" : "debug") +
                               " static libraries for aarch64-ios and aarch64-ios-sim, with " + clib_stem(opt) + ".h";
            std::fprintf(stderr, "%s Built %s  %s\n", term::tick(c).c_str(), term::accent(c, out).c_str(),
                         term::dim(c, what + " \xC2\xB7 " + (reused ? "unchanged, " : "in ") + term::duration(ms(t0) / 1000.0)).c_str());
        }
        return 0;
    }
    BuildKind kind = opt.library     ? BuildKind::library
                     : opt.staticlib ? BuildKind::staticlib
                     : opt.cdylib    ? BuildKind::cdylib
                     : opt.plugin    ? BuildKind::plugin
                                     : BuildKind::program;
    std::string soname = (opt.cdylib || opt.plugin) ? std::filesystem::path(build_output_path(opt)).filename().string() : std::string();
    // What the record and the incremental manifest take from the checked program, once the build
    // knows its objects. They're saved only when it has succeeded.
    bool save_manifest = false, write_stubs = true;
    auto keep_for_cache = [&](const BuildResult& b) {
        if (!record.empty()) {
            // And the runtime's files and the toolchain, which the cache's keys hold.
            for (const std::string& f : b.inputs) {
                std::string ap = absolute_path(f);
                made.files.push_back(ap);
                watched_non_mod.push_back(std::move(ap));
            }
            std::string clang_abs = absolute_path(tc.clang);
            made.files.push_back(clang_abs);
            watched_non_mod.push_back(clang_abs);
            if (!tc.lld_path.empty() && tc.lld_path == tc.lld_beside) {
                std::string lld_abs = absolute_path(tc.lld_beside);
                made.files.push_back(lld_abs);
                watched_non_mod.push_back(lld_abs);
            } else {
                made.missing.push_back(absolute_path(tc.lld_beside));
                if (!tc.lld_path.empty()) {
                    std::string lld_abs = absolute_path(tc.lld_path);
                    made.files.push_back(lld_abs);
                    watched_non_mod.push_back(lld_abs);
                }
            }
            for (std::vector<std::string>* v : {&made.files, &made.folders, &watched_non_mod}) {
                std::sort(v->begin(), v->end());
                v->erase(std::unique(v->begin(), v->end()), v->end());
            }
        }
        if (!incr_path.empty() && !opt.stdin_text && diags.all().empty() && !front->expand_printed &&
            !from_packages.pkg_config) {
            if (used_incr) {
                save_manifest = update_incr_manifest(incr_manifest, incr_plan, program, sources, names, inc_modules,
                                                     started, front->incr_check, &incr_emit, &files, &b,
                                                     os_name(opt.target.os), write_stubs);
            } else if (!record.empty()) {
                std::size_t user_mods = 0, real_mods = 0;
                bool any_large = false;
                for (const Module* m : program.modules) {
                    if (m->builtin) continue;
                    real_mods++;
                    bool is_std = !m->name.parts.empty() && names.text(m->name.parts[0]) == "std";
                    if (!is_std) {
                        user_mods++;
                        if (m->file > 0 && sources.file(m->file).text.size() > kLargeModuleBytes) any_large = true;
                    }
                }
                if (user_mods >= 2 || any_large || real_mods >= 32) {
                    incr_manifest = build_incr_manifest(
                        program, sources, names, false, started,
                        front->expand_answer.empty() ? std::string() : absolute_path(front->expand_answer),
                        front->attr_closure_mods, front->generated_by_mod,
                        watched_non_mod, made.folders, made.missing, made.library_folders,
                        front->incr_check, &incr_emit, &files, &b, os_name(opt.target.os));
                    incr_manifest.packages = std::move(from_packages);
                    if (front->loader && front->loader->packages().any()) incr_manifest.info = info;
                    save_manifest = true;
                }
            }
        }
    };
    // The checked program isn't needed past that, and a large one takes gigabytes, so it's freed
    // before clang and the linker run rather than held beside them.
    auto before_compile = [&](const BuildResult& b) {
        keep_for_cache(b);
        front.reset();
        release_free_memory();
    };
    BuildResult b = build_program(tc, c_sources, opt.mode, kind, opt.verbose, march, info, linking,
                                  used_incr ? incr_plan.prebuilt_units : std::vector<PrebuiltUnit>{}, soname, before_compile,
                                  BuiltFrom{CALX_VERSION, CALX_COMMIT, main_file});
    building.reset();
    if (!b.ok) return 1;
    if (front) keep_for_cache(b);
    if (opt.is_clib()) {
        if (!write_cache_file(b.exe + ".h", header)) {
            std::fprintf(stderr, "calx: can't write %s.h\n", b.exe.c_str());
            return 1;
        }
    }
    if (opt.timings) {
        std::fprintf(stderr, "front end: %.1f ms, emit: %.1f ms, clang: %.1f ms, link: %.1f ms%s\n", front_ms, emit_ms,
                     b.compile_ms, b.link_ms, b.reused ? " (reused the cached program)" : "");
    }
    if (!record.empty() && !b.stale_profile) {
        made.exe = b.exe;
        made.checkout = b.checkout;
        save_record(record, made, started);
    }
    if (save_manifest) save_incr_manifest(incr_path, incr_manifest, write_stubs);
    // The program was in the cache, so nothing ran that needed the memory, and the checked program
    // is left for the system to free as the process ends: freeing its many small pieces one at a
    // time took a cached build of a program that uses std.regex half a millisecond (CLX-240).
    (void)front.release();
    return finish(opt, ours, b.exe, tests, t0, b.reused, opt.plans_tests() ? &selection : nullptr);
}
