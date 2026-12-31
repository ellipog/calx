/* The Calx runtime's files and directories, behind std.fs.
 *
 * Paths come from Calx as UTF-8 with a length. On Windows they're converted to UTF-16 for the
 * wide API, so any name works; on Linux they're passed as they are. Each call that fails records
 * why for `cx_fs_error_kind` and `cx_fs_error_code`, per thread.
 *
 * A file is opened, read or written, and closed through a handle, a HANDLE or a descriptor as an
 * i64, so std.fs reads a whole file in a few large reads without a size the file could outgrow.
 * `cx_fs_open`'s `write` is 0 to read, 1 to replace what the file holds, 2 to add to its end, and 3
 * to read and write in place, creating the file if it's missing and keeping what it holds.
 * Results with no fixed size, a directory's names or a new temporary directory's path, go to a
 * per-thread buffer that std.fs copies out.
 *
 * This file is compiled into a program only when it uses std.fs. */
#ifdef _WIN32
#if defined(__x86_64__) || defined(_M_X64)
#define CALX_WIN32_FS
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#endif
#else
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <copyfile.h>
#include <sys/mount.h>
/* macOS names stat's times so. */
#define st_atim st_atimespec
#define st_mtim st_mtimespec
#else
#include <sys/statvfs.h>
#include <sys/syscall.h>
#endif
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calx_rt.h"
#include "calx_probe.h"

CX_COLD void cx_panic_text(const char* at, const char* message);

/* How `cx_fs_rename` moves a file. */
enum { RENAME_SYNC = 1, RENAME_NEW = 2 };

enum { FS_NOT_FOUND = 1, FS_DENIED = 2, FS_EXISTS = 3, FS_BAD_PATH = 4, FS_IS_DIR = 5, FS_NOT_EMPTY = 6, FS_OTHER = 7 };
enum { KIND_NONE = 0, KIND_FILE = 1, KIND_DIR = 2, KIND_LINK = 3, KIND_OTHER = 4, KIND_ERROR = 5 };

static _Thread_local cx_u32 fs_err_kind;
static _Thread_local cx_i32 fs_err_code;

/* The per-thread result buffer. */
static _Thread_local char* fs_buf;
static _Thread_local size_t fs_len, fs_cap;

/* What the last `cx_fs_stat` on this thread found: the size in bytes, and the modified time in
 * milliseconds since 1970. */
static _Thread_local cx_i64 stat_size, stat_modified;
/* And its permission bits, as Unix gives them: read, write and run for the owner, the group and
 * others. */
static _Thread_local cx_u32 stat_mode;
/* And what it is, following links: KIND_FILE, KIND_DIR or KIND_OTHER. */
static _Thread_local cx_u32 stat_kind;

static CX_COLD void fs_out_of_memory(void) { cx_panic_text("<memory>", "out of memory"); }

static void fs_fail(cx_u32 kind, cx_i32 code) {
    fs_err_kind = kind;
    fs_err_code = code;
}

static void buf_add(const char* s, size_t n) {
    if (fs_len + n > fs_cap) {
        size_t c = fs_cap ? fs_cap : 256;
        while (c < fs_len + n) c *= 2;
        char* p = (char*)realloc(fs_buf, c);
        if (!p) fs_out_of_memory();
        fs_buf = p;
        fs_cap = c;
    }
    memcpy(fs_buf + fs_len, s, n);
    fs_len += n;
}

/* A path with a NUL in it would name a different file than it says. */
static int path_ok(const cx_u8* p, size_t n) {
    if (memchr(p, 0, n)) {
        fs_fail(FS_BAD_PATH, 0);
        return 0;
    }
    return 1;
}

/* The system's separator between a path's names, as Java's `File.separatorChar`. */
cx_u8 cx_fs_separator(void) {
#ifdef _WIN32
    return '\\';
#else
    return '/';
#endif
}

#ifdef _WIN32

/* A network share whose server can't be reached, ERROR_BAD_NETPATH, isn't FS_NOT_FOUND, as what's
 * there can't be told. */
static void fail_win(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
        fs_fail(FS_NOT_FOUND, (cx_i32)e);
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
        fs_fail(FS_DENIED, (cx_i32)e);
        break;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        fs_fail(FS_EXISTS, (cx_i32)e);
        break;
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_DIRECTORY:
        fs_fail(FS_BAD_PATH, (cx_i32)e);
        break;
    case ERROR_DIR_NOT_EMPTY:
        fs_fail(FS_NOT_EMPTY, (cx_i32)e);
        break;
    default:
        fs_fail(FS_OTHER, (cx_i32)e);
        break;
    }
}

/* The path as UTF-16, NUL-terminated, which the caller frees; NULL if it can't be. */
static wchar_t* wide(const cx_u8* p, size_t n) {
    if (!path_ok(p, n)) return NULL;
    if (n > 0x7FFFFFFF) {
        fs_fail(FS_BAD_PATH, 0);
        return NULL;
    }
    int units = n ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, NULL, 0) : 0;
    if (n && units == 0) {
        fs_fail(FS_BAD_PATH, (cx_i32)GetLastError());
        return NULL;
    }
    wchar_t* w = (wchar_t*)malloc(((size_t)units + 1) * sizeof(wchar_t));
    if (!w) fs_out_of_memory();
    if (units) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, w, units);
    w[units] = 0;
    return w;
}

/* The path as `wide` gives it, for the calls that open, make or remove what's there: in the `\\?\`
 * form if it's 248 units or more, since Windows' file functions refuse such paths otherwise, and
 * CreateDirectoryW's limit is 248. That form turns off the rest of Windows' path handling, so the
 * path is made absolute by GetFullPathNameW first, with `.` and `..` taken out and each `/` a `\`;
 * a share's `\\server\share` becomes `\\?\UNC\server\share` (CLX-209). A path that isn't absolute counts
 * from the current folder, so how long it is, is known only then. */
static wchar_t* wide_long(const cx_u8* p, size_t n) {
    wchar_t* w = wide(p, n);
    if (!w) return NULL;
    size_t units = wcslen(w);
    if (w[0] == L'\\' && w[1] == L'\\' && (w[2] == L'?' || w[2] == L'.') && w[3] == L'\\') return w;
    int drive = units > 2 && w[1] == L':' && (w[2] == L'\\' || w[2] == L'/');
    int share = units > 1 && (w[0] == L'\\' || w[0] == L'/') && (w[1] == L'\\' || w[1] == L'/');
    if (units < 248 && (drive || share)) return w;
    /* With the NUL, which Windows counts here. */
    DWORD need = GetFullPathNameW(w, 0, NULL, NULL);
    if (need == 0 || (units < 248 && need <= 248)) return w;
    wchar_t* full = (wchar_t*)malloc((size_t)need * sizeof(wchar_t));
    if (!full) fs_out_of_memory();
    DWORD got = GetFullPathNameW(w, need, full, NULL);
    if (got == 0 || got >= need) {
        free(full);
        return w;
    }
    int unc = full[0] == L'\\' && full[1] == L'\\';
    const wchar_t* prefix = unc ? L"\\\\?\\UNC\\" : L"\\\\?\\";
    size_t head = unc ? 8 : 4, skip = unc ? 2 : 0;
    wchar_t* out = (wchar_t*)malloc((head + got - skip + 1) * sizeof(wchar_t));
    if (!out) fs_out_of_memory();
    memcpy(out, prefix, head * sizeof(wchar_t));
    memcpy(out + head, full + skip, (got - skip) * sizeof(wchar_t));
    out[head + got - skip] = 0;
    free(full);
    free(w);
    return out;
}

