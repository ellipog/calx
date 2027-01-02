#include "toolchain.h"
#include "jobs.h"
#include "record.h"
#include "target.h"
#include "term.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace calx {

namespace {

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// How many ThinLTO jobs a release link runs: `CALX_LTO_JOBS`, or else `CALX_JOBS`, and otherwise
// `all`, one for each logical processor lld may use (CLX-496).
std::string lto_jobs() {
    std::size_t n = jobs_in("CALX_LTO_JOBS");
    if (n == 0 && jobs_in("CALX_JOBS") > 0) n = job_count();
    return n > 0 ? std::to_string(n) : "all";
}

#ifdef _WIN32
constexpr char kPathSep = ';';
#else
constexpr char kPathSep = ':';
#endif
// The host's, for the programs calx itself starts, such as clang.
constexpr const char* kExe = exe_suffix(kHost.os);
// What clang builds for with mingw-w64's headers and libraries and the UCRT (CLX-110).
[[maybe_unused]] constexpr const char* kMingwTarget = mingw_target_flag(kHost.arch);

}  // namespace

// A name part no other build, in this process or another, uses at the same time: for the
// temporary files a build writes into the shared cache before renaming them.
std::string unique_stamp() {
    static std::atomic<unsigned long long> count{0};
#ifdef _WIN32
    unsigned long long pid = GetCurrentProcessId();
#else
    unsigned long long pid = static_cast<unsigned long long>(getpid());
#endif
    return std::to_string(pid) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
           "-" + std::to_string(count++);
}

namespace {

// Whether `p` is a file, or a link to one, asked with one call. std::filesystem opens the file
// on Windows to ask, which took every build a millisecond to search PATH for clang (CLX-240).
bool plain_file(const fs::path& p) {
#ifdef _WIN32
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

// Makes the folder `p` and those it's in, unless it's there, which is asked with one call where
// making them asks the system for each folder on the way (CLX-240).
void make_dirs(const fs::path& p) {
#ifdef _WIN32
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return;
#else
    struct stat st;
    if (::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return;
#endif
    std::error_code ec;
    fs::create_directories(p, ec);
}

std::string find_on_path(const std::string& name) {
    std::string path = env("PATH");
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t end = path.find(kPathSep, start);
        if (end == std::string::npos) end = path.size();
        if (end > start) {
            fs::path candidate = fs::path(path.substr(start, end - start)) / (name + kExe);
            if (plain_file(candidate)) return candidate.string();
        }
        start = end + 1;
    }
    return {};
}

double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// Whether the environment's `NAME=value` says which repository git works in. Git sets these for a
// hook and for what `git rebase --exec` runs, and a git started there takes them over the folder
// it's told to look in (CLX-847). They're those of `git rev-parse --local-env-vars` that aren't
// settings, which may be what lets it read the repository at all.
bool names_repository(std::string_view var) {
    static constexpr std::string_view kNames[] = {
        "GIT_DIR=", "GIT_WORK_TREE=", "GIT_IMPLICIT_WORK_TREE=", "GIT_INDEX_FILE=", "GIT_COMMON_DIR=", "GIT_OBJECT_DIRECTORY=",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES=", "GIT_PREFIX=", "GIT_SHALLOW_FILE=", "GIT_GRAFT_FILE="};
    for (std::string_view name : kNames) {
        if (var.substr(0, name.size()) == name) return true;
    }
    return false;
}

#ifdef _WIN32
// Quotes one argument the way CommandLineToArgvW and the C runtime read it back.
std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            backslashes++;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out += c;
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            out += c;
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, L'\\');
    out += L'"';
    return out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// `path` in the form Windows' file functions take at any length, as clang and lld do too: absolute,
// with backslashes, `.` and `..` taken out, after `\\?\`, or `\\?\UNC\` for a share. That form
// turns off the rest of Windows' path handling, which is why it's made normal first (CLX-209).
std::string verbatim(const std::string& path) {
    if (path.rfind("\\\\?\\", 0) == 0) return path;
    std::error_code ec;
    fs::path p(widen(path));
    if (!p.is_absolute()) {
        fs::path cwd = fs::current_path(ec);
        if (ec) return path;
        p = cwd / p;
    }
    std::wstring s = p.lexically_normal().make_preferred().wstring();
    if (s.rfind(L"\\\\", 0) == 0) return narrow(L"\\\\?\\UNC\\" + s.substr(2));
    return narrow(L"\\\\?\\" + s);
}

// Where a program's standard streams go: files, or the compiler's own when null. Errors go with
// the output when `errors` is null and `output` isn't.
struct Redirect {
    const std::string* input = nullptr;
    const std::string* output = nullptr;
    const std::string* errors = nullptr;
    bool any_repository = false;  // without what `names_repository`
};

// Shared for deleting, too: a linker that has finished can hold its log open a while longer as
// it exits (run_linker), and the log is deleted then.
HANDLE open_for(const std::string& path, bool write) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    return CreateFileW(widen(path.size() >= 248 ? verbatim(path) : path).c_str(), write ? GENERIC_WRITE : GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_DELETE, &sa,
                       write ? CREATE_ALWAYS : OPEN_EXISTING, write ? FILE_ATTRIBUTE_TEMPORARY : FILE_ATTRIBUTE_NORMAL,
                       nullptr);
}

#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

// Why this thread's last start failed, for why_not_started.
thread_local DWORD start_error = 0;

// Starts a program, with its streams where `r` says, in `job` if there's one.
HANDLE start(const std::vector<std::string>& argv, Redirect r = {}, HANDLE job = nullptr, const std::string& name = "") {
    std::wstring cmd;
    for (std::size_t i = 0; i < argv.size(); i++) {
        if (i) cmd += L' ';
        cmd += quote_arg(widen(i == 0 && !name.empty() ? name : argv[i]));
    }
    STARTUPINFOEXW ex{};
    STARTUPINFOW& si = ex.StartupInfo;
    si.cb = sizeof si;
    HANDLE files[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    auto close_all = [&] {
        for (HANDLE f : files) if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    };
    if (r.input || r.output) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (r.input) {
            files[0] = open_for(*r.input, false);
            if (files[0] == INVALID_HANDLE_VALUE) return nullptr;
            si.hStdInput = files[0];
        }
        if (r.output) {
            files[1] = open_for(*r.output, true);
            if (files[1] == INVALID_HANDLE_VALUE) {
                close_all();
                return nullptr;
            }
            si.hStdOutput = files[1];
            si.hStdError = files[1];
        }
        if (r.errors) {
            files[2] = open_for(*r.errors, true);
            if (files[2] == INVALID_HANDLE_VALUE) {
                close_all();
                return nullptr;
            }
            si.hStdError = files[2];
        }
    }
    PROCESS_INFORMATION pi{};
    std::wstring app = widen(argv[0]);
    std::wstring vars;
    if (r.any_repository) {
        if (wchar_t* all = GetEnvironmentStringsW()) {
            for (const wchar_t* v = all; *v; v += std::wcslen(v) + 1) {
                if (!names_repository(narrow(v))) vars.append(v, std::wcslen(v) + 1);
            }
            FreeEnvironmentStringsW(all);
        }
        vars += L'\0';
    }
    DWORD flags = vars.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT;
    auto create = [&](DWORD more) {
        std::wstring line = cmd;  // CreateProcessW may write in it
        BOOL made = CreateProcessW(app.c_str(), line.data(), nullptr, nullptr, TRUE, flags | more, vars.empty() ? nullptr : vars.data(),
                                   nullptr, &si, &pi);
        start_error = made ? 0 : GetLastError();
        return made;
    };
    // It starts in the job. Put there after, suspended until then, it would stay suspended for good
    // if this process were killed in between.
    BOOL ok = FALSE;
    bool in_job = false;
    SIZE_T size = 0;
    if (job) InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> room(size);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(room.data());
    if (size && InitializeProcThreadAttributeList(attrs, 1, 0, &size)) {
        if (UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, nullptr, nullptr)) {
            ex.lpAttributeList = attrs;
            si.cb = sizeof ex;
            ok = in_job = create(EXTENDED_STARTUPINFO_PRESENT);
            si.cb = sizeof si;
        }
        DeleteProcThreadAttributeList(attrs);
    }
    // The job may not take it, as when this process is in one that can't hold another.
    bool refused = start_error == ERROR_ACCESS_DENIED || start_error == ERROR_INVALID_PARAMETER || start_error == ERROR_NOT_SUPPORTED;
    if (!ok && (!job || !ex.lpAttributeList || refused)) ok = create(job ? CREATE_SUSPENDED : 0);
    close_all();
    if (!ok) return nullptr;
    if (job && !in_job) {
        AssignProcessToJobObject(job, pi.hProcess);   // if it can't, it runs outside one
        ResumeThread(pi.hThread);
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// A job whose programs, and those they start, are killed if it closes while it may: when this
// process ends without letting it go, as when it's killed. Its programs may still leave it.
HANDLE kill_on_close_job() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info)) {
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

// Lets the job's programs go on after it closes.
void let_go(HANDLE job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info);
    CloseHandle(job);
}

// The program `calx run` is waiting for, while it runs (CLX-445).
std::atomic<HANDLE> waited_for{nullptr};

// While `calx run` waits for its program, the console's Ctrl+C and Ctrl+Break don't end it, which
// would end the program with the job before it had handled them: the program has them already,
// as it's in the same console process group. After the console closes, a logoff or a shutdown, the
// system ends this process once its handlers return, so this one waits for the program first,
// until the system's time is up.
BOOL WINAPI wait_for_program(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) return TRUE;
    HANDLE h = waited_for.load();
    if (h) WaitForSingleObject(h, INFINITE);
    return FALSE;
}

