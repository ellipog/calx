#include "jobs.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#endif

namespace calx {

namespace {

std::size_t jobs_of(const std::string& v) {
    bool number = !v.empty() && v.size() <= 6 && v.find_first_not_of("0123456789") == std::string::npos;
    return number ? std::stoul(v) : 0;
}

unsigned count_processors() {
    unsigned all = std::max(1u, std::thread::hardware_concurrency());
#ifdef _WIN32
    // Both are 0 for a process on several processor groups, which has no one mask.
    DWORD_PTR mine = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &mine, &system) && mine != 0 && mine != system) {
        return static_cast<unsigned>(std::popcount(static_cast<unsigned long long>(mine)));
    }
#elif defined(__linux__)
    // It fails on a machine with more processors than a `cpu_set_t` has room for.
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) return static_cast<unsigned>(std::max(1, CPU_COUNT(&set)));
#endif
    return all;
}

}  // namespace

std::size_t jobs_in(const char* name) {
    const char* v = std::getenv(name);
    return v ? jobs_of(v) : 0;
}

bool set_jobs(const std::string& n) {
    if (jobs_of(n) == 0) return false;
#ifdef _WIN32
    _putenv_s("CALX_JOBS", n.c_str());
#else
    setenv("CALX_JOBS", n.c_str(), 1);
#endif
    return true;
}

unsigned processors() {
    static const unsigned n = count_processors();
    return n;
}

unsigned job_count() {
    std::size_t n = jobs_in("CALX_JOBS");
    return n > 0 && n < processors() ? static_cast<unsigned>(n) : processors();
}

}  // namespace calx