/* Adds UTF-16 text to the result buffer as UTF-8. An unpaired surrogate becomes U+FFFD. */
static void buf_add_wide(const wchar_t* w, int units) {
    if (units == 0) return;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, w, units, NULL, 0, NULL, NULL);
    if (bytes <= 0) return;
    char* s = (char*)malloc((size_t)bytes);
    if (!s) fs_out_of_memory();
    WideCharToMultiByte(CP_UTF8, 0, w, units, s, bytes, NULL, NULL);
    buf_add(s, (size_t)bytes);
    free(s);
}

cx_i64 cx_fs_open(const cx_u8* path, size_t len, cx_u32 write) {
    wchar_t* w = wide_long(path, len);
    if (!w) return -1;
    /* 3 writes in place, and keeps a file open: shared as Java's FileChannel shares one, so others
     * may read, write and remove it meanwhile. */
    HANDLE h = write == 3 ? CreateFileW(w, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
             : write == 2 ? CreateFileW(w, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
             : write ? CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                     : CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        DWORD attrs = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            fs_fail(FS_IS_DIR, (cx_i32)e);
        } else {
            fail_win(e);
        }
        free(w);
        return -1;
    }
    free(w);
    return (cx_i64)(intptr_t)h;
}

/* A new file to read and write, only if nothing is at the path. CREATE_NEW fails on any name
 * that's there, a link to nothing too, and FILE_FLAG_OPEN_REPARSE_POINT keeps it from following
 * one. Of `mode` only the owner's write bit counts, as in `cx_fs_set_mode`: without it the file is
 * made read-only, and this handle may still write it. Who else may read it is the folder's ACL's
 * to say. */
cx_i64 cx_fs_create_new(const cx_u8* path, size_t len, cx_u32 mode) {
    wchar_t* w = wide_long(path, len);
    if (!w) return -1;
    DWORD attrs = (mode & 0200) ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY;
    HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           CREATE_NEW, attrs | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        /* A directory there is refused as denied; it's something at the path all the same. */
        DWORD there = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && there != INVALID_FILE_ATTRIBUTES && (there & FILE_ATTRIBUTE_DIRECTORY)) {
            fs_fail(FS_EXISTS, (cx_i32)e);
        } else {
            fail_win(e);
        }
        free(w);
        return -1;
    }
    free(w);
    return (cx_i64)(intptr_t)h;
}

cx_i64 cx_fs_size(cx_i64 h) {
    LARGE_INTEGER size;
    if (!GetFileSizeEx((HANDLE)(intptr_t)h, &size)) return -1;
    return (cx_i64)size.QuadPart;
}

/* Moves the next read or write to `at` bytes from the start. */
cx_i32 cx_fs_seek(cx_i64 h, cx_u64 at) {
    LARGE_INTEGER to;
    to.QuadPart = (LONGLONG)at;
    if (!SetFilePointerEx((HANDLE)(intptr_t)h, to, NULL, FILE_BEGIN)) {
        fail_win(GetLastError());
        return 0;
    }
    return 1;
}

cx_i64 cx_fs_read(cx_i64 h, cx_u8* to, size_t n) {
    DWORD want = n > 0x40000000 ? 0x40000000 : (DWORD)n;
    DWORD got = 0;
    if (!ReadFile((HANDLE)(intptr_t)h, to, want, &got, NULL)) {
        fail_win(GetLastError());
        return -1;
    }
    return (cx_i64)got;
}

cx_i32 cx_fs_write(cx_i64 h, const cx_u8* from, size_t n) {
    while (n > 0) {
        DWORD want = n > 0x40000000 ? 0x40000000 : (DWORD)n;
        DWORD put = 0;
        if (!WriteFile((HANDLE)(intptr_t)h, from, want, &put, NULL)) {
            fail_win(GetLastError());
            return 0;
        }
        from += put;
        n -= put;
    }
    return 1;
}

/* Returns once what was written through the handle is on the disk, as Java's force(true). */
cx_i32 cx_fs_sync(cx_i64 h) {
    if (!FlushFileBuffers((HANDLE)(intptr_t)h)) {
        fail_win(GetLastError());
        return 0;
    }
    return 1;
}

cx_i32 cx_fs_close(cx_i64 h) {
    if (!CloseHandle((HANDLE)(intptr_t)h)) {
        fail_win(GetLastError());
        return 0;
    }
    return 1;
}

/* Opens the file to write, creating it if it's missing and keeping what it holds, writes `n` bytes
 * at its start and syncs them, if there are any, then locks all of it without waiting: Java's
 * FileChannel.open with CREATE and WRITE, write, force(true) and tryLock, sharing the file as Java
 * does. The range is Java's, 0 to Long.MAX_VALUE. The handle, -1 for an error, or -2 if another
 * handle holds a lock on the file, which refuses the write too. */
cx_i64 cx_fs_lock(const cx_u8* path, size_t len, const cx_u8* bytes, size_t n) {
    wchar_t* w = wide_long(path, len);
    if (!w) return -1;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        DWORD attrs = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            fs_fail(FS_IS_DIR, (cx_i32)e);
        } else {
            fail_win(e);
        }
        free(w);
        return -1;
    }
    free(w);
    cx_i64 handle = (cx_i64)(intptr_t)h;
    OVERLAPPED at;
    memset(&at, 0, sizeof at);
    DWORD e = 0;
    if (n > 0 && (!cx_fs_write(handle, bytes, n) || !cx_fs_sync(handle))) {
        e = (DWORD)fs_err_code;
    } else if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0xFFFFFFFF, 0x7FFFFFFF, &at)) {
        e = GetLastError();
    }
    if (e != 0) {
        CloseHandle(h);
        if (e == ERROR_LOCK_VIOLATION) return -2;
        fail_win(e);
        return -1;
    }
    return handle;
}

/* Lets the lock `cx_fs_lock` took go, and closes its handle. */
cx_i32 cx_fs_unlock(cx_i64 h) {
    OVERLAPPED at;
    memset(&at, 0, sizeof at);
    BOOL unlocked = UnlockFileEx((HANDLE)(intptr_t)h, 0, 0xFFFFFFFF, 0x7FFFFFFF, &at);
    DWORD e = unlocked ? 0 : GetLastError();
    if (!CloseHandle((HANDLE)(intptr_t)h) && unlocked) e = GetLastError();
    if (e != 0) {
        fail_win(e);
        return 0;
    }
    return 1;
}

/* Moves `from` to `to`, replacing a file there unless `how` has RENAME_NEW. With RENAME_SYNC,
 * MoveFileExW returns once the move is on the disk. */
cx_i32 cx_fs_rename(const cx_u8* from, size_t from_len, const cx_u8* to, size_t to_len, cx_u32 how) {
    wchar_t* a = wide_long(from, from_len);
    if (!a) return 0;
    wchar_t* b = wide_long(to, to_len);
    if (!b) {
        free(a);
        return 0;
    }
    BOOL ok = MoveFileExW(a, b, (how & RENAME_NEW ? 0 : MOVEFILE_REPLACE_EXISTING) | (how & RENAME_SYNC ? MOVEFILE_WRITE_THROUGH : 0));
    if (!ok) fail_win(GetLastError());
    free(a);
    free(b);
    return ok ? 1 : 0;
}

cx_i32 cx_fs_remove_file(const cx_u8* path, size_t len) {
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    BOOL ok = DeleteFileW(w);
    if (!ok) {
        DWORD e = GetLastError();
        DWORD attrs = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            fs_fail(FS_IS_DIR, (cx_i32)e);
        } else {
            fail_win(e);
        }
    }
    free(w);
    return ok ? 1 : 0;
}

cx_i32 cx_fs_remove_dir(const cx_u8* path, size_t len) {
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    BOOL ok = RemoveDirectoryW(w);
    if (!ok) fail_win(GetLastError());
    free(w);
    return ok ? 1 : 0;
}