int finish(HANDLE h) {
    WaitForSingleObject(h, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return static_cast<int>(code);
}
#else
// Where a program's standard streams go: files, or the compiler's own when null. Errors go with
// the output when `errors` is null and `output` isn't.
struct Redirect {
    const std::string* input = nullptr;
    const std::string* output = nullptr;
    const std::string* errors = nullptr;
    bool any_repository = false;  // without what `names_repository`
};

// Starts a program, with its streams where `r` says.
pid_t start(const std::vector<std::string>& argv, Redirect r = {}, const std::string& name = "", bool group = false) {
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    if (!name.empty()) args[0] = const_cast<char*>(name.c_str());
    args.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (r.input) posix_spawn_file_actions_addopen(&actions, 0, r.input->c_str(), O_RDONLY, 0);
    if (r.output) {
        posix_spawn_file_actions_addopen(&actions, 1, r.output->c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (r.errors) {
            posix_spawn_file_actions_addopen(&actions, 2, r.errors->c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        } else {
            posix_spawn_file_actions_adddup2(&actions, 1, 2);
        }
    }
    std::vector<char*> vars;
    if (r.any_repository) {
        for (char** v = environ; *v; v++) {
            if (!names_repository(*v)) vars.push_back(*v);
        }
        vars.push_back(nullptr);
    }
    pid_t pid;
    posix_spawnattr_t attr;
    int rc = group ? posix_spawnattr_init(&attr) : 0;
    bool initialized = group && !rc;
    if (initialized) {
        rc = posix_spawnattr_setpgroup(&attr, 0);
        if (!rc) rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    }
    if (!rc) rc = posix_spawnp(&pid, argv[0].c_str(), &actions, group ? &attr : nullptr, args.data(), vars.empty() ? environ : vars.data());
    if (initialized) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return rc == 0 ? pid : -1;
}

// Starts the program `calx run` stands for, which the system kills when this process ends, however
// it ends, as the job does on Windows: a test runner that stops `calx run` stops the program, which
// would otherwise keep the runner's pipes open. The death signal follows the thread that forks,
// which is the main one, there till the end. macOS has no such signal, so there `calx run` takes
// the program's place instead (run_last). The signals in `reset` go back to their default in the
// child, and its signal mask to `mask`, if given, before it runs the program.
pid_t start_bound(const std::vector<std::string>& argv, const std::string& name, const std::vector<int>& reset = {},
                  const sigset_t* mask = nullptr) {
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    if (!name.empty()) args[0] = const_cast<char*>(name.c_str());
    args.push_back(nullptr);
#ifdef __linux__
    pid_t parent = getpid();
#endif
    pid_t pid = fork();
    if (pid == 0) {
        for (int sig : reset) signal(sig, SIG_DFL);
        if (mask) sigprocmask(SIG_SETMASK, mask, nullptr);
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(127);  // this process ended before the signal was set
#endif
        execvp(argv[0].c_str(), args.data());
        _exit(127);
    }
    return pid;
}

#ifdef __linux__
// While `calx run` waits for its program, SIGINT, SIGTERM and SIGHUP don't end it, which would end
// the program with the death signal before it had handled them, as a server that cleans up does
// (CLX-445). The program has one the terminal sent already, since the terminal sends it to its
// foreground group, which the program is in. One sent with kill(2) may have been sent to
// `calx run` alone, as a test runner stops what it started, or to the group, and the two can't be
// told apart, so it's passed on: a program handling it then hears it as one, unless it took the
// first in between. One that came before the program started is passed on once it has.
std::atomic<pid_t> forward_to{0};
std::atomic<unsigned> held{0};  // a bit for each signal that came before the program started

void pass_held(pid_t to) {
    unsigned bits = held.exchange(0);
    for (int sig = 1; sig < 32; sig++) {
        if (bits & (1u << sig)) kill(to, sig);
    }
}

void pass_on(int sig, siginfo_t* info, void*) {
    int saved = errno;
    if (info->si_code != SI_KERNEL) {
        pid_t to = forward_to.load();
        if (to > 0) {
            kill(to, sig);
        } else {
            held.fetch_or(1u << sig);
            to = forward_to.load();  // started meanwhile: its starter may have looked already
            if (to > 0) pass_held(to);
        }
    }
    errno = saved;
}

// Runs the program as run_process does, passing on signals as above. A program a signal ended ends
// this process with it, so whatever waits for `calx run` sees how the program ended, as on macOS,
// where `calx run` is the program.
int run_passing_on(const std::vector<std::string>& argv, const std::string& name, RunPath* started) {
    static const int kPassed[] = {SIGINT, SIGTERM, SIGHUP};
    std::vector<int> set;
    sigset_t block, was_mask;
    sigemptyset(&block);
    struct sigaction was[3];
    for (int i = 0; i < 3; i++) {
        int sig = kPassed[i];
        sigaction(sig, nullptr, &was[i]);
        // One this process was started ignoring, as nohup ignores SIGHUP, stays ignored, and the
        // program is started ignoring it too.
        if (!(was[i].sa_flags & SA_SIGINFO) && was[i].sa_handler == SIG_IGN) continue;
        struct sigaction a {};
        a.sa_sigaction = pass_on;
        a.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&a.sa_mask);
        sigaction(sig, &a, nullptr);
        set.push_back(sig);
        sigaddset(&block, sig);
    }
    // Held off on this thread until the program's ID is known, and in the child until their
    // defaults are back.
    pthread_sigmask(SIG_BLOCK, &block, &was_mask);
    pid_t pid = start_bound(argv, name, set, &was_mask);
    if (pid > 0) {
        forward_to.store(pid);
        pass_held(pid);
    }
    pthread_sigmask(SIG_SETMASK, &was_mask, nullptr);
    int status = 0;
    if (pid > 0) {
        if (started) started->started();
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    forward_to.store(0);
    for (int i = 0; i < 3; i++) {
        if (std::find(set.begin(), set.end(), kPassed[i]) != set.end()) sigaction(kPassed[i], &was[i], nullptr);
    }
    if (pid < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (!WIFSIGNALED(status)) return 1;
    int sig = WTERMSIG(status);
    if (sig == SIGINT || sig == SIGTERM || sig == SIGHUP) {
        std::fflush(stdout);
        std::fflush(stderr);
        signal(sig, SIG_DFL);
        sigset_t only;
        sigemptyset(&only);
        sigaddset(&only, sig);
        pthread_sigmask(SIG_UNBLOCK, &only, nullptr);
        raise(sig);
    }
    return 128 + sig;
}
#endif

int finish(pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}
#endif

bool has_runtime(const fs::path& home) { return plain_file(home / "runtime" / "calx_rt.h"); }

}  // namespace

fs::path self_exe() {
#ifdef _WIN32
    std::wstring w(1024, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, w.data(), static_cast<DWORD>(w.size()));
        if (n == 0) return {};
        if (n < w.size()) {
            w.resize(n);
            return fs::path(w);
        }
        w.resize(w.size() * 2);
    }
#elif defined(__APPLE__)
    std::string b(1024, '\0');
    uint32_t n = static_cast<uint32_t>(b.size());
    if (_NSGetExecutablePath(b.data(), &n) != 0) {
        b.resize(n);  // too small: n is the size it needs
        if (_NSGetExecutablePath(b.data(), &n) != 0) return {};
    }
    b.resize(std::strlen(b.c_str()));
    std::error_code ec;
    fs::path p = fs::canonical(b, ec);  // the path it was started by, which may be a link
    return ec ? fs::path(b) : p;
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}

std::string find_home(std::string& error) {
    // Worked out once: the driver asks for it for modules and again for the toolchain.
    static const auto found = [] {
        std::pair<std::string, std::string> r;  // the home, or the reason there's none
        // CALX_HOME, then the installation the executable is in (`bin/calx` beside `runtime/`
        // and `std/`), then the source tree it was built from.
        std::string home = env("CALX_HOME");
        if (!home.empty()) {
            if (has_runtime(home)) r.first = home;
            else r.second = "can't find the Calx runtime under " + home + ", where CALX_HOME points";
            return r;
        }
        fs::path installed = self_exe().parent_path().parent_path();
        if (!installed.empty() && has_runtime(installed)) {
            r.first = installed.string();
            return r;
        }
#ifdef CALX_DEFAULT_HOME
        if (has_runtime(CALX_DEFAULT_HOME)) {
            r.first = CALX_DEFAULT_HOME;
            return r;
        }
#endif
        r.second = "can't find the Calx runtime beside " + self_exe().string() +
                   "; reinstall Calx, or set CALX_HOME to the folder that holds runtime/ and std/";
        return r;
    }();
    if (found.first.empty()) error = found.second;
    return found.first;
}

std::string cache_dir() {
    std::string cache = env("CALX_CACHE");
#ifdef _WIN32
    if (cache.empty()) {
        std::string base = env("LOCALAPPDATA");
        cache = (fs::path(base.empty() ? env("TEMP") : base) / "calx" / "cache").string();
    }
    // What's kept under the cache adds up to about 90 characters, so past 100 its paths could pass
    // MAX_PATH. Those are written from the `\\?\` form, which takes any length (CLX-209).
    if (cache.size() > 100) cache = verbatim(cache);
    return cache;
#else
    if (!cache.empty()) return cache;
    std::string base = env("XDG_CACHE_HOME");
    if (!base.empty()) return (fs::path(base) / "calx").string();
    // macOS keeps caches in ~/Library/Caches, which Time Machine leaves out, as pip's are kept.
    if (kHost.os == Os::macos) return (fs::path(env("HOME")) / "Library" / "Caches" / "calx").string();
    return (fs::path(env("HOME")) / ".cache" / "calx").string();
#endif
}

fs::path long_path(const std::string& path) {
#ifdef _WIN32
    // CreateDirectoryW's limit is 248, lower than the others' 260.
    return fs::path(widen(path.size() >= 248 ? verbatim(path) : path));
#else
    return fs::path(path);
#endif
}

std::string which(const std::string& name) { return find_on_path(name); }

// The macOS SDK, found without starting xcrun, which opens a window offering the Command Line Tools
// where they're missing: SDKROOT, then in the developer folder `xcode-select` chose, then where the
// Command Line Tools and Xcode put it. "" if none is there.
std::string find_sdk() {
    std::string root = env("SDKROOT");
    if (!root.empty()) return root;
    std::error_code ec;
    std::vector<fs::path> tries;
    fs::path chosen = fs::read_symlink("/var/db/xcode_select_link", ec);
    if (!ec && !chosen.empty()) {
        tries.push_back(chosen / "SDKs" / "MacOSX.sdk");                                              // the Command Line Tools
        tries.push_back(chosen / "Platforms" / "MacOSX.platform" / "Developer" / "SDKs" / "MacOSX.sdk");  // Xcode
    }
    tries.push_back("/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk");
    tries.push_back("/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk");
    for (const fs::path& p : tries) {
        if (fs::is_directory(p, ec)) return p.string();
    }
    return "";
}

std::string find_ios_sdk(bool simulator, std::string& error) {
    const char* sdk = simulator ? "iphonesimulator" : "iphoneos";
    const char* what = simulator ? "the iOS simulator" : "iOS";
#ifdef __APPLE__
    // xcrun knows which Xcode `xcode-select` or DEVELOPER_DIR chose, and where its SDKs are. With
    // only the Command Line Tools it has none for iOS, and says so rather than offering to install.
    std::string out = (fs::temp_directory_path() / ("calx-xcrun-" + unique_stamp())).string();
    int status = run_to_file({"/usr/bin/xcrun", "--sdk", sdk, "--show-sdk-path"}, out);
    std::string said;
    read_file(out, said);
    std::error_code ec;
    fs::remove(out, ec);
    while (!said.empty() && (said.back() == '\n' || said.back() == '\r')) said.pop_back();
    if (status == 0 && said.find('\n') == std::string::npos && fs::is_directory(said, ec)) return said;
    error = std::string("can't find the SDK for ") + what + ": `xcrun --sdk " + sdk +
            " --show-sdk-path` found none. It comes with Xcode, from the App Store or developer.apple.com; install it, "
            "open it once, and if it's installed choose it with `sudo xcode-select -s /Applications/Xcode.app`";
    return "";
#else
    error = std::string("the SDK for ") + what + " comes with Xcode, so building for it takes a Mac";
    return "";
#endif
}

bool find_armv7_sysroot(Toolchain& tc, std::string& error) {
    std::string named = env("CALX_SYSROOT");
    fs::path root = named.empty() ? fs::path(tc.home) / "toolchain" / "armv7-linux-musleabihf" : fs::path(named);
    std::error_code ec;
    root = fs::absolute(root, ec);
    fs::path lib = root / "usr" / "lib";
    for (const char* file : {"libc.a", "crt1.o", "crti.o", "crtn.o"}) {
        if (plain_file(lib / file)) continue;
        error = named.empty() ? "building for armv7-linux takes musl for it; set CALX_SYSROOT to a folder that has it, with usr/include and usr/lib"
                              : "CALX_SYSROOT is " + named + ", which has no usr/lib/" + file + "; it takes musl for armv7-linux";
        return false;
    }
    // Under usr/lib, in the folder clang keeps its own libraries in, whose name has its version.
    for (fs::recursive_directory_iterator it(lib, ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name == "libclang_rt.builtins-armhf.a" && (tc.builtins.empty() || it->path().string() < tc.builtins)) {
            tc.builtins = it->path().string();
        }
    }
    if (tc.builtins.empty()) {
        error = "there's no libclang_rt.builtins-armhf.a under " + lib.string() + "; building for armv7-linux takes compiler-rt for it";
        return false;
    }
    tc.sysroot = root.string();
    tc.static_curl = plain_file(lib / "libcurl.a") && plain_file(lib / "libssl.a") && plain_file(lib / "libcrypto.a");
    return true;
}

bool find_toolchain(Toolchain& tc, std::string& error) {
    tc.home = find_home(error);
    if (tc.home.empty()) return false;
    // CALX_CC, then the toolchain the installation carries, then clang on PATH (CLX-110).
    tc.clang = env("CALX_CC");
    if (tc.clang.empty()) {
        fs::path bundled = fs::path(tc.home) / "toolchain" / "bin" / (std::string("clang") + kExe);
        if (plain_file(bundled)) tc.clang = bundled.string();
    }
    if (tc.clang.empty()) tc.clang = find_on_path("clang");
    if (tc.clang.empty()) {
        error = "can't find clang; put it on PATH or set CALX_CC, or run `calx doctor`";
        return false;
    }
    std::error_code ec;
    fs::path clang_path = fs::absolute(tc.clang, ec);
    if (!plain_file(clang_path)) {
        error = "clang isn't at " + tc.clang;
        return false;
    }
    tc.clang = clang_path.string();
    fs::path dir = clang_path.parent_path();
#ifdef _WIN32
    // llvm-mingw's layout: the target's headers and libraries in a folder named for it, beside bin.
    // Its clang drives lld as ld.lld, with GNU ld's options.
    std::error_code dir_ec;
    tc.mingw = fs::is_directory(dir.parent_path() / mingw_dir(kHost.arch), dir_ec);
    if (tc.mingw) {
        tc.lld_beside = (dir / "ld.lld.exe").string();
        tc.lld_path = plain_file(tc.lld_beside) ? tc.lld_beside : "";
    } else {
        tc.lld_beside = (dir / "lld-link.exe").string();
        tc.lld_path = plain_file(tc.lld_beside) ? tc.lld_beside : find_on_path("lld-link");
    }
#else
    // clang's -fuse-ld=lld starts lld as ld64.lld for macOS, with ld64's options (CLX-279).
    const char* lld_name = kHost.os == Os::macos ? "ld64.lld" : "ld.lld";
    tc.lld_beside = (dir / lld_name).string();
    tc.lld_path = plain_file(tc.lld_beside) ? tc.lld_beside : find_on_path(lld_name);
    if (kHost.os == Os::macos) {
        for (const char* name : {"dsymutil", "llvm-dsymutil"}) {
            if (tc.dsymutil.empty() && plain_file(dir / name)) tc.dsymutil = (dir / name).string();
        }
        if (tc.dsymutil.empty()) tc.dsymutil = find_on_path("dsymutil");
        tc.sdk = find_sdk();
        // For iOS, Xcode's SDK for it instead, in every key, so builds against two SDKs, from
        // two Xcodes, never share a file (CLX-408).
        if (tc.target.os == Os::ios) {
            tc.sdk = find_ios_sdk(tc.target.simulator, error);
            if (tc.sdk.empty()) return false;
        }
    }
#endif
    if (is_armv7(tc.target)) {
        if (!find_armv7_sysroot(tc, error)) return false;
        // clang starts lld by the name it has for the target, whatever the host's linker is.
        tc.mingw = false;
        tc.lld_beside = (dir / (std::string("ld.lld") + kExe)).string();
        tc.lld_path = plain_file(tc.lld_beside) ? tc.lld_beside : find_on_path("ld.lld");
        if (tc.lld_path.empty()) {
            error = "can't find ld.lld to link for armv7-linux; install lld or put ld.lld on PATH";
            return false;
        }
    }
    tc.lld = !tc.lld_path.empty();
    if (is_wasm(tc.target)) {
        auto find_wasm_tool = [&](const char* name) -> std::string {
            fs::path p = dir / (std::string(name) + kExe);
            if (plain_file(p)) return p.string();
            std::error_code cec;
            fs::path real_dir = fs::canonical(clang_path, cec).parent_path();
            if (!cec && real_dir != dir) {
                fs::path rp = real_dir / (std::string(name) + kExe);
                if (plain_file(rp)) return rp.string();
            }
            return find_on_path(name);
        };
        tc.wasm_ld = find_wasm_tool("wasm-ld");
        if (tc.wasm_ld.empty()) {
            tc.wasm_ld = find_wasm_tool("lld");
            tc.wasm_ld_is_lld = !tc.wasm_ld.empty();
        }
        if (tc.wasm_ld.empty()) {
            error = "can't find wasm-ld (from LLVM's lld) to link wasm32; install lld or put wasm-ld on PATH";
            return false;
        }
    }
    auto size = fs::file_size(clang_path, ec);
    // A long long, as libc++ counts file times in a 128-bit integer to_string has no form for.
    auto time = static_cast<long long>(fs::last_write_time(clang_path, ec).time_since_epoch().count());
    // The target too, so an x64 calx and an Arm64 one sharing a cache, as on Windows on Arm, never
    // take each other's files, whatever flags they pass.
    tc.identity = target_name(tc.target) + "|" + tc.clang + "|" + std::to_string(size) + "|" + std::to_string(time);
    // The toolchain a release carries names itself in VERSION beside its bin/, since its files
    // come with the archive's fixed dates: a release with another clang compiles everything again.
    std::string version;
    if (read_file((dir.parent_path() / "VERSION").string(), version)) tc.identity += "|" + version;
    if (tc.target.os == Os::ios) tc.identity += "|" + tc.sdk;
    if (is_armv7(tc.target)) {
        auto stamp = [&](const fs::path& p) {
            return "|" + p.string() + "|" + std::to_string(static_cast<long long>(fs::last_write_time(p, ec).time_since_epoch().count()));
        };
        tc.identity += stamp(fs::path(tc.sysroot) / "usr" / "lib" / "libc.a") + stamp(tc.builtins);
        if (tc.static_curl) tc.identity += stamp(fs::path(tc.sysroot) / "usr" / "lib" / "libcurl.a");
    }

    tc.cache = cache_dir();
    make_dirs(fs::path(tc.cache) / "obj");
    make_dirs(fs::path(tc.cache) / "bin");
    return true;
}

std::string hash_hex(const std::vector<std::string_view>& parts) {
    // Two 64-bit lanes over each part, eight bytes a step, and its length. Each step is a multiply
    // and an xor-shift, both one-to-one, so no two words leave a lane the same. A byte a step took
    // a cached build of a program that uses std.regex 10 ms of hashing (CLX-240).
    std::uint64_t a = 0xcbf29ce484222325ull, b = 0x84222325cbf29ce4ull;
    auto step = [&](std::uint64_t w) {
        a = (a ^ w) * 0x9e3779b97f4a7c15ull;
        a ^= a >> 32;
        b = (b ^ ((w << 23) | (w >> 41))) * 0xc2b2ae3d27d4eb4full;
        b ^= b >> 29;
    };
    for (std::string_view p : parts) {
        std::size_t n = p.size(), i = 0;
        for (; i + 8 <= n; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, p.data() + i, 8);
            step(w);
        }
        std::uint64_t tail = 0;
        if (i < n) std::memcpy(&tail, p.data() + i, n - i);
        step(tail);
        step(n);
    }
    char buf[33];
    std::snprintf(buf, sizeof buf, "%016llx%016llx", static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return buf;
}

void set_environment(const char* name, const std::string& value) {
#ifdef _WIN32
    SetEnvironmentVariableW(widen(name).c_str(), widen(value).c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

void unset_environment(const char* name) {
#ifdef _WIN32
    SetEnvironmentVariableW(widen(name).c_str(), nullptr);
#else
    unsetenv(name);
#endif
}

void set_run_environment(const std::string& source) {
    fs::path self = self_exe();
#ifdef _WIN32
    if (!self.empty()) SetEnvironmentVariableW(L"CALX", self.c_str());
#else
    if (!self.empty()) setenv("CALX", self.c_str(), 1);
#endif
    std::error_code ec;
    fs::path full = fs::absolute(fs::path(source), ec);
    if (ec) return;
    std::string text = full.lexically_normal().string();
#ifdef _WIN32
    SetEnvironmentVariableW(L"CALX_SCRIPT", widen(text).c_str());
#else
    setenv("CALX_SCRIPT", text.c_str(), 1);
#endif
}

int run_process(const std::vector<std::string>& argv, const std::string& name, RunPath* started) {
#ifdef _WIN32
    // `calx run` stands for the program: if it's killed, as a test runner stops one that ran too
    // long, the program and everything it started go with it, which `taskkill /T` alone can't
    // reach once their parents have gone. A program that ends by itself leaves what it started
    // running, as it would have without `calx run`.
    HANDLE job = kill_on_close_job();
    auto h = start(argv, {}, job, name);
    if (!h) {
        if (job) CloseHandle(job);
        return -1;
    }
    if (started) started->started();
    int status = finish(h);
    if (job) let_go(job);
    return status;
#else
    auto h = start_bound(argv, name);
    if (h < 0) return -1;
    if (started) started->started();
#endif
    return finish(h);
}

std::string exit_text(int status) {
    if (status == kNotStarted) return "it couldn't start";
    if (status > 0) return "exit status " + std::to_string(status);
    char hex[32];
    std::snprintf(hex, sizeof hex, "exit status 0x%08X", static_cast<unsigned>(status));
    return hex;
}

std::string why_not_started() {
#ifdef _WIN32
    // ERROR_VIRUS_INFECTED and ERROR_VIRUS_DELETED: an antivirus stopped it as it started. A
    // program missing from the cache just after it was built was most likely taken by one too.
    if (start_error == 225 || start_error == 226 || start_error == ERROR_FILE_NOT_FOUND) {
        return std::string(start_error == ERROR_FILE_NOT_FOUND ? "it's gone from the cache since it was built, as when an antivirus takes it"
                                                               : "Windows says it holds a threat") +
               ". Microsoft Defender's machine-learning models (names ending in !ml) take a program\n"
               "Calx built for malware now and then, by mistake. `calx doctor` says what Defender took and\n"
               "what to do";
    }
#endif
    return {};
}

int run_last(const std::vector<std::string>& argv, const std::string& name, RunPath* started) {
#ifdef _WIN32
    HANDLE job = kill_on_close_job();
    auto h = start(argv, {}, job, name);
    if (!h) {
        if (job) CloseHandle(job);
        return -1;
    }
    waited_for.store(h);
    SetConsoleCtrlHandler(wait_for_program, TRUE);
    if (started) started->started();
    WaitForSingleObject(h, INFINITE);
    SetConsoleCtrlHandler(wait_for_program, FALSE);
    waited_for.store(nullptr);
    int status = finish(h);
    if (job) let_go(job);
    return status;
#elif defined(__APPLE__)
    (void)started;  // a RunPath holds nothing there
    // macOS can't end a child with its parent, as Linux's death signal and Windows' job do, so
    // `calx run` becomes the program: whatever kills it, a test runner or the terminal, kills the
    // program, and its signals and its status are the program's own (CLX-284). What this process
    // has open, the build's locks, is close-on-exec.
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    if (!name.empty()) args[0] = const_cast<char*>(name.c_str());
    args.push_back(nullptr);
    execvp(argv[0].c_str(), args.data());
    return -1;
#elif defined(__linux__)
    return run_passing_on(argv, name, started);
#else
    return run_process(argv, name, started);
#endif
}

bool start_detached(const std::vector<std::string>& argv) {
#ifdef _WIN32
    std::wstring cmd;
    for (std::size_t i = 0; i < argv.size(); i++) {
        if (i) cmd += L' ';
        cmd += quote_arg(widen(argv[i]));
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring app = widen(argv[0]);
    // No handles are inherited, so a caller reading this process's output through a pipe sees it
    // end when this process does, not when the child does. No console, and its own process group,
    // so Ctrl+C in the terminal doesn't reach it. Out of the terminal's job where that's allowed.
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB,
                             nullptr, nullptr, &si, &pi);
    if (!ok) ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    // Its own session, with its streams on /dev/null, so it outlives the terminal and a caller
    // reading this process's output through a pipe sees it end when this process does.
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int fd = 0; fd < 3; fd++) posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", fd ? O_WRONLY : O_RDONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    pid_t pid;
    int rc = posix_spawn(&pid, args[0], &actions, &attr, args.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return rc == 0;
#endif
}

int run_to_file(const std::vector<std::string>& argv, const std::string& output) {
    Redirect r;
    r.output = &output;
    auto h = start(argv, r);
#ifdef _WIN32
    if (!h) return -1;
#else
    if (h < 0) return -1;
#endif
    return finish(h);
}

#ifndef _WIN32
namespace {
std::atomic<int> interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free);
constexpr int stop_signals[] = {SIGINT, SIGTERM, SIGHUP};
struct sigaction previous[3];
}

void begin_timed_tests() {
    interrupted = 0;
    struct sigaction action {};
    action.sa_handler = [](int sig) { interrupted.store(sig); };
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < 3; ++i) {
        if (sigaction(stop_signals[i], nullptr, &previous[i]) == 0 && previous[i].sa_handler == SIG_DFL)
            sigaction(stop_signals[i], &action, nullptr);
    }
}

bool timed_tests_interrupted() { return interrupted.load() != 0; }

void end_timed_tests() {
    for (int i = 0; i < 3; ++i) {
        if (previous[i].sa_handler == SIG_DFL) sigaction(stop_signals[i], &previous[i], nullptr);
    }
    if (int sig = interrupted.load()) {
        raise(sig);
        std::_Exit(128 + sig);
    }
}
#endif

#ifdef _WIN32
static const std::string nothing = "NUL";
#else
static const std::string nothing = "/dev/null";
#endif

int run_test_to_file(const std::vector<std::string>& argv, const std::string& output, unsigned seconds, bool& late, bool no_input) {
    Redirect r;
    r.output = &output;
    if (no_input) r.input = &nothing;
#ifndef _WIN32
    // In a group of its own, one that read the terminal would be stopped until its time was up.
    if (seconds && isatty(0)) r.input = &nothing;
#endif
    late = false;
#ifdef _WIN32
    HANDLE job = kill_on_close_job();
    HANDLE h = start(argv, r, job);
    if (!h) {
        if (job) CloseHandle(job);
        return -1;
    }
    if (seconds && WaitForSingleObject(h, seconds * 1000) == WAIT_TIMEOUT) {
        late = true;
        if (job) TerminateJobObject(job, 124);
        else TerminateProcess(h, 124);
    }
    int status = finish(h);
    if (job) let_go(job);
    return late ? 124 : status;
#else
    if (seconds && timed_tests_interrupted()) return -1;
    pid_t pid = start(argv, r, "", seconds != 0);
    if (pid < 0) return -1;
    if (!seconds) return finish(pid);
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (;;) {
        // Looked at without taking its status, which `finish` does.
        siginfo_t info{};
        int rc = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        if (rc == 0 && info.si_pid == pid) return finish(pid);
        if (rc != 0 && errno != EINTR) return finish(pid);
        if (timed_tests_interrupted() || std::chrono::steady_clock::now() >= until) {
            late = true;
            // The leader hasn't been reaped, so its group number can't have been reused.
            kill(-pid, SIGKILL);
            finish(pid);
            return 124;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
#endif
}

int run_tests_to_file(const std::vector<std::string>& argv, const std::string& output) {
#ifdef _WIN32
    bool late = false;
    return run_test_to_file(argv, output, 0, late, true);
#else
    if (timed_tests_interrupted()) return -1;
    Redirect r;
    r.input = &nothing;
    r.output = &output;
    pid_t pid = start(argv, r);
    if (pid < 0) return -1;
    std::optional<std::chrono::steady_clock::time_point> until;
    for (;;) {
        siginfo_t info{};
        int rc = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        if (rc == 0 && info.si_pid == pid) return finish(pid);
        if (rc != 0 && errno != EINTR) return finish(pid);
        if (int sig = interrupted.load(); sig && !until) {
            kill(pid, sig);
            until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        }
        if (until && std::chrono::steady_clock::now() >= *until) {
            kill(pid, SIGKILL);
            return finish(pid);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#endif
}

int run_redirected(const std::vector<std::string>& argv, const std::string& input, const std::string& output,
                   const std::string& errors, bool any_repository, int seconds) {
    Redirect r{&input, &output, &errors, any_repository};
    auto h = start(argv, r);
#ifdef _WIN32
    if (!h) return -1;
    if (seconds > 0 && WaitForSingleObject(h, static_cast<DWORD>(seconds) * 1000) == WAIT_TIMEOUT) {
        TerminateProcess(h, 1);
        finish(h);
        return kOutOfTime;
    }
#else
    if (h < 0) return -1;
    if (seconds > 0) {
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        for (;;) {
            siginfo_t info{};
            // Only looks, so that `finish` still has a status to read.
            if (waitid(P_PID, static_cast<id_t>(h), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid != 0) break;
            if (std::chrono::steady_clock::now() >= until) {
                kill(h, SIGKILL);
                finish(h);
                return kOutOfTime;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
#endif
    return finish(h);
}

// Runs a linker, its output to `output` or the compiler's own, and returns its status as soon as
// it has one. On Windows a process's handle is only signalled once every handle it held is
// closed, and lld holds each ThinLTO cache entry it wrote, of 16 KB or more, mapped from the
// writable file until it exits. Defender scans each such file as that last handle closes, one
// after another: a cold release build of 64 modules for mingw-w64 waited ~380 ms after its link
// was done, ~6 ms an entry (CLX-252). Its job hears that it exited before that, with its exit
// status set. The message isn't guaranteed, so the status is also looked at every 50 ms.
static int run_linker(const std::vector<std::string>& argv, const std::string* output) {
#ifdef _WIN32
    Redirect r;
    r.output = output;
    HANDLE job = kill_on_close_job();
    HANDLE port = job ? CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1) : nullptr;
    if (port) {
        JOBOBJECT_ASSOCIATE_COMPLETION_PORT link{};
        link.CompletionPort = port;
        if (!SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &link, sizeof link)) {
            CloseHandle(port);
            port = nullptr;
        }
    }
    HANDLE h = start(argv, r, job);
    if (!h) {
        if (port) CloseHandle(port);
        if (job) CloseHandle(job);
        return -1;
    }
    BOOL in_job = FALSE;
    if (port && !(IsProcessInJob(h, job, &in_job) && in_job)) {
        CloseHandle(port);  // it runs outside the job, which hears nothing of it
        port = nullptr;
    }
    int status = -1;
    bool known = false;
    DWORD pid = GetProcessId(h);
    while (port && !known) {
        DWORD message = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED data = nullptr;
        bool exited = GetQueuedCompletionStatus(port, &message, &key, &data, 50) &&
                      (message == JOB_OBJECT_MSG_EXIT_PROCESS || message == JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS) &&
                      static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(data)) == pid;
        DWORD code = STILL_ACTIVE;
        if (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE) {
            status = static_cast<int>(code);
            known = true;
        } else if (exited || WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
            break;
        }
    }
    if (known) CloseHandle(h);
    else status = finish(h);
    if (port) CloseHandle(port);
    if (job) let_go(job);  // a linker still closing its files finishes doing so
    return status;
#else
    Redirect r;
    r.output = output;
    pid_t pid = start(argv, r);
    if (pid < 0) return -1;
    return finish(pid);
#endif
}

namespace {

// At most one compiler for each logical processor runs at a time on this machine, however many
// builds run together, as a test runner's jobs do (CLX-205). More would only wait for the
// processors, holding their memory as they wait: eight builds of Calcite's tests, of 100 to 144
// modules each, had 761 clangs running at once, in 22 GB. Each slot is a lock the system lets go
// when the process holding it ends, however it ends, so a build that's killed frees its slots: on
// Windows a named mutex, which the next to wait for it takes as abandoned, and elsewhere a lock on
// a file of its own. A thread waits only for the slots it doesn't hold, since it would take a
// mutex it holds again. If the system won't make the locks, the limit is this build's alone.
class Slots {
public:
    // Given by `take` when the locks have stopped working: the process goes ahead without one.
    static constexpr int kUnlocked = -2;

    Slots() {
        // The machine's processors, not only those this process may use, as every build has the
        // same slots.
        unsigned n = std::max(1u, std::thread::hardware_concurrency());
#ifdef _WIN32
        n = std::min<unsigned>(n, MAXIMUM_WAIT_OBJECTS);  // what WaitForMultipleObjects waits for
        for (unsigned k = 0; k < n; k++) {
            HANDLE m = CreateMutexW(nullptr, FALSE, (L"Local\\calx-compile-slot-" + std::to_wstring(k)).c_str());
            if (!m) {
                close();
                break;
            }
            locks_.push_back(m);
        }
#else
        // In /tmp where there's one, whatever TMPDIR says, as the limit is the machine's and a test
        // runner can give each test a TMPDIR of its own. The folder must be this user's, so another
        // can't hold its locks.
        std::error_code ec;
        fs::path base = fs::is_directory("/tmp", ec) ? fs::path("/tmp") : fs::temp_directory_path(ec);
        fs::path dir = base / ("calx-compile-slots-" + std::to_string(getuid()));
        if (!ec) fs::create_directories(dir, ec);
        struct stat st;
        if (!ec && (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()))
            ec = std::make_error_code(std::errc::permission_denied);
        for (unsigned k = 0; k < n && !ec; k++) {
            int fd = open((dir / std::to_string(k)).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (fd < 0) {
                close();
                break;
            }
            locks_.push_back(fd);
        }
#endif
        held_.assign(n, false);
    }
    ~Slots() { close(); }
    Slots(const Slots&) = delete;
    Slots& operator=(const Slots&) = delete;

    std::size_t size() const { return held_.size(); }

    // A slot for this thread, waiting for one if `wait`; -1 if none is free, or kUnlocked.
    int take(bool wait) {
        std::vector<int> mine;  // the slots this thread doesn't hold
        for (std::size_t k = 0; k < held_.size(); k++) {
            if (held_[k]) continue;
            if (locks_.empty()) {
                held_[k] = true;
                return static_cast<int>(k);
            }
            mine.push_back(static_cast<int>(k));
        }
        if (mine.empty()) return -1;
#ifdef _WIN32
        std::vector<HANDLE> hs;
        for (int k : mine) hs.push_back(locks_[k]);
        DWORD w = WaitForMultipleObjects(static_cast<DWORD>(hs.size()), hs.data(), FALSE, wait ? INFINITE : 0);
        std::size_t i;
        if (w < WAIT_OBJECT_0 + hs.size()) {
            i = w - WAIT_OBJECT_0;
        } else if (w >= WAIT_ABANDONED_0 && w < WAIT_ABANDONED_0 + hs.size()) {
            i = w - WAIT_ABANDONED_0;  // its holder ended without letting it go
        } else if (w == WAIT_TIMEOUT) {
            return -1;
        } else {
            return kUnlocked;
        }
        held_[mine[i]] = true;
        return mine[i];
#else
        for (;;) {
            for (int k : mine) {
                if (flock(locks_[k], LOCK_EX | LOCK_NB) == 0) {
                    held_[k] = true;
                    return k;
                }
                if (errno != EWOULDBLOCK && errno != EINTR) return kUnlocked;
            }
            if (!wait) return -1;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
#endif
    }

    void give(int k) {
        if (k < 0) return;
        held_[k] = false;
        if (locks_.empty()) return;
#ifdef _WIN32
        ReleaseMutex(locks_[k]);
#else
        flock(locks_[k], LOCK_UN);
#endif
    }

private:
    void close() {
        for (std::size_t k = 0; k < locks_.size(); k++) {
            if (k < held_.size() && held_[k]) give(static_cast<int>(k));
#ifdef _WIN32
            CloseHandle(locks_[k]);
#else
            ::close(locks_[k]);
#endif
        }
        locks_.clear();
    }

#ifdef _WIN32
    std::vector<HANDLE> locks_;
#else
    std::vector<int> locks_;
#endif
    std::vector<bool> held_;
};

}  // namespace

namespace {

struct DagJob {
    std::vector<std::string> cmd;
    int dep = -1;  // index into jobs vector that must succeed first, or -1
    std::function<bool(int)> on_done;  // called with exit status; return false to mark failure
};

int run_parallel_dag(const std::vector<DagJob>& jobs, const std::vector<std::string>& logs = {}) {
#ifdef _WIN32
    using Proc = HANDLE;
#else
    using Proc = pid_t;
#endif
    struct Running {
        Proc proc;
        int slot;
        std::size_t idx;
#ifdef __linux__
        int pidfd = -1;
#endif
    };
    Slots slots;
    // `CALX_JOBS` runs fewer at once, for a machine whose memory or processors are wanted elsewhere,
    // and so does an affinity.
    std::size_t most = std::min<std::size_t>(slots.size(), job_count());
    std::vector<Running> running;
    // 0 = waiting, 1 = running, 2 = succeeded, 3 = failed/skipped
    std::vector<std::uint8_t> state(jobs.size(), 0);
    std::size_t remaining = jobs.size();
    int result = 0;

    auto next_ready = [&]() -> std::size_t {
        for (std::size_t i = 0; i < jobs.size(); i++) {
            if (state[i] != 0) continue;
            int d = jobs[i].dep;
            if (d < 0) return i;
            std::uint8_t ds = state[static_cast<std::size_t>(d)];
            if (ds == 2) return i;
            if (ds == 3) {
                state[i] = 3;
                remaining--;
                if (result == 0) result = 1;
            }
        }
        return SIZE_MAX;
    };

    while (remaining > 0 || !running.empty()) {
        while (running.size() < most) {
            std::size_t idx = next_ready();
            if (idx == SIZE_MAX) break;
            int slot = slots.take(running.empty());
            if (slot == -1) break;
            Redirect redirect;
            if (!logs.empty()) redirect.output = &logs[idx];
            auto h = start(jobs[idx].cmd, redirect);
#ifdef _WIN32
            if (!h) {
#else
            if (h < 0) {
#endif
                slots.give(slot);
                state[idx] = 3;
                remaining--;
                if (result == 0) result = -1;
                if (jobs[idx].on_done) jobs[idx].on_done(-1);
                continue;
            }
            state[idx] = 1;
#ifdef __linux__
            int pfd = -1;
#ifdef SYS_pidfd_open
            pfd = static_cast<int>(syscall(SYS_pidfd_open, h, 0));
#endif
            running.push_back({h, slot, idx, pfd});
#else
            running.push_back({h, slot, idx});
#endif
        }
        if (running.empty()) {
            // Drain any newly unblocked/skipped jobs if all dependencies failed.
            if (next_ready() == SIZE_MAX && remaining > 0) break;
            continue;
        }
        auto complete = [&](std::size_t ridx, int status) {
            std::size_t jidx = running[ridx].idx;
            bool ok = (status == 0);
            if (jobs[jidx].on_done && !jobs[jidx].on_done(status)) ok = false;
            if (!ok && result == 0) result = status != 0 ? status : 1;
            state[jidx] = ok ? 2 : 3;
            remaining--;
            slots.give(running[ridx].slot);
            running.erase(running.begin() + static_cast<std::ptrdiff_t>(ridx));
        };
#ifdef _WIN32
        std::size_t done = 0;
        std::vector<HANDLE> hs;
        hs.reserve(running.size());
        for (const Running& r : running) hs.push_back(r.proc);
        DWORD w = WaitForMultipleObjects(static_cast<DWORD>(hs.size()), hs.data(), FALSE, INFINITE);
        if (w < WAIT_OBJECT_0 + hs.size()) done = w - WAIT_OBJECT_0;
        int status = finish(running[done].proc);
        complete(done, status);
#else
        bool reaped_any = false;
#ifdef __linux__
        bool all_pidfd = true;
        for (const Running& r : running) {
            if (r.pidfd < 0) { all_pidfd = false; break; }
        }
        if (all_pidfd) {
            std::vector<struct pollfd> pfds(running.size());
            for (std::size_t i = 0; i < running.size(); i++) {
                pfds[i].fd = running[i].pidfd;
                pfds[i].events = POLLIN;
                pfds[i].revents = 0;
            }
            int pr = 0;
            do { pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), -1); } while (pr < 0 && errno == EINTR);
            if (pr > 0) {
                for (std::size_t i = running.size(); i-- > 0;) {
                    if (pfds[i].revents == 0) continue;
                    int st = 0;
                    pid_t got;
                    do { got = waitpid(running[i].proc, &st, 0); } while (got < 0 && errno == EINTR);
                    int status = got < 0 ? 1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
                    ::close(running[i].pidfd);
                    complete(i, status);
                    reaped_any = true;
                }
            }
        }
#endif
        if (!reaped_any) {
            for (bool found = false; !found;) {
                for (std::size_t i = running.size(); i-- > 0;) {
                    int st = 0;
                    pid_t got = waitpid(running[i].proc, &st, WNOHANG);
                    if (got == running[i].proc || (got < 0 && errno != EINTR)) {
                        found = true;
                        int status = got < 0 ? 1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
#ifdef __linux__
                        if (running[i].pidfd >= 0) ::close(running[i].pidfd);
#endif
                        complete(i, status);
                    }
                }
                if (!found) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
#endif
    }
    return result;
}

}  // namespace

int run_parallel(const std::vector<std::vector<std::string>>& commands) {
    std::vector<DagJob> jobs;
    jobs.reserve(commands.size());
    for (const auto& c : commands) jobs.push_back({c, -1, {}});
    return run_parallel_dag(jobs);
}

namespace {

// A file open to read, with the system's own calls, closed as it goes.
class InFile {
public:
    explicit InFile(const std::string& path) {
#ifdef _WIN32
        h_ = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        LARGE_INTEGER size;
        if (h_ != INVALID_HANDLE_VALUE && GetFileSizeEx(h_, &size)) {
            size_ = static_cast<std::uint64_t>(size.QuadPart);
            ok_ = true;
        }
#else
        fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd_ >= 0 && ::fstat(fd_, &st) == 0 && !S_ISDIR(st.st_mode)) {
            size_ = static_cast<std::uint64_t>(st.st_size);
            ok_ = true;
        }
#endif
    }
    ~InFile() {
#ifdef _WIN32
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    InFile(const InFile&) = delete;
    InFile& operator=(const InFile&) = delete;

    bool ok() const { return ok_; }
    std::uint64_t size() const { return size_; }

    // Fills `to` with the next `n` bytes, or as many as are left; how many it read, or -1 if
    // reading failed.
    long long fill(char* to, std::size_t n) {
        std::size_t got = 0;
        while (got < n) {
#ifdef _WIN32
            DWORD want = static_cast<DWORD>(std::min<std::size_t>(n - got, 1u << 30)), r = 0;
            if (!ReadFile(h_, to + got, want, &r, nullptr)) return -1;
#else
            ssize_t r = ::read(fd_, to + got, n - got);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) return -1;
#endif
            if (r == 0) break;
            got += static_cast<std::size_t>(r);
        }
        return static_cast<long long>(got);
    }

private:
#ifdef _WIN32
    HANDLE h_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    std::uint64_t size_ = 0;
    bool ok_ = false;
};

// Compared a block at a time, so a file the size of a program's PDB isn't read into memory
// whole only to be compared (CLX-240).
constexpr std::size_t kBlock = 256 * 1024;

}  // namespace

// Straight into `out` at its size, with the system's own calls: through a stream, reading the
// sources, the runtime and a program twice over took a cached build of a program that uses
// std.regex 2 ms (CLX-240).
bool read_file(const std::string& path, std::string& out) {
    out.clear();
    InFile f(path);
    if (!f.ok()) return false;
    if (f.size() == 0) return true;
    out.resize(static_cast<std::size_t>(f.size()));
    long long got = f.fill(out.data(), out.size());
    if (got < 0) return false;
    out.resize(static_cast<std::size_t>(got));
    return true;
}

std::string pgo_cache_key(const std::string& pgo_env) {
    if (pgo_env.empty()) return {};
    if (pgo_env == "generate") return "generate";
    std::string data;
    if (read_file(pgo_env, data)) return hash_hex({"pgo", pgo_env, data});
    return "missing:" + pgo_env;
}

bool write_file_atomic(const std::string& path, const std::string& data) {
    fs::path to = long_path(path);
    fs::path temp = long_path(path + ".tmp" + unique_stamp());
#ifdef _WIN32
    HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = data.data();
    std::size_t left = data.size();
    bool ok = true;
    while (left > 0) {
        DWORD want = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 30)), wrote = 0;
        if (!WriteFile(h, p, want, &wrote, nullptr) || wrote == 0) {
            ok = false;
            break;
        }
        p += wrote;
        left -= wrote;
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(temp.c_str());
        return false;
    }
    if (!MoveFileExW(temp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
#else
    {
        std::ofstream out(temp, std::ios::binary);
        if (!out) return false;
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!out) return false;
    }
    std::error_code ec;
    fs::rename(temp, to, ec);
    if (ec) {
        fs::remove(temp, ec);
        return false;
    }
    return true;
#endif
}

bool file_exists(const std::string& path) { return plain_file(long_path(path)); }

namespace {

// How putting a finished file into the cache went.
enum class Placed { placed, already_there, failed };

// Puts the finished file at `temp` in the cache as `to`, in the same folder, unless a file is
// there already, and either way leaves nothing at `temp` (CLX-419). The cache's names are hashes
// of what their files hold, so a file that's there already is as good as this one, but it isn't
// the same bytes: an object's debug information names its C file, whose name is the build's own,
// and the folder clang ran in. And another build may be reading it by name: GNU ar takes each
// object's size from its name and then copies that many bytes from the file it opened, so a
// rename over it had ar copy too few bytes, "file truncated", or too many, into an archive the
// host's linker couldn't read. So a file in the cache is never replaced: the first build to put
// one there wins, and the rest throw theirs away. A rename onto a file can't do that; a hard
// link can, which fails if the name is taken, and Windows' MoveFileEx does without being asked
// to replace. On Windows, a file a scanner has open just after it's written can't be moved for
// a moment, so that's tried again.
Placed place_new(const std::string& temp, const std::string& to) {
#ifdef _WIN32
    std::error_code ec;
    fs::path from_path = long_path(temp), to_path = long_path(to);
    for (int attempt = 0;; attempt++) {
        if (MoveFileExW(from_path.c_str(), to_path.c_str(), 0)) return Placed::placed;
        DWORD e = GetLastError();
        if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS) break;
        // Held open by a scanner, or the name is a file another build's trim is deleting.
        if ((e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_LOCK_VIOLATION) && attempt < 100) {
            Sleep(10);
            continue;
        }
        break;
    }
    fs::remove(from_path, ec);
    return plain_file(to_path) ? Placed::already_there : Placed::failed;
#else
    if (::link(temp.c_str(), to.c_str()) == 0) {
        ::unlink(temp.c_str());
        return Placed::placed;
    }
    // A file system without hard links, such as FAT, gets a rename after a look, which replaces a
    // file that another build put there in between.
    if (errno != EEXIST && !plain_file(to) && ::rename(temp.c_str(), to.c_str()) == 0) return Placed::placed;
    ::unlink(temp.c_str());
    return plain_file(to) ? Placed::already_there : Placed::failed;
#endif
}

// Reads the command lines `clang -###` prints, which quote every argument and escape `"`, `\`
// and `$` with a backslash.
std::vector<std::vector<std::string>> parse_commands(const std::string& text) {
    std::vector<std::vector<std::string>> commands;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string_view line(text.data() + pos, end - pos);
        pos = end + 1;
        std::size_t i = line.find_first_not_of(' ');
        if (i == std::string_view::npos || line[i] != '"') continue;
        std::vector<std::string> args;
        while (i < line.size()) {
            if (line[i] == ' ' || line[i] == '\r') {
                i++;
                continue;
            }
            std::string arg;
            if (line[i] == '"') {
                i++;
                while (i < line.size() && line[i] != '"') {
                    if (line[i] == '\\' && i + 1 < line.size()) i++;
                    arg += line[i++];
                }
                i++;
            } else {
                while (i < line.size() && line[i] != ' ' && line[i] != '\r') arg += line[i++];
            }
            args.push_back(std::move(arg));
        }
        commands.push_back(std::move(args));
    }
    return commands;
}

// Replaces every occurrence of `from` in each argument with `to`, and returns how many there were.
int substitute(std::vector<std::string>& args, const std::string& from, const std::string& to) {
    int count = 0;
    for (std::string& a : args) {
        for (std::size_t at = a.find(from); at != std::string::npos; at = a.find(from, at + to.size())) {
            a.replace(at, from.size(), to);
            count++;
        }
    }
    return count;
}

const char* const kLinkInputs = "{calx-inputs}";  // stands for every object, however many
const char* const kLinkOutput = "{calx-output}";

// The environment clang reads to find the C runtime and the system libraries.
const char* const kLinkEnv[] = {"VCToolsInstallDir", "VCINSTALLDIR", "VSINSTALLDIR", "WindowsSdkDir",
                                "WindowsSDKVersion", "UniversalCRTSdkDir", "UCRTVersion", "LIB",
                                "LIBRARY_PATH", "SDKROOT"};

void print_command(const std::vector<std::string>& argv) {
    for (const std::string& a : argv) std::fprintf(stderr, "%s ", a.c_str());
    std::fputc('\n', stderr);
}

void print_file(const std::string& path) {
    std::string text;
    if (read_file(path, text)) std::fwrite(text.data(), 1, text.size(), stderr);
}

// Links `inputs` into `output`. For a link, clang's driver only works out the linker's command
// line, which costs about 18 ms of starting clang each time. So the first link asks it once with
// `-###`, and caches the answer as a template, and later links run the linker straight from it
// (D64). If a cached command fails, say because Visual Studio moved, the driver works it out again.
// Windows starts no program with a command line over 32,767 characters, and a link of a few hundred
// modules from a cache with a long path passes that: Calcite's server, 320 objects, came to 38,334
// (CLX-208). Then its arguments go in the response file `rsp`, which clang and lld-link both read
// as `@rsp`, quoted as a Windows command line is.
static std::vector<std::string> fit_command(const std::vector<std::string>& args, const std::string& rsp) {
#ifdef _WIN32
    std::size_t n = 0;
    for (const std::string& a : args) n += a.size() + 3;
    if (n < 30000 || args.empty()) return args;
    std::string text;
    for (std::size_t i = 1; i < args.size(); i++) {
        const std::string& a = args[i];
        if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) {
            text += a;
        } else {
            text += '"';
            std::size_t backslashes = 0;
            for (char c : a) {
                if (c == '\\') {
                    backslashes++;
                    continue;
                }
                text.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
                text += c;
                backslashes = 0;
            }
            text.append(backslashes * 2, '\\');
            text += '"';
        }
        text += '\n';
    }
    if (!write_file_atomic(rsp, text)) return args;
    // The clang driver reads a response file as a Unix shell would, backslashes and all, unless
    // told otherwise; lld-link takes the same flag. ld.lld linking for mingw-w64 has no such flag,
    // and on Windows reads one as a Windows command line already.
    if (fs::path(args[0]).stem() == "ld.lld") return {args[0], "@" + rsp};
    return {args[0], "--rsp-quoting=windows", "@" + rsp};
#else
    (void)rsp;
    return args;
#endif
}

std::string link_template_path(const Toolchain& tc, const std::vector<std::string>& link_flags) {
    std::vector<std::string> key_text = {"link", tc.identity};
    key_text.insert(key_text.end(), link_flags.begin(), link_flags.end());
    for (const char* name : kLinkEnv) key_text.push_back(std::string(name) + "=" + env(name));
    std::vector<std::string_view> key_parts(key_text.begin(), key_text.end());
    return (fs::path(tc.cache) / "link" / (hash_hex(key_parts) + ".txt")).string();
}

// Pre-probes `clang -###` with placeholder inputs/output so the cached linker template is ready
// before `link_program` runs on a cold cache.
void prewarm_link_template(const Toolchain& tc, const std::vector<std::string>& link_flags) {
    std::string template_path = link_template_path(tc, link_flags);
    if (file_exists(template_path)) return;
    std::string fake_in = "__calx_probe_in__.o";
    std::string fake_out = "__calx_probe_out__";
    std::vector<std::string> ask = {tc.clang, fake_in, "-o", fake_out};
    ask.insert(ask.end(), link_flags.begin(), link_flags.end());
#ifdef __APPLE__
    if (std::find(link_flags.begin(), link_flags.end(), "-flto=thin") != link_flags.end()) {
        ask.push_back("-Wl,-object_path_lto," + fake_out + ".lto");
    }
#endif
    ask.push_back("-###");
    std::string log = (fs::path(tc.cache) / "link" / ("probe-" + unique_stamp() + ".log")).string();
    make_dirs(fs::path(log).parent_path());
    std::vector<std::vector<std::string>> commands;
    if (run_to_file(ask, log) == 0) {
        std::string text;
        if (read_file(log, text)) commands = parse_commands(text);
    }
    std::error_code ec;
    fs::remove(long_path(log), ec);
    if (commands.size() != 1 || commands[0].empty()) return;
    std::vector<std::string> args = commands[0];
#ifdef _WIN32
    if (!file_exists(args[0]) && file_exists(args[0] + ".exe")) args[0] += ".exe";
#endif
    auto first = std::find(args.begin(), args.end(), fake_in);
    if (first == args.end()) return;
    std::vector<std::string> tmpl(args.begin(), first);
    tmpl.push_back(kLinkInputs);
    tmpl.insert(tmpl.end(), first + 1, args.end());
    if (std::count(tmpl.begin(), tmpl.end(), fake_in) != 0) return;
    if (substitute(tmpl, fake_out, kLinkOutput) < 1) return;
    std::string text;
    for (const std::string& a : tmpl) text += a + "\n";
    if (!text.empty()) text.pop_back();
    write_cache_file(template_path, text);
}

bool link_program(const Toolchain& tc, const std::vector<std::string>& inputs, const std::string& output,
                  const std::vector<std::string>& link_flags, bool verbose) {
    // An object another build's trim deleted is made again by the caller, which links once more,
    // so it isn't an error to print: clang would say the file is missing.
    for (const std::string& in : inputs) {
        if (!file_exists(in)) return false;
    }
    std::vector<std::string> driver = {tc.clang};
    driver.insert(driver.end(), inputs.begin(), inputs.end());
    driver.push_back("-o");
    driver.push_back(output);
    driver.insert(driver.end(), link_flags.begin(), link_flags.end());
#ifdef __APPLE__
    // ThinLTO's objects kept in a folder beside the output, as the debug map dsymutil reads names
    // them; otherwise they're all /tmp/lto.tmp, and gone. lld hardlinks them from its cache. Named
    // for the output, so the saved command below stands for every link.
    if (std::find(link_flags.begin(), link_flags.end(), "-flto=thin") != link_flags.end()) {
        driver.push_back("-Wl,-object_path_lto," + output + ".lto");
    }
#endif

    std::string template_path = link_template_path(tc, link_flags);
    std::string log = output + ".log";
    std::string rsp = output + ".rsp";
    std::error_code ec;

    // Runs a step of the link, its output to `to` or the compiler's own, through a response file
    // when it's too long for a command line. The linker itself is done when it says it is.
    auto run = [&](const std::vector<std::string>& args, const std::string* to, bool linker = false) {
        std::vector<std::string> fit = fit_command(args, rsp);
        int status = linker ? run_linker(fit, to) : to ? run_to_file(fit, *to) : run_process(fit);
        if (fit != args) fs::remove(rsp, ec);
        return status;
    };
    // The driver linking by itself, the last thing to try, which says so if it can't even start.
    auto by_driver = [&]() {
        if (verbose) print_command(driver);
        int status = run(driver, nullptr);
        if (status < 0) std::fprintf(stderr, "calx: couldn't start %s to link\n", tc.clang.c_str());
        return status == 0;
    };

    auto fill = [&](const std::vector<std::string>& tmpl) {
        std::vector<std::string> args;
        for (const std::string& a : tmpl) {
            if (a == kLinkInputs) args.insert(args.end(), inputs.begin(), inputs.end());
            else args.push_back(a);
        }
        substitute(args, kLinkOutput, output);
        return args;
    };

    std::string saved;
    if (read_file(template_path, saved)) {
        std::vector<std::string> args;
        std::size_t pos = 0;
        while (pos < saved.size()) {
            std::size_t end = saved.find('\n', pos);
            if (end == std::string::npos) end = saved.size();
            args.push_back(saved.substr(pos, end - pos));
            pos = end + 1;
        }
        args = fill(std::move(args));
        if (verbose) print_command(args);
        if (!args.empty() && run(args, &log, true) == 0) {
            if (verbose) print_file(log);
            fs::remove(log, ec);
            return true;
        }
        fs::remove(log, ec);
        fs::remove(template_path, ec);
    }

    // Ask the driver for the linker's command line.
    std::vector<std::string> ask = driver;
    ask.push_back("-###");
    std::vector<std::vector<std::string>> commands;
    if (run(ask, &log) == 0) {
        std::string text;
        if (read_file(log, text)) commands = parse_commands(text);
    }
    fs::remove(log, ec);
    if (commands.size() == 1 && !commands[0].empty()) {
        std::vector<std::string> args = commands[0];
#ifdef _WIN32
        // `-###` names the linker without `.exe`, which CreateProcess needs.
        if (!file_exists(args[0]) && file_exists(args[0] + ".exe")) args[0] += ".exe";
#endif
        if (verbose) print_command(args);
        int status = run(args, nullptr, true);
        if (status > 0) return false;
        if (status < 0) return by_driver();
        // Cached only if the inputs appear once each, whole and in order, so one placeholder can
        // stand for them, and the template rebuilds this command.
        std::vector<std::string> tmpl;
        auto first = std::find(args.begin(), args.end(), inputs.empty() ? std::string() : inputs[0]);
        bool exact = !inputs.empty() && first != args.end() &&
                     static_cast<std::size_t>(args.end() - first) >= inputs.size() &&
                     std::equal(inputs.begin(), inputs.end(), first);
        if (exact) {
            tmpl.assign(args.begin(), first);
            tmpl.push_back(kLinkInputs);
            tmpl.insert(tmpl.end(), first + static_cast<std::ptrdiff_t>(inputs.size()), args.end());
            for (const std::string& in : inputs) exact = exact && std::count(tmpl.begin(), tmpl.end(), in) == 0;
            exact = exact && substitute(tmpl, output, kLinkOutput) >= 1;
        }
        if (exact && fill(tmpl) == args) {
            std::string text;
            for (const std::string& a : tmpl) text += a + "\n";
            text.pop_back();
            fs::create_directories(fs::path(template_path).parent_path(), ec);
            write_file_atomic(template_path, text);
        }
        return true;
    }
    return by_driver();
}

bool link_wasm(const Toolchain& tc, const std::vector<std::string>& inputs, const std::string& output,
               const std::vector<std::string>& link_flags, bool verbose) {
    for (const std::string& in : inputs) {
        if (!file_exists(in)) return false;
    }
    std::vector<std::string> cmd = {tc.wasm_ld};
    if (tc.wasm_ld_is_lld) {
        cmd.push_back("-flavor");
        cmd.push_back("wasm");
    }
    cmd.insert(cmd.end(), link_flags.begin(), link_flags.end());
    cmd.insert(cmd.end(), inputs.begin(), inputs.end());
    cmd.push_back("-o");
    cmd.push_back(output);
    if (verbose) print_command(cmd);
    std::string rsp = output + ".rsp";
    std::error_code ec;
    std::vector<std::string> fit = fit_command(cmd, rsp);
    int status = run_process(fit);
    if (fit != cmd) fs::remove(rsp, ec);
    if (status < 0) std::fprintf(stderr, "calx: couldn't start %s to link wasm32\n", tc.wasm_ld.c_str());
    return status == 0;
}

// What the cache keeps (D64). On Windows a debug program and its PDB take under 1 MB, and a
// release one about 7 MB, mostly the static C runtime's debug info.
constexpr std::size_t kKeepPrograms = 64;
constexpr std::uintmax_t kProgramBytes = 256u << 20;
// Whether standard error is a terminal someone is watching.
static bool stderr_is_terminal() {
#ifdef _WIN32
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != 0;
#else
    return isatty(2) != 0;
#endif
}

constexpr std::size_t kKeepObjects = 1024;
constexpr std::uintmax_t kObjectBytes = 256u << 20;
}  // namespace

// A static library's header beside it in the cache, `<hash>.lib.h`, was written with
// write_file_atomic, whose rename replaces the file: on Windows that fails while another build has
// it open, reading it to compare or putting its own there, so one of several builds of the same
// library at once failed with "can't write". So it's put there as the cache's other files are, by
// place_new, which never replaces one; a file there already is as good as this one when it holds
// the same bytes, as it does, since the name is the hash of the library the header was made with.
// One that differs, left by a build of a calx that wrote it otherwise, is replaced, again a few
// times while another build has it open.
bool write_file_direct(const std::string& path, std::string_view data) {
#ifdef _WIN32
    fs::path to = long_path(path);
    HANDLE h = CreateFileW(to.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = data.data();
    std::size_t left = data.size();
    bool ok = true;
    while (left > 0) {
        DWORD want = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 30)), wrote = 0;
        if (!WriteFile(h, p, want, &wrote, nullptr) || wrote == 0) {
            ok = false;
            break;
        }
        p += wrote;
        left -= wrote;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(to.c_str());
    return ok;
#else
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    return ::close(fd) == 0;
#endif
}

bool write_cache_file(const std::string& path, const std::string& data) {
    std::string there;
    if (read_file(path, there) && there == data) return true;
    std::string temp = path + ".tmp" + unique_stamp();
    {
        std::ofstream out(long_path(temp), std::ios::binary);
        if (!out) return false;
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!out) {
            out.close();
            std::error_code ec;
            fs::remove(long_path(temp), ec);
            return false;
        }
    }
    switch (place_new(temp, path)) {
    case Placed::placed: return true;
    case Placed::failed: return false;
    case Placed::already_there: break;
    }
    for (int attempt = 0; attempt < 50; attempt++) {
        if (read_file(path, there) && there == data) return true;
        if (write_file_atomic(path, data)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

const std::chrono::minutes kCacheGrace{10};

namespace {

// Marks a cached file as just used, for trim, skipping the write when it was already marked
// within the last 5 minutes (kCacheGrace is 10 minutes).
void touch(const std::string& path) {
    Stamp s = stamp_of(path);
    if (!s.ok) return;
#ifdef _WIN32
    constexpr std::int64_t kTouchAfter = 5LL * 60 * 10'000'000;
#else
    constexpr std::int64_t kTouchAfter = 5LL * 60 * 1'000'000'000;
#endif
    if (s.time >= stamp_now() - kTouchAfter) return;
    std::error_code ec;
    fs::last_write_time(long_path(path), fs::file_time_type::clock::now(), ec);
}

// Single-syscall existence + lazy touch check for cached objects.
bool cache_hit_touch(const std::string& path) {
    Stamp s = stamp_of(path);
    if (!s.ok) return false;
#ifdef _WIN32
    constexpr std::int64_t kTouchAfter = 5LL * 60 * 10'000'000;
#else
    constexpr std::int64_t kTouchAfter = 5LL * 60 * 1'000'000'000;
#endif
    if (s.time < stamp_now() - kTouchAfter) {
        std::error_code ec;
        fs::last_write_time(long_path(path), fs::file_time_type::clock::now(), ec);
    }
    return true;
}

// A stamp-keyed digest of one or more runtime files, cached under `cache/abi/` so warm and
// incremental builds avoid reading and hashing hundreds of KB of unchanged runtime C/H files.
bool cached_files_digest(const std::string& cache, std::string_view tag, const std::vector<fs::path>& paths,
                         std::string& out_digest, std::vector<std::string>* out_texts = nullptr) {
    std::string id;
    for (const fs::path& p : paths) {
        Stamp s = stamp_of(p.string());
        if (!s.ok) return false;
        if (!id.empty()) id += '\n';
        id += p.string() + "|" + std::to_string(s.size) + "|" + std::to_string(s.time);
    }
    if (!out_texts) {
        fs::path saved = fs::path(cache) / "abi" / (hash_hex({"rt-dig", tag, id}) + ".txt");
        if (read_file(saved.string(), out_digest) && out_digest.size() == 32) return true;
        std::vector<std::string> texts;
        texts.reserve(paths.size());
        for (const fs::path& p : paths) {
            texts.emplace_back();
            if (!read_file(p.string(), texts.back())) return false;
        }
        std::vector<std::string_view> parts;
        parts.reserve(texts.size() + 1);
        parts.push_back(tag);
        for (const std::string& t : texts) parts.push_back(t);
        out_digest = hash_hex(parts);
        make_dirs(saved.parent_path());
        write_cache_file(saved.string(), out_digest);
        return true;
    }
    out_texts->clear();
    out_texts->reserve(paths.size());
    for (const fs::path& p : paths) {
        out_texts->emplace_back();
        if (!read_file(p.string(), out_texts->back())) return false;
    }
    std::vector<std::string_view> parts;
    parts.reserve(out_texts->size() + 1);
    parts.push_back(tag);
    for (const std::string& t : *out_texts) parts.push_back(t);
    out_digest = hash_hex(parts);
    return true;
}

enum class CompileLock { acquired, busy, unavailable };

// Keep lock files outside obj/: trimming an open lock file can split the lock in two.
struct CompileLockGuard {
    CompileLockGuard() = default;
    CompileLockGuard(const CompileLockGuard&) = delete;
    CompileLockGuard& operator=(const CompileLockGuard&) = delete;

    CompileLock try_acquire(const fs::path& path) {
#ifdef _WIN32
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return CompileLock::unavailable;
        OVERLAPPED at{};
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at)) {
            DWORD error = GetLastError();
            CloseHandle(h);
            return error == ERROR_LOCK_VIOLATION ? CompileLock::busy : CompileLock::unavailable;
        }
        handle = h;
#else
        int f = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (f < 0) return CompileLock::unavailable;
        int status;
        do { status = flock(f, LOCK_EX | LOCK_NB); } while (status < 0 && errno == EINTR);
        if (status < 0) {
            int error = errno;
            ::close(f);
            return error == EWOULDBLOCK || error == EAGAIN ? CompileLock::busy : CompileLock::unavailable;
        }
        fd = f;
#endif
        return CompileLock::acquired;
    }

    ~CompileLockGuard() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
        if (fd >= 0) ::close(fd);
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
};

// Keeps the most recently used entries of a cache folder, up to `keep` of them and `budget`
// bytes, and deletes the rest. The newest entry always stays. An entry is every file whose name
// starts with the same 32-digit hash, such as a program and its PDB.
Trimmed trim(const fs::path& dir, std::size_t keep, std::uintmax_t budget) {
    struct Entry {
        // Not {}: libstdc++'s file clock counts from 2174, so {} is later than any real time.
        fs::file_time_type newest = fs::file_time_type::min();
        std::uintmax_t bytes = 0;
    };
    struct File {
        std::string hash;
        fs::path path;
        std::uintmax_t bytes;
    };
    std::error_code ec;
    std::unordered_map<std::string, Entry> by_hash;
    std::vector<File> files;
    Trimmed r;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) {
        std::string name = e.path().filename().string();
        if (name.size() < 32) continue;
        fs::file_time_type t = e.last_write_time(ec);
        // A folder with one C file is what a `CALX_PGO` build that was stopped left behind.
        if (!ec && e.is_directory(ec) && t < fs::file_time_type::clock::now() - std::chrono::hours(1)) {
            std::error_code gone;
            fs::remove(e.path() / "calx.c", gone);
            fs::remove(e.path(), gone);
        }
        if (!e.is_regular_file(ec)) continue;
        std::string hash = name.substr(0, 32);
        std::uintmax_t size = e.file_size(ec);
        if (ec) size = 0;
        files.push_back({hash, e.path(), size});
        Entry& entry = by_hash[hash];
        if (t > entry.newest) entry.newest = t;
        entry.bytes += size;
        r.left += size;
    }
    if (by_hash.size() <= keep && r.left <= budget) return r;
    std::vector<std::pair<std::string, Entry>> entries(by_hash.begin(), by_hash.end());
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.second.newest > b.second.newest; });
    std::vector<std::string> old;
    std::uintmax_t kept = 0;
    // Another build may have just reused an entry it's about to link, so nothing used in the last
    // few minutes goes, even past the limits: a test suite's builds side by side use more.
    fs::file_time_type recent = fs::file_time_type::clock::now() - kCacheGrace;
    for (std::size_t i = 0; i < entries.size(); i++) {
        kept += entries[i].second.bytes;
        if (i > 0 && (i >= keep || kept > budget) && entries[i].second.newest < recent) old.push_back(entries[i].first);
    }
    if (old.empty()) return r;
    std::sort(old.begin(), old.end());
    // Another build may have marked an entry as used since the listing, so its files' times are
    // read again just before it goes, and an entry with any file used since stays whole: a
    // program isn't kept without its PDB.
    std::vector<std::string> used;
    for (const File& f : files) {
        if (!std::binary_search(old.begin(), old.end(), f.hash)) continue;
        fs::file_time_type t = fs::last_write_time(f.path, ec);
        if (!ec && t >= recent) used.push_back(f.hash);
    }
    std::sort(used.begin(), used.end());
    for (const File& f : files) {
        if (std::binary_search(old.begin(), old.end(), f.hash) && !std::binary_search(used.begin(), used.end(), f.hash) &&
            fs::remove(f.path, ec)) {
            r.freed += f.bytes;
            r.left -= f.bytes;
        }
    }
    return r;
}

}  // namespace

Trimmed trim_cache(const std::string& dir, std::size_t keep, std::uintmax_t budget) { return trim(dir, keep, budget); }

void trim_test_files(const std::string& cache) {
    fs::path records = fs::path(cache) / "affected", mark = records / ".trimmed";
    std::error_code ec;
    auto now = fs::file_time_type::clock::now();
    auto last = fs::last_write_time(mark, ec);
    if (!ec && now - last < std::chrono::seconds(30)) return;
    if (ec) write_file_atomic(mark.string(), "");
    else fs::last_write_time(mark, now, ec);
    // One that a run was killed in the middle of writing never got its name.
    auto older = [&](const fs::directory_entry& e, auto age) {
        std::error_code tec;
        auto t = e.last_write_time(tec);
        return !tec && now - t > age;
    };
    std::vector<fs::path> gone;
    for (const fs::directory_entry& e : fs::directory_iterator(records, ec)) {
        if (e.path().filename().string().find(".tmp") != std::string::npos && older(e, kCacheGrace)) gone.push_back(e.path());
    }
    // A folder's time is that of the last test that began or ended in it.
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(cache) / "tests", ec)) {
        if (older(e, std::chrono::hours(48))) gone.push_back(e.path());
    }
    for (const fs::path& p : gone) fs::remove_all(p, ec);
    std::string mb = env("CALX_CACHE_MB");
    unsigned long long megabytes = mb.empty() ? 0 : std::strtoull(mb.c_str(), nullptr, 10);
    if (megabytes > 0) trim(records, static_cast<std::size_t>(-1), static_cast<std::uintmax_t>(megabytes) << 20);
    else trim(records, 2048, std::uintmax_t{256} << 20);
}

