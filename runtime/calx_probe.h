/* What std.probe counts. The runtime of a program that uses it is built with CX_PROBE, and then counts, on
 * each thread, what the program allocates and frees, and each call to the system here that can make a
 * thread wait. Each file of the runtime includes this after the system's headers, so a call in it to one of
 * these is the macro's, which counts and then calls it. Built without CX_PROBE, there's nothing here.
 *
 * A new call to the system goes here too, unless docs/std/probe.md says its kind isn't counted: the clock,
 * what the system says of the process or a thread, setting up signal handlers and locks, and waking a
 * thread. Nothing here looks at the program's own C, at C packages, at SQLite or at libopus. */
#ifndef CALX_PROBE_H
#define CALX_PROBE_H
#ifndef CX_PROBE
#define CX_PROBE_LOCK() ((void)0)
#else

#include <stdlib.h>
#ifndef _WIN32
/* Some files include some of these later, which would then declare a macro. */
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ftw.h>
#include <ifaddrs.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#ifdef __APPLE__
#include <copyfile.h>
#include <dispatch/dispatch.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#else
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#include <sys/epoll.h>
#include <sys/random.h>
#endif
#endif

/* In the order of std.probe's `Counts`. */
enum {
    CX_PROBE_ALLOCATIONS,
    CX_PROBE_BYTES,
    CX_PROBE_FREES,
    CX_PROBE_LOCKS,
    CX_PROBE_WAITS,
    CX_PROBE_SYSTEM,
    CX_PROBE_COUNTS
};
extern _Thread_local cx_u64 cx_probe_counts[CX_PROBE_COUNTS];
#define CX_PROBED(what, ...) (cx_probe_counts[CX_PROBE_##what]++, __VA_ARGS__)

#ifdef CX_PROBE_ALLOCATOR
/* The functions the program calls are at the end of calx_alloc.c, which count and call these. What the
 * allocator does for itself, such as taking memory from malloc in a debug build, isn't the program's. */
#define cx_alloc probed_alloc
#define cx_realloc probed_realloc
#define cx_realloc_keep probed_realloc_keep
#define cx_free probed_free
void* cx_alloc(cx_usize n);
void* cx_realloc(void* p, cx_usize old, cx_usize n);
void* cx_realloc_keep(void* p, cx_usize old, cx_usize n, cx_usize keep);
void cx_free(void* p, cx_usize n);
#else
static inline void* cx_probe_took(void* p, size_t n) {
    cx_probe_counts[CX_PROBE_ALLOCATIONS]++;
    cx_probe_counts[CX_PROBE_BYTES] += n;
    return p;
}
static inline void* cx_probe_malloc(size_t n) { return cx_probe_took(malloc(n), n); }
static inline void* cx_probe_calloc(size_t n, size_t size) { return cx_probe_took(calloc(n, size), n * size); }
static inline void* cx_probe_realloc(void* p, size_t n) { return cx_probe_took(realloc(p, n), n); }
static inline void cx_probe_free(void* p) {
    cx_probe_counts[CX_PROBE_FREES] += p != 0;
    free(p);
}
#define malloc(n) cx_probe_malloc(n)
#define calloc(n, size) cx_probe_calloc(n, size)
#define realloc(p, n) cx_probe_realloc(p, n)
#define free(p) cx_probe_free(p)
#ifndef _WIN32
/* It allocates what it gives when it's given nowhere to put it, which its caller frees. */
static inline char* cx_probe_realpath(const char* path, char* to) {
    char* r = realpath(path, to);
    if (r && !to) {
        size_t n = 0;
        while (r[n]) n++;
        (void)cx_probe_took(r, n + 1);
    }
    return r;
}
#define realpath(...) CX_PROBED(SYSTEM, cx_probe_realpath(__VA_ARGS__))
#endif
#endif

/* The runtime's own spin locks, the allocator's among them, are taken with an exchange that acquires. One
 * that's taken another way says so with this. */
#define CX_PROBE_LOCK() ((void)CX_PROBED(LOCKS, 0))
#define __atomic_exchange_n(p, v, order) (cx_probe_counts[CX_PROBE_LOCKS] += (order) == __ATOMIC_ACQUIRE, __atomic_exchange_n(p, v, order))

/* A turn of a loop that waits for another thread is a wait too. */
static inline void cx_probe_pause(void) { CX_SPIN_PAUSE(); }
#undef CX_SPIN_PAUSE
#define CX_SPIN_PAUSE() CX_PROBED(WAITS, cx_probe_pause())