cx_i32 cx_fs_make_dir(const cx_u8* path, size_t len) {
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    BOOL ok = CreateDirectoryW(w, NULL);
    if (!ok) fail_win(GetLastError());
    free(w);
    return ok ? 1 : 0;
}

/* Whether a reparse point is a link: a symbolic link or a junction. Others, such as cloud files,
 * are what they appear to be. */
static int is_link(const wchar_t* w) {
    WIN32_FIND_DATAW d;
    HANDLE f = FindFirstFileW(w, &d);
    if (f == INVALID_HANDLE_VALUE) return 0;
    FindClose(f);
    return d.dwReserved0 == IO_REPARSE_TAG_SYMLINK || d.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT;
}

cx_u32 cx_fs_kind(const cx_u8* path, size_t len, cx_u32 follow) {
    wchar_t* w = wide_long(path, len);
    if (!w) return KIND_ERROR;
    DWORD attrs = GetFileAttributesW(w);
    cx_u32 kind;
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME) {
            kind = KIND_NONE;
        } else {
            fail_win(e);
            kind = KIND_ERROR;
        }
    } else if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && is_link(w)) {
        if (!follow) {
            kind = KIND_LINK;
        } else {
            /* What the link leads to, if anything. */
            HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS, NULL);
            BY_HANDLE_FILE_INFORMATION info;
            if (h == INVALID_HANDLE_VALUE) {
                kind = KIND_NONE;
            } else {
                kind = !GetFileInformationByHandle(h, &info)                     ? KIND_NONE
                       : (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? KIND_DIR
                                                                            : KIND_FILE;
                CloseHandle(h);
            }
        }
    } else if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        kind = KIND_DIR;
    } else if (attrs & FILE_ATTRIBUTE_DEVICE) {
        kind = KIND_OTHER;
    } else {
        kind = KIND_FILE;
    }
    free(w);
    return kind;
}

/* A FILETIME counts 100 ns from 1601. This many of them had passed by 1970. */
#define TICKS_TO_1970 116444736000000000LL

/* A handle to what's at the path, following links, with `access` alone, which may be 0 to read
 * its attributes. A directory opens too. */
static HANDLE open_attributes(const cx_u8* path, size_t len, DWORD access) {
    wchar_t* w = wide_long(path, len);
    if (!w) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) fail_win(GetLastError());
    free(w);
    return h;
}

/* Fills what the last stat found from an open handle's information. */
static int stat_handle(HANDLE h) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        fail_win(GetLastError());
        return 0;
    }
    stat_size = (cx_i64)(((cx_u64)info.nFileSizeHigh << 32) | info.nFileSizeLow);
    cx_i64 ticks = (cx_i64)(((cx_u64)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime);
    ticks -= TICKS_TO_1970;
    /* Rounded down, as Java's `lastModified` is, for times before 1970 too. */
    stat_modified = ticks / 10000 - (ticks % 10000 < 0);
    /* Windows has only a read-only flag, which these bits say as Python's `os.stat` does. */
    stat_mode = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) stat_mode |= 0111;
    stat_kind = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? KIND_DIR
              : (info.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) ? KIND_OTHER
                                                                : KIND_FILE;
    return 1;
}

cx_i32 cx_fs_stat(const cx_u8* path, size_t len) {
    HANDLE h = open_attributes(path, len, 0);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = stat_handle(h);
    CloseHandle(h);
    return ok;
}

/* The stat of a file kept open, which on Windows saves opening it again: a file opened right
 * after it was closed waits for the antivirus to look at it again. */
cx_i32 cx_fs_handle_stat(cx_i64 h) { return stat_handle((HANDLE)(intptr_t)h); }

/* The volume that holds the path: its size, what's used of it, and what this user may still
 * write, in bytes, into `out`, from GetDiskFreeSpaceExW. It takes only a folder, so a file's path
 * asks for the folder it's in, as Python's `shutil.disk_usage` does, and a share's root, which
 * must end in a backslash, gets one. */
cx_i32 cx_fs_disk_usage(const cx_u8* path, size_t len, cx_u64* out) {
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    size_t units = wcslen(w);
    /* Room for a backslash, or for ".\" in place of a bare name. */
    wchar_t* dir = (wchar_t*)malloc((units + 3) * sizeof(wchar_t));
    if (!dir) fs_out_of_memory();
    memcpy(dir, w, (units + 1) * sizeof(wchar_t));
    free(w);
    if (units >= 2 && (dir[0] == L'\\' || dir[0] == L'/') && (dir[1] == L'\\' || dir[1] == L'/') &&
        dir[units - 1] != L'\\' && dir[units - 1] != L'/') {
        dir[units] = L'\\';
        dir[units + 1] = 0;
    }
    ULARGE_INTEGER avail, total, free_all;
    BOOL ok = GetDiskFreeSpaceExW(dir, &avail, &total, &free_all);
    if (!ok && GetLastError() == ERROR_DIRECTORY) {
        /* A file: the folder it's in, up to its last separator, or the current one. */
        size_t cut = units;
        while (cut > 0 && dir[cut - 1] != L'\\' && dir[cut - 1] != L'/' && dir[cut - 1] != L':') cut--;
        if (cut == 0) {
            dir[0] = L'.';
            dir[1] = L'\\';
            cut = 2;
        }
        dir[cut] = 0;
        ok = GetDiskFreeSpaceExW(dir, &avail, &total, &free_all);
    }
    if (!ok) fail_win(GetLastError());
    free(dir);
    if (!ok) return 0;
    out[0] = total.QuadPart;
    out[1] = total.QuadPart - free_all.QuadPart;
    out[2] = avail.QuadPart;
    return 1;
}

cx_i32 cx_fs_set_mode(const cx_u8* path, size_t len, cx_u32 mode) {
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    /* Only the owner's write bit means anything here: without it the file is read-only. */
    DWORD attrs = GetFileAttributesW(w);
    BOOL ok = attrs != INVALID_FILE_ATTRIBUTES;
    if (ok) {
        DWORD want = (mode & 0200) ? (attrs & ~(DWORD)FILE_ATTRIBUTE_READONLY) : (attrs | FILE_ATTRIBUTE_READONLY);
        if (want != attrs) ok = SetFileAttributesW(w, want);
    }
    if (!ok) fail_win(GetLastError());
    free(w);
    return ok ? 1 : 0;
}

cx_i32 cx_fs_set_modified(const cx_u8* path, size_t len, cx_i64 ms) {
    HANDLE h = open_attributes(path, len, FILE_WRITE_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) return 0;
    cx_u64 ticks = (cx_u64)(ms * 10000 + TICKS_TO_1970);
    FILETIME t;
    t.dwLowDateTime = (DWORD)ticks;
    t.dwHighDateTime = (DWORD)(ticks >> 32);
    int ok = SetFileTime(h, NULL, NULL, &t);
    if (!ok) fail_win(GetLastError());
    CloseHandle(h);
    return ok;
}

/* The names in a directory, each followed by a NUL, in the result buffer. With `typed`, each
 * name comes after a byte that says what's there without following a link, as `cx_fs_kind`
 * does: the find data has the attributes and the reparse tag, so nothing more is asked. */