std::string compiler_hash(const Toolchain& tc) {
    fs::path exe = self_exe();
    std::error_code ec;
    auto size = fs::file_size(exe, ec);
    if (ec) return {};
    auto time = static_cast<long long>(fs::last_write_time(exe, ec).time_since_epoch().count());
    if (ec) return {};
    std::string id = exe.string() + "|" + std::to_string(size) + "|" + std::to_string(time);
    fs::path saved = fs::path(tc.cache) / "abi" / (hash_hex({"compiler", id}) + ".txt");
    std::string self;
    if (!read_file(saved.string(), self) || self.size() != 32) {
        std::string bytes;
        if (!read_file(exe.string(), bytes)) return {};
        self = hash_hex({"compiler-bytes", bytes});
        fs::create_directories(saved.parent_path(), ec);
        write_file_atomic(saved.string(), self);
    }
    return self;
}

namespace {

// The runtime as a library sees it (D123): every function calx_rt.h declares with `CX_FN`, in
// order, and a hash of the compiler and the header, which a library and the program that opens it
// must share, since the compiler decides how Calx values are laid out and passed. The compiler's
// part is a hash of its own bytes, kept in the cache under its size and time, so it's read once.
struct RuntimeApi {
    std::vector<std::string> fns;
    std::uint64_t abi = 0;
};

bool runtime_api(const Toolchain& tc, const std::string& header, RuntimeApi& api) {
    for (std::size_t at = header.find("CX_FN("); at != std::string::npos; at = header.find("CX_FN(", at + 1)) {
        // A declaration starts its line, after at most an attribute: not the macro's own
        // definition, nor a comment that names it.
        std::size_t line = header.rfind('\n', at);
        line = line == std::string::npos ? 0 : line + 1;
        std::string_view before(header.data() + line, at - line);
        bool attr = before.size() > 18 && before.substr(0, 15) == "__attribute__((" &&
                    before.substr(before.size() - 3) == ")) " && before.find_first_of(";/#") == std::string_view::npos;
        if (!before.empty() && before != "CX_COLD " && !attr) continue;
        // `CX_FN(ret, name, (params))`: the name is after the first comma.
        std::size_t comma = header.find(',', at);
        if (comma == std::string::npos) return false;
        std::size_t b = comma + 1;
        while (b < header.size() && header[b] == ' ') b++;
        std::size_t e = b;
        while (e < header.size() && (std::isalnum(static_cast<unsigned char>(header[e])) || header[e] == '_')) e++;
        if (e == b) return false;
        api.fns.push_back(header.substr(b, e - b));
    }
    std::string self = compiler_hash(tc);
    if (self.empty()) return false;
    std::string h = hash_hex({"abi", self, header});
    api.abi = std::stoull(h.substr(0, 16), nullptr, 16);
    return true;
}

std::string hex64(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llxull", static_cast<unsigned long long>(v));
    return buf;
}

// A program that opens libraries holds the address of each runtime function, in the header's
// order, after the empty table every table starts at.
std::string runtime_table_c(const RuntimeApi& api) {
    std::string s = "/* The runtime functions a library takes from this program (D123). */\n#include \"calx_rt.h\"\n\n"
                    "void* const cx_runtime_fns[] = {\n    (void*)cx_table_empty,\n";
    for (const std::string& f : api.fns) s += "    (void*)&" + f + ",\n";
    s += "};\nconst cx_usize cx_runtime_count = " + std::to_string(api.fns.size()) + ";\nconst cx_u64 cx_runtime_abi = " +
         hex64(api.abi) + ";\n";
    return s;
}

// A library's pointers to those functions, which `attach` fills in, and `cx_library`, the one
// symbol it exports, which says what it was built with and lists what it exports.
std::string library_attach_c(const RuntimeApi& api) {
    std::string s = "/* This library's pointers to the runtime functions of the program that opens it (D123). */\n"
                    "#include \"calx_rt.h\"\n\nconst cx_u8* cx_table_empty_at;\n";
    for (const std::string& f : api.fns) s += "__typeof__(" + f + ") " + f + ";\n";
    s += "\nstatic void attach(void* const* f) {\n    cx_table_empty_at = (const cx_u8*)f[0];\n";
    for (std::size_t i = 0; i < api.fns.size(); i++) {
        s += "    " + api.fns[i] + " = (__typeof__(" + api.fns[i] + "))f[" + std::to_string(i + 1) + "];\n";
    }
    s += "}\n\nconst cx_lib_export* cx_lib_exports(cx_usize* count);\n\n"
         "#ifdef _WIN32\n__declspec(dllexport)\n#else\n__attribute__((visibility(\"default\")))\n#endif\n"
         "const cx_lib_info cx_library = {" + hex64(api.abi) + ", " + std::to_string(api.fns.size()) +
         ", attach, cx_lib_exports, (const void*)&cx_global_cell};\n";
    return s;
}

}  // namespace