#define fopen(...) CX_PROBED(SYSTEM, fopen(__VA_ARGS__))
#define fread(...) CX_PROBED(SYSTEM, fread(__VA_ARGS__))
#define fwrite(...) CX_PROBED(SYSTEM, fwrite(__VA_ARGS__))
#define fputs(...) CX_PROBED(SYSTEM, fputs(__VA_ARGS__))
#define fflush(...) CX_PROBED(SYSTEM, fflush(__VA_ARGS__))
#define fclose(...) CX_PROBED(SYSTEM, fclose(__VA_ARGS__))
#define fgets(...) CX_PROBED(SYSTEM, fgets(__VA_ARGS__))
#define fscanf(...) CX_PROBED(SYSTEM, fscanf(__VA_ARGS__))
#define socket(...) CX_PROBED(SYSTEM, socket(__VA_ARGS__))
#define bind(...) CX_PROBED(SYSTEM, bind(__VA_ARGS__))
#define listen(...) CX_PROBED(SYSTEM, listen(__VA_ARGS__))
#define shutdown(...) CX_PROBED(SYSTEM, shutdown(__VA_ARGS__))
#define gethostname(...) CX_PROBED(SYSTEM, gethostname(__VA_ARGS__))
#define connect(...) CX_PROBED(SYSTEM, connect(__VA_ARGS__))
#define accept(...) CX_PROBED(SYSTEM, accept(__VA_ARGS__))
#define send(...) CX_PROBED(SYSTEM, send(__VA_ARGS__))
#define recv(...) CX_PROBED(SYSTEM, recv(__VA_ARGS__))
#define sendto(...) CX_PROBED(SYSTEM, sendto(__VA_ARGS__))
#define recvfrom(...) CX_PROBED(SYSTEM, recvfrom(__VA_ARGS__))
#define getaddrinfo(...) CX_PROBED(SYSTEM, getaddrinfo(__VA_ARGS__))
#define select(...) CX_PROBED(WAITS, select(__VA_ARGS__))

#ifdef _WIN32

#define AcquireSRWLockExclusive(l) CX_PROBED(LOCKS, AcquireSRWLockExclusive(l))
#define AcquireSRWLockShared(l) CX_PROBED(LOCKS, AcquireSRWLockShared(l))
#define TryAcquireSRWLockExclusive(l) CX_PROBED(LOCKS, TryAcquireSRWLockExclusive(l))
#define EnterCriticalSection(l) CX_PROBED(LOCKS, EnterCriticalSection(l))
#define InitOnceExecuteOnce(...) CX_PROBED(LOCKS, InitOnceExecuteOnce(__VA_ARGS__))

#define Sleep(ms) CX_PROBED(WAITS, Sleep(ms))
#define SwitchToThread() CX_PROBED(WAITS, SwitchToThread())
#define WaitForSingleObject(...) CX_PROBED(WAITS, WaitForSingleObject(__VA_ARGS__))
#define WaitForSingleObjectEx(...) CX_PROBED(WAITS, WaitForSingleObjectEx(__VA_ARGS__))
#define WaitForMultipleObjects(...) CX_PROBED(WAITS, WaitForMultipleObjects(__VA_ARGS__))
#define SleepConditionVariableSRW(...) CX_PROBED(WAITS, SleepConditionVariableSRW(__VA_ARGS__))
#define WaitOnAddress(...) CX_PROBED(WAITS, WaitOnAddress(__VA_ARGS__))
#define GetQueuedCompletionStatus(...) CX_PROBED(WAITS, GetQueuedCompletionStatus(__VA_ARGS__))
#define GetQueuedCompletionStatusEx(...) CX_PROBED(WAITS, GetQueuedCompletionStatusEx(__VA_ARGS__))
#define GetOverlappedResult(h, o, n, wait) (cx_probe_counts[(wait) ? CX_PROBE_WAITS : CX_PROBE_SYSTEM]++, GetOverlappedResult(h, o, n, wait))
#define UnregisterWaitEx(...) CX_PROBED(WAITS, UnregisterWaitEx(__VA_ARGS__))
#define WaitNamedPipeW(...) CX_PROBED(WAITS, WaitNamedPipeW(__VA_ARGS__))