static cx_i32 list_dir(const cx_u8* path, size_t len, int typed) {
    fs_len = 0;
    if (!path_ok(path, len)) return 0;
    /* `path\*`, with no separator doubled. */
    size_t n = len;
    cx_u8* pattern = (cx_u8*)malloc(n + 3);
    if (!pattern) fs_out_of_memory();
    memcpy(pattern, path, n);
    if (n > 0 && pattern[n - 1] != '/' && pattern[n - 1] != '\\') pattern[n++] = '\\';
    pattern[n++] = '*';
    wchar_t* w = wide_long(pattern, n);
    free(pattern);
    if (!w) return 0;
    WIN32_FIND_DATAW d;
    HANDLE f = FindFirstFileExW(w, FindExInfoBasic, &d, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(w);
        if (e == ERROR_FILE_NOT_FOUND) return 1; /* an empty drive root */
        if (e == ERROR_DIRECTORY) e = ERROR_PATH_NOT_FOUND;
        fail_win(e);
        return 0;
    }
    free(w);
    do {
        const wchar_t* name = d.cFileName;
        if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0))) continue;
        if (typed) {
            DWORD a = d.dwFileAttributes;
            int link = (a & FILE_ATTRIBUTE_REPARSE_POINT) &&
                       (d.dwReserved0 == IO_REPARSE_TAG_SYMLINK || d.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
            char k = (char)(link                              ? KIND_LINK
                            : (a & FILE_ATTRIBUTE_DIRECTORY) ? KIND_DIR
                            : (a & FILE_ATTRIBUTE_DEVICE)    ? KIND_OTHER
                                                             : KIND_FILE);
            buf_add(&k, 1);
        }
        buf_add_wide(name, (int)wcslen(name));
        buf_add("", 1);
    } while (FindNextFileW(f, &d));
    DWORD e = GetLastError();
    FindClose(f);
    if (e != ERROR_NO_MORE_FILES) {
        fail_win(e);
        return 0;
    }
    return 1;
}

cx_i32 cx_fs_list(const cx_u8* path, size_t len) { return list_dir(path, len, 0); }
cx_i32 cx_fs_list_typed(const cx_u8* path, size_t len) { return list_dir(path, len, 1); }