const char* library_suffix(Target t) { return lib_suffix(t.os); }

std::vector<std::string> library_files(Target t, const Linking& linking) {
    std::vector<std::string> out;
    for (const std::string& dir : linking.folders) {
        for (const std::string& lib : linking.libraries) {
            std::vector<std::string> names;
            if (t.os == Os::windows) {
                // Visual Studio's linker takes `mpv.lib`; mingw's lld `libmpv.dll.a` or `libmpv.a` too.
                names = {lib + ".lib", "lib" + lib + ".dll.a", lib + ".dll.a", "lib" + lib + ".a", "lib" + lib + ".lib"};
            } else if (apple(t)) {
                names = {"lib" + lib + ".tbd", "lib" + lib + ".dylib", "lib" + lib + ".a"};
            } else {
                names = {"lib" + lib + ".so", "lib" + lib + ".a"};
            }
            for (const std::string& n : names) {
                std::string path = dir + "/" + n;
                std::error_code ec;
                if (fs::is_regular_file(long_path(path), ec)) out.push_back(path);
            }
        }
    }
    return out;
}

std::vector<std::string> linked_libraries(const Linking& linking) {
    std::vector<std::string> all = linking.libraries;
    for (const char* lib : {"c", "m", "pthread", "dl", "rt", "stdc++", "c++", "c++abi", "gcc", "gcc_s", "gcc_eh", "unwind"}) {
        if (std::find(all.begin(), all.end(), lib) == all.end()) all.push_back(lib);
    }
    return all;
}

void add_library_folders(const std::vector<std::string>& folders) {
    if (folders.empty()) return;
#ifdef _WIN32
    const char* name = "PATH";
    const char* sep = ";";
#elif defined(__APPLE__)
    const char* name = "DYLD_FALLBACK_LIBRARY_PATH";
    const char* sep = ":";
#else
    const char* name = "LD_LIBRARY_PATH";
    const char* sep = ":";
#endif
    std::string value;
    for (const std::string& f : folders) value += (value.empty() ? "" : sep) + f;
    std::string was = env(name);
#ifdef __APPLE__
    // Unset, it stands for these, which setting it would otherwise lose.
    if (was.empty()) {
        std::string home = env("HOME");
        was = (home.empty() ? "" : home + "/lib:") + "/usr/local/lib:/usr/lib";
    }
#endif
    if (!was.empty()) value += sep + was;
#ifdef _WIN32
    SetEnvironmentVariableW(L"PATH", widen(value).c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

namespace {

// Whether the file at `path` holds what the file at `from` does, with `patch` in place of its
// bytes at `patch_at`. Both are read a block at a time into the same two buffers: a whole
// program that embeds 16 MB, read into memory zeroed first, took a cached build of it 5 ms more
// than this, and a mapping is slower still, at a page fault for each 4 KB (CLX-241).
bool same_file(const std::string& path, const std::string& from, std::size_t patch_at = 0, std::string_view patch = {}) {
    InFile a(path), b(from);
    if (!a.ok() || !b.ok() || a.size() != b.size() || patch_at + patch.size() > b.size()) return false;
    std::unique_ptr<char[]> blocks(new char[2 * kBlock]);
    char* x = blocks.get();
    char* y = x + kBlock;
    for (std::uint64_t at = 0; at < a.size();) {
        std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kBlock, a.size() - at));
        if (a.fill(x, want) != static_cast<long long>(want) || b.fill(y, want) != static_cast<long long>(want)) return false;
        // The part of the patch in this block, if any.
        std::uint64_t lo = std::max<std::uint64_t>(at, patch_at), hi = std::min<std::uint64_t>(at + want, patch_at + patch.size());
        if (lo < hi) std::memcpy(y + (lo - at), patch.data() + (lo - patch_at), static_cast<std::size_t>(hi - lo));
        if (std::memcmp(x, y, want) != 0) return false;
        at += want;
    }
    return true;
}

#ifdef _WIN32
// A file mapped into memory, to read a few parts of: a program's headers. The cache's programs
// are only ever replaced whole by a rename, never written in place, so it can't change under it.
class MappedFile {
public:
    explicit MappedFile(const std::string& path) {
        HANDLE f = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER size;
        if (GetFileSizeEx(f, &size) && size.QuadPart > 0) {
            if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
                data_ = static_cast<const char*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
                if (data_) size_ = static_cast<std::size_t>(size.QuadPart);
                CloseHandle(m);
            }
        }
        CloseHandle(f);
    }
    ~MappedFile() {
        if (data_) UnmapViewOfFile(data_);
    }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool ok() const { return data_ != nullptr; }
    std::string_view bytes() const { return data_ ? std::string_view(data_, size_) : std::string_view(); }

private:
    const char* data_ = nullptr;
    std::size_t size_ = 0;
};
#endif

}  // namespace

bool place_build(const std::string& built, const std::string& out, std::string& error) {
    std::error_code ec;
    // The output's folder is made if it isn't there, as `-o build/app` expects.
    fs::path parent = fs::path(out).parent_path();
    if (!parent.empty()) make_dirs(long_path(parent.string()));
    // A file that already holds what it would get is left as it is, but for its time, which is
    // now, as a build's output's is. Writing a program on Windows has it scanned again, which took
    // a small program's build 20 ms, and a program that's running can't be written over. What it
    // would get is the file at `from`, with `patch` at `patch_at`.
    auto put = [&](const std::string& path, const std::string& from, std::size_t patch_at = 0, std::string_view patch = {}) {
        if (same_file(path, from, patch_at, patch)) {
            fs::last_write_time(long_path(path), fs::file_time_type::clock::now(), ec);
            return true;
        }
        std::string bytes;
        if (!read_file(from, bytes) || patch_at + patch.size() > bytes.size()) {
            error = "can't read " + from;
            return false;
        }
        bytes.replace(patch_at, patch.size(), patch);
        if (!write_file_atomic(path, bytes)) {
            error = "can't write " + path;
            return false;
        }
        return true;
    };
#ifndef _WIN32
#ifdef __APPLE__
    // The DWARF beside the program in the cache goes in the bundle debuggers look for beside it,
    // `out.dSYM`, where the runtime's traces read it too (CLX-278).
    if (file_exists(built + ".dwarf")) {
        fs::path dwarf = fs::path(out + ".dSYM") / "Contents" / "Resources" / "DWARF";
        make_dirs(dwarf.string());
        if (!put((dwarf / fs::path(out).filename()).string(), built + ".dwarf")) return false;
    }
#endif
#ifdef __linux__
    // Copy-on-write clone (btrfs/xfs) onto a temp file and atomic rename: instant even for 76 MB
    // debug binaries, avoids reading both files in same_file, and succeeds even if `out` is running.
    {
        int src_fd = ::open(built.c_str(), O_RDONLY | O_CLOEXEC);
        if (src_fd >= 0) {
            struct stat st;
            if (::fstat(src_fd, &st) == 0) {
                std::string tmp = out + ".tmp" + unique_stamp();
                int dst_fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 0777);
                if (dst_fd >= 0) {
                    bool cloned = ::ioctl(dst_fd, FICLONE, src_fd) == 0;
                    if (cloned) ::fchmod(dst_fd, st.st_mode & 0777);
                    ::close(dst_fd);
                    if (cloned && ::rename(tmp.c_str(), out.c_str()) == 0) {
                        ::close(src_fd);
                        return true;
                    }
                    ::unlink(tmp.c_str());
                }
            }
            ::close(src_fd);
        }
    }
#endif
    if (same_file(out, built)) {
        fs::last_write_time(long_path(out), fs::file_time_type::clock::now(), ec);
        return true;
    }
    // Copied, so it keeps its permission to run.
    fs::copy_file(long_path(built), long_path(out), fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "can't write " + out + ": " + ec.message();
        return false;
    }
    (void)put;
#else
    // The image names its PDB by the path it was linked with, in the cache, which a later build
    // can trim. So the PDB goes beside it as `out.pdb`, and the image names that instead: the
    // name alone, which debuggers and dbghelp look for beside the image.
    MappedFile built_file(built);
    if (!built_file.ok()) {
        error = "can't read " + built;
        return false;
    }
    std::string_view image = built_file.bytes();
    auto u16 = [&](std::size_t at) -> std::uint32_t {
        return at + 2 <= image.size() ? static_cast<unsigned char>(image[at]) | static_cast<unsigned char>(image[at + 1]) << 8 : 0;
    };
    auto u32 = [&](std::size_t at) -> std::uint32_t { return u16(at) | u16(at + 2) << 16; };
    std::size_t pe = u32(0x3C);
    if (pe + 4 > image.size() || image.compare(pe, 4, std::string_view("PE\0\0", 4)) != 0) return put(out, built);
    std::size_t opt = pe + 24;
    std::size_t dirs = opt + (u16(opt) == 0x20B ? 112 : 96);
    std::uint32_t debug_rva = u32(dirs + 6 * 8), debug_size = u32(dirs + 6 * 8 + 4);
    std::size_t sections = opt + u16(pe + 20), count = u16(pe + 6);
    std::size_t debug = 0;
    for (std::size_t i = 0; i < count; i++) {
        std::size_t s = sections + 40 * i;
        std::uint32_t vsize = u32(s + 8), va = u32(s + 12), rsize = u32(s + 16), raw = u32(s + 20);
        if (debug_rva >= va && debug_rva < va + std::max(vsize, rsize)) debug = debug_rva - va + raw;
    }
    if (!debug) return put(out, built);
    for (std::size_t e = debug; e + 28 <= debug + debug_size && e + 28 <= image.size(); e += 28) {
        std::uint32_t type = u32(e + 12), size = u32(e + 16), at = u32(e + 24);
        if (type != 2 || at + size > image.size() || size < 25 || image.compare(at, 4, "RSDS") != 0) continue;
        std::size_t name_at = at + 24, room = size - 24;
        std::string pdb(image.substr(name_at, image.find('\0', name_at) - name_at));
        fs::path to = fs::path(out).replace_extension(".pdb");
        std::string name = to.filename().string();
        if (name.size() + 1 > room || !file_exists(pdb)) break;
        if (!put(to.string(), pdb)) return false;
        return put(out, built, name_at, name + std::string(room - name.size(), '\0'));
    }
    if (!put(out, built)) return false;
#endif
    return true;
}

#ifdef _WIN32
namespace {

// The file at `path`, open to read, so that while it's open no one can rename, replace or delete
// it, though others can read it and start programs from it. Null if it can't be opened.
HANDLE hold_file(const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

// Whether the file `held` has open is the one at `path`, by another name or the same: a hard link.
bool same_identity(HANDLE held, const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION a, b;
    bool same = GetFileInformationByHandle(held, &a) && GetFileInformationByHandle(h, &b) &&
                a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
                a.nFileIndexLow == b.nFileIndexLow;
    CloseHandle(h);
    return same;
}

std::uint64_t filetime(const FILETIME& t) { return static_cast<std::uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

// When the file at `path` was last written, in 100 ns from 1601, which a hard link shares with
// its other names. Asked of the file, not of its folder's listing, which keeps a link's time as it
// was when the link was made.
std::uint64_t written_at(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) ? filetime(d.ftLastWriteTime) : 0;
}

// The run folders of the 256 programs that ran most recently stay, each with the program's
// path the firewall knows, and the rest go, but for any that ran in the last kCacheGrace. A
// folder's time is its program's, which a build reusing it marks as used.
void trim_runs(const fs::path& runs) {
    constexpr std::size_t kKeepRuns = 256;
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (const fs::directory_entry& e : fs::directory_iterator(runs, ec)) {
        if (e.is_directory(ec)) dirs.push_back(e.path());
    }
    if (dirs.size() <= kKeepRuns) return;
    std::vector<std::pair<std::uint64_t, fs::path>> by_time;
    for (const fs::path& d : dirs) {
        std::uint64_t newest = 0;
        for (const fs::directory_entry& e : fs::directory_iterator(d, ec)) newest = std::max(newest, written_at(e.path()));
        by_time.push_back({newest, d});
    }
    std::sort(by_time.begin(), by_time.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    std::uint64_t recent = filetime(now) - static_cast<std::uint64_t>(std::chrono::seconds(kCacheGrace).count()) * 10'000'000;
    for (std::size_t i = kKeepRuns; i < by_time.size(); i++) {
        if (by_time[i].first < recent) fs::remove_all(by_time[i].second, ec);  // a program running there stays
    }
}

}  // namespace
#endif

RunPath::RunPath(const std::string& built, const std::vector<std::string_view>& key, const std::string& name) : path_(built) {
#ifdef _WIN32
    std::string dir = (fs::path(cache_dir()) / "run" / hash_hex(key)).string();
    std::string to = dir + "\\" + name + ".exe";
    fs::path to_path = long_path(to), from = long_path(built);
    // Holds the program at `to` if it's the one built: the same file, as a hard link makes it, or
    // else a copy with the same bytes.
    auto take = [&] {
        HANDLE h = hold_file(to_path);
        if (!h) return false;
        if (!same_identity(h, from) && !same_file(to, built)) {
            CloseHandle(h);
            return false;
        }
        held_ = h;
        path_ = to;
        return true;
    };
    // Nothing changed since it was last put there: two files opened, and nothing written.
    if (take()) return;
    std::error_code ec;
    make_dirs(long_path(dir));
    // What runs before renamed aside, which goes once it's no longer running.
    std::vector<fs::path> aside;
    for (const fs::directory_entry& e : fs::directory_iterator(long_path(dir), ec)) {
        if (e.path().extension() == L".old") aside.push_back(e.path());
    }
    for (const fs::path& p : aside) fs::remove(p, ec);
    // Put there whole under a name of its own, then given the name, so a run beside this one never
    // starts half a file. A hard link takes no room and no time, and Defender has scanned it
    // already; a copy is for a cache on a file system without them.
    std::string stamp = unique_stamp();
    fs::path temp = long_path(to + "." + stamp + ".new");
    if (!CreateHardLinkW(temp.c_str(), from.c_str(), nullptr) && !CopyFileW(from.c_str(), temp.c_str(), TRUE)) return;
    // A program running from there can't be replaced, but it can be renamed, and it runs on as it was.
    bool placed = MoveFileExW(temp.c_str(), to_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!placed) {
        fs::path old = long_path(to + "." + stamp + ".old");
        placed = MoveFileExW(to_path.c_str(), old.c_str(), 0) && MoveFileExW(temp.c_str(), to_path.c_str(), 0);
    }
    if (!placed) DeleteFileW(temp.c_str());
    // Another build may have put its own program there since, or holds the one there to start it:
    // then this one starts from the cache.
    take();
    trim_runs(long_path((fs::path(cache_dir()) / "run").string()));
#else
    (void)key;
    (void)name;
#endif
}

RunPath::~RunPath() { started(); }

void RunPath::started() {
#ifdef _WIN32
    if (held_) CloseHandle(static_cast<HANDLE>(held_));
#endif
    held_ = nullptr;
}

// `text` as it's written between a C string's quotes: a branch's name can have a quote in it.
static std::string c_text(const std::string& text) {
    std::string out;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == ' ' || c == '.' || c == '-' || c == '_' || c == '/') {
            out += static_cast<char>(c);
        } else {
            out += '\\';
            for (int shift : {6, 3, 0}) out += static_cast<char>('0' + ((c >> shift) & 7));
        }
    }
    return out;
}