#define VirtualAlloc(...) CX_PROBED(SYSTEM, VirtualAlloc(__VA_ARGS__))
#define VirtualFree(...) CX_PROBED(SYSTEM, VirtualFree(__VA_ARGS__))
#define CreateFileW(...) CX_PROBED(SYSTEM, CreateFileW(__VA_ARGS__))
#define ReadFile(...) CX_PROBED(SYSTEM, ReadFile(__VA_ARGS__))
#define WriteFile(...) CX_PROBED(SYSTEM, WriteFile(__VA_ARGS__))
#define FlushFileBuffers(f) CX_PROBED(SYSTEM, FlushFileBuffers(f))
#define CloseHandle(h) CX_PROBED(SYSTEM, CloseHandle(h))
#define FindClose(h) CX_PROBED(SYSTEM, FindClose(h))
#define ReOpenFile(...) CX_PROBED(SYSTEM, ReOpenFile(__VA_ARGS__))
#define GetFileSizeEx(...) CX_PROBED(SYSTEM, GetFileSizeEx(__VA_ARGS__))
#define SetFilePointerEx(...) CX_PROBED(SYSTEM, SetFilePointerEx(__VA_ARGS__))
#define SetEndOfFile(f) CX_PROBED(SYSTEM, SetEndOfFile(f))
#define LockFileEx(...) CX_PROBED(SYSTEM, LockFileEx(__VA_ARGS__))
#define UnlockFileEx(...) CX_PROBED(SYSTEM, UnlockFileEx(__VA_ARGS__))
#define CreateFileMappingW(...) CX_PROBED(SYSTEM, CreateFileMappingW(__VA_ARGS__))
#define MapViewOfFile(...) CX_PROBED(SYSTEM, MapViewOfFile(__VA_ARGS__))
#define UnmapViewOfFile(p) CX_PROBED(SYSTEM, UnmapViewOfFile(p))
#define GetFileSecurityW(...) CX_PROBED(SYSTEM, GetFileSecurityW(__VA_ARGS__))
#define SetFileSecurityW(...) CX_PROBED(SYSTEM, SetFileSecurityW(__VA_ARGS__))
#define GetNamedSecurityInfoW(...) CX_PROBED(SYSTEM, GetNamedSecurityInfoW(__VA_ARGS__))
#define SetNamedSecurityInfoW(...) CX_PROBED(SYSTEM, SetNamedSecurityInfoW(__VA_ARGS__))
#define GetFileAttributesExW(...) CX_PROBED(SYSTEM, GetFileAttributesExW(__VA_ARGS__))
#define GetDriveTypeW(d) CX_PROBED(SYSTEM, GetDriveTypeW(d))
#define GetLogicalDrives() CX_PROBED(SYSTEM, GetLogicalDrives())
#define GetTempPathW(...) CX_PROBED(SYSTEM, GetTempPathW(__VA_ARGS__))
#define GetCurrentDirectoryW(...) CX_PROBED(SYSTEM, GetCurrentDirectoryW(__VA_ARGS__))
#define SetCurrentDirectoryW(d) CX_PROBED(SYSTEM, SetCurrentDirectoryW(d))
#define _read(...) CX_PROBED(SYSTEM, _read(__VA_ARGS__))
#define _wfopen(...) CX_PROBED(SYSTEM, _wfopen(__VA_ARGS__))
#define PeekNamedPipe(...) CX_PROBED(SYSTEM, PeekNamedPipe(__VA_ARGS__))
#define CreateNamedPipeW(...) CX_PROBED(SYSTEM, CreateNamedPipeW(__VA_ARGS__))
#define ConnectNamedPipe(...) CX_PROBED(SYSTEM, ConnectNamedPipe(__VA_ARGS__))
#define GetConsoleMode(...) CX_PROBED(SYSTEM, GetConsoleMode(__VA_ARGS__))
#define SetConsoleMode(...) CX_PROBED(SYSTEM, SetConsoleMode(__VA_ARGS__))
#define GetConsoleScreenBufferInfo(...) CX_PROBED(SYSTEM, GetConsoleScreenBufferInfo(__VA_ARGS__))
#define GetUserNameW(...) CX_PROBED(SYSTEM, GetUserNameW(__VA_ARGS__))
#define RegGetValueW(...) CX_PROBED(SYSTEM, RegGetValueW(__VA_ARGS__))
#define GetAdaptersAddresses(...) CX_PROBED(SYSTEM, GetAdaptersAddresses(__VA_ARGS__))
#define GetFileAttributesW(...) CX_PROBED(SYSTEM, GetFileAttributesW(__VA_ARGS__))
#define GetFileInformationByHandle(...) CX_PROBED(SYSTEM, GetFileInformationByHandle(__VA_ARGS__))
#define GetFinalPathNameByHandleW(...) CX_PROBED(SYSTEM, GetFinalPathNameByHandleW(__VA_ARGS__))
#define GetDiskFreeSpaceExW(...) CX_PROBED(SYSTEM, GetDiskFreeSpaceExW(__VA_ARGS__))
#define FindFirstFileW(...) CX_PROBED(SYSTEM, FindFirstFileW(__VA_ARGS__))
#define FindFirstFileExW(...) CX_PROBED(SYSTEM, FindFirstFileExW(__VA_ARGS__))
#define FindNextFileW(...) CX_PROBED(SYSTEM, FindNextFileW(__VA_ARGS__))
#define CreateDirectoryW(...) CX_PROBED(SYSTEM, CreateDirectoryW(__VA_ARGS__))
#define RemoveDirectoryW(...) CX_PROBED(SYSTEM, RemoveDirectoryW(__VA_ARGS__))
#define CreateSymbolicLinkW(...) CX_PROBED(SYSTEM, CreateSymbolicLinkW(__VA_ARGS__))
#define CopyFileW(...) CX_PROBED(SYSTEM, CopyFileW(__VA_ARGS__))
#define MoveFileExW(...) CX_PROBED(SYSTEM, MoveFileExW(__VA_ARGS__))
#define DeleteFileW(...) CX_PROBED(SYSTEM, DeleteFileW(__VA_ARGS__))
#define SetFileAttributesW(...) CX_PROBED(SYSTEM, SetFileAttributesW(__VA_ARGS__))
#define SetFileTime(...) CX_PROBED(SYSTEM, SetFileTime(__VA_ARGS__))
#define DeviceIoControl(...) CX_PROBED(SYSTEM, DeviceIoControl(__VA_ARGS__))
#define ReadConsoleW(...) CX_PROBED(SYSTEM, ReadConsoleW(__VA_ARGS__))
#define WSASend(...) CX_PROBED(SYSTEM, WSASend(__VA_ARGS__))
#define WSARecv(...) CX_PROBED(SYSTEM, WSARecv(__VA_ARGS__))
#define WSASendTo(...) CX_PROBED(SYSTEM, WSASendTo(__VA_ARGS__))
#define WSARecvFrom(...) CX_PROBED(SYSTEM, WSARecvFrom(__VA_ARGS__))
#define WSASocketW(...) CX_PROBED(SYSTEM, WSASocketW(__VA_ARGS__))
#define WSAIoctl(...) CX_PROBED(SYSTEM, WSAIoctl(__VA_ARGS__))
#define closesocket(s) CX_PROBED(SYSTEM, closesocket(s))
#define LoadLibraryExW(...) CX_PROBED(SYSTEM, LoadLibraryExW(__VA_ARGS__))
#undef LoadLibraryW
#define LoadLibraryW(name) CX_PROBED(SYSTEM, LoadLibraryW(name))
#define CreateThread(...) CX_PROBED(SYSTEM, CreateThread(__VA_ARGS__))
#define CreateProcessW(...) CX_PROBED(SYSTEM, CreateProcessW(__VA_ARGS__))
#define CreateProcessWithLogonW(...) CX_PROBED(SYSTEM, CreateProcessWithLogonW(__VA_ARGS__))
#define OpenProcess(...) CX_PROBED(SYSTEM, OpenProcess(__VA_ARGS__))
#define TerminateProcess(...) CX_PROBED(SYSTEM, TerminateProcess(__VA_ARGS__))
#define TerminateJobObject(...) CX_PROBED(SYSTEM, TerminateJobObject(__VA_ARGS__))
#define FreeLibrary(l) CX_PROBED(SYSTEM, FreeLibrary(l))
#define BCryptGenRandom(...) CX_PROBED(SYSTEM, BCryptGenRandom(__VA_ARGS__))