/* Whether `a` and `b` name one file, by its volume and its index on it. */
static int same_file(const wchar_t* a, const wchar_t* b) {
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE ha = CreateFileW(a, 0, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (ha == INVALID_HANDLE_VALUE) return 0;
    HANDLE hb = CreateFileW(b, 0, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    int same = 0;
    if (hb != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION ia, ib;
        same = GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
               ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber && ia.nFileIndexHigh == ib.nFileIndexHigh &&
               ia.nFileIndexLow == ib.nFileIndexLow;
        CloseHandle(hb);
    }
    CloseHandle(ha);
    return same;
}

/* Copies the file at `from` to `to`, replacing a file there, with the system's own copy, which
 * keeps the modified time and the attributes, as it keeps the read-only flag. A file copied onto
 * itself, which CopyFileW refuses, is left as it is, as on Linux. */
cx_i32 cx_fs_copy(const cx_u8* from, size_t from_len, const cx_u8* to, size_t to_len) {
    wchar_t* a = wide_long(from, from_len);
    if (!a) return 0;
    wchar_t* b = wide_long(to, to_len);
    if (!b) {
        free(a);
        return 0;
    }
    BOOL ok = CopyFileW(a, b, FALSE);
    if (!ok) {
        DWORD e = GetLastError();
        DWORD attrs = GetFileAttributesW(a);
        if (same_file(a, b)) {
            ok = TRUE;
        } else if (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            fs_fail(FS_IS_DIR, (cx_i32)e);
        } else {
            fail_win(e);
        }
    }
    free(a);
    free(b);
    return ok ? 1 : 0;
}

/* The folder the program runs in, into the result buffer. */
cx_i32 cx_fs_current_dir(void) {
    fs_len = 0;
    DWORD n = GetCurrentDirectoryW(0, NULL);
    if (n == 0) {
        fail_win(GetLastError());
        return 0;
    }
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) fs_out_of_memory();
    DWORD got = GetCurrentDirectoryW(n, w);
    if (got == 0 || got >= n) {
        free(w);
        fail_win(got == 0 ? GetLastError() : ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    buf_add_wide(w, (int)got);
    free(w);
    return 1;
}

cx_i32 cx_fs_set_current_dir(const cx_u8* path, size_t len) {
    wchar_t* w = wide(path, len);
    if (!w) return 0;
    BOOL ok = SetCurrentDirectoryW(w);
    if (!ok) fail_win(GetLastError());
    free(w);
    return ok ? 1 : 0;
}

/* The path made absolute, into the result buffer, as Windows makes one, with GetFullPathNameW:
 * on the current folder, or that of its drive for `C:x`, with `.` and `..` taken out by the text
 * and each `/` a `\`. An empty path is the current folder. std.fs normalizes it after. */
cx_i32 cx_fs_absolute(const cx_u8* path, size_t len) {
    fs_len = 0;
    wchar_t* w = len ? wide(path, len) : wide((const cx_u8*)".", 1);
    if (!w) return 0;
    DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
    wchar_t* full = n ? (wchar_t*)malloc((size_t)n * sizeof(wchar_t)) : NULL;
    if (n && !full) fs_out_of_memory();
    DWORD got = n ? GetFullPathNameW(w, n, full, NULL) : 0;
    int ok = n && got && got < n;
    if (ok) {
        buf_add_wide(full, (int)got);
    } else {
        fail_win(n == 0 || got == 0 ? GetLastError() : ERROR_BUFFER_OVERFLOW);
    }
    free(full);
    free(w);
    return ok;
}

/* A new, empty directory in the system's temporary folder, whose path goes in the result buffer. */
cx_i32 cx_fs_temp_dir(void) {
    static volatile LONG counter;
    wchar_t base[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, base);
    if (n == 0 || n > MAX_PATH) {
        fail_win(n == 0 ? GetLastError() : ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    for (int attempt = 0; attempt < 100; attempt++) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        wchar_t name[MAX_PATH + 64];
        swprintf(name, MAX_PATH + 64, L"%lscalx-%lx-%lx-%llx", base, (unsigned long)GetCurrentProcessId(),
                 (unsigned long)InterlockedIncrement(&counter), (unsigned long long)t.QuadPart);
        if (CreateDirectoryW(name, NULL)) {
            fs_len = 0;
            buf_add_wide(name, (int)wcslen(name));
            return 1;
        }
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS) {
            fail_win(e);
            return 0;
        }
    }
    fail_win(ERROR_ALREADY_EXISTS);
    return 0;
}

/* The path with every link followed, as the system names what it leads to, in the result
 * buffer: `C:\...`, or `\\server\share\...` on a network, without the `\\?\` the system adds. */
cx_i32 cx_fs_real_path(const cx_u8* path, size_t len) {
    fs_len = 0;
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        fail_win(GetLastError());
        return 0;
    }
    wchar_t small[MAX_PATH + 1];
    wchar_t* name = small;
    DWORD n = GetFinalPathNameByHandleW(h, small, MAX_PATH + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n > MAX_PATH) {
        name = (wchar_t*)malloc(((size_t)n + 1) * sizeof(wchar_t));
        if (!name) fs_out_of_memory();
        n = GetFinalPathNameByHandleW(h, name, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    DWORD e = GetLastError();
    CloseHandle(h);
    if (n == 0) {
        if (name != small) free(name);
        fail_win(e);
        return 0;
    }
    const wchar_t* s = name;
    if (n >= 8 && wcsncmp(s, L"\\\\?\\UNC\\", 8) == 0) {
        buf_add("\\\\", 2);
        s += 8;
        n -= 8;
    } else if (n >= 4 && wcsncmp(s, L"\\\\?\\", 4) == 0) {
        s += 4;
        n -= 4;
    }
    buf_add_wide(s, (int)n);
    if (name != small) free(name);
    return 1;
}

/* A reparse point's data, as `FSCTL_GET_REPARSE_POINT` gives it, for the two kinds that are
 * links: its tag, then where its names are in its path buffer, in bytes. */
typedef struct {
    ULONG tag;
    USHORT data_length;
    USHORT reserved;
    USHORT substitute_offset;
    USHORT substitute_length;
    USHORT print_offset;
    USHORT print_length;
    /* A symbolic link has its flags here, then its names; a junction its names. */
    ULONG flags;
} reparse_head;

/* Adds a link's name to the result buffer, without the `\??\` or `\\?\` the system may put on
 * its front: `\??\C:\x` is `C:\x`, and `\??\UNC\server\x` is `\\server\x`. */
static void buf_add_link_name(const wchar_t* s, int units) {
    if (units >= 4 && (wcsncmp(s, L"\\??\\", 4) == 0 || wcsncmp(s, L"\\\\?\\", 4) == 0)) {
        if (units >= 8 && wcsncmp(s + 4, L"UNC\\", 4) == 0) {
            buf_add("\\", 1);
            s += 7;
            units -= 7;
        } else {
            s += 4;
            units -= 4;
        }
    }
    buf_add_wide(s, units);
}

/* What a link points to, in the result buffer, as it was made: the name the system shows for it,
 * or if that's empty the name it follows. 2 for a symbolic link, 3 for a junction, 1 if what's at
 * the path is neither, or 0 if it can't be read. */
cx_i32 cx_fs_read_link(const cx_u8* path, size_t len) {
    fs_len = 0;
    wchar_t* w = wide_long(path, len);
    if (!w) return 0;
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        fail_win(GetLastError());
        return 0;
    }
    unsigned char* data = (unsigned char*)malloc(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    if (!data) fs_out_of_memory();
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, data, MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &got, NULL);
    DWORD e = GetLastError();
    CloseHandle(h);
    if (!ok) {
        free(data);
        if (e == ERROR_NOT_A_REPARSE_POINT) return 1;
        fail_win(e);
        return 0;
    }
    reparse_head head;
    if (got < 16) {
        free(data);
        return 1;
    }
    memcpy(&head, data, got < sizeof head ? got : sizeof head);
    size_t names;
    cx_i32 kind;
    if (head.tag == IO_REPARSE_TAG_SYMLINK) {
        names = 20;
        kind = 2;
    } else if (head.tag == IO_REPARSE_TAG_MOUNT_POINT) {
        names = 16;
        kind = 3;
    } else {
        free(data);
        return 1;
    }
    USHORT offset = head.print_offset, length = head.print_length;
    if (length == 0) {
        offset = head.substitute_offset;
        length = head.substitute_length;
    }
    /* A name past the data, or an odd one, is a link that's broken; it reads as nothing. */
    if ((offset | length) & 1 || names + offset + length > got) {
        free(data);
        return kind;
    }
    wchar_t* name = (wchar_t*)malloc((size_t)length + sizeof(wchar_t));
    if (!name) fs_out_of_memory();
    memcpy(name, data + names + offset, length);
    name[length / 2] = 0;
    free(data);
    buf_add_link_name(name, length / 2);
    free(name);
    return kind;
}

/* A symbolic link at `path` to `target`, as given but with each `/` made `\`, which the system
 * needs in a link. It's a link to a directory if the target is one now, a relative target taken
 * from the link's directory, as Java's `Files.createSymbolicLink` decides. It's made without
 * the privilege links once needed where the system allows that, as in developer mode. */
cx_i32 cx_fs_make_link(const cx_u8* target, size_t target_len, const cx_u8* path, size_t len) {
    wchar_t* to = wide(target, target_len);
    if (!to) return 0;
    wchar_t* w = wide(path, len);
    if (!w) {
        free(to);
        return 0;
    }
    for (wchar_t* c = to; *c; c++) {
        if (*c == L'/') *c = L'\\';
    }
    /* The target as seen from the link's directory. */
    int absolute = to[0] == L'\\' || (to[0] && to[1] == L':');
    size_t dir = 0;
    for (size_t i = 0; w[i]; i++) {
        if (w[i] == L'\\' || w[i] == L'/') dir = i + 1;
    }
    size_t to_units = wcslen(to);
    wchar_t* seen = (wchar_t*)malloc((dir + to_units + 1) * sizeof(wchar_t));
    if (!seen) fs_out_of_memory();
    size_t n = 0;
    if (!absolute) {
        memcpy(seen, w, dir * sizeof(wchar_t));
        n = dir;
    }
    memcpy(seen + n, to, (to_units + 1) * sizeof(wchar_t));
    DWORD attrs = GetFileAttributesW(seen);
    free(seen);
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    BOOLEAN ok = CreateSymbolicLinkW(w, to, flags);
    DWORD e = GetLastError();
    free(to);
    free(w);
    if (!ok) {
        fail_win(e);
        return 0;
    }
    return 1;
}

#else

static void fail_errno(int e) {
    switch (e) {
    case ENOENT:
        fs_fail(FS_NOT_FOUND, e);
        break;
    case EACCES:
    case EPERM:
    case EROFS:
        fs_fail(FS_DENIED, e);
        break;
    case EEXIST:
        fs_fail(FS_EXISTS, e);
        break;
    case EISDIR:
        fs_fail(FS_IS_DIR, e);
        break;
    case ENOTEMPTY:
        fs_fail(FS_NOT_EMPTY, e);
        break;
    default:
        fs_fail(FS_OTHER, e);
        break;
    }
}

/* The path, NUL-terminated, which the caller frees; NULL if it can't be. */
static char* cpath(const cx_u8* p, size_t n) {
    if (!path_ok(p, n)) return NULL;
    char* s = (char*)malloc(n + 1);
    if (!s) fs_out_of_memory();
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

cx_i64 cx_fs_open(const cx_u8* path, size_t len, cx_u32 write) {
    char* s = cpath(path, len);
    if (!s) return -1;
    int fd = write == 3 ? open(s, O_RDWR | O_CREAT | O_CLOEXEC, 0666)
             : write == 2 ? open(s, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666)
             : write ? open(s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666) : open(s, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail_errno(errno);
        free(s);
        return -1;
    }
    free(s);
    if (!write) {
        /* Opening a directory works on Linux; reading it is the error, so say so now. */
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            close(fd);
            fs_fail(FS_IS_DIR, EISDIR);
            return -1;
        }
    }
    return fd;
}

/* A new file to read and write, only if nothing is at the path: O_EXCL refuses any name that's
 * there, a link to nothing too, and O_NOFOLLOW makes sure no link is followed. It's made with
 * `mode`'s permission bits, which the umask can only narrow, so it's never wider than asked; then
 * fchmod on the descriptor, which no other program holds, sets them exactly. */
cx_i64 cx_fs_create_new(const cx_u8* path, size_t len, cx_u32 mode) {
    char* s = cpath(path, len);
    if (!s) return -1;
    int fd = open(s, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, (mode_t)(mode & 0777));
    if (fd < 0) {
        int e = errno;
        /* Some systems say a link is there as ELOOP, or on FreeBSD EMLINK, rather than EEXIST. */
        if (e == ELOOP || e == EMLINK) {
            fs_fail(FS_EXISTS, e);
        } else {
            fail_errno(e);
        }
        free(s);
        return -1;
    }
    if (fchmod(fd, (mode_t)(mode & 07777)) != 0) {
        int e = errno;
        close(fd);
        unlink(s);
        fail_errno(e);
        free(s);
        return -1;
    }
    free(s);
    return fd;
}

cx_i64 cx_fs_size(cx_i64 h) {
    struct stat st;
    if (fstat((int)h, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return (cx_i64)st.st_size;
}

/* Moves the next read or write to `at` bytes from the start. */
cx_i32 cx_fs_seek(cx_i64 h, cx_u64 at) {
    if (lseek((int)h, (off_t)at, SEEK_SET) < 0) {
        fail_errno(errno);
        return 0;
    }
    return 1;
}

cx_i64 cx_fs_read(cx_i64 h, cx_u8* to, size_t n) {
    for (;;) {
        ssize_t got = read((int)h, to, n > 0x40000000 ? 0x40000000 : n);
        if (got >= 0) return (cx_i64)got;
        if (errno != EINTR) {
            fail_errno(errno);
            return -1;
        }
    }
}

cx_i32 cx_fs_write(cx_i64 h, const cx_u8* from, size_t n) {
    while (n > 0) {
        ssize_t put = write((int)h, from, n > 0x40000000 ? 0x40000000 : n);
        if (put < 0) {
            if (errno == EINTR) continue;
            fail_errno(errno);
            return 0;
        }
        from += put;
        n -= (size_t)put;
    }
    return 1;
}

/* fsync, which on macOS leaves the bytes in the drive's own cache, so there F_FULLFSYNC, with
 * fsync for a file system that has no F_FULLFSYNC. */
static int sync_fd(int fd) {
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
    if (errno == EINTR) return -1;
#endif
    return fsync(fd);
}

/* Returns once what was written through the descriptor is on the disk, as Java's force(true). */
cx_i32 cx_fs_sync(cx_i64 h) {
    while (sync_fd((int)h) != 0) {
        if (errno != EINTR) {
            fail_errno(errno);
            return 0;
        }
    }
    return 1;
}

cx_i32 cx_fs_close(cx_i64 h) {
    if (close((int)h) != 0 && errno != EINTR) {
        fail_errno(errno);
        return 0;
    }
    return 1;
}

/* Opens the file to write, creating it if it's missing and keeping what it holds, writes `n` bytes
 * at its start and syncs them, if there are any, then locks all of it without waiting, as Java's
 * FileChannel.open with CREATE and WRITE, write, force(true) and tryLock do. The lock is an open
 * file description lock, which conflicts with the fcntl locks Java takes, as they do with each
 * other, and which, unlike those, closing another descriptor of the file doesn't let go. The
 * descriptor, -1 for an error, or -2 if another holds a lock on the file. */
cx_i64 cx_fs_lock(const cx_u8* path, size_t len, const cx_u8* bytes, size_t n) {
    char* s = cpath(path, len);
    if (!s) return -1;
    int fd = open(s, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) {
        fail_errno(errno);
        free(s);
        return -1;
    }
    free(s);
    if (n > 0 && (!cx_fs_write(fd, bytes, n) || !cx_fs_sync(fd))) {
        close(fd);
        return -1;
    }
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
#ifdef F_OFD_SETLK
    int cmd = F_OFD_SETLK;
#else
    int cmd = F_SETLK;
#endif
    while (fcntl(fd, cmd, &fl) != 0) {
        int e = errno;
        if (e == EINTR) continue;
#ifdef F_OFD_SETLK
        /* A kernel older than 3.15 has only the classic locks. */
        if (e == EINVAL && cmd == F_OFD_SETLK) {
            cmd = F_SETLK;
            continue;
        }
#endif
        close(fd);
        if (e == EAGAIN || e == EACCES) return -2;
        fail_errno(e);
        return -1;
    }
    return fd;
}

/* Lets the lock `cx_fs_lock` took go, by closing its descriptor. */
cx_i32 cx_fs_unlock(cx_i64 h) {
    return cx_fs_close(h);
}

/* The length of the folder part of `p`, NUL-terminated: up to its last '/', which is kept when it's
 * the first, or 0 for a name with no folder, which is in ".". */
static size_t folder_len(const char* p) {
    const char* slash = strrchr(p, '/');
    if (!slash) return 0;
    return slash == p ? 1 : (size_t)(slash - p);
}

/* Syncs the folder `p`, with its first `n` bytes naming it, or "." for none, so that a name made or
 * moved in it is on the disk. A file system that can't sync a folder, as fsync's EINVAL says, offers
 * nothing more, and that's not an error. */
static int sync_folder(const char* p, size_t n) {
    char* s = (char*)malloc(n + 2);
    if (!s) fs_out_of_memory();
    if (n == 0) {
        s[0] = '.';
        s[1] = 0;
    } else {
        memcpy(s, p, n);
        s[n] = 0;
    }
    int fd;
    while ((fd = open(s, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 && errno == EINTR) {
    }
    free(s);
    if (fd < 0) {
        fail_errno(errno);
        return 0;
    }
    int ok = 1;
    while (sync_fd(fd) != 0) {
        if (errno == EINTR) continue;
        if (errno != EINVAL) {
            fail_errno(errno);
            ok = 0;
        }
        break;
    }
    close(fd);
    return ok;
}

/* Moves `a` to `b` if nothing is there, in one step. Where the file system can't, as NFS can't, `b` is
 * made a second name of the file, which fails if it's taken, and the first is then removed. A folder
 * can't have two names, so it isn't moved there. */
static int rename_new(const char* a, const char* b) {
#if defined(__APPLE__)
    if (renamex_np(a, b, RENAME_EXCL) == 0) return 1;
    if (errno != ENOTSUP && errno != EINVAL) return 0;
#elif defined(SYS_renameat2)
    /* 1 is RENAME_NOREPLACE, which older headers don't have. */
    if (syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 1) == 0) return 1;
    if (errno != ENOSYS && errno != EINVAL) return 0;
#endif
    int e = errno;
    /* As link, but macOS's makes a second name of what a link leads to. A folder, or a file system
     * without second names, is EPERM, and what the move itself said is truer. */
    if (linkat(AT_FDCWD, a, AT_FDCWD, b, 0) != 0) {
        if (errno == EPERM) errno = e;
        return 0;
    }
    /* An NFS server that did remove it, and whose answer was lost, says ENOENT when it's asked again.
     * So only an error that says the first name is still there lets the second go: it could be the
     * file's last. */
    if (unlink(a) == 0 || errno == ENOENT) return 1;
    e = errno;
    if (e == EACCES || e == EPERM || e == EROFS || e == EBUSY) unlink(b);
    errno = e;
    return 0;
}

/* Moves `from` to `to`, replacing a file there unless `how` has RENAME_NEW. With RENAME_SYNC, it then
 * syncs the folder `to` is in, and the one `from` was in if that's another, so the move is on the
 * disk, as rename alone doesn't promise. */
cx_i32 cx_fs_rename(const cx_u8* from, size_t from_len, const cx_u8* to, size_t to_len, cx_u32 how) {
    char* a = cpath(from, from_len);
    if (!a) return 0;
    char* b = cpath(to, to_len);
    if (!b) {
        free(a);
        return 0;
    }
    int ok = how & RENAME_NEW ? rename_new(a, b) : rename(a, b) == 0;
    if (!ok) fail_errno(errno);
    if (ok && (how & RENAME_SYNC)) {
        size_t na = folder_len(a);
        size_t nb = folder_len(b);
        ok = sync_folder(b, nb);
        if (ok && (na != nb || memcmp(a, b, na) != 0)) ok = sync_folder(a, na);
    }
    free(a);
    free(b);
    return ok;
}

cx_i32 cx_fs_remove_file(const cx_u8* path, size_t len) {
    char* s = cpath(path, len);
    if (!s) return 0;
    int ok = unlink(s) == 0;
    if (!ok) fail_errno(errno);
    free(s);
    return ok;
}

cx_i32 cx_fs_remove_dir(const cx_u8* path, size_t len) {
    char* s = cpath(path, len);
    if (!s) return 0;
    int ok = rmdir(s) == 0;
    if (!ok) fail_errno(errno == EEXIST ? ENOTEMPTY : errno);
    free(s);
    return ok;
}

cx_i32 cx_fs_make_dir(const cx_u8* path, size_t len) {
    char* s = cpath(path, len);
    if (!s) return 0;
    int ok = mkdir(s, 0777) == 0;
    if (!ok) fail_errno(errno);
    free(s);
    return ok;
}

cx_u32 cx_fs_kind(const cx_u8* path, size_t len, cx_u32 follow) {
    char* s = cpath(path, len);
    if (!s) return KIND_ERROR;
    struct stat st;
    int r = follow ? stat(s, &st) : lstat(s, &st);
    int e = errno;
    free(s);
    if (r != 0) {
        if (e == ENOENT || e == ENOTDIR) return KIND_NONE;
        fail_errno(e);
        return KIND_ERROR;
    }
    if (S_ISREG(st.st_mode)) return KIND_FILE;
    if (S_ISDIR(st.st_mode)) return KIND_DIR;
    if (S_ISLNK(st.st_mode)) return KIND_LINK;
    return KIND_OTHER;
}

/* Fills what the last stat found from what `stat` or `fstat` gave. */
static void stat_from(const struct stat* st) {
    stat_size = (cx_i64)st->st_size;
    /* tv_nsec is never negative, so this rounds down, as Java's `lastModified` does. */
    stat_modified = (cx_i64)st->st_mtim.tv_sec * 1000 + st->st_mtim.tv_nsec / 1000000;
    stat_mode = (cx_u32)(st->st_mode & 07777);
    stat_kind = S_ISREG(st->st_mode) ? KIND_FILE : S_ISDIR(st->st_mode) ? KIND_DIR : KIND_OTHER;
}

cx_i32 cx_fs_stat(const cx_u8* path, size_t len) {
    char* s = cpath(path, len);
    if (!s) return 0;
    struct stat st;
    int r = stat(s, &st);
    int e = errno;
    free(s);
    if (r != 0) {
        fail_errno(e);
        return 0;
    }
    stat_from(&st);
    return 1;
}

cx_i32 cx_fs_handle_stat(cx_i64 h) {
    struct stat st;
    if (fstat((int)h, &st) != 0) {
        fail_errno(errno);
        return 0;
    }
    stat_from(&st);
    return 1;
}

/* The file system that holds the path: its size, what's used of it, and what a user without
 * root may still write, in bytes, into `out`, as Python's `shutil.disk_usage` and `df` count
 * them. What the file system keeps back for root counts in neither used nor free, so the two can
 * add up to less than the size. statvfs on Linux, and statfs on macOS, whose statvfs has only 32
 * bits for a count of blocks. */
cx_i32 cx_fs_disk_usage(const cx_u8* path, size_t len, cx_u64* out) {
    char* s = cpath(path, len);
    if (!s) return 0;
#ifdef __APPLE__
    struct statfs st;
    int r;
    while ((r = statfs(s, &st)) != 0 && errno == EINTR) {
    }
#else
    struct statvfs st;
    int r;
    while ((r = statvfs(s, &st)) != 0 && errno == EINTR) {
    }
#endif
    int e = errno;
    free(s);
    if (r != 0) {
        fail_errno(e);
        return 0;
    }
#ifdef __APPLE__
    cx_u64 unit = (cx_u64)st.f_bsize;
#else
    cx_u64 unit = st.f_frsize ? (cx_u64)st.f_frsize : (cx_u64)st.f_bsize;
#endif
    out[0] = (cx_u64)st.f_blocks * unit;
    out[1] = ((cx_u64)st.f_blocks - (cx_u64)st.f_bfree) * unit;
    out[2] = (cx_u64)st.f_bavail * unit;
    return 1;
}

cx_i32 cx_fs_set_mode(const cx_u8* path, size_t len, cx_u32 mode) {
    char* s = cpath(path, len);
    if (!s) return 0;
    int ok = chmod(s, (mode_t)(mode & 07777)) == 0;
    if (!ok) fail_errno(errno);
    free(s);
    return ok;
}

cx_i32 cx_fs_set_modified(const cx_u8* path, size_t len, cx_i64 ms) {
    char* s = cpath(path, len);
    if (!s) return 0;
    cx_i64 sec = ms / 1000, rest = ms % 1000;
    if (rest < 0) {
        sec -= 1;
        rest += 1000;
    }
    /* The access time stays as it is. */
    struct timespec t[2];
    t[0].tv_sec = 0;
    t[0].tv_nsec = UTIME_OMIT;
    t[1].tv_sec = (time_t)sec;
    t[1].tv_nsec = (long)(rest * 1000000);
    int ok = utimensat(AT_FDCWD, s, t, 0) == 0;
    if (!ok) fail_errno(errno);
    free(s);
    return ok;
}

/* Adds a name to the result buffer as UTF-8, with U+FFFD for each maximal part of it that isn't
 * UTF-8, as the Unicode standard recommends. */
static void buf_add_name(const unsigned char* s, size_t n) {
    static const char replacement[] = "\xEF\xBF\xBD";
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        size_t need;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c < 0x80) {
            buf_add((const char*)s + i, 1);
            i++;
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            if (c == 0xE0) lo = 0xA0;
            if (c == 0xED) hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            if (c == 0xF0) lo = 0x90;
            if (c == 0xF4) hi = 0x8F;
        } else {
            buf_add(replacement, 3);
            i++;
            continue;
        }
        size_t j = 1;
        while (j <= need && i + j < n) {
            unsigned char d = s[i + j];
            if (d < lo || d > hi) break;
            lo = 0x80;
            hi = 0xBF;
            j++;
        }
        if (j == need + 1) {
            buf_add((const char*)s + i, j);
        } else {
            buf_add(replacement, 3);
        }
        i += j;
    }
}

/* With `typed`, each name comes after a byte that says what's there without following a link,
 * from the entry's type, or 0 where the file system doesn't say, as some don't, for the caller
 * to look. */
static cx_i32 list_dir(const cx_u8* path, size_t len, int typed) {
    fs_len = 0;
    char* s = cpath(path, len);
    if (!s) return 0;
    DIR* d = opendir(s);
    free(s);
    if (!d) {
        fail_errno(errno == ENOTDIR ? ENOENT : errno);
        return 0;
    }
    for (;;) {
        errno = 0;
        struct dirent* e = readdir(d);
        if (!e) break;
        const char* name = e->d_name;
        if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0))) continue;
        if (typed) {
            unsigned char t = e->d_type;
            char k = (char)(t == DT_REG ? KIND_FILE : t == DT_DIR ? KIND_DIR : t == DT_LNK ? KIND_LINK : t == DT_UNKNOWN ? 0 : KIND_OTHER);
            buf_add(&k, 1);
        }
        buf_add_name((const unsigned char*)name, strlen(name));
        buf_add("", 1);
    }
    int err = errno;
    closedir(d);
    if (err) {
        fail_errno(err);
        return 0;
    }
    return 1;
}

cx_i32 cx_fs_list(const cx_u8* path, size_t len) { return list_dir(path, len, 0); }
cx_i32 cx_fs_list_typed(const cx_u8* path, size_t len) { return list_dir(path, len, 1); }

/* Copies the file at `from` to `to`, replacing a file there, keeping its permission bits and
 * modified time, as Windows' own copy keeps them. The kernel copies the bytes, with
 * `copy_file_range`, which shares them on a file system that can, or `fcopyfile` on macOS, or with
 * reads and writes where neither can. */
cx_i32 cx_fs_copy(const cx_u8* from, size_t from_len, const cx_u8* to, size_t to_len) {
    char* a = cpath(from, from_len);
    if (!a) return 0;
    char* b = cpath(to, to_len);
    if (!b) {
        free(a);
        return 0;
    }
    int in = open(a, O_RDONLY | O_CLOEXEC), out = -1, ok = 0;
    struct stat st, ost;
    if (in < 0) {
        fail_errno(errno);
    } else if (fstat(in, &st) != 0) {
        fail_errno(errno);
    } else if (S_ISDIR(st.st_mode)) {
        fs_fail(FS_IS_DIR, EISDIR);
    } else if ((out = open(b, O_WRONLY | O_CREAT | O_CLOEXEC, st.st_mode & 07777)) < 0) {
        fail_errno(errno);
    } else if (fstat(out, &ost) != 0) {
        fail_errno(errno);
    } else if (ost.st_dev == st.st_dev && ost.st_ino == st.st_ino) {
        /* A file copied onto itself is left as it is: emptying `to` first would empty `from`. */
        ok = 1;
    } else if (ftruncate(out, 0) != 0) {
        fail_errno(errno);
    } else {
        ok = 1;
        int kernel = 1;
        /* The reads' and writes' buffer, on the heap: in a _Thread_local its 64 KB were in every
         * thread's static TLS, which glibc carves out of each thread's stack, so the 64 KB stack
         * of std.signal's thread had no room left and the thread couldn't start (CLX-417). */
        enum { CHUNK = 1 << 16 };
        char* chunk = NULL;
        for (;;) {
            ssize_t n;
            if (kernel) {
#ifdef __APPLE__
                /* macOS copies all of it in one call; where it can't, the copy starts over. */
                n = fcopyfile(in, out, NULL, COPYFILE_DATA) == 0 ? 0 : -1;
                if (n < 0 && errno == ENOTSUP && lseek(in, 0, SEEK_SET) == 0 && lseek(out, 0, SEEK_SET) == 0 &&
                    ftruncate(out, 0) == 0) {
                    kernel = 0;
                    continue;
                }
#else
                n = copy_file_range(in, NULL, out, NULL, 1 << 30, 0);
                if (n < 0 && (errno == EXDEV || errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP)) {
                    kernel = 0;
                    continue;
                }
#endif
            } else if (!chunk && !(chunk = malloc(CHUNK))) {
                errno = ENOMEM;
                n = -1;
            } else {
                n = read(in, chunk, CHUNK);
                for (ssize_t done = 0; n > 0 && done < n;) {
                    ssize_t w = write(out, chunk + done, (size_t)(n - done));
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        n = -1;
                        break;
                    }
                    done += w;
                }
            }
            if (n == 0) break;
            if (n < 0) {
                if (errno == EINTR) continue;
                fail_errno(errno);
                ok = 0;
                break;
            }
        }
        free(chunk);
        if (ok) {
            struct timespec t[2] = {st.st_atim, st.st_mtim};
            if (fchmod(out, st.st_mode & 07777) != 0 || futimens(out, t) != 0) {
                fail_errno(errno);
                ok = 0;
            }
        }
    }
    if (out >= 0 && close(out) != 0 && ok) {
        fail_errno(errno);
        ok = 0;
    }
    if (in >= 0) close(in);
    free(a);
    free(b);
    return ok;
}