std::string checkout_of(const std::string& main_file) {
    const std::string none = "\t\t";
    if (main_file.empty()) return none;
    std::string git = which("git");
    if (git.empty()) return none;
    std::string full = absolute_path(main_file);
    std::u8string folder = fs::path(std::u8string(full.begin(), full.end())).parent_path().u8string();
    std::string dir(folder.begin(), folder.end());
    std::error_code ec;
    std::string base = (fs::temp_directory_path(ec) / ("calx-git-" + unique_stamp())).string();
    write_file_atomic(base + ".in", "");
    // Without the locks a status takes to save what it found, which another git command in the
    // repository would trip over, or a file watcher the repository's settings name.
    int status = run_redirected({git, "--no-optional-locks", "-c", "core.fsmonitor=false", "-C", dir, "status", "--porcelain=v2",
                                 "--branch", "--untracked-files=no"},
                                base + ".in", base + ".out", base + ".err", true);
    std::string out;
    if (status == 0) read_file(base + ".out", out);
    for (const char* end : {".in", ".out", ".err"}) fs::remove(base + end, ec);
    std::string commit, branch;
    bool changed = false;
    for (std::size_t at = 0; at < out.size();) {
        std::size_t end = std::min(out.find('\n', at), out.size());
        std::string_view line = std::string_view(out).substr(at, end - at);
        at = end + 1;
        auto value = [&](std::string_view name, std::string& to) {
            if (line.substr(0, name.size()) == name) to = std::string(line.substr(name.size()));
        };
        value("# branch.oid ", commit);
        value("# branch.head ", branch);
        changed = changed || (!line.empty() && line[0] != '#');
    }
    // In a repository with no commit yet, and one with no branch checked out.
    if (commit == "(initial)") commit.clear();
    if (branch == "(detached)") branch.clear();
    if (commit.empty() && branch.empty()) return none;
    return commit + "\t" + branch + "\t" + (changed ? "1" : "0");
}

namespace {

// The file of clang's profile runtime a program made with `-fprofile-generate` links, if this
// toolchain is without it, or "".
std::string missing_profile_runtime(const Toolchain& tc, const std::vector<std::string>& flags) {
    std::string log = (fs::path(tc.cache) / ("profile" + unique_stamp() + ".txt")).string();
    std::vector<std::string> cmd = {tc.clang, "-###"};
    for (const std::string& f : flags) {
        if (f.rfind("-flto", 0) != 0) cmd.push_back(f);
    }
    cmd.insert(cmd.end(), {"-x", "c", "-", "-o", "unused"});
    std::string said, missing;
    if (run_to_file(cmd, log) == 0) read_file(log, said);
    std::error_code ec;
    fs::remove(log, ec);
    // The linker's command, each argument in quotes, with a backslash before one in it.
    for (std::size_t i = 0; i < said.size(); i++) {
        if (said[i] != '"') continue;
        std::string arg;
        for (i++; i < said.size() && said[i] != '"'; i++) {
            if (said[i] == '\\' && i + 1 < said.size()) i++;
            arg += said[i];
        }
        if (arg.find("clang_rt.profile") != std::string::npos && arg[0] != '-' && !file_exists(arg)) missing = arg;
    }
    return missing;
}

// Whether a file starts as a profile does that `llvm-profdata merge` made, which is what clang takes.
bool is_profile(const std::string& path) {
    std::string data;
    return read_file(path, data) && data.compare(0, 8, "\xfflprofi\x81") == 0;
}

// How a program's functions stand against the profile it's built with.
struct ProfileFit {
    std::size_t functions = 0;  // in its C
    std::size_t changed = 0;    // that have other branches than when the profile was made
    bool foreign = false;       // the profile has nothing of its `main`
    std::string unreadable;     // why clang can't use the profile, if it can't
};

// The runtime's functions, which each C file has its own copies of, aren't the program's.
bool is_program_fn(std::string_view name) { return !name.empty() && name.substr(0, 3) != "cx_" && name != "main"; }

// The C name of the program's `main`, which C's `main` calls, in the C file that has it, or "".
std::string_view entry_of(std::string_view c) {
    std::size_t at = c.find("\nint main(");
    if (at == std::string_view::npos) return {};
    std::size_t e = c.find("__main(", at);
    if (e == std::string_view::npos) return {};
    std::size_t b = e;
    while (std::isalnum(static_cast<unsigned char>(c[b - 1])) || c[b - 1] == '_') b--;
    return c.substr(b, e + 6 - b);
}

// What clang said as it compiled the unit `c` with `profile`, without what it said of the functions,
// which goes in `fit`. A function the profile has nothing of doesn't make it out of date: the linker
// leaves what nothing calls out of the program that counts, so a new profile is without those too.
// The program's `main` is always there.
std::string read_fit(const std::string& said, std::string_view c, const std::string& profile, ProfileFit& fit) {
    std::string_view entry = entry_of(c);
    const std::string cant = "error: Error in reading profile " + profile + ": ";
    std::string rest;
    std::size_t at = 0;
    while (at < said.size()) {
        std::size_t e = std::min(said.find('\n', at), said.size());
        std::string_view l = std::string_view(said).substr(at, e - at);
        at = e + 1;
        auto name_after = [&](std::string_view what) -> std::string_view {
            std::size_t b = l.find(what);
            if (b == std::string_view::npos) return {};
            b += what.size();
            return l.substr(b, std::min(l.find(' ', b), l.size()) - b);
        };
        if (std::size_t b = l.find(cant); b != std::string_view::npos) {
            fit.unreadable = std::string(l.substr(b + cant.size()));
        } else if (l.find("[-Wbackend-plugin]") != std::string_view::npos) {
            if (is_program_fn(name_after("(hash mismatch) "))) fit.changed++;
            else if (!entry.empty() && name_after("no profile data available for function ") == entry) fit.foreign = true;
        } else if (l.find(" generated.") == std::string_view::npos || l.find("warning") == std::string_view::npos) {
            rest += std::string(l) + "\n";
        }
    }
    return rest;
}

// How many functions of the program's a C file defines: each starts at the edge, with its `{` last, or
// the label one that calls itself goes back to.
std::size_t count_functions(std::string_view c) {
    std::size_t n = 0, at = 0;
    while (at < c.size()) {
        std::size_t e = std::min(c.find('\n', at), c.size());
        std::string_view l = c.substr(at, e - at);
        at = e + 1;
        constexpr std::string_view label = " cx_top:;";
        if (l.size() > label.size() && l.substr(l.size() - label.size()) == label) l.remove_suffix(label.size());
        if (l.size() < 4 || l.substr(l.size() - 3) != ") {" || !(std::isalpha(static_cast<unsigned char>(l[0])) || l[0] == '_')) continue;
        while (l.substr(0, 14) == "__attribute__(") l = l.substr(std::min(l.find(")) ") + 3, l.size()));
        std::size_t open = l.find('('), b = open;
        while (b > 0 && (std::isalnum(static_cast<unsigned char>(l[b - 1])) || l[b - 1] == '_')) b--;
        if (is_program_fn(l.substr(b, open - b))) n++;
    }
    return n;
}

}  // namespace

// The flags are build_program's for a release build of a program on this system, whose reasons are
// there.
std::vector<std::string> object_command(const Toolchain& tc, const std::string& cpu, const std::string& c, const std::string& o) {
    std::vector<std::string> cmd = {tc.clang, "-c", "-std=gnu17", "-fwrapv", "-ffp-contract=off", "-fno-math-errno",
                                    "-fno-trapping-math", "-w", "-ffunction-sections", "-fdata-sections", "-fsigned-char",
                                    "-gline-tables-only"};
#ifdef _WIN32
    if (tc.mingw) {
        cmd.push_back(kMingwTarget);
        cmd.push_back("-gcodeview");
    }
#else
    cmd.push_back("-fstack-clash-protection");
#ifdef __APPLE__
    cmd.push_back("-fdebug-default-version=5");
    cmd.push_back("-mmacosx-version-min=11.0");
    if (!tc.sdk.empty()) {
        cmd.push_back("-isysroot");
        cmd.push_back(tc.sdk);
    }
#endif
#endif
    cmd.push_back("-O3");
    std::string march = cpu.empty() ? std::string(release_cpu_flag(tc.target)) : cpu;
    if (!march.empty()) cmd.push_back(march);
    if (env("CALX_PROFILE") == "1") {
        cmd.push_back("-fno-omit-frame-pointer");
        cmd.push_back("-mno-omit-leaf-frame-pointer");
    }
    cmd.push_back("-I" + (fs::path(tc.home) / "runtime").string());
    cmd.push_back(c);
    cmd.push_back("-o");
    cmd.push_back(o);
    return cmd;
}

