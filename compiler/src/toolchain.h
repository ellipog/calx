// Building programs: finding clang, the object cache (D64), and running processes.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "target.h"
#include "winres.h"

namespace calx {

enum class BuildMode { debug, release };

// A program, a library a program opens while it runs (D123), a static library (CLX-334), a C-ABI
// shared library (CLX-390), or a standalone C-ABI plugin (CLX-620), each with its own runtime and
// `@export_c` exports.
enum class BuildKind { program, library, staticlib, cdylib, plugin };

struct Toolchain {
    // What it builds for: the host, or what `--target` named, which find_toolchain checks it can
    // build for and finds the SDK of (CLX-409).
    Target target = kHost;
    std::string clang;    // the clang executable
    bool lld = false;     // whether lld is next to it, or on PATH
    std::string lld_path;    // where, or ""
    std::string lld_beside;  // where it would be next to clang
    // For wasm32: wasm-ld (or lld invoked with `-flavor wasm`), found beside clang or on PATH.
    std::string wasm_ld;
    bool wasm_ld_is_lld = false;
    // On Windows, whether clang targets mingw-w64 and the UCRT, as the toolchain a release carries
    // does (llvm-mingw's layout), rather than Visual Studio's C runtime and the Windows SDK.
    bool mingw = false;
    // On macOS, dsymutil, which gathers a program's DWARF from its objects into a file beside it
    // for stack traces and debuggers, as the PDB is on Windows (CLX-278); "" where there's none.
    std::string dsymutil;
    // For macOS, the SDK: libSystem's headers and stubs, from Apple's Command Line Tools or Xcode,
    // passed as -isysroot, which LLVM's own clang needs and Apple's finds itself; "" if there's none.
    // For iOS, Xcode's SDK for an iPhone or the simulator, which xcrun names (CLX-408).
    std::string sdk;
    // For armv7-linux, the folder that has musl for it, passed as --sysroot, and in it compiler-rt's
    // library of what the processor has no instructions for (CLX-936).
    std::string sysroot;
    std::string builtins;
    // And whether it has libcurl, for std.http, as a static library (CLX-943).
    bool static_curl = false;
    std::string identity; // what changes when clang does: its path, size and modification time
    std::string home;     // the Calx installation: runtime/ and std/ are under it
    std::string cache;    // the object cache
};

// The compiler's own executable.
std::filesystem::path self_exe();

// The Calx home, which holds runtime/ and std/: CALX_HOME, or the installation the executable is
// in (the folder above its bin/), or the source tree the compiler was built from. Returns it
// empty, with the reason in `error`, if none has a runtime.
std::string find_home(std::string& error);

// Finds the Calx home (see find_home), clang (CALX_CC, or the toolchain the installation carries in
// toolchain/bin, or `clang` on PATH) and the cache (CALX_CACHE, or the platform's cache folder). On
// failure returns false and puts the reason in `error`.
bool find_toolchain(Toolchain& tc, std::string& error);

// The macOS SDK's folder: SDKROOT, or the one the Command Line Tools or Xcode installed, found
// without starting xcrun; "" if there's none.
std::string find_sdk();

// Xcode's iOS SDK, for an iPhone or with `simulator` the simulator, as `xcrun --sdk iphoneos
// --show-sdk-path` names it, which DEVELOPER_DIR and `xcode-select` choose between; "" with the
// reason in `error` if there's none (CLX-408).
std::string find_ios_sdk(bool simulator, std::string& error);

// Finds the C library a build for armv7-linux links: CALX_SYSROOT, or the folder
// `armv7-linux-musleabihf` in the installation's toolchain. Returns false, with the reason in
// `error`, if there's none or it lacks a file (CLX-936).
bool find_armv7_sysroot(Toolchain& tc, std::string& error);

// The program `name` (with `.exe` on Windows) in the first folder on PATH that has it, or "".
std::string which(const std::string& name);

// The cache folder: CALX_CACHE, or `%LOCALAPPDATA%\calx\cache` on Windows, and elsewhere
// `$XDG_CACHE_HOME/calx`, or else `~/.cache/calx` on Linux and `~/Library/Caches/calx` on macOS.
// On Windows, one of more than 100 characters is given in the `\\?\` form, so the paths under it
// can pass MAX_PATH.
std::string cache_dir();

// `path` to open, make or remove: on Windows, in the `\\?\` form if it's 248 characters or more,
// since Windows' file functions refuse longer paths otherwise. Messages show the path as given.
std::filesystem::path long_path(const std::string& path);

// Starts a program that runs on after this one ends, with no console, no inherited handles and
// its streams going nowhere. Returns whether it started.
bool start_detached(const std::vector<std::string>& argv);

// A 128-bit hash as 32 hex digits, for cache keys.
std::string hash_hex(const std::vector<std::string_view>& parts);

// Cache-key stamp for `CALX_PGO`: "generate" as-is, or a content hash of the profile file.
std::string pgo_cache_key(const std::string& pgo_env);

// Runs a program and waits for it. Returns its exit status, or -1 if it couldn't start. With
// `name`, the program sees that as its `argv[0]`, rather than its path.
// `started`, if given, is told once it has started, before it's waited for.
class RunPath;
int run_process(const std::vector<std::string>& argv, const std::string& name = "", RunPath* started = nullptr);

// Runs the program `calx run` stands for, as the last thing this process does, and returns its
// status, or -1 if it couldn't start: on macOS in this process's place, so it doesn't return if it
// started, and elsewhere as run_process, which ties the program's life to this process's, but
// waiting through the signals and console events that ask the program to stop, so it can handle
// them (CLX-445).
int run_last(const std::vector<std::string>& argv, const std::string& name, RunPath* started = nullptr);

// Why the last program this thread tried to start couldn't, when there's more to say than that it
// couldn't: on Windows, that an antivirus stopped it or took it from the cache, and what to do
// (CLX-414). "" otherwise.
std::string why_not_started();

// The status in place of a program's own when it couldn't be started. On Windows a crash's is
// negative too, as an access violation's 0xC0000005 is.
constexpr int kNotStarted = -1;

// How a program that didn't end with 0 ended, for a message: `exit status 3`, or on Windows
// `exit status 0xC0000005`.
std::string exit_text(int status);

// Sets a variable the programs calx starts see.
void set_environment(const char* name, const std::string& value);
void unset_environment(const char* name);

// Sets this process's environment for the program `calx run` starts next: CALX, this compiler's
// path, for a script that builds or checks with the compiler that ran it, as Python's
// `sys.executable`, and CALX_SCRIPT, the full path of `source`, which is `std.env.script()`. The
// program's runtime takes CALX_SCRIPT out of its own environment as it starts, so what that
// program starts doesn't inherit it; CALX it does.
void set_run_environment(const std::string& source);

// Runs a program with its standard output and error going to the file `output`.
int run_to_file(const std::vector<std::string>& argv, const std::string& output);

// Runs a test so, and ends it after `seconds`, with status 124 and `late` set, unless that's 0. On Windows
// it ends with this process too, and so does what it started.
// With `no_input` it has nothing to read.
int run_test_to_file(const std::vector<std::string>& argv, const std::string& output, unsigned seconds, bool& late,
                     bool no_input = false);

#ifndef _WIN32
// A timed test has its own group. On interruption the workers stop their groups before the
// main thread raises the signal again.
void begin_timed_tests();
bool timed_tests_interrupted();
void end_timed_tests();
#endif

// Runs a `calx test` so, for `--compare`, with nothing to read, as the first of its runs would read what's
// there and the others find nothing. On Windows it ends with this process, through a job. Elsewhere,
// between `begin_timed_tests` and `end_timed_tests`, it's passed the signal that interrupts this one, but
// it goes on if this one is killed with SIGKILL. It stays in this one's group, so that the terminal's
// signals reach its tests, and they may read the terminal. When only this one is signalled on macOS, a
// test without `--timeout` goes on, as it does when a plain `calx test` is.
int run_tests_to_file(const std::vector<std::string>& argv, const std::string& output);

// Runs a program with its standard input read from the file `input`, and its standard output and
// error written to the files `output` and `errors`. With `any_repository`, it's git, asked about the
// repository of the folder it's told, not the one this process was started for, as from a hook. With
// `seconds`, one that runs longer is stopped, and the status is `kOutOfTime`.
constexpr int kOutOfTime = -2;
int run_redirected(const std::vector<std::string>& argv, const std::string& input, const std::string& output,
                   const std::string& errors, bool any_repository = false, int seconds = 0);

// Runs several programs at once, at most one for each logical processor on the machine at a time,
// counting those every other calx runs this way, and waits for all of them. Returns the first
// nonzero status, or -1 if one couldn't start.
int run_parallel(const std::vector<std::vector<std::string>>& commands);

bool read_file(const std::string& path, std::string& out);
bool write_file_atomic(const std::string& path, const std::string& data);
// Puts `data` at `path` in the shared cache, where other builds may be reading or putting the same
// file at once: a file with the same bytes there already is kept, and one is never replaced while
// another build may have it open.
bool write_cache_file(const std::string& path, const std::string& data);
bool file_exists(const std::string& path);

// A name part no other build, in this process or another, uses at the same time, for the files a
// build writes in the shared cache.
std::string unique_stamp();

// What a program that asks `std.build_info` was built from (CLX-847), but for what the build finds
// itself: this compiler, and the program's main file, "" for code in no file.
struct BuiltFrom {
    std::string calx_version;
    std::string calx_commit;
    std::string main_file;
};

// What's checked out in the git repository `main_file` is in, on one line, with a tab between each:
// the commit, the branch, "" for neither, and whether tracked files have changes that aren't
// committed, as 1 or 0. Two tabs without a file, a repository or git.
std::string checkout_of(const std::string& main_file);

struct PrebuiltUnit {
    std::string obj_path;
    std::string content_hash;
    std::uint64_t rt_mask = 0;
};

struct BuildResult {
    bool ok = false;
    std::string exe;        // the linked program or library, in the cache
    bool reused = false;    // nothing was compiled or linked
    double compile_ms = 0;  // clang, including the runtime when it wasn't cached
    double link_ms = 0;
    std::vector<std::string> inputs;  // the runtime's files it read, whose text is in the keys
    std::vector<PrebuiltUnit> units;  // compiled units parallel to `c_sources` (for incremental cache)
    std::string checkout;  // `checkout_of` as the program has it, if it asks for `build_info`
    bool stale_profile = false;  // it said the profile doesn't fit, which each build says again
};

// CLX-331: the C libraries a build links besides the runtime's, from the program's `@link`s and
// `calx build -l`, the folders `-L` adds to where the linker looks for them, and the macOS
// frameworks it links.
// CLX-371: a C, C++ or Objective-C file a package's calx.toml lists, compiled with the build's
// clang and linked into the program, with its language as `-x` names it, and the options its
// package gives it: `-I`, `-D`, pkg-config's and its own.
struct ForeignSource {
    std::string path;  // absolute
    std::string language;
    std::vector<std::string> flags;
};

struct Linking {
    std::vector<std::string> libraries;   // `mpv` for `-lmpv`
    std::vector<std::string> frameworks;  // `Cocoa` for `-framework Cocoa`
    std::vector<std::string> folders;     // absolute
    // CLX-371: what packages compile, the headers in their own folders that it may include, which
    // the objects' keys hold, and the linker's options pkg-config gave.
    std::vector<ForeignSource> sources;
    std::vector<std::string> headers;
    std::vector<std::string> link_options;
    // Where `headers` were found, by `package_headers`: folders looked in by themselves, and those
    // looked in with the folders inside them.
    std::vector<std::string> source_folders, include_folders;
    bool pkg_config = false;  // some of it is what pkg-config said, which it can say otherwise later
    bool any() const { return !libraries.empty() || !frameworks.empty() || !link_options.empty(); }
};

// The files in `linking`'s folders the linker could take for its libraries, on `t`: `libmpv.so`,
// `libmpv.a`, `mpv.lib` and the like, which a build's keys and record hold, so a library built
// again links again.
std::vector<std::string> library_files(Target t, const Linking& linking);

// The libraries it names, and those of the C and C++ compilers, which the linker takes from a folder that
// has them without being asked for them.
std::vector<std::string> linked_libraries(const Linking& linking);

// CLX-331: puts `folders` first in where the system finds a program's shared libraries as it
// starts, for `calx run` and `calx test`: PATH on Windows, LD_LIBRARY_PATH on Linux, and
// DYLD_FALLBACK_LIBRARY_PATH on macOS, as `cargo run` does.
void add_library_folders(const std::vector<std::string>& folders);

// Compiles each of `c_sources`, one per module, and links them with the runtime. Each object is
// cached under a hash of its C text, so only files whose text changed are compiled again, in
// parallel (D64), at most one clang for each logical processor on the machine at a time
// (run_parallel, CLX-205), and an unchanged program is reused whole. A library has no runtime of
// its own: it takes the program's when the program opens it (D123). A release build counts on the
// processor `cpu` names, clang's flag for it, or on the default with "" (CLX-381). On Windows a
// program or library carries a version resource and a manifest made from `info` (CLX-414). A
// program or library links the C libraries `linking` names, and finds them beside itself as it
// starts, on every system, as Windows finds a DLL (CLX-331); a static library's host links them.
// When the program isn't in the cache, `before_compile` is called once before clang or the linker
// runs, with the result's `inputs`, `units` and `exe` filled in, so the caller can free what the
// rest of the build doesn't need.
BuildResult build_program(const Toolchain& tc, const std::vector<std::string>& c_sources, BuildMode mode, BuildKind kind,
                          bool verbose, const std::string& cpu = "", const ProgramInfo& info = {},
                          const Linking& linking = {}, const std::vector<PrebuiltUnit>& prebuilt = {},
                          const std::string& soname = "",
                          const std::function<void(const BuildResult&)>& before_compile = {},
                          const BuiltFrom& from = {});

// The command that compiles the C file `c` to the object `o` as a release build of a program does with
// ThinLTO off, for the processor `cpu` names, clang's flag for it, or the default with "": for
// `calx analyze`, which adds what makes clang say what its optimizer did.
std::vector<std::string> object_command(const Toolchain& tc, const std::string& cpu, const std::string& c, const std::string& o);

// A hash of the compiler's own bytes, as 32 hex digits, kept in the cache under its size and time
// so it's worked out once per build of the compiler.
std::string compiler_hash(const Toolchain& tc);

// How long the cache keeps what a build used, whatever its limits, since another build that's
// running side by side may need it still.
extern const std::chrono::minutes kCacheGrace;

// Keeps the most recently used entries of a cache folder, up to `keep` of them and `budget`
// bytes, and deletes the rest, but for anything used in the last kCacheGrace. An entry is every
// file whose name starts with the same 32-digit hash.
struct Trimmed {
    std::uintmax_t freed = 0;  // the bytes of the files it deleted
    std::uintmax_t left = 0;   // the bytes of those still there
};
Trimmed trim_cache(const std::string& dir, std::size_t keep, std::uintmax_t budget);

// Does so, at most every 30 seconds, for what `calx test --affected` keeps of each file's tests, and
// clears up after runs of `calx test` that were killed.
void trim_test_files(const std::string& cache);

// What a built library's file name ends with: `.dll`, `.so` or `.dylib`.
const char* library_suffix(Target t);

// CLX-334: what a static library's file name ends with, `.lib` on Windows and `.a` elsewhere, and
// the name `calx build --staticlib` gives one built from `stem`: `stem.lib`, or `libstem.a`.
const char* staticlib_suffix(Target t);
std::string staticlib_name(Target t, const std::string& stem);

// CLX-390: the default file name `calx build --cdylib` gives one built from `stem`: `stem.dll`,
// `libstem.dylib`, or `libstem.so`.
std::string cdylib_name(Target t, const std::string& stem);

// Puts `objects` in the static library `output`, with the first archiver it finds: on Windows
// llvm-lib or lld, beside clang or on PATH, or Visual Studio's lib.exe; on macOS libtool; and
// elsewhere llvm-ar beside clang, or ar. Says what's wrong and returns false if it can't.
bool archive_objects(const Toolchain& tc, const std::vector<std::string>& objects, const std::string& output, bool verbose);

// CLX-408: puts static libraries built for an iPhone and for the simulator, `device` and
// `simulator`, in the XCFramework `out`, which Xcode links as one for either, with `header`, named
// `stem.h`, and a module map that lets Swift import it as `stem`, both in a folder named for it so
// two XCFrameworks in one app don't clash. Made with `xcodebuild -create-xcframework`, in a folder
// of its own in the cache, and then put at `out` in place of the XCFramework there, if any. Says
// what's wrong and returns false if it can't.
bool make_xcframework(const Toolchain& tc, const std::string& device, const std::string& simulator, const std::string& header,
                      const std::string& stem, const std::string& out, bool verbose);

// Copies what `build_program` built to `out`, for `calx build`. On Windows its PDB goes beside it
// as `out.pdb`, so stack traces and debuggers still find it once the cache has let it go.
bool place_build(const std::string& built, const std::string& out, std::string& error);

// CLX-432: where `calx run`, `calx test` and `calx serve` start the program `built` in the cache.
// On Windows, one path for each script and kind of build: `NAME.exe` in a folder of the cache's
// `run` named for a hash of `key`, made a hard link to `built`, or a copy of it, when it holds
// another program. Windows Defender Firewall keeps its answer for each program's path, so a
// program that listens on every address is asked about once, not again each time it's built
// anew. A program still running from there is renamed aside first, as Windows can't replace it.
// The file is held from here until `started`, or the end, so no other build can put another
// program there in between. Where it can't be put there, and elsewhere, it's `built` itself.
class RunPath {
public:
    RunPath(const std::string& built, const std::vector<std::string_view>& key, const std::string& name);
    ~RunPath();
    RunPath(const RunPath&) = delete;
    RunPath& operator=(const RunPath&) = delete;

    const std::string& path() const { return path_; }
    // Lets the file go, once the program has started from it.
    void started();

private:
    std::string path_;
    void* held_ = nullptr;
};

}  // namespace calx