/* The folder the program runs in, into the result buffer. */
cx_i32 cx_fs_current_dir(void) {
    fs_len = 0;
    size_t cap = 256;
    for (;;) {
        char* s = (char*)malloc(cap);
        if (!s) fs_out_of_memory();
        if (getcwd(s, cap)) {
            buf_add(s, strlen(s));
            free(s);
            return 1;
        }
        int e = errno;
        free(s);
        if (e != ERANGE) {
            fail_errno(e);
            return 0;
        }
        cap *= 2;
    }
}

cx_i32 cx_fs_set_current_dir(const cx_u8* path, size_t len) {
    char* s = cpath(path, len);
    if (!s) return 0;
    int ok = chdir(s) == 0;
    if (ok) cx_test_dirty();
    if (!ok) fail_errno(errno);
    free(s);
    return ok;
}

/* The path on the current folder, unless it starts at the root, into the result buffer, for
 * std.fs to normalize: what Python's `os.path.abspath` does. */
cx_i32 cx_fs_absolute(const cx_u8* path, size_t len) {
    if (!path_ok(path, len)) return 0;
    if (len > 0 && path[0] == '/') {
        fs_len = 0;
        buf_add((const char*)path, len);
        return 1;
    }
    if (!cx_fs_current_dir()) return 0;
    buf_add("/", 1);
    buf_add((const char*)path, len);
    return 1;
}