BuildResult build_program(const Toolchain& tc, const std::vector<std::string>& c_sources_in, BuildMode mode, BuildKind kind,
                          bool verbose, const std::string& cpu, const ProgramInfo& info, const Linking& linking,
                          const std::vector<PrebuiltUnit>& prebuilt, const std::string& soname,
                          const std::function<void(const BuildResult&)>& before_compile,
                          const BuiltFrom& from) {
    bool detail = std::getenv("CALX_TIMINGS_DETAIL") != nullptr;
    auto tb0 = std::chrono::steady_clock::now();
    BuildResult r;
    // The processor a release build counts on, in its compile and its link, and so in every key.
    const std::string march = cpu.empty() ? std::string(release_cpu_flag(tc.target)) : cpu;
    bool wasm = is_wasm(tc.target);
    bool armv7 = is_armv7(tc.target);
    bool library = kind == BuildKind::library;
    // CLX-334: a static library carries its own runtime, as a program does, and is archived rather
    // than linked; its host links it, with its own linker.
    bool staticlib = kind == BuildKind::staticlib;
    // CLX-390, CLX-620: a C-ABI shared library or standalone plugin carries its own runtime,
    // catches panics like a static library, and links into a `.so` / `.dll` / `.dylib`.
    bool cdylib = kind == BuildKind::cdylib || kind == BuildKind::plugin;
    fs::path runtime = fs::path(tc.home) / "runtime";
    const char* rt_file = wasm ? "calx_wasm.c" : "calx_rt.c";
    const std::vector<fs::path> rt_header_paths = {
        runtime / "calx_rt.h",        runtime / "calx_sort.h",  runtime / "calx_btree.h",
        runtime / "calx_heap.h",      runtime / "calx_slots.h", runtime / "calx_win32_min.h",
        runtime / "calx_rt_internal.h", runtime / "calx_probe.h"};
    for (const fs::path& p : rt_header_paths) r.inputs.push_back(p.string());
    r.inputs.push_back((runtime / rt_file).string());
    // Cache the 180 KB runtime header digest and 300 KB calx_rt.c digest by stamp so warm and
    // incremental builds avoid reading and hashing them on every invocation.
    std::string rt_hash, rt_c_hash;
    if (!cached_files_digest(tc.cache, "runtime-header-v2", rt_header_paths, rt_hash) ||
        !cached_files_digest(tc.cache, "runtime-core-v2", {runtime / rt_file}, rt_c_hash)) {
        std::fprintf(stderr, "calx: can't read the runtime in %s\n", runtime.string().c_str());
        return r;
    }
    std::vector<std::string> extra_sources;
    extra_sources.reserve(3);
    std::vector<std::string_view> c_sources;
    c_sources.reserve(c_sources_in.size() + 2);
    for (const std::string& c : c_sources_in) c_sources.push_back(c);
    // Java's semantics hold in every mode: wrapping, no contraction (D63, CALX_SPEC.md).
    // Line tables in both modes, so debuggers and profilers show Calx lines through `#line`.
    // They don't change the generated code.
    // Each function and each piece of data in a section of its own, so the link drops what nothing
    // reaches. A plain `char` is signed everywhere, as on x86, where Arm Linux makes it unsigned
    // (CLX-274).
    std::vector<std::string> flags = {"-std=gnu17", "-fwrapv",          "-ffp-contract=off", "-fno-math-errno",
                                      "-fno-trapping-math",
                                      "-w",         "-ffunction-sections", "-fdata-sections",
                                      "-fsigned-char"};
    if (wasm) {
        flags.push_back(clang_target_flag(tc.target));
        flags.push_back("-ffreestanding");
        flags.push_back("-fvisibility=hidden");
        if (mode == BuildMode::debug) {
            flags.push_back("-O0");
            flags.push_back("-DCX_DEBUG");
        } else {
            flags.push_back("-O3");
            if (!march.empty()) flags.push_back(march);
        }
    } else if (armv7) {
        // musl's headers and clang's own, for hard floats and NEON, which every ARMv7-A phone and
        // board with it has. The runtime and wide integer methods count in `__int128`, which clang has
        // off by default on a 32-bit processor. calx_armv7.c has what it calls, and walks the stack for
        // traces by the frame pointers, as musl has nothing that does.
        for (const std::string& f : {clang_target_flag(tc.target), "--sysroot=" + tc.sysroot, std::string("-mfloat-abi=hard"),
                                     std::string("-mfpu=neon"), std::string("-fforce-enable-int128"), std::string("-fno-omit-frame-pointer"),
                                     std::string("-gline-tables-only")}) {
            flags.push_back(f);
        }
        if (tc.static_curl) flags.push_back("-DCX_STATIC_CURL");
        if (mode == BuildMode::debug) {
            flags.push_back("-O0");
            flags.push_back("-DCX_DEBUG");
        } else {
            flags.push_back("-O3");
            if (!march.empty()) flags.push_back(march);
        }
    } else {
        flags.push_back("-gline-tables-only");
#ifndef _WIN32
        // A function whose frame is bigger than a page touches each page of it in turn, so a stack
        // that overflows always reaches the page kept below it and panics, never stepping over it
        // into other memory. Windows' code does this already, through __chkstk.
        flags.push_back("-fstack-clash-protection");
#ifdef __APPLE__
        // DWARF 5, which the runtime's trace reader takes, where clang for macOS may write 4; set as
        // the default, since -gdwarf-5 would also make the debug info full. The SDK, which LLVM's own
        // clang needs told, and the first macOS for Apple Silicon, 11, so a program runs on every one.
        // For iOS, clang's target names the oldest iOS it runs on, kIosMin, and the SDK is Xcode's
        // for an iPhone or the simulator (CLX-408).
        flags.push_back("-fdebug-default-version=5");
        if (tc.target.os == Os::ios) flags.push_back(clang_target_flag(tc.target));
        else flags.push_back("-mmacosx-version-min=11.0");
        if (!tc.sdk.empty()) {
            flags.push_back("-isysroot");
            flags.push_back(tc.sdk);
        }
#endif
#else
        // With mingw-w64's headers and libraries beside it, clang builds for them, whatever its own
        // default target: LLVM's release builds for Visual Studio's unless told, and loads the
        // configuration beside it named for the target. It writes DWARF unless asked for CodeView,
        // which the PDB holds and dbghelp reads for stack traces, as with Visual Studio's.
        if (tc.mingw && !staticlib) {
            flags.push_back(kMingwTarget);
            flags.push_back("-gcodeview");
        }
        // A static library is for a host that links with Visual Studio's linker, as Rust's MSVC
        // target and Visual Studio's own projects do, so it's built for Visual Studio's C runtime even
        // by llvm-mingw's clang, whose own objects that linker can't take, and with its headers. It's
        // the DLL C runtime in both modes, /MD, which such a host links by default (CLX-334).
        if (tc.mingw && staticlib) flags.push_back(msvc_target_flag(kHost.arch));
        bool dll_crt = staticlib || (!tc.mingw && mode == BuildMode::debug);
#endif
        if (mode == BuildMode::debug) {
            flags.push_back("-O0");
            flags.push_back("-DCX_DEBUG");  // the runtime checks that everything allocated is freed
        } else {
            flags.push_back("-O3");
            if (!march.empty()) flags.push_back(march);
        }
#ifdef _WIN32
        // The DLL C runtime in a debug build: linking the static one copies its debug info into
        // every PDB, which doubles the link time. Release builds link it statically, so they run
        // anywhere. With mingw every build uses the UCRT's DLL, which every Windows from 10 on has.
        if (dll_crt) flags.push_back("-fms-runtime-lib=dll");
#endif
        // `CALX_PROFILE=1` keeps every function's frame pointer, so a sampling profiler such as perf
        // walks the stack from its samples without unwind tables. It costs a register, so it's off.
        // The flags are part of every cache key, so such a build never mixes with another.
        if (env("CALX_PROFILE") == "1") {
            flags.push_back("-fno-omit-frame-pointer");
            flags.push_back("-mno-omit-leaf-frame-pointer");
        }
    }
    // Release builds compile each file to LLVM bitcode, and optimize the program as a whole when
    // it links (ThinLTO), so a small function inlines into every module that calls it, as it would
    // within one, and so do the runtime's. Only lld can; without it each file is optimized alone
    // (D99). `CALX_LTO=0` turns it off, for test runs that build many programs: each file is then
    // machine code, kept in the object cache, so a build that finds all its files there only
    // links, where ThinLTO makes the machine code again in every link.
    // A static library's objects are machine code, whatever linker its host has.
    std::string lto_env = env("CALX_LTO");
    bool full_lto = !wasm && mode == BuildMode::release && tc.lld && (lto_env == "2" || lto_env == "full") && !staticlib;
    bool lto = !wasm && mode == BuildMode::release && tc.lld && lto_env != "0" && !staticlib;
    // `CALX_LTO=all` puts the files of over 2 MB in ThinLTO too, which below are compiled alone.
    bool all_lto = lto && lto_env == "all";
    if (lto) flags.push_back(full_lto ? "-flto=full" : "-flto=thin");
    std::string pgo_env = env("CALX_PGO");
    bool pgo = !wasm && mode == BuildMode::release && !pgo_env.empty();
    std::string pgo_key = pgo ? pgo_cache_key(pgo_env) : std::string();
    bool pgo_use = pgo && pgo_env != "generate";
    if (pgo) {
        if (pgo_use) {
            flags.push_back("-fprofile-use=" + pgo_env);
            // What clang says of a function whose branches changed since the profile was made, or that
            // the profile has nothing of, is read rather than shown (read_fit).
            flags.erase(std::remove(flags.begin(), flags.end(), "-w"), flags.end());
            flags.insert(flags.end(), {"-Wno-everything", "-Wbackend-plugin", "-mllvm", "-pgo-warn-missing-function"});
        } else {
            flags.push_back("-fprofile-generate");
        }
        // A static function's counts are kept under its file's name and its own. The C files have a
        // name of their own in every build, so the build that uses a profile would find none of
        // those functions in it. Here each file is `calx.c` in a folder of its own, and the folder
        // doesn't count. Static functions of one name are copies of one helper, such as the sort of
        // a `List<String>`, and their counts add up.
        flags.insert(flags.end(), {"-mllvm", "-static-func-full-module-prefix=false"});
    }
    if (library) {
        flags.push_back("-DCX_LIBRARY");
#ifndef _WIN32
        // Only `cx_library` is for the system to find.
        flags.push_back("-fPIC");
        flags.push_back("-fvisibility=hidden");
#endif
    }
    if (cdylib) {
        flags.push_back("-DCX_STATICLIB");
        flags.push_back("-DCX_CDYLIB");
        // CLX-623: a plugin's runtime can be bound to the program that opens it, whose fuel, stack
        // floor, plugin heap and catch its calls then use.
        if (kind == BuildKind::plugin) flags.push_back("-DCX_PLUGIN");
#ifndef _WIN32
        // Only `@export_c` functions, `calx_init`/`calx_shutdown`/panic hooks, and `calx_plugin_info`
        // are exported; hiding everything else keeps multiple loaded libraries' runtimes isolated.
        flags.push_back("-fPIC");
        flags.push_back("-fvisibility=hidden");
#endif
    }
#ifndef _WIN32
    // A host may link a static library into a position-independent program, as Rust and most
    // systems' compilers build by default, or into a shared library.
    if (staticlib) flags.push_back("-fPIC");
#endif
    // A static library's runtime catches a panic and gives it to the host, rather than ending the
    // host's process (CLX-407).
    if (staticlib) flags.push_back("-DCX_STATICLIB");
    std::string flag_text;
    for (const std::string& f : flags) flag_text += f + " ";
    if (!pgo_key.empty()) flag_text += "pgo:" + pgo_key + " ";
    // Under ThinLTO, large/glue units, build-id, and cold optional runtime files compile directly
    // to native -O3 machine code (skipping -flto=thin) so ThinLTO focuses on small hot modules and
    // core runtime without re-optimizing and re-codegenning hundreds of MB on every link.
    // Shared glue units (drop/copy/eq/show/hash/cmp/table resize) compile at -O2 in release mode.
    std::vector<std::string> native_flags, glue_flags, cold_flags;
    std::string native_flag_text, glue_flag_text, cold_flag_text;
    if (lto) {
        for (const std::string& f : flags) {
            if (f != "-flto=thin" && f != "-flto=full") {
                native_flags.push_back(f);
                native_flag_text += f + " ";
            }
        }
        if (!pgo_key.empty()) native_flag_text += "pgo:" + pgo_key + " ";
    }
    if (mode == BuildMode::release) {
        for (const std::string& f : flags) {
            if (f == "-flto=thin" || f == "-flto=full") continue;
            std::string g = (f == "-O3") ? std::string("-O2") : f;
            glue_flags.push_back(g);
            glue_flag_text += g + " ";
            std::string c = (f == "-O3") ? std::string("-O1") : f;
            cold_flags.push_back(c);
            cold_flag_text += c + " ";
        }
        if (!pgo_key.empty()) {
            glue_flag_text += "pgo:" + pgo_key + " ";
            cold_flag_text += "pgo:" + pgo_key + " ";
        }
    }
    auto is_embed_unit = [&](std::string_view s) {
        return s.compare(0, 27, "// Generated by calx (embed") == 0;
    };
    auto is_glue_unit = [&](std::string_view) {
        return false;
    };
    auto is_native_unit = [&](std::string_view s) {
        return lto && !full_lto && !is_glue_unit(s) && ((s.size() > (2048u << 10) && !all_lto) || is_embed_unit(s));
    };

    std::string obj_dir = (fs::path(tc.cache) / "obj").string();
    // Core runtime (`calx_rt.c`) compiles as native -O2 in ThinLTO release builds (hot short-key
    // hashing is inline in calx_rt.h, and the allocator stays in ThinLTO), avoiding re-optimizing
    // 2,800 lines of startup/panic/io code on every ThinLTO link.
    bool rt_native = !wasm && mode == BuildMode::release && !full_lto;
    std::string rt_key = hash_hex({"runtime", rt_hash, rt_c_hash, rt_native ? glue_flag_text : flag_text, tc.identity});
    std::string rt_obj = (fs::path(obj_dir) / (rt_key + ".o")).string();
    std::vector<std::string> keys, objs;
    std::string all_keys = rt_key;
    // Parts of the runtime that only some programs call are files of their own, compiled and
    // linked only into those: networking, so the others don't load the socket libraries when they
    // start, the sorts of integers (D96), which take clang a second to optimize, Java's tables (D105),
    // the tables that change the case of text (D117), the hashes, crypto, zlib, lz4 and HTTP (D118),
    // threads and their queues (D121), files, the text methods, and printing floats, with its
    // table of powers of ten.
    // Bitmask indices for optional runtime parts + library-opening + build_id, cached per unit
    // so incremental builds know exact runtime dependencies without re-scanning clean `.c` files.
    enum RtPartBit : int {
        rt_opens = 0, rt_wants_id, rt_clib, rt_net, rt_jtable, rt_ohtable, rt_case, rt_float, rt_fparse,
        rt_format, rt_text, rt_tls, rt_digest, rt_crypto, rt_argon2, rt_ed25519, rt_p256, rt_aead,
        rt_zlib, rt_http, rt_keyring, rt_lz4, rt_log, rt_xz, rt_xzenc, rt_zstd, rt_zstdenc, rt_bz2,
        rt_bz2enc, rt_jpeg, rt_fs, rt_proc, rt_signal, rt_thread, rt_sort, rt_sqlite, rt_opus, rt_wants_info,
        rt_stacks, rt_sched, rt_sync, rt_probe
    };
    auto rt_bit = [](RtPartBit b) -> std::uint64_t { return std::uint64_t{1} << static_cast<int>(b); };
    auto scan_rt_mask = [&](std::string_view s) -> std::uint64_t {
        std::uint64_t mask = 0;
        if (s.find("\"cx_build_id\"") != std::string_view::npos) mask |= rt_bit(rt_wants_id);
        if (s.find("\"cx_build_info\"") != std::string_view::npos) mask |= rt_bit(rt_wants_info);
        auto starts = [](std::string_view id, std::string_view p) {
            return id.size() >= p.size() && id.compare(0, p.size(), p) == 0;
        };
        for (std::size_t at = s.find("cx_"); at != std::string_view::npos; at = s.find("cx_", at + 3)) {
            std::size_t e = at + 3;
            while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '_')) e++;
            if (e < s.size() && s[e] == '(') e++;
            std::string_view id = s.substr(at, e - at);
            if (id.size() < 5) continue;
            switch (id[3]) {
                case 'a':
                    if (starts(id, "cx_aead_")) mask |= rt_bit(rt_aead);
                    else if (starts(id, "cx_argon2_")) mask |= rt_bit(rt_argon2) | rt_bit(rt_digest);
                    break;
                case 'b':
                    if (starts(id, "cx_bz2_")) mask |= rt_bit(rt_bz2);
                    else if (starts(id, "cx_bz2e_")) mask |= rt_bit(rt_bz2enc);
                    break;
                case 'c':
                    if (starts(id, "cx_clib_")) mask |= rt_bit(rt_clib);
                    else if (starts(id, "cx_case_")) mask |= rt_bit(rt_case);
                    else if (starts(id, "cx_crypto_") || starts(id, "cx_cfb8_")) mask |= rt_bit(rt_crypto);
                    break;
                case 'd':
                    if (starts(id, "cx_digest_")) mask |= rt_bit(rt_digest);
                    else if (starts(id, "cx_deflate")) mask |= rt_bit(rt_zlib);
                    break;
                case 'e':
                    if (starts(id, "cx_ed25519_")) mask |= rt_bit(rt_ed25519) | rt_bit(rt_digest);
                    break;
                case 'f':
                    if (starts(id, "cx_fs_")) mask |= rt_bit(rt_fs);
                    else if (starts(id, "cx_format_f")) mask |= rt_bit(rt_float) | rt_bit(rt_format);
                    else if (starts(id, "cx_format_")) mask |= rt_bit(rt_format);
                    break;
                case 'g':
                    if (starts(id, "cx_gcm_")) mask |= rt_bit(rt_aead);
                    // std.memory's `Global<T>` cells lock as queues do, in calx_thread.c (CLX-738).
                    else if (starts(id, "cx_global_")) mask |= rt_bit(rt_thread);
                    break;
                case 'h':
                    if (starts(id, "cx_http_")) mask |= rt_bit(rt_http);
                    break;
                case 'i':
                    if (starts(id, "cx_inflate")) mask |= rt_bit(rt_zlib);
                    break;
                case 'j':
                    if (starts(id, "cx_jt_")) mask |= rt_bit(rt_jtable);
                    else if (starts(id, "cx_jpg_")) mask |= rt_bit(rt_jpeg);
                    break;
                case 'k':
                    if (starts(id, "cx_keyring_")) mask |= rt_bit(rt_keyring);
                    break;
                case 'l':
                    if (starts(id, "cx_lib_")) mask |= rt_bit(rt_opens);
                    else if (starts(id, "cx_lz4_")) mask |= rt_bit(rt_lz4);
                    else if (starts(id, "cx_log_")) mask |= rt_bit(rt_log);
                    break;
                case 'n':
                    if (starts(id, "cx_net_")) mask |= rt_bit(rt_net);
                    break;
                case 'o':
                    if (starts(id, "cx_oh_")) mask |= rt_bit(rt_ohtable);
                    else if (starts(id, "cx_opus_")) mask |= rt_bit(rt_opus);
                    break;
                case 'p':
                    if (starts(id, "cx_proc_")) mask |= rt_bit(rt_proc);
                    else if (starts(id, "cx_parallel_order")) mask |= rt_bit(rt_sched) | rt_bit(rt_thread) | rt_bit(rt_crypto);
                    else if (starts(id, "cx_probe_")) mask |= rt_bit(rt_probe);
                    else if (starts(id, "cx_print_f")) mask |= rt_bit(rt_float) | rt_bit(rt_format);
                    else if (starts(id, "cx_parse_f")) mask |= rt_bit(rt_fparse);
                    else if (starts(id, "cx_p256_")) mask |= rt_bit(rt_p256) | rt_bit(rt_digest);
                    break;
                case 'q':
                    if (starts(id, "cx_queue_")) mask |= rt_bit(rt_thread);
                    break;
                case 'r':
                    if (starts(id, "cx_rsa_")) mask |= rt_bit(rt_crypto);
                    break;
                case 's':
                    if (starts(id, "cx_signal_")) mask |= rt_bit(rt_signal);
                    else if (starts(id, "cx_stacks_")) mask |= rt_bit(rt_stacks);
                    // std.schedule's threads and queues are calx_sched.c's, which holds calx_thread.c.
                    else if (starts(id, "cx_sched_")) mask |= rt_bit(rt_sched) | rt_bit(rt_thread) | rt_bit(rt_crypto);
                    else if (starts(id, "cx_sync_")) mask |= rt_bit(rt_sync);
                    else if (starts(id, "cx_sqlite_")) mask |= rt_bit(rt_sqlite);
                    else if (starts(id, "cx_sort_i8(") || starts(id, "cx_sort_i16(") || starts(id, "cx_sort_i32(") ||
                             starts(id, "cx_sort_i64(") || starts(id, "cx_sort_u8(") || starts(id, "cx_sort_u16(") ||
                             starts(id, "cx_sort_u32(") || starts(id, "cx_sort_u64(") || starts(id, "cx_sort_usize(") ||
                             starts(id, "cx_sort_char(") || starts(id, "cx_sort_rune(") || starts(id, "cx_sort_bool(") ||
                             starts(id, "cx_sort_total_")) {
                        mask |= rt_bit(rt_sort);
                    }
                    break;
                case 't':
                    if (starts(id, "cx_thread_")) mask |= rt_bit(rt_thread);
                    else if (starts(id, "cx_tls_")) {
                        mask |= rt_bit(rt_tls) | rt_bit(rt_digest) | rt_bit(rt_crypto) | rt_bit(rt_ed25519) |
                                rt_bit(rt_p256) | rt_bit(rt_aead);
                    } else if (starts(id, "cx_text_trim(") || starts(id, "cx_text_replace") ||
                               starts(id, "cx_text_repeat") || starts(id, "cx_text_pad") ||
                               starts(id, "cx_text_split(") || starts(id, "cx_text_split_first(") ||
                               starts(id, "cx_text_split_into(") || starts(id, "cx_text_split_whitespace(") ||
                               starts(id, "cx_text_lines(") || starts(id, "cx_text_join") ||
                               starts(id, "cx_text_words")) {
                        mask |= rt_bit(rt_text);
                    }
                    break;
                case 'x':
                    if (starts(id, "cx_x25519")) mask |= rt_bit(rt_ed25519) | rt_bit(rt_digest);
                    else if (starts(id, "cx_xz_")) mask |= rt_bit(rt_xz);
                    else if (starts(id, "cx_xze_")) mask |= rt_bit(rt_xzenc);
                    break;
                case 'z':
                    if (starts(id, "cx_zlib_")) mask |= rt_bit(rt_zlib);
                    else if (starts(id, "cx_zstd_")) mask |= rt_bit(rt_zstd);
                    else if (starts(id, "cx_zse_")) mask |= rt_bit(rt_zstdenc);
                    break;
                case 'S':
                    if (starts(id, "cx_Sender")) mask |= rt_bit(rt_thread);
                    break;
                case 'R':
                    if (starts(id, "cx_Receiver")) mask |= rt_bit(rt_thread);
                    break;
                case 'T':
                    if (starts(id, "cx_Thread")) mask |= rt_bit(rt_thread);
                    break;
                default: break;
            }
        }
        return mask;
    };
    std::size_t base_n = c_sources.size();
    std::vector<std::string> base_keys(base_n);
    std::vector<std::string> base_content_hashes(base_n);
    std::vector<std::uint64_t> base_rt_masks(base_n, 0);
    // 0 = main flags, 1 = native_flags (LTO-off -O3), 2 = glue_flags (LTO-off -O2)
    std::vector<std::uint8_t> unit_flavor(base_n, 0);
    auto scan_one = [&](std::size_t i) {
        std::string_view s = c_sources[i];
        std::uint8_t fl = is_glue_unit(s) ? 2 : is_native_unit(s) ? 1 : 0;
        unit_flavor[i] = fl;
        const std::string& ft = fl == 2 ? glue_flag_text : fl == 1 ? native_flag_text : flag_text;
        base_keys[i] = hash_hex({"module", s, rt_hash, ft, tc.identity});
        base_content_hashes[i] = hash_hex({s});
        base_rt_masks[i] = scan_rt_mask(s);
    };
    unsigned nthreads = base_n >= 8 ? std::min<unsigned>(static_cast<unsigned>(base_n), job_count()) : 1;
    if (nthreads <= 1) {
        for (std::size_t i = 0; i < base_n; i++) scan_one(i);
    } else {
        std::atomic<std::size_t> next_idx{0};
        std::vector<std::thread> workers;
        workers.reserve(nthreads);
        for (unsigned t = 0; t < nthreads; t++) {
            workers.emplace_back([&] {
                for (;;) {
                    std::size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (i >= base_n) break;
                    scan_one(i);
                }
            });
        }
        for (auto& w : workers) w.join();
    }
    std::uint64_t combined_rt_mask = 0;
    for (std::uint64_t m : base_rt_masks) combined_rt_mask |= m;
    for (const PrebuiltUnit& pu : prebuilt) combined_rt_mask |= pu.rt_mask;
    bool opens = !library && ((combined_rt_mask & rt_bit(rt_opens)) != 0);
    bool wants_id = (combined_rt_mask & rt_bit(rt_wants_id)) != 0;
    bool wants_info = (combined_rt_mask & rt_bit(rt_wants_info)) != 0;
    // std.probe reads what a runtime built to count has counted, so only a program that uses it gets one.
    const bool probe = (combined_rt_mask & rt_bit(rt_probe)) != 0;
    if (probe) {
        if (library) {
            std::fprintf(stderr, "calx: a library made with --lib runs on the runtime of the program that opens it, so std.probe can't count there; use it in the program\n");
            return r;
        }
        rt_key = hash_hex({"runtime", "CX_PROBE", rt_key});
        rt_obj = (fs::path(obj_dir) / (rt_key + ".o")).string();
        all_keys = rt_key;
    }
    // A library takes the runtime's functions from the program that opens it, and a program that
    // opens libraries has every one of them to give (D123).
    if (library || opens) {
        std::string rt_h;
        if (!read_file((runtime / "calx_rt.h").string(), rt_h)) {
            std::fprintf(stderr, "calx: can't read the runtime in %s\n", runtime.string().c_str());
            return r;
        }
        RuntimeApi api;
        if (!runtime_api(tc, rt_h, api)) {
            std::fprintf(stderr, "calx: can't read the runtime's functions in %s\n", runtime.string().c_str());
            return r;
        }
        extra_sources.push_back(library ? library_attach_c(api) : runtime_table_c(api));
        c_sources.push_back(extra_sources.back());
        std::string_view s = c_sources.back();
        std::uint8_t fl = is_glue_unit(s) ? 2 : is_native_unit(s) ? 1 : 0;
        unit_flavor.push_back(fl);
        const std::string& ft = fl == 2 ? glue_flag_text : fl == 1 ? native_flag_text : flag_text;
        base_keys.push_back(hash_hex({"module", s, rt_hash, ft, tc.identity}));
        base_content_hashes.push_back(hash_hex({s}));
        combined_rt_mask |= scan_rt_mask(s);
    }
    // The runtime asks std.schedule for the order of a loop's iterations only in a program that has it.
    const bool sched = (combined_rt_mask & rt_bit(rt_sched)) != 0;
    if (sched && library) {
        std::fprintf(stderr, "calx: a library can't use `std.schedule`; put tests that do in a file of their own, which imports the library's modules\n");
        return r;
    }
    if (sched) {
        rt_key = hash_hex({"runtime", "CX_SCHED", rt_key});
        rt_obj = (fs::path(obj_dir) / (rt_key + ".o")).string();
        all_keys = rt_key;
    }
    auto has_part = [&](RtPartBit b) { return opens || ((combined_rt_mask & rt_bit(b)) != 0); };
    struct RtPart {
        std::string file;
        std::string obj;
        // 0 = flags (LTO/debug), 1 = native_flags (-O3 no LTO), 2 = glue_flags (-O2 no LTO), 3 = cold_flags (-O1 no LTO)
        std::uint8_t flag_mode = 0;
    };
    std::vector<RtPart> parts;               // each file and its object
    std::vector<std::string> part_hashes;    // and its digest, for the build ID
    auto scheduled_part = [&](std::string_view file) {
        return sched && (file == "calx_rt_par.c" || file == "calx_sync.c");
    };
    auto part = [&](const char* file, bool keep_lto = false, std::uint8_t opt_tier = 1, const char* holds = nullptr) {
        fs::path p = runtime / file;
        r.inputs.push_back(p.string());
        std::vector<fs::path> sources = {p};
        if (holds) {
            sources.push_back(runtime / holds);
            r.inputs.push_back(sources.back().string());
        }
        std::string dig;
        if (!cached_files_digest(tc.cache, "runtime-part-src", sources, dig)) return false;
        if (probe) dig = hash_hex({"CX_PROBE", dig});
        if (scheduled_part(file)) dig = hash_hex({"CX_SCHED", dig});
        std::uint8_t fm = 0;
        if (mode == BuildMode::release && !full_lto && !keep_lto) {
            if (opt_tier == 3) fm = 3;
            else if (opt_tier == 2) fm = 2;
            else if (lto) fm = 1;
        }
        const std::string& ft = fm == 3 ? cold_flag_text : fm == 2 ? glue_flag_text : fm == 1 ? native_flag_text : flag_text;
        std::string key = hash_hex({"runtime-part", file, rt_hash, dig, ft, tc.identity});
        parts.push_back({file, (fs::path(obj_dir) / (key + ".o")).string(), fm});
        all_keys += " " + key;
        part_hashes.push_back(std::move(dig));
        return true;
    };
    // Stack traces are in every program, since any can panic, in a file of their own since they
    // read debug information, which the rest of the runtime never does. On wasm32 the freestanding
    // runtime handles panics directly without DWARF stack unwinding.
    // Cold runtime units (stack traces, OS/env/term/process wrappers) compile at -O1 in release;
    // parallel-for/catch/plugin compiles at -O2 native; data (arenas/SIMD parsing) stays -O3 native.
    bool parts_ok = wasm ? true : (part("calx_trace.c", false, 3) && part("calx_rt_data.c", false, 1) &&
                                   part("calx_rt_sys.c", false, 3) && part("calx_rt_par.c", false, 2));
    if (parts_ok && armv7) parts_ok = part("calx_armv7.c");
    if (parts_ok && !wasm && opens) parts_ok = part("calx_lib.c");
    // Loading a shared library, which `Library` does and std.c's `CLibrary` (CLX-477).
    if (parts_ok && !wasm && has_part(rt_clib)) parts_ok = part("calx_clib.c");
    if (parts_ok && !wasm && has_part(rt_net)) parts_ok = part("calx_net.c");
    if (parts_ok && has_part(rt_jtable)) parts_ok = part("calx_jtable.c", true);
    if (parts_ok && has_part(rt_ohtable)) parts_ok = part("calx_ohtable.c", true);
    if (parts_ok && has_part(rt_case)) parts_ok = part("calx_case.c");
    if (parts_ok && has_part(rt_float)) parts_ok = part("calx_float.c");
    if (parts_ok && has_part(rt_fparse)) parts_ok = part("calx_fparse.c");
    if (parts_ok && has_part(rt_format)) parts_ok = part("calx_format.c");
    if (parts_ok && has_part(rt_text)) parts_ok = part("calx_text.c");
    if (parts_ok && !wasm && has_part(rt_tls)) parts_ok = part("calx_tls.c");
    if (parts_ok && has_part(rt_digest)) parts_ok = part("calx_digest.c");
    if (parts_ok && !wasm && has_part(rt_crypto)) parts_ok = part("calx_crypto.c");
    if (parts_ok && !wasm && has_part(rt_argon2)) parts_ok = part("calx_argon2.c");
    if (parts_ok && !wasm && has_part(rt_ed25519)) parts_ok = part("calx_ed25519.c");
    if (parts_ok && !wasm && has_part(rt_p256)) parts_ok = part("calx_p256.c");
    if (parts_ok && !wasm && has_part(rt_aead)) parts_ok = part("calx_aead.c");
    if (parts_ok && has_part(rt_zlib)) parts_ok = part("calx_zlib.c");
    if (parts_ok && !wasm && has_part(rt_http)) parts_ok = part("calx_http.c");
    if (parts_ok && !wasm && has_part(rt_keyring)) parts_ok = part("calx_keyring.c");
    if (parts_ok && has_part(rt_lz4)) parts_ok = part("calx_lz4.c");
    if (parts_ok && !wasm && has_part(rt_log)) parts_ok = part("calx_log.c");
    if (parts_ok && has_part(rt_xz)) parts_ok = part("calx_xz.c");
    if (parts_ok && has_part(rt_xzenc)) parts_ok = part("calx_xzenc.c");
    if (parts_ok && has_part(rt_zstd)) parts_ok = part("calx_zstd.c");
    if (parts_ok && has_part(rt_zstdenc)) parts_ok = part("calx_zstdenc.c");
    if (parts_ok && has_part(rt_bz2)) parts_ok = part("calx_bz2.c");
    if (parts_ok && has_part(rt_bz2enc)) parts_ok = part("calx_bz2enc.c");
    if (parts_ok && has_part(rt_jpeg)) parts_ok = part("calx_jpeg.c");
    if (parts_ok && !wasm && has_part(rt_fs)) parts_ok = part("calx_fs.c");
    if (parts_ok && !wasm && has_part(rt_proc)) parts_ok = part("calx_proc.c");
    if (parts_ok && !wasm && has_part(rt_signal)) parts_ok = part("calx_signal.c");
    if (parts_ok && !wasm && has_part(rt_stacks)) parts_ok = part("calx_stacks.c");
    if (parts_ok && !wasm && has_part(rt_sync)) parts_ok = part("calx_sync.c");
    if (parts_ok && !wasm && has_part(rt_thread)) {
        parts_ok = sched ? part("calx_sched.c", true, 1, "calx_thread.c") : part("calx_thread.c", true);
    }
    if (parts_ok && has_part(rt_sort)) parts_ok = part("calx_sort.c");
    // Libraries the runtime carries whole, SQLite and libopus, are big C that takes clang seconds to
    // optimize. So each is compiled once for each build mode, always with -O2, and never with
    // ThinLTO, which would optimize it again in every release link. Its content hash is kept in
    // the cache under its files' paths, sizes and times, as compiler_hash keeps calx's, so a fresh
    // checkout with new mtimes hashes it once and still hits the cached object.
    struct Vendored {
        const char* name;  // what it's called while it compiles: "SQLite for std.sqlite"
        const char* time;  // and how long that takes: "about 15 seconds"
        fs::path src;      // the one file clang compiles
        std::vector<std::string> flags;
        std::string obj;
    };
    std::vector<Vendored> vendored;
    // `files` are all of its files, `src` among them; `own` are its options after the build's.
    auto vendor = [&](const char* tag, const char* name, const char* time, const fs::path& src, const std::vector<fs::path>& files,
                      const std::vector<std::string>& own) {
        std::error_code ec;
        std::string id;
        for (const fs::path& f : files) {
            r.inputs.push_back(f.string());
            auto size = fs::file_size(f, ec);
            if (ec) return false;
            auto stamp = static_cast<long long>(fs::last_write_time(f, ec).time_since_epoch().count());
            if (ec) return false;
            if (!id.empty()) id += "\n";
            id += f.string() + "|" + std::to_string(size) + "|" + std::to_string(stamp);
        }
        std::string hash;
        fs::path saved = fs::path(tc.cache) / "abi" / (hash_hex({std::string(tag) + "-src", id}) + ".txt");
        if (read_file(saved.string(), hash) && hash.size() == 32) {
            touch(saved.string());
        } else {
            // One file's hash is of its bytes; several files' of each one's path in the folder
            // and bytes, in order.
            std::vector<std::string> texts = {std::string(tag) + "-bytes"};
            for (const fs::path& f : files) {
                if (files.size() > 1) texts.push_back(f.lexically_relative(src.parent_path()).generic_string());
                texts.emplace_back();
                if (!read_file(f.string(), texts.back())) return false;
            }
            hash = hash_hex(std::vector<std::string_view>(texts.begin(), texts.end()));
            fs::create_directories(saved.parent_path(), ec);
            write_file_atomic(saved.string(), hash);
        }
        Vendored v{name, time, src, {}, {}};
        for (const std::string& f : flags) {
            if (f != "-O0" && f != "-O3" && f != "-flto=thin" && f != "-DCX_DEBUG" && f != "-gline-tables-only" &&
                !(pgo_use && (f == "-Wno-everything" || f == "-Wbackend-plugin"))) {
                v.flags.push_back(f);
            }
        }
        v.flags.push_back("-O2");
        if (pgo_use) v.flags.push_back("-w");  // in place of those two, as for packages' C below
        v.flags.insert(v.flags.end(), own.begin(), own.end());
        std::string text;
        for (const std::string& f : v.flags) text += f + " ";
        if (!pgo_key.empty()) text += "pgo:" + pgo_key + " ";
        std::string key = hash_hex({tag, hash, text, tc.identity});
        v.obj = (fs::path(obj_dir) / (key + ".o")).string();
        all_keys += " " + key;
        vendored.push_back(std::move(v));
        return true;
    };
    // SQLite, under std.sqlite (CLX-108), is its amalgamation: 9.6 MB of C that takes clang 12 s to
    // optimize. -O2, as SQLite advises, with its recommended options
    // (https://sqlite.org/compile.html#rcmd): strings only in single quotes, no memory statistics,
    // and no deprecated, shared-cache or extension-loading code. Then the full-text
    // search, R-tree and math functions Python's builds have, and multi-thread mode, since a
    // connection is only ever used by one thread at a time.
    if (parts_ok && !wasm && has_part(rt_sqlite)) {
        parts_ok = part("calx_sqlite.c");
        fs::path src = runtime / "sqlite" / "sqlite3.c";
        parts_ok = parts_ok && vendor("sqlite", "SQLite for std.sqlite", "about 15 seconds", src, {src},
                                      {"-DSQLITE_DQS=0", "-DSQLITE_THREADSAFE=2", "-DSQLITE_DEFAULT_MEMSTATUS=0",
                                       "-DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1", "-DSQLITE_LIKE_DOESNT_MATCH_BLOBS",
                                       "-DSQLITE_OMIT_DECLTYPE", "-DSQLITE_OMIT_DEPRECATED",
                                       "-DSQLITE_OMIT_SHARED_CACHE",
                                       "-DSQLITE_OMIT_LOAD_EXTENSION", "-DSQLITE_USE_ALLOCA", "-DSQLITE_ENABLE_FTS5",
                                       "-DSQLITE_ENABLE_RTREE", "-DSQLITE_ENABLE_MATH_FUNCTIONS"});
    }
    // libopus, under std.opus (CLX-575), is runtime/opus/libopus.c, which includes the rest of the
    // folder's C and sets how it's built. Its headers are found where its build system puts them.
    if (parts_ok && !wasm && has_part(rt_opus)) {
        parts_ok = part("calx_opus.c");
        fs::path dir = runtime / "opus";
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        std::vector<std::string> own;
        for (const char* sub : {"", "include", "celt", "silk", "silk/fixed"}) own.push_back("-I" + (dir / sub).string());
        parts_ok = parts_ok && !ec && !files.empty() &&
                   vendor("opus", "libopus for std.opus", "about 10 seconds", dir / "libopus.c", files, own);
    }
    if (!parts_ok) {
        std::fprintf(stderr, "calx: can't read the runtime in %s\n", runtime.string().c_str());
        return r;
    }
    // The allocator is a file of its own, linked into every program (D95). On wasm32 the
    // linear-memory allocator lives inside calx_wasm.c.
    std::string alloc_hash, alloc_obj;
    if (!wasm) {
        fs::path ap = runtime / "calx_alloc.c";
        r.inputs.push_back(ap.string());
        if (!cached_files_digest(tc.cache, "runtime-alloc-src", {ap}, alloc_hash)) {
            std::fprintf(stderr, "calx: can't read the runtime in %s\n", runtime.string().c_str());
            return r;
        }
        std::string alloc_key = hash_hex({"runtime-alloc", rt_hash, alloc_hash, flag_text, tc.identity});
        if (probe) alloc_key = hash_hex({"CX_PROBE", alloc_key});
        alloc_obj = (fs::path(obj_dir) / (alloc_key + ".o")).string();
        all_keys += " " + alloc_key;
    }
    // CLX-371: the C, C++ and Objective-C packages list, compiled with the build's target, mode,
    // processor and debug info, but as C is otherwise compiled, without the semantics the
    // generated C counts on, and each cached under a hash of its text, its options and the
    // headers in its package's folders.
    // For macOS and iOS they're machine code in release builds too (CLX-856). Mach-O's names start
    // with '_', so clang keeps a name an asm label gives, as Calx's calls and `@export_c` functions
    // have, apart from the plain one the C has, and ThinLTO took the two for two functions, and
    // dropped the one it found no call to. A linker finds machine code's by their real names.
    // Nothing is read of what clang says of these files and a profile, so they're compiled as they are
    // without one, with `-w`. `-Wno-everything` would let through what clang takes for an error by
    // default, such as a call of a function nothing declares.
    auto for_profile = [&](const std::string& f) { return pgo_use && (f == "-Wno-everything" || f == "-Wbackend-plugin"); };
    std::vector<std::string> foreign_flags;
    if (pgo_use) foreign_flags.push_back("-w");
    for (const std::string& f : flags) {
        if (for_profile(f)) continue;
        if (apple(tc.target) && f.rfind("-flto=", 0) == 0) continue;
        if (f == "-std=gnu17" || f == "-fwrapv" || f == "-ffp-contract=off" || f == "-fno-math-errno" ||
            f == "-fsigned-char" || f.rfind("-DCX_", 0) == 0) {
            continue;
        }
        foreign_flags.push_back(f);
    }
    std::vector<std::pair<const ForeignSource*, std::string>> foreign;  // each file and its object
    bool cxx = false;
    if (!linking.sources.empty()) {
        std::vector<std::string> header_parts = {"headers"};
        for (const std::string& h : linking.headers) {
            std::string text;
            if (!read_file(h, text)) continue;
            r.inputs.push_back(h);
            header_parts.push_back(h);
            header_parts.push_back(std::move(text));
        }
        std::vector<std::string_view> header_views(header_parts.begin(), header_parts.end());
        std::string headers_hash = hash_hex(header_views);
        std::string foreign_text;
        for (const std::string& f : foreign_flags) foreign_text += f + " ";
        // The flags only have the profile's path. With another profile under that path, an object
        // from before it would be linked to modules compiled after the new one, and lld refuses
        // two profiles in one program.
        if (!pgo_key.empty()) foreign_text += "pgo:" + pgo_key + " ";
        for (const ForeignSource& s : linking.sources) {
            std::string text;
            if (!read_file(s.path, text)) {
                std::fprintf(stderr, "calx: can't read %s, which a calx.toml lists under [c]\n", s.path.c_str());
                return r;
            }
            r.inputs.push_back(s.path);
            std::string own;
            for (const std::string& f : s.flags) own += f + "\n";
            std::string key = hash_hex({"foreign", s.path, s.language, text, own, headers_hash, foreign_text, tc.identity});
            foreign.push_back({&s, (fs::path(obj_dir) / (key + ".o")).string()});
            all_keys += " " + key;
            cxx = cxx || s.language.find("++") != std::string::npos;
        }
    }
    // A program that asks for its build ID (std.build) gets it from a file of its own: a hash of
    // its generated C and the runtime it links, without the build's flags, so it's the same in
    // debug and release and changes exactly when the program's code does. Compiled as a plain
    // native object (without -flto=thin) so changing the build ID never triggers ThinLTO cache
    // misses in unrelated modules.
    std::size_t build_id_idx = SIZE_MAX;
    std::string code_id;
    if (wants_id || wants_info) {
        std::vector<std::string_view> unit_hashes;
        unit_hashes.reserve(base_content_hashes.size() + prebuilt.size());
        for (const std::string& h : base_content_hashes) unit_hashes.push_back(h);
        for (const PrebuiltUnit& pu : prebuilt) unit_hashes.push_back(pu.content_hash);
        std::sort(unit_hashes.begin(), unit_hashes.end());
        std::vector<std::string_view> id_parts = {"build-id", rt_hash, rt_c_hash, alloc_hash};
        for (const std::string& h : part_hashes) id_parts.push_back(h);
        for (std::string_view h : unit_hashes) id_parts.push_back(h);
        code_id = hash_hex(id_parts);
    }
    if (wants_id) {
        extra_sources.push_back("// Generated by calx. Do not edit.\n#include \"calx_rt.h\"\n\n"
                                "const cx_u8* cx_build_id(void) __asm__(CX_SYMBOL(\"cx_build_id\"));\n"
                                "const cx_u8* cx_build_id(void) { return (const cx_u8*)\"" +
                                code_id + "\"; }\n");
        build_id_idx = c_sources.size();
        c_sources.push_back(extra_sources.back());
        unit_flavor.push_back(lto ? 1 : 0);
        base_keys.push_back(hash_hex({"module", c_sources.back(), rt_hash, lto ? native_flag_text : flag_text, tc.identity}));
    }
    // What the program was built from (std.build_info, CLX-847), in a file of its own too. Its key
    // has the code, the checkout and this compiler, but not the time, so the program that's reused
    // while they're the same keeps the time it was built.
    std::size_t build_info_idx = SIZE_MAX;
    if (wants_info) {
        r.checkout = checkout_of(from.main_file);
        long long now = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::system_clock::now().time_since_epoch())
                                                   .count());
        std::string fixed = env("SOURCE_DATE_EPOCH");
        bool dated = !fixed.empty() && fixed.size() <= 12 && fixed.find_first_not_of("0123456789") == std::string::npos;
        std::string facts = from.calx_version + "\t" + from.calx_commit + "\t" + (mode == BuildMode::release ? "1" : "0") + "\t" + r.checkout;
        extra_sources.push_back("// Generated by calx. Do not edit.\n#include \"calx_rt.h\"\n\n"
                                "const cx_u8* cx_build_info(void) __asm__(CX_SYMBOL(\"cx_build_info\"));\n"
                                "const cx_u8* cx_build_info(void) { return (const cx_u8*)\"" +
                                c_text((dated ? fixed + "000" : std::to_string(now)) + "\t" + facts) + "\"; }\n");
        build_info_idx = c_sources.size();
        c_sources.push_back(extra_sources.back());
        unit_flavor.push_back(lto ? 1 : 0);
        base_keys.push_back(hash_hex({"build-info", code_id, facts, dated ? fixed : std::string(), rt_hash,
                                      lto ? native_flag_text : flag_text, tc.identity}));
    }
    auto is_build_unit = [&](std::size_t i) { return i == build_id_idx || i == build_info_idx; };
    keys = std::move(base_keys);
    objs.reserve(keys.size());
    std::vector<std::string> unit_key_list;
    unit_key_list.reserve(keys.size() + prebuilt.size());
    for (const std::string& k : keys) {
        objs.push_back((fs::path(obj_dir) / (k + ".o")).string());
        unit_key_list.push_back(k);
    }
    for (const PrebuiltUnit& pu : prebuilt) {
        unit_key_list.push_back(fs::path(pu.obj_path).stem().string());
    }
    std::sort(unit_key_list.begin(), unit_key_list.end());
    for (const std::string& k : unit_key_list) all_keys += " " + k;
    r.units.resize(base_n);
    for (std::size_t i = 0; i < base_n; i++) {
        r.units[i] = PrebuiltUnit{objs[i], base_content_hashes[i], base_rt_masks[i]};
    }

    std::vector<std::string> link_flags;
    std::string library_stamps;
    if (wasm) {
        link_flags = {"--no-entry", "--gc-sections", "--stack-first", "-z", "stack-size=1048576"};
        if (mode == BuildMode::release) link_flags.push_back("--strip-all");
    } else if (armv7) {
        // A static program, so it runs on any Linux for the processor, whatever C library that has
        // (CLX-936). The files are named, since clang looks for compiler-rt beside itself.
        fs::path lib = fs::path(tc.sysroot) / "usr" / "lib";
        link_flags = {clang_target_flag(tc.target), "--sysroot=" + tc.sysroot, "-fuse-ld=lld", "-static", "-nostdlib"};
        for (const char* file : {"crt1.o", "crti.o"}) link_flags.push_back((lib / file).string());
        link_flags.push_back("-L" + lib.string());
        for (const std::string& dir : linking.folders) link_flags.push_back("-L" + dir);
        for (const std::string& name : linking.libraries) link_flags.push_back("-l" + name);
        link_flags.insert(link_flags.end(), linking.link_options.begin(), linking.link_options.end());
        Linking looked;
        looked.libraries = linked_libraries(linking);
        looked.folders = linking.folders;
        for (const std::string& f : library_files(tc.target, looked)) {
            std::error_code ec;
            auto size = fs::file_size(long_path(f), ec);
            auto time = ec ? 0LL : static_cast<long long>(fs::last_write_time(long_path(f), ec).time_since_epoch().count());
            library_stamps += f + " " + std::to_string(size) + " " + std::to_string(time) + "\n";
            r.inputs.push_back(f);
        }
        // libcurl and what Alpine's is built with, those the folder has. The linker takes from each only
        // what's called, so a program without std.http has none of it.
        if (tc.static_curl) {
            for (const char* name : {"curl", "ssl", "crypto", "nghttp2", "nghttp3", "ngtcp2", "ngtcp2_crypto_ossl", "ngtcp2_crypto_quictls",
                                     "cares", "idn2", "psl", "unistring", "brotlidec", "brotlienc", "brotlicommon", "zstd", "z"}) {
                if (plain_file(lib / ("lib" + std::string(name) + ".a"))) link_flags.push_back("-l" + std::string(name));
            }
        }
        for (const std::string& f : {std::string("-lc"), tc.builtins, (lib / "crtn.o").string(), std::string("-Wl,--gc-sections")}) {
            link_flags.push_back(f);
        }
        if (lto) {
            link_flags.push_back(full_lto ? "-flto=full" : "-flto=thin");
            link_flags.push_back("-O3");
            for (const char* f : {"-mfloat-abi=hard", "-mfpu=neon"}) link_flags.push_back(f);
            link_flags.push_back(march);
            if (!full_lto) {
                link_flags.push_back("-Xlinker");
                link_flags.push_back("--thinlto-cache-dir=" + (fs::path(tc.cache) / "lto").string());
                link_flags.push_back("-Xlinker");
                link_flags.push_back("--thinlto-cache-policy=cache_size_bytes=512m");
            }
        }
    } else {
#ifdef _WIN32
    if (tc.mingw) link_flags.push_back(kMingwTarget);
#endif
    if (tc.lld) link_flags.push_back("-fuse-ld=lld");
    if (library || cdylib) {
        link_flags.push_back("-shared");
#ifdef _WIN32
        // Nothing links against a `--lib` at link time: programs open it. mingw's lld writes no
        // import library unless asked.
        if (library && !tc.mingw) link_flags.push_back("-Wl,/noimplib");
#elif defined(__APPLE__)
        if (cdylib && !soname.empty()) link_flags.push_back("-Wl,-install_name,@rpath/" + soname);
#else
        if (cdylib) {
            if (!soname.empty()) link_flags.push_back("-Wl,-soname," + soname);
            link_flags.push_back("-lpthread");
            link_flags.push_back("-ldl");
        }
#endif
    }
#ifdef _WIN32
    // The main thread's stack is 8 MiB, as Linux and macOS give it and as the runtime gives every
    // thread it starts, so a program recurses as deep on every system (D135). Windows' is 1 MiB
    // unless the program says. It's address space, taken as memory only as the stack grows.
    if (!library && !cdylib) link_flags.push_back(tc.mingw ? "-Wl,--stack,8388608" : "-Wl,/STACK:8388608");
    link_flags.push_back("-g");  // writes the PDB that holds the line tables
    if (tc.mingw) {
        // A PDB beside the image, named for it, as Visual Studio's linker writes, and the sections
        // nothing reads dropped. Nothing else of the debug info stays in the image, as with Visual
        // Studio's linker: mingw-w64's start-up code and libraries carry DWARF, which lld would
        // otherwise keep in sections named like `/4`, with a symbol table for their names, which
        // no program of Visual Studio's has and Windows Defender's models count against one
        // (CLX-414). Stack traces read the PDB, which keeps everything.
        if (!cdylib) link_flags.push_back("-Wl,--pdb=");
        link_flags.push_back("-Wl,--strip-all");
        link_flags.push_back("-Wl,--gc-sections");
        // The system libraries the runtime's parts use, which Visual Studio's linker takes from the
        // `#pragma comment(lib)` in each. A program imports from one only what it calls.
        for (const char* lib : {"-lws2_32", "-liphlpapi", "-lwinhttp", "-lbcrypt", "-lsynchronization", "-ladvapi32", "-luserenv"}) link_flags.push_back(lib);
    } else {
        // The PDB makes lld-link keep every section by default; a section nothing reads, such as
        // an `embed` table a program never looks at, is dropped as it would be without one.
        link_flags.push_back("-Wl,/OPT:REF");
        // The driver always names the static C runtime when linking; the objects name the DLL one.
        if (mode == BuildMode::debug) link_flags.push_back("-Wl,-nodefaultlib:libcmt");
        // The manifest is in the resources below, so the linker makes none of its own.
        if (!staticlib) link_flags.push_back("-Wl,/manifest:no");
    }
#elif defined(__APPLE__)
    // ld64 drops what nothing reaches with -dead_strip, as ld.lld does with --gc-sections, and the
    // C library holds the math library (CLX-279). libSystem's stubs come from the SDK.
    link_flags.push_back("-Wl,-dead_strip");
    if (tc.target.os == Os::ios) link_flags.push_back(clang_target_flag(tc.target));
    else link_flags.push_back("-mmacosx-version-min=11.0");
    if (!tc.sdk.empty()) {
        link_flags.push_back("-isysroot");
        link_flags.push_back(tc.sdk);
    }
#else
    link_flags.push_back("-lm");
    link_flags.push_back("-Wl,--gc-sections");
#endif
    // CLX-331: the C libraries the program's `@link`s and `-l` name, found in the `-L` folders and
    // then where the linker looks itself. A static library's host links them. A shared library
    // beside the program, or beside a library, is found as it starts, on every system, as
    // Windows finds a DLL.
    if (!staticlib && (linking.any() || !linking.folders.empty())) {
        for (const std::string& dir : linking.folders) link_flags.push_back("-L" + dir);
        for (const std::string& lib : linking.libraries) link_flags.push_back("-l" + lib);
        link_flags.insert(link_flags.end(), linking.link_options.begin(), linking.link_options.end());
        if (apple(tc.target)) {
            for (const std::string& fw : linking.frameworks) {
                link_flags.push_back("-framework");
                link_flags.push_back(fw);
            }
        }
        if (linking.any() && apple(tc.target)) link_flags.push_back("-Wl,-rpath,@loader_path");
        else if (linking.any() && tc.target.os == Os::linux) link_flags.push_back("-Wl,-rpath,$ORIGIN");
        // A library built again links again: the files the linker could take are in the key.
        Linking looked;
        looked.libraries = linked_libraries(linking);
        looked.folders = linking.folders;
        for (const std::string& f : library_files(tc.target, looked)) {
            std::error_code ec;
            auto size = fs::file_size(long_path(f), ec);
            auto time = ec ? 0LL : static_cast<long long>(fs::last_write_time(long_path(f), ec).time_since_epoch().count());
            library_stamps += f + " " + std::to_string(size) + " " + std::to_string(time) + "\n";
            r.inputs.push_back(f);
        }
    }
    // CLX-371: a program or library with C++ in it links the C++ library, as clang++ links one. On
    // Linux that's the system's libstdc++, and the toolchain Calx carries links no unwinder of its
    // own (`-unwindlib=none`), so C++'s exceptions take GCC's, which g++ installs with libstdc++.
    if (cxx && !staticlib) {
        link_flags.push_back("--driver-mode=g++");
        if (tc.target.os == Os::linux) link_flags.push_back("-lgcc_s");
    }
    if (lto) {
        // lld keeps each file's machine code in a cache of its own, so a link after an edit
        // compiles again only the files the edit could change. It prunes the cache itself.
        // CALX_LTO_CACHE_MB bounds it (default 512 MB) and sets a shorter prune interval for CI.
        std::string lto_cache = (fs::path(tc.cache) / "lto").string();
        std::string lto_mb = env("CALX_LTO_CACHE_MB");
        unsigned long long lto_limit = lto_mb.empty() ? 0 : std::strtoull(lto_mb.c_str(), nullptr, 10);
        std::string lto_policy = lto_limit > 0 ? "cache_size_bytes=" + std::to_string(lto_limit) + "m:prune_interval=60s"
                                               : std::string("cache_size_bytes=512m");
        link_flags.push_back(full_lto ? "-flto=full" : "-flto=thin");
        // Keep ThinLTO cross-module importing focused on small functions (<= 15 IR instrs,
        // decaying 0.5x per transitive hop), run post-link LTO opt at O1 (each unit already ran
        // -O3 pre-link), and keep CodeGen at O2 (CGO1 is slower on both link and runtime).
#ifdef _WIN32
        if (tc.mingw) {
            // mingw's lld takes ld.lld's options, and the optimization level from the driver.
            link_flags.push_back(full_lto ? "-O3" : "-O2");
            link_flags.push_back(march);
            if (full_lto) {
                for (const std::string& f : {std::string("--lto-O3"), std::string("--lto-CGO3")}) {
                    link_flags.push_back("-Xlinker");
                    link_flags.push_back(f);
                }
            } else {
                for (const std::string& f : {"--thinlto-cache-policy=" + lto_policy,
                                             "--thinlto-cache-dir=" + lto_cache,
                                             std::string("--lto-O2"),
                                             std::string("--lto-CGO3"),
                                             std::string("-mllvm"), std::string("-import-instr-limit=80"),
                                             std::string("-mllvm"), std::string("-import-instr-evolution-factor=0.7")}) {
                    link_flags.push_back("-Xlinker");
                    link_flags.push_back(f);
                }
            }
        } else {
            if (full_lto) {
                for (const std::string& f : {std::string("/opt:lldlto=3"), std::string("/opt:lldltocgo=3")}) {
                    link_flags.push_back("-Xlinker");
                    link_flags.push_back(f);
                }
            } else {
                for (const std::string& f : {std::string("/opt:lldlto=2"), std::string("/opt:lldltocgo=3"),
                                             "/lldltocachepolicy:" + lto_policy,
                                             std::string("/mllvm:-import-instr-limit=80"),
                                             std::string("/mllvm:-import-instr-evolution-factor=0.7")}) {
                    link_flags.push_back("-Xlinker");
                    link_flags.push_back(f);
                }
                link_flags.push_back("-Xlinker");
                link_flags.push_back("/lldltocache:" + lto_cache);
            }
        }
#elif defined(__APPLE__)
        // ld64.lld takes ld64's name for the cache's folder, and lld's for its policy.
        link_flags.push_back(full_lto ? "-O3" : "-O2");
        link_flags.push_back(march);
        if (full_lto) {
            for (const std::string& f : {std::string("--lto-O3"), std::string("--lto-CGO3")}) {
                link_flags.push_back("-Xlinker");
                link_flags.push_back(f);
            }
        } else {
            for (const std::string& f : {"--thinlto-cache-policy=" + lto_policy, std::string("-cache_path_lto"),
                                         lto_cache, std::string("--lto-CGO3"),
                                         std::string("-mllvm"), std::string("-import-instr-limit=80"),
                                         std::string("-mllvm"), std::string("-import-instr-evolution-factor=0.7")}) {
                link_flags.push_back("-Xlinker");
                link_flags.push_back(f);
            }
        }
#else
        link_flags.push_back("-O3");
        link_flags.push_back(march);
        if (full_lto) {
            for (const std::string& f : {std::string("--lto-O3"), std::string("--lto-CGO3")}) {
                link_flags.push_back("-Xlinker");
                link_flags.push_back(f);
            }
        } else {
            for (const std::string& f : {"--thinlto-cache-policy=" + lto_policy,
                                         "--thinlto-cache-dir=" + lto_cache,
                                         std::string("--lto-O3"),
                                         std::string("--lto-CGO3"),
                                         std::string("-mllvm"), std::string("-import-instr-limit=150"),
                                         std::string("-mllvm"), std::string("-import-instr-evolution-factor=0.7")}) {
                link_flags.push_back("-Xlinker");
                link_flags.push_back(f);
            }
        }
#endif
    }
    if (pgo) {
        if (pgo_env == "generate") link_flags.push_back("-fprofile-generate");
        else link_flags.push_back("-fprofile-use=" + pgo_env);
#ifdef _WIN32
        // By itself lld lays a Windows program's functions out by the calls the profile counted, and
        // in another order from one link to the next: two builds of the same source after the same
        // profile had some hundred of 8,454 functions elsewhere. In the order of the objects each
        // build is the same but for its ID and time, as builds without a profile are.
        if (pgo_env != "generate" && tc.mingw) {
            link_flags.push_back("-Xlinker");
            link_flags.push_back("-Xlink=-call-graph-profile-sort:no");
        }
#endif
    }
    }
    // For Windows a program or library carries a version resource and a manifest, as Visual
    // Studio's builds do, without which Windows Defender's models took some for malware
    // (CLX-414). They're a `.res` file, which lld links as it would an object, kept in the cache
    // under its own hash; the same info always gives the same bytes.
    std::string res_text, res_obj;
    if (!staticlib && tc.target.os == Os::windows) {
        res_text = windows_resources(info, library || cdylib);
        std::string res_key = hash_hex({"resources", res_text});
        res_obj = (fs::path(obj_dir) / (res_key + ".res")).string();
        all_keys += " " + res_key;
    }
    std::string link_text;
    for (const std::string& f : link_flags) link_text += f + " ";
    const char* kind_tag = staticlib ? "staticlib" : kind == BuildKind::cdylib ? "cdylib" : kind == BuildKind::plugin ? "plugin" : "";
    std::string exe_key = hash_hex({"exe", all_keys, link_text, pgo_key, kind_tag, cdylib ? soname : std::string(), tc.identity, library_stamps});
    if (lto && !full_lto) {
        // ThinLTO runs a job for each logical processor, as clang does for the files. lld's
        // default is one for each physical core, which on a runner with two threads to a core
        // left half the processors idle for the whole link (CLX-496). `CALX_LTO_JOBS` sets a
        // number instead. It's not in the key: the program is the same however many jobs made it.
        std::string jobs = lto_jobs();
#ifdef _WIN32
        link_flags.push_back("-Xlinker");
        link_flags.push_back(tc.mingw || armv7 ? "--thinlto-jobs=" + jobs : "/opt:lldltojobs=" + jobs);
#else
        link_flags.push_back("-Xlinker");
        link_flags.push_back("--thinlto-jobs=" + jobs);
#endif
    }
    // lld's own threads, for the rest of the link. It has up to 16, and no more than its affinity
    // has room for. They aren't in the key either.
    if (jobs_in("CALX_JOBS") > 0 && (wasm || (tc.lld && !staticlib))) {
        if (!wasm) link_flags.push_back("-Xlinker");
        bool link_exe = kHost.os == Os::windows && !tc.mingw && !wasm && !armv7;
        link_flags.push_back((link_exe ? "/threads:" : "--threads=") + std::to_string(job_count()));
    }
    const char* suffix = staticlib ? staticlib_suffix(tc.target) : (library || cdylib) ? library_suffix(tc.target) : exe_suffix(tc.target.os);
    r.exe = (fs::path(tc.cache) / "bin" / (exe_key + suffix)).string();
    bool cache_hit = file_exists(r.exe);
    // How the program fits its profile is kept beside each object made with it, as a build that finds
    // some of them made says the same as the one that made them.
    auto say_fit = [&] {
        if (!pgo_use) return;
        ProfileFit all;
        auto add = [&](const std::string& obj) {
            std::string kept;
            unsigned long long n = 0, changed = 0, foreign = 0;
            if (!read_file(obj + ".fit", kept) || std::sscanf(kept.c_str(), "%llu %llu %llu", &n, &changed, &foreign) != 3) return;
            touch(obj + ".fit");  // or the trim could take it before the program it's about
            all.functions += n;
            all.changed += changed;
            all.foreign = all.foreign || foreign;
        };
        for (const std::string& obj : objs) add(obj);
        for (const PrebuiltUnit& pu : prebuilt) add(pu.obj_path);
        if (!all.changed && !all.foreign) return;
        r.stale_profile = true;
        if (all.foreign) {
            std::fprintf(stderr, "calx: the profile %s doesn't fit the program: it has nothing of its `main`\n", pgo_env.c_str());
            return;
        }
        std::fprintf(stderr, "calx: the profile %s is out of date: %zu of the program's %zu function%s changed since it was made; "
                             "clang optimizes %s without it\n",
                     pgo_env.c_str(), all.changed, all.functions, all.functions == 1 ? "" : "s", all.changed == 1 ? "that one" : "those");
    };
