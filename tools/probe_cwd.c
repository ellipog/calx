/* Temporary probe for CLX-487: what a confined program learns of its working folder. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>

int wmain(void) {
    wchar_t cwd[MAX_PATH], out[MAX_PATH];
    DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
    wprintf(L"cwd: %lu %ls\n", n, cwd);
    n = GetLongPathNameW(cwd, out, MAX_PATH);
    wprintf(L"long: %lu err %lu %ls\n", n, n ? 0 : GetLastError(), n ? out : L"-");
    HANDLE h = CreateFileW(cwd, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wprintf(L"open cwd: err %lu\n", GetLastError());
    } else {
        DWORD flags[4] = {0, VOLUME_NAME_NT, VOLUME_NAME_GUID, FILE_NAME_OPENED};
        for (int i = 0; i < 4; i++) {
            n = GetFinalPathNameByHandleW(h, out, MAX_PATH, flags[i]);
            wprintf(L"final %lu: %lu err %lu %ls\n", flags[i], n, n ? 0 : GetLastError(), n ? out : L"-");
        }
        CloseHandle(h);
    }
    /* Each folder above, its attributes. */
    wchar_t up[MAX_PATH];
    wcscpy(up, cwd);
    for (;;) {
        wchar_t* cut = wcsrchr(up, L'\\');
        if (!cut || cut - up < 2) break;
        *cut = 0;
        if (wcslen(up) == 2) wcscat(up, L"\\");
        DWORD a = GetFileAttributesW(up);
        wprintf(L"attrs %ls: %lx err %lu\n", up, a, a == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0);
        if (wcslen(up) <= 3) break;
    }
    fflush(stdout);
    return 0;
}