cx_i32 cx_fs_temp_dir(void) {
    const char* base = getenv("TMPDIR");
    if (!base || !*base) base = "/tmp";
    size_t n = strlen(base);
    while (n > 1 && base[n - 1] == '/') n--;
    char* t = (char*)malloc(n + 13);
    if (!t) fs_out_of_memory();
    memcpy(t, base, n);
    memcpy(t + n, "/calx-XXXXXX", 13);
    if (!mkdtemp(t)) {
        fail_errno(errno);
        free(t);
        return 0;
    }
    /* With its links followed, as the current folder is named once it's there: macOS's TMPDIR is
     * under /var, a link to /private/var. */
    char* real = realpath(t, NULL);
    fs_len = 0;
    buf_add(real ? real : t, strlen(real ? real : t));
    free(real);
    free(t);
    return 1;
}

/* The absolute path with every link, `.` and `..` resolved, in the result buffer. */
cx_i32 cx_fs_real_path(const cx_u8* path, size_t len) {
    fs_len = 0;
    char* s = cpath(path, len);
    if (!s) return 0;
    char* r = realpath(s, NULL);
    int e = errno;
    free(s);
    if (!r) {
        fail_errno(e == ENOTDIR ? ENOENT : e);
        return 0;
    }
    buf_add_name((const unsigned char*)r, strlen(r));
    free(r);
    return 1;
}