#else

#define pthread_mutex_lock(l) CX_PROBED(LOCKS, pthread_mutex_lock(l))
#define pthread_mutex_trylock(l) CX_PROBED(LOCKS, pthread_mutex_trylock(l))
#define pthread_once(...) CX_PROBED(LOCKS, pthread_once(__VA_ARGS__))

#define pthread_cond_wait(...) CX_PROBED(WAITS, pthread_cond_wait(__VA_ARGS__))
#define pthread_cond_timedwait(...) CX_PROBED(WAITS, pthread_cond_timedwait(__VA_ARGS__))
#define pthread_join(...) CX_PROBED(WAITS, pthread_join(__VA_ARGS__))
#define nanosleep(...) CX_PROBED(WAITS, nanosleep(__VA_ARGS__))
#define sched_yield() CX_PROBED(WAITS, sched_yield())
#define poll(...) CX_PROBED(WAITS, poll(__VA_ARGS__))
#define waitpid(...) CX_PROBED(WAITS, waitpid(__VA_ARGS__))
#ifdef __APPLE__
#define fcopyfile(...) CX_PROBED(SYSTEM, fcopyfile(__VA_ARGS__))
#define renamex_np(...) CX_PROBED(SYSTEM, renamex_np(__VA_ARGS__))
#define getentropy(...) CX_PROBED(SYSTEM, getentropy(__VA_ARGS__))
#define arc4random_buf(...) CX_PROBED(SYSTEM, arc4random_buf(__VA_ARGS__))
#define sysctl(...) CX_PROBED(SYSTEM, sysctl(__VA_ARGS__))
#define dispatch_semaphore_wait(...) CX_PROBED(WAITS, dispatch_semaphore_wait(__VA_ARGS__))
#define pthread_cond_timedwait_relative_np(...) CX_PROBED(WAITS, pthread_cond_timedwait_relative_np(__VA_ARGS__))
#define kevent(...) CX_PROBED(WAITS, kevent(__VA_ARGS__))
#define __ulock_wait(...) CX_PROBED(WAITS, __ulock_wait(__VA_ARGS__))
#define os_sync_wait_on_address(...) CX_PROBED(WAITS, os_sync_wait_on_address(__VA_ARGS__))
#define os_sync_wait_on_address_with_timeout(...) CX_PROBED(WAITS, os_sync_wait_on_address_with_timeout(__VA_ARGS__))
#else
#define epoll_wait(...) CX_PROBED(WAITS, epoll_wait(__VA_ARGS__))
#define ppoll(...) CX_PROBED(WAITS, ppoll(__VA_ARGS__))
/* A futex is what the threads of a `parallel for` wait on. Waking them goes past this, as waking a thread
 * isn't counted anywhere. */