#ifdef _WIN32
    if (cache_hit && cdylib) cache_hit = file_exists(fs::path(r.exe).replace_extension(".lib").string());
#endif
    if (cache_hit) {
        touch(r.exe);
#ifdef _WIN32
        if (cdylib) touch(fs::path(r.exe).replace_extension(".lib").string());
#endif
        if (detail) std::fprintf(stderr, "  [build] prep+hash: %.1f ms (exe hit)\n", ms_since(tb0));
        say_fit();
        r.ok = true;
        r.reused = true;
        return r;
    }
    double prep_ms = ms_since(tb0);
    if (detail) std::fprintf(stderr, "  [build] prep+hash: %.1f ms (%zu c files)\n", prep_ms, c_sources.size());
    if (std::error_code ec; pgo_use && fs::is_directory(pgo_env, ec)) {
        std::fprintf(stderr, "calx: %s, which CALX_PGO names, is a folder: name the profile in it\n", pgo_env.c_str());
        return r;
    }
    if (pgo_use && !file_exists(pgo_env)) {
        std::fprintf(stderr, "calx: can't read the profile %s, which CALX_PGO names\n", pgo_env.c_str());
        return r;
    }
    if (pgo && !pgo_use) {
        std::string missing = missing_profile_runtime(tc, flags);
        if (!missing.empty()) {
            std::fprintf(stderr, "calx: CALX_PGO=generate needs clang's profile runtime, which this toolchain is without: %s; "
                                 "name a clang that has it in CALX_CC\n",
                         missing.c_str());
            return r;
        }
    }
    if (before_compile) before_compile(r);

    auto t0 = std::chrono::steady_clock::now();
    // On a cold cache, pre-warm the `clang -###` linker template in parallel with object compilation
    // so the link step starts `ld.lld` directly with zero driver-probe latency.
    std::thread link_prewarm;
    if (!wasm && !staticlib && !cdylib && !file_exists(link_template_path(tc, link_flags))) {
        link_prewarm = std::thread([&] { prewarm_link_template(tc, link_flags); });
    }
    struct PrewarmJoin {
        std::thread& t;
        ~PrewarmJoin() {
            if (t.joinable()) t.join();
        }
    } prewarm_guard{link_prewarm};
    // Compiles every object that isn't in the cache, and marks the rest as just used. It runs again
    // when the link finds one gone: another build's `trim` can read an object's time before this
    // build marks it, and delete it after.
    auto make_objects = [&]() -> bool {
        struct CompileJob {
            std::vector<std::string> cmd;
            std::size_t weight = 0;
            int pch_group = -1;  // -1 = no PCH dep; 0/1/2 = depends on PCH slot
            bool is_pch = false;
            int pch_id = -1;
            std::string pch_temp;
            std::string pch_final;
            std::string rm_c_path;
            std::string obj;
        };
        std::vector<CompileJob> jobs;
        std::vector<std::pair<std::string, std::string>> renames;
        auto compile = [&](const std::string& src_path, const std::string& obj, const std::vector<std::string>& extra,
                           const std::vector<std::string>* own_flags = nullptr, std::size_t weight = 0,
                           int pch_group = -1, const std::string& rm_c = "") {
            std::string temp = obj + ".tmp" + unique_stamp();
            std::vector<std::string> cmd = {tc.clang, "-c"};
            const std::vector<std::string>& base = own_flags ? *own_flags : flags;
            cmd.insert(cmd.end(), base.begin(), base.end());
            cmd.insert(cmd.end(), extra.begin(), extra.end());
            cmd.push_back("-I" + runtime.string());
            cmd.push_back(src_path);
            cmd.push_back("-o");
            cmd.push_back(temp);
            jobs.push_back({std::move(cmd), weight, pch_group, false, -1, {}, {}, rm_c, obj});
            renames.push_back({temp, obj});
        };
        bool runtime_too = false;
        // The libraries this build compiles, by their names, and those another build is compiling,
        // which it waits for, with its lock on each it compiles.
        std::vector<const Vendored*> vendored_now, vendored_wait;
        std::vector<CompileLockGuard> vendored_guards(vendored.size());
        fs::path lock_dir = long_path((fs::path(tc.cache) / "vendor-locks").string());
        if (!vendored.empty()) make_dirs(lock_dir);
        auto lock_path = [&](const Vendored& v) { return lock_dir / fs::path(v.obj).filename(); };
        if (!library) {  // a library links none of the runtime
            constexpr std::size_t kVendoredWeight = ~std::size_t{0};
            constexpr std::size_t kRuntimeWeight = kVendoredWeight - 2;
            std::vector<std::string> rt_defs = {"-D_CRT_SECURE_NO_WARNINGS"};
            if (probe) rt_defs.push_back("-DCX_PROBE");
            if (!cache_hit_touch(rt_obj)) {
                std::vector<std::string> extra = rt_defs;
                if (sched) extra.push_back("-DCX_SCHED");
                compile((runtime / rt_file).string(), rt_obj, extra, rt_native ? &glue_flags : nullptr, kRuntimeWeight);
                runtime_too = true;
            }
            if (!wasm && !cache_hit_touch(alloc_obj)) {
                compile((runtime / "calx_alloc.c").string(), alloc_obj, rt_defs, nullptr, kRuntimeWeight);
            }
            for (const RtPart& rp : parts) {
                const std::vector<std::string>* pflags = rp.flag_mode == 3 ? &cold_flags
                                                       : rp.flag_mode == 2 ? &glue_flags
                                                       : rp.flag_mode == 1 ? &native_flags
                                                                           : nullptr;
                if (cache_hit_touch(rp.obj)) continue;
                std::vector<std::string> extra = rt_defs;
                if (scheduled_part(rp.file)) extra.push_back("-DCX_SCHED");
                if (rp.file == "calx_http.c" && tc.target.os == Os::ios) {
                    // On iOS, HTTP is URLSession's and WebSockets' connections Network.framework's,
                    // so that part is Objective-C, which links its frameworks itself (CLX-410).
                    extra.insert(extra.end(), {"-x", "objective-c"});
                }
                compile((runtime / rp.file).string(), rp.obj, extra, pflags, kRuntimeWeight);
            }
            for (std::size_t i = 0; i < vendored.size(); i++) {
                const Vendored& v = vendored[i];
                if (cache_hit_touch(v.obj)) continue;
                auto lock = vendored_guards[i].try_acquire(lock_path(v));
                if (lock == CompileLock::busy) {
                    vendored_wait.push_back(&v);
                } else if (cache_hit_touch(v.obj)) {
                    continue;
                } else if (lock == CompileLock::unavailable) {
                    std::fprintf(stderr, "calx: can't lock the cached object %s\n", v.obj.c_str());
                    return false;
                } else {
                    // Seconds of waiting with nothing said would look like a hang. The status line
                    // says it where there is one.
                    vendored_now.push_back(&v);
                    if (stderr_is_terminal() && !term::err().live) {
                        std::fprintf(stderr, "calx: compiling %s, once (%s)\n", v.name, v.time);
                    }
                    compile(v.src.string(), v.obj, {"-D_CRT_SECURE_NO_WARNINGS"}, &v.flags, kVendoredWeight);
                }
            }
        }
        // Another build of a program of the same name may write the same file at the same time.
        if (!res_obj.empty()) {
            if (!cache_hit_touch(res_obj) && !write_file_atomic(res_obj, res_text) && !file_exists(res_obj)) {
                std::fprintf(stderr, "calx: can't write %s\n", res_obj.c_str());
                return false;
            }
        }
        // CLX-371: the files packages list under [c], in the language their extension names.
        std::size_t foreign_count = 0;
        for (const auto& [s, obj] : foreign) {
            if (cache_hit_touch(obj)) continue;
            std::vector<std::string> extra = {"-x", s->language};
            // Visual Studio's C++ library stops a clang older than the one it was made with, and
            // the clang Calx carries isn't made to match whichever Visual Studio is installed.
            if (tc.target.os == Os::windows && !tc.mingw && s->language.find("++") != std::string::npos) {
                extra.push_back("-D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH");
            }
            extra.insert(extra.end(), s->flags.begin(), s->flags.end());
            compile(s->path, obj, extra, &foreign_flags);
            foreign_count++;
        }
        // Determine which module objects are missing, and count how many use each PCH flavor.
        std::vector<std::size_t> missing;
        std::size_t flavor_counts[3] = {0, 0, 0};
        for (std::size_t i = 0; i < c_sources.size(); i++) {
            if (cache_hit_touch(objs[i])) continue;
            missing.push_back(i);
            if (!is_build_unit(i) && !is_embed_unit(c_sources[i])) {
                flavor_counts[unit_flavor[i]]++;
            }
        }
        // Use an existing PCH whenever present; only build a new PCH when 3+ modules need it, and
        // schedule the PCH build inside the parallel DAG alongside runtime compilation so it adds
        // zero serial latency to cold builds.
        struct PchPlan {
            std::vector<std::string> extra;
            int dep_id = -1;  // 0/1/2 if building PCH in DAG, -1 if already cached or skipped
        };
        auto plan_pch = [&](int id, std::size_t count, const std::vector<std::string>& fl, const std::string& fl_text) -> PchPlan {
            if (count == 0) return {};
            fs::path hdr = runtime / "calx_rt.h";
            Stamp hs = stamp_of(hdr.string());
            if (!hs.ok) return {};
            std::string pch_key = hash_hex({"pch", hdr.string(), std::to_string(hs.size), std::to_string(hs.time),
                                            rt_hash, fl_text, tc.identity});
            std::string pch_path = (fs::path(obj_dir) / (pch_key + ".pch")).string();
            if (cache_hit_touch(pch_path)) {
                return {{"-include-pch", pch_path}, -1};
            }
            // Skip building an uncached PCH for 1-2 files: parsing calx_rt.h directly is faster
            // than building a PCH first and then deserializing it.
            if (count < 3) return {};
            std::string temp_pch = pch_path + ".tmp" + unique_stamp();
            std::vector<std::string> pch_cmd = {tc.clang, "-c", "-x", "c-header"};
            pch_cmd.insert(pch_cmd.end(), fl.begin(), fl.end());
            pch_cmd.push_back("-I" + runtime.string());
            pch_cmd.push_back(hdr.string());
            pch_cmd.push_back("-o");
            pch_cmd.push_back(temp_pch);
            constexpr std::size_t kPchWeight = ~std::size_t{0} - 1;
            jobs.push_back({std::move(pch_cmd), kPchWeight, -1, true, id, temp_pch, pch_path, {}, {}});
            return {{"-include-pch", pch_path}, id};
        };
        PchPlan pch_main = plan_pch(0, flavor_counts[0], flags, flag_text);
        PchPlan pch_native = plan_pch(1, flavor_counts[1], native_flags, native_flag_text);
        PchPlan pch_glue = plan_pch(2, flavor_counts[2], glue_flags, glue_flag_text);

        auto tw0 = std::chrono::steady_clock::now();
        std::string c_stamp = unique_stamp();
        std::vector<std::string> c_paths(missing.size());
        for (std::size_t k = 0; k < missing.size(); k++) {
            std::size_t i = missing[k];
            fs::path c_path = fs::path(obj_dir) / (keys[i] + "." + c_stamp + (pgo ? "" : ".c"));
            if (pgo) {
                make_dirs(long_path(c_path.string()));
                c_path /= "calx.c";
            }
            c_paths[k] = c_path.string();
            if (is_build_unit(i) && lto) {
                compile(c_paths[k], objs[i], {}, &native_flags, c_sources[i].size(), -1, c_paths[k]);
            } else if (is_embed_unit(c_sources[i])) {
                compile(c_paths[k], objs[i], {}, lto ? &native_flags : nullptr, c_sources[i].size(), -1, c_paths[k]);
            } else if (unit_flavor[i] == 2) {
                compile(c_paths[k], objs[i], pch_glue.extra, &glue_flags, c_sources[i].size(), pch_glue.dep_id, c_paths[k]);
            } else if (unit_flavor[i] == 1) {
                compile(c_paths[k], objs[i], pch_native.extra, &native_flags, c_sources[i].size(), pch_native.dep_id, c_paths[k]);
            } else {
                compile(c_paths[k], objs[i], pch_main.extra, nullptr, c_sources[i].size(), pch_main.dep_id, c_paths[k]);
            }
        }
        auto remove_c = [&] {
            std::error_code ec;
            for (const std::string& c_path : c_paths) {
                fs::remove(c_path, ec);
                if (pgo) fs::remove(fs::path(c_path).parent_path(), ec);
            }
        };
        std::atomic<bool> write_failed{false};
        std::string failed_path;
        unsigned wthreads = missing.size() >= 16 ? std::min<unsigned>(static_cast<unsigned>(missing.size()), std::min(8u, job_count())) : 1;
        if (wthreads <= 1) {
            for (std::size_t k = 0; k < missing.size(); k++) {
                if (!write_file_direct(c_paths[k], c_sources[missing[k]])) {
                    write_failed = true;
                    failed_path = c_paths[k];
                    break;
                }
            }
        } else {
            std::atomic<std::size_t> wnext{0};
            std::vector<std::thread> wworkers;
            wworkers.reserve(wthreads);
            for (unsigned t = 0; t < wthreads; t++) {
                wworkers.emplace_back([&] {
                    for (;;) {
                        std::size_t k = wnext.fetch_add(1, std::memory_order_relaxed);
                        if (k >= missing.size() || write_failed.load(std::memory_order_relaxed)) break;
                        if (!write_file_direct(c_paths[k], c_sources[missing[k]])) {
                            if (!write_failed.exchange(true)) failed_path = c_paths[k];
                            break;
                        }
                    }
                });
            }
            for (auto& w : wworkers) w.join();
        }
        if (write_failed) {
            std::fprintf(stderr, "calx: can't write %s\n", failed_path.c_str());
            remove_c();
            return false;
        }
        double write_c_ms = ms_since(tw0);
        // LPT scheduling: start PCH + runtime + largest compile jobs first so no single big shard sits at the tail.
        std::stable_sort(jobs.begin(), jobs.end(), [](const CompileJob& a, const CompileJob& b) { return a.weight > b.weight; });
        int pch_job_idx[3] = {-1, -1, -1};
        for (std::size_t j = 0; j < jobs.size(); j++) {
            if (jobs[j].is_pch && jobs[j].pch_id >= 0 && jobs[j].pch_id < 3) {
                pch_job_idx[jobs[j].pch_id] = static_cast<int>(j);
            }
        }
        std::vector<DagJob> dag_jobs;
        dag_jobs.reserve(jobs.size());
        for (CompileJob& j : jobs) {
            int dep = (j.pch_group >= 0 && j.pch_group < 3) ? pch_job_idx[j.pch_group] : -1;
            std::function<bool(int)> on_done;
            if (j.is_pch) {
                std::string t_pch = j.pch_temp, f_pch = j.pch_final;
                on_done = [t_pch = std::move(t_pch), f_pch = std::move(f_pch)](int st) {
                    if (st != 0) {
                        std::error_code ec;
                        fs::remove(long_path(t_pch), ec);
                        return false;
                    }
                    return place_new(t_pch, f_pch) != Placed::failed;
                };
            } else if (!j.rm_c_path.empty()) {
                std::string rm = j.rm_c_path;
                on_done = [rm = std::move(rm)](int st) {
                    std::error_code ec;
                    fs::remove(long_path(rm), ec);
                    return st == 0;
                };
            }
            dag_jobs.push_back({std::move(j.cmd), dep, std::move(on_done)});
        }
        if (verbose) {
            for (const auto& c : dag_jobs) {
                for (const std::string& a : c.cmd) std::fprintf(stderr, "%s ", a.c_str());
                std::fputc('\n', stderr);
            }
        }
        if (!dag_jobs.empty()) {
            std::size_t n = c_paths.size();
            std::string vendored_names;
            for (const Vendored* v : vendored_now) vendored_names += (vendored_names.empty() ? "" : " and ") + std::string(v->name);
            term::step(!vendored_now.empty() ? "Compiling " + vendored_names + ", once (" + vendored_now.back()->time + ")"
                       : runtime_too         ? std::string("Compiling the runtime, once for this toolchain and mode")
                       : foreign_count > 0 && n == 0
                           ? "Compiling " + std::to_string(foreign_count) + (foreign_count == 1 ? " C file" : " C files")
                           : "Compiling " + std::to_string(n) + (n == 1 ? " module" : " modules"));
            auto tc0 = std::chrono::steady_clock::now();
            std::vector<std::string> logs;
            if (pgo_use) {
                logs.reserve(jobs.size());
                for (const CompileJob& job : jobs) {
                    logs.push_back((job.is_pch ? job.pch_temp : job.obj) + "." + c_stamp + ".log");
                }
            }
            int status = run_parallel_dag(dag_jobs, logs);
            double clang_only_ms = ms_since(tc0);
            if (detail) {
                std::fprintf(stderr, "  [build] write_c: %.1f ms (%zu files), clang_parallel: %.1f ms (%zu jobs)\n",
                             write_c_ms, c_paths.size(), clang_only_ms, dag_jobs.size());
            }
            std::error_code ec;
            remove_c();
            std::string unreadable, others;
            for (std::size_t j = 0; j < logs.size(); j++) {
                std::string said;
                ProfileFit fit;
                read_file(logs[j], said);
                fs::remove(long_path(logs[j]), ec);
                if (jobs[j].is_pch && status == 0) continue;
                auto unit = std::find(objs.begin(), objs.end(), jobs[j].obj);
                std::string_view c;
                if (unit != objs.end()) c = c_sources[static_cast<std::size_t>(unit - objs.begin())];
                others += read_fit(said, c, pgo_env, fit);
                if (unreadable.empty()) unreadable = fit.unreadable;
                if (status != 0 || unit == objs.end()) continue;
                fit.functions = count_functions(c);
                write_file_atomic(jobs[j].obj + ".fit", std::to_string(fit.functions) + " " + std::to_string(fit.changed) + " " +
                                                            (fit.foreign ? "1\n" : "0\n"));
            }
            // Each clang says the same of a profile it can't use, so that's said once, below.
            bool bad_profile = status != 0 && pgo_use && (!unreadable.empty() || !is_profile(pgo_env));
            if (!bad_profile && !others.empty()) std::fputs(others.c_str(), stderr);
            if (status != 0) {
                for (auto& [temp, obj] : renames) fs::remove(long_path(temp), ec);
            }
            if (bad_profile && is_profile(pgo_env)) {
                std::fprintf(stderr, "calx: clang can't use the profile %s, which CALX_PGO names: %s\n", pgo_env.c_str(), unreadable.c_str());
                return false;
            }
            if (bad_profile) {
                std::fprintf(stderr, "calx: %s, which CALX_PGO names, isn't a profile clang can use; `llvm-profdata merge -o "
                                     "app.profdata FILES` makes one of the .profraw files a program built with "
                                     "CALX_PGO=generate leaves\n",
                             pgo_env.c_str());
                return false;
            }
            if (status != 0 && foreign_count > 0) {
                std::fprintf(stderr, "calx: clang failed (status %d); what it said above is about the files a calx.toml lists "
                                     "under [c], or else `calx doctor` says what's missing\n",
                             status);
                return false;
            }
            if (status != 0) {
                // The compiler checks everything it emits, so a failure is either clang not finding the
                // system's headers and libraries, or a bug in Calx.
                std::fprintf(stderr,
                             "calx: clang failed (status %d). If it couldn't find a header or a library, `calx doctor`\n"
                             "says what's missing. Otherwise it's a bug in the Calx compiler, worth reporting at\n"
                             "https://github.com/ellipog/calx/issues\n",
                             status);
                return false;
            }
            // Another build may have made the same object meanwhile, and be reading it: its stays.
            for (auto& [temp, obj] : renames) {
                if (place_new(temp, obj) == Placed::failed) {
                    std::fprintf(stderr, "calx: can't write %s\n", obj.c_str());
                    return false;
                }
            }
        }
        // Publish our objects and release their locks before waiting on another build's objects.
        vendored_guards.clear();
        for (const Vendored* v : vendored_wait) {
            CompileLockGuard guard;
            auto path = lock_path(*v);
            auto lock = CompileLock::busy;
            while (!file_exists(v->obj) && (lock = guard.try_acquire(path)) == CompileLock::busy) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (file_exists(v->obj)) {
                touch(v->obj);
            } else {
                if (lock == CompileLock::unavailable) {
                    std::fprintf(stderr, "calx: can't lock the cached object %s\n", v->obj.c_str());
                    return false;
                }
                std::string temp = v->obj + ".tmp" + unique_stamp();
                std::vector<std::string> cmd = {tc.clang, "-c"};
                cmd.insert(cmd.end(), v->flags.begin(), v->flags.end());
                cmd.push_back("-D_CRT_SECURE_NO_WARNINGS");
                cmd.push_back("-I" + runtime.string());
                cmd.push_back(v->src.string());
                cmd.push_back("-o");
                cmd.push_back(temp);
                if (run_parallel({cmd}) != 0 || place_new(temp, v->obj) == Placed::failed) {
                    std::error_code ec;
                    fs::remove(temp, ec);
                    return false;
                }
            }
        }
        return true;
    };
    if (!make_objects()) return r;
    if (link_prewarm.joinable()) link_prewarm.join();
    r.compile_ms = ms_since(t0);
    say_fit();

    auto t1 = std::chrono::steady_clock::now();
    // Linked under a unique name, then renamed, so two builds of one program can't collide. On
    // Windows the PDB keeps the unique name, which the executable records, so debuggers find it.
    std::string stamp = unique_stamp();
    std::string temp_exe = (fs::path(tc.cache) / "bin" / (exe_key + "." + stamp + suffix)).string();
    std::string link_to;  // the name the linker is given, where it isn't `temp_exe`