/* What a symbolic link points to, as it was made, in the result buffer: 2, or 1 if what's at the
 * path isn't a link, or 0 if it can't be read. */
cx_i32 cx_fs_read_link(const cx_u8* path, size_t len) {
    fs_len = 0;
    char* s = cpath(path, len);
    if (!s) return 0;
    size_t cap = 256;
    for (;;) {
        char* b = (char*)malloc(cap);
        if (!b) fs_out_of_memory();
        ssize_t n = readlink(s, b, cap);
        if (n < 0) {
            int e = errno;
            free(b);
            free(s);
            if (e == EINVAL) return 1;
            fail_errno(e == ENOTDIR ? ENOENT : e);
            return 0;
        }
        if ((size_t)n < cap) {
            buf_add_name((const unsigned char*)b, (size_t)n);
            free(b);
            free(s);
            return 2;
        }
        /* It may not have all fit. */
        free(b);
        cap *= 2;
    }
}

/* A symbolic link at `path` to `target`, as given. */
cx_i32 cx_fs_make_link(const cx_u8* target, size_t target_len, const cx_u8* path, size_t len) {
    char* to = cpath(target, target_len);
    if (!to) return 0;
    char* s = cpath(path, len);
    if (!s) {
        free(to);
        return 0;
    }
    int ok = symlink(to, s) == 0;
    if (!ok) fail_errno(errno);
    free(to);
    free(s);
    return ok;
}

#endif

cx_i64 cx_fs_stat_size(void) { return stat_size; }
cx_i64 cx_fs_stat_modified(void) { return stat_modified; }
cx_u32 cx_fs_stat_mode(void) { return stat_mode; }
cx_u32 cx_fs_stat_kind(void) { return stat_kind; }

size_t cx_fs_result_len(void) { return fs_len; }
void cx_fs_result_copy(cx_u8* to) {
    if (fs_len) memcpy(to, fs_buf, fs_len);
}
cx_u32 cx_fs_error_kind(void) { return fs_err_kind; }
cx_i32 cx_fs_error_code(void) { return fs_err_code; }