#define syscall(n, ...) (cx_probe_counts[(n) == SYS_futex ? CX_PROBE_WAITS : CX_PROBE_SYSTEM]++, syscall(n, ##__VA_ARGS__))
#define copy_file_range(...) CX_PROBED(SYSTEM, copy_file_range(__VA_ARGS__))
#define mremap(...) CX_PROBED(SYSTEM, mremap(__VA_ARGS__))
#define getrandom(...) CX_PROBED(SYSTEM, getrandom(__VA_ARGS__))
#define accept4(...) CX_PROBED(SYSTEM, accept4(__VA_ARGS__))
#define epoll_ctl(...) CX_PROBED(SYSTEM, epoll_ctl(__VA_ARGS__))
#define epoll_create1(...) CX_PROBED(SYSTEM, epoll_create1(__VA_ARGS__))
#define eventfd(...) CX_PROBED(SYSTEM, eventfd(__VA_ARGS__))
#define pipe2(...) CX_PROBED(SYSTEM, pipe2(__VA_ARGS__))
#endif

#define mmap(...) CX_PROBED(SYSTEM, mmap(__VA_ARGS__))
#define munmap(...) CX_PROBED(SYSTEM, munmap(__VA_ARGS__))
#define madvise(...) CX_PROBED(SYSTEM, madvise(__VA_ARGS__))
#define msync(...) CX_PROBED(SYSTEM, msync(__VA_ARGS__))
#define mprotect(...) CX_PROBED(SYSTEM, mprotect(__VA_ARGS__))
#define close(f) CX_PROBED(SYSTEM, close(f))
#define closedir(d) CX_PROBED(SYSTEM, closedir(d))
#define pread(...) CX_PROBED(SYSTEM, pread(__VA_ARGS__))
#define lseek(...) CX_PROBED(SYSTEM, lseek(__VA_ARGS__))
#define fcntl(...) CX_PROBED(SYSTEM, fcntl(__VA_ARGS__))
#define ioctl(...) CX_PROBED(SYSTEM, ioctl(__VA_ARGS__))
#define access(...) CX_PROBED(SYSTEM, access(__VA_ARGS__))
#define symlink(...) CX_PROBED(SYSTEM, symlink(__VA_ARGS__))
#define readlink(...) CX_PROBED(SYSTEM, readlink(__VA_ARGS__))
#define mkdtemp(...) CX_PROBED(SYSTEM, mkdtemp(__VA_ARGS__))
#define nftw(...) CX_PROBED(SYSTEM, nftw(__VA_ARGS__))
#define remove(...) CX_PROBED(SYSTEM, remove(__VA_ARGS__))
#define getcwd(...) CX_PROBED(SYSTEM, getcwd(__VA_ARGS__))
#define chdir(...) CX_PROBED(SYSTEM, chdir(__VA_ARGS__))
#define fchdir(...) CX_PROBED(SYSTEM, fchdir(__VA_ARGS__))
#define pipe(...) CX_PROBED(SYSTEM, pipe(__VA_ARGS__))
#define socketpair(...) CX_PROBED(SYSTEM, socketpair(__VA_ARGS__))
#define sendfile(...) CX_PROBED(SYSTEM, sendfile(__VA_ARGS__))
#define getifaddrs(...) CX_PROBED(SYSTEM, getifaddrs(__VA_ARGS__))
#define getpwuid_r(...) CX_PROBED(SYSTEM, getpwuid_r(__VA_ARGS__))
#define tcgetattr(...) CX_PROBED(SYSTEM, tcgetattr(__VA_ARGS__))
#define tcsetattr(...) CX_PROBED(SYSTEM, tcsetattr(__VA_ARGS__))
#define wait4(...) CX_PROBED(SYSTEM, wait4(__VA_ARGS__))
#define waitid(...) CX_PROBED(SYSTEM, waitid(__VA_ARGS__))
#define kill(...) CX_PROBED(SYSTEM, kill(__VA_ARGS__))
#define dlclose(l) CX_PROBED(SYSTEM, dlclose(l))
#define read(...) CX_PROBED(SYSTEM, read(__VA_ARGS__))
#define write(...) CX_PROBED(SYSTEM, write(__VA_ARGS__))
#define fsync(...) CX_PROBED(SYSTEM, fsync(__VA_ARGS__))
#define open(...) CX_PROBED(SYSTEM, open(__VA_ARGS__))
#define stat(...) CX_PROBED(SYSTEM, stat(__VA_ARGS__))
#define lstat(...) CX_PROBED(SYSTEM, lstat(__VA_ARGS__))
#define fstat(...) CX_PROBED(SYSTEM, fstat(__VA_ARGS__))
#define opendir(...) CX_PROBED(SYSTEM, opendir(__VA_ARGS__))
#define readdir(...) CX_PROBED(SYSTEM, readdir(__VA_ARGS__))
#define mkdir(...) CX_PROBED(SYSTEM, mkdir(__VA_ARGS__))
#define rmdir(...) CX_PROBED(SYSTEM, rmdir(__VA_ARGS__))
#define link(...) CX_PROBED(SYSTEM, link(__VA_ARGS__))
#define unlink(...) CX_PROBED(SYSTEM, unlink(__VA_ARGS__))
#define rename(...) CX_PROBED(SYSTEM, rename(__VA_ARGS__))
#define ftruncate(...) CX_PROBED(SYSTEM, ftruncate(__VA_ARGS__))
#define chmod(...) CX_PROBED(SYSTEM, chmod(__VA_ARGS__))
#define fchmod(...) CX_PROBED(SYSTEM, fchmod(__VA_ARGS__))
#define futimens(...) CX_PROBED(SYSTEM, futimens(__VA_ARGS__))
#define utimensat(...) CX_PROBED(SYSTEM, utimensat(__VA_ARGS__))
#define statvfs(...) CX_PROBED(SYSTEM, statvfs(__VA_ARGS__))
#define dlopen(...) CX_PROBED(SYSTEM, dlopen(__VA_ARGS__))
#define fork() CX_PROBED(SYSTEM, fork())
#define posix_spawn(...) CX_PROBED(SYSTEM, posix_spawn(__VA_ARGS__))
#define pthread_create(...) CX_PROBED(SYSTEM, pthread_create(__VA_ARGS__))

#endif

#endif
#endif