#ifdef _WIN32
    fs::path temp_cdylib_dir;
    std::string temp_implib, final_implib, temp_pdb;
    if (cdylib) {
        // Link under a unique folder using the output DLL's own filename so both the PE export
        // directory and the `.lib` import library record that filename rather than a cache hash.
        std::string dll_name = soname.empty() ? (exe_key + ".dll") : soname;
        temp_cdylib_dir = fs::path(tc.cache) / "bin" / (exe_key + "." + stamp);
        make_dirs(long_path(temp_cdylib_dir.string()));
        temp_exe = (temp_cdylib_dir / dll_name).string();
        temp_implib = (temp_cdylib_dir / fs::path(dll_name).replace_extension(".lib")).string();
        final_implib = fs::path(r.exe).replace_extension(".lib").string();
        temp_pdb = (fs::path(tc.cache) / "bin" / (exe_key + "." + stamp + ".pdb")).string();
        if (tc.mingw) {
            // clang adds `.exe` to a name without a suffix, but not to one that ends with a dot, which
            // Windows drops.
            if (fs::path(dll_name).extension().empty()) link_to = temp_exe + ".";
            link_flags.push_back("-Xlinker");
            link_flags.push_back("--pdb=" + temp_pdb);
            link_flags.push_back("-Xlinker");
            link_flags.push_back("--out-implib=" + temp_implib);
        } else {
            link_flags.push_back("-Xlinker");
            link_flags.push_back("/PDB:" + temp_pdb);
            link_flags.push_back("-Xlinker");
            link_flags.push_back("/implib:" + temp_implib);
        }
    }
#endif
    std::vector<std::string> inputs = objs;
    for (const PrebuiltUnit& pu : prebuilt) {
        touch(pu.obj_path);
        inputs.push_back(pu.obj_path);
    }
    if (!library) {
        inputs.push_back(rt_obj);
        if (!wasm) inputs.push_back(alloc_obj);
        for (const RtPart& rp : parts) inputs.push_back(rp.obj);
        for (const Vendored& v : vendored) inputs.push_back(v.obj);
    }
    for (const auto& [s, obj] : foreign) inputs.push_back(obj);
    if (!res_obj.empty()) inputs.push_back(res_obj);
    term::step(staticlib ? "Making the static library" : lto ? "Linking, and optimizing across modules" : "Linking");
    auto put_together = [&]() {
        return staticlib ? archive_objects(tc, inputs, temp_exe, verbose)
               : wasm    ? link_wasm(tc, inputs, temp_exe, link_flags, verbose)
                         : link_program(tc, inputs, link_to.empty() ? temp_exe : link_to, link_flags, verbose);
    };
    bool linked = put_together();
    if (!linked && std::any_of(inputs.begin(), inputs.end(), [](const std::string& f) { return !file_exists(f); })) {
        linked = make_objects() && put_together();
    }
    if (!linked) {
#ifdef _WIN32
        if (!temp_cdylib_dir.empty()) {
            std::error_code rm_ec;
            fs::remove_all(long_path(temp_cdylib_dir.string()), rm_ec);
        }
#endif
        if (!staticlib && linking.any()) {
            std::string names;
            for (const std::string& lib : linking.libraries) names += (names.empty() ? "" : ", ") + lib;
            for (const std::string& fw : linking.frameworks) names += (names.empty() ? "" : ", ") + fw;
            std::fprintf(stderr,
                         "calx: linking failed; if it couldn't find a C library the program links (%s), `-L FOLDER` adds "
                         "where to look, and `calx doctor` checks the linker and the system's libraries\n",
                         names.c_str());
        } else if (!staticlib) {
            std::fprintf(stderr, "calx: linking failed; `calx doctor` checks the linker and the system's libraries\n");
        }
        return r;
    }
    [[maybe_unused]] std::error_code ec;
#ifdef __APPLE__
    // The DWARF the objects hold, in one file beside the program, `<program>.dwarf`, which the
    // runtime's traces read and the cache trims with it: macOS's linker leaves it in the objects.
    // It goes in first, so a program in the cache always has its file. Without dsymutil, traces
    // name no lines.
    // A static library's objects keep their own, for the host's link to gather.
    if (!staticlib && !wasm && !tc.dsymutil.empty()) {
        std::vector<std::string> gather = {tc.dsymutil, "--flat", "-o", temp_exe + ".dwarf", temp_exe};
        if (verbose) print_command(gather);
        if (run_to_file(gather, temp_exe + ".log") == 0) place_new(temp_exe + ".dwarf", r.exe + ".dwarf");
        else fs::remove(temp_exe + ".dwarf", ec);
        fs::remove(temp_exe + ".log", ec);
    }
    // ThinLTO's objects, which only dsymutil read: the folder link_program named for this link.
    fs::remove_all(temp_exe + ".lto", ec);
#endif
    // A program or library another build of the same one put there first stays, as it may be
    // being copied out or archived into a host's link right now.
    Placed placed = place_new(temp_exe, r.exe);
    if (placed == Placed::failed) {
#ifdef _WIN32
        if (!temp_cdylib_dir.empty()) fs::remove_all(long_path(temp_cdylib_dir.string()), ec);
#endif
        std::fprintf(stderr, "calx: can't write %s\n", r.exe.c_str());
        return r;
    }
#ifdef _WIN32
    if (cdylib) {
        if (file_exists(temp_implib)) place_new(temp_implib, final_implib);
        if (placed == Placed::already_there && !temp_pdb.empty()) fs::remove(long_path(temp_pdb), ec);
        if (!temp_cdylib_dir.empty()) fs::remove_all(long_path(temp_cdylib_dir.string()), ec);
    } else if (placed == Placed::already_there) {
        // The PDB of a program that lost names nothing that's kept.
        fs::remove(long_path(fs::path(temp_exe).replace_extension(".pdb").string()), ec);
    }
#endif
    r.link_ms = ms_since(t1);
    r.ok = true;
    // `CALX_CACHE_MB` keeps that many megabytes of each, however many files: a CI job that builds
    // more programs than the limits hold, and keeps the cache for its next run, then finds the
    // files its first builds made still there.
    // Nothing used in the last 10 minutes (kCacheGrace) is ever trimmed, so scanning the cache at
    // most once every 30 seconds avoids millions of stat calls during a test suite.
    fs::path trim_mark = fs::path(tc.cache) / ".trimmed";
    auto trim_now = fs::file_time_type::clock::now();
    std::error_code trim_ec;
    auto last_trim = fs::last_write_time(trim_mark, trim_ec);
    if (trim_ec || trim_now - last_trim >= std::chrono::seconds(30)) {
        if (trim_ec) write_file_atomic(trim_mark.string(), "");
        else fs::last_write_time(trim_mark, trim_now, trim_ec);
        std::size_t keep_programs = kKeepPrograms, keep_objects = kKeepObjects;
        std::uintmax_t program_bytes = kProgramBytes, object_bytes = kObjectBytes;
        std::string mb = env("CALX_CACHE_MB");
        unsigned long long megabytes = mb.empty() ? 0 : std::strtoull(mb.c_str(), nullptr, 10);
        if (megabytes > 0) {
            keep_programs = keep_objects = static_cast<std::size_t>(-1);
            program_bytes = object_bytes = static_cast<std::uintmax_t>(megabytes) << 20;
        }
        trim(fs::path(tc.cache) / "bin", keep_programs, program_bytes);
        trim(obj_dir, keep_objects, object_bytes);
    }
    return r;
}

}  // namespace calx
