/* Temporary probe for CLX-487: what a confined program learns of its working folder. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>

#include <sddl.h>
#include <aclapi.h>

static void sd_of(const wchar_t* name) {
    HANDLE h = CreateFileW(name, READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wprintf(L"sd %ls: open err %lu\n", name, GetLastError());
    } else {
        PSECURITY_DESCRIPTOR sd;
        wchar_t* s = NULL;
        DWORD e = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL, &sd);
        if (!e) ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, &s, NULL);
        wprintf(L"sd %ls: %lu %ls\n", name, e, s ? s : L"-");
        CloseHandle(h);
    }
    h = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    wprintf(L"open %ls with 0: err %lu\n", name, h == INVALID_HANDLE_VALUE ? GetLastError() : 0);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

int wmain(int argc, wchar_t** argv) {
    if (argc > 1) {
        static const wchar_t* devs[] = {L"Null", L"MountPointManager", L"KsecDD", L"CNG", L"DeviceApi", L"ConDrv", L"Afd", L"Nsi", L"Beep",
                                        L"NamedPipe", L"Mailslot", L"Tcp", L"Mup", L"LanmanRedirector", L"PcwDrv", L"DfsClient", L"WMIDataDevice",
                                        L"Ip", L"Udp", L"RawIp", L"VolMgrControl", L"Harddisk0\\DR0", L"HarddiskVolume3", L"HarddiskVolume4",
                                        L"FileInfo", L"Netbios", L"NetBT_Tcpip", L"Lxss", L"WinDfs", L"DeviceApi\\CMApi", L"CmApi", L"KsecDD"};
        for (size_t i = 0; i < sizeof devs / sizeof *devs; i++) {
            wchar_t n[200];
            swprintf(n, 200, L"\\\\?\\GLOBALROOT\\Device\\%ls", devs[i]);
            sd_of(n);
        }
        return 0;
    }
    sd_of(L"\\\\?\\GLOBALROOT\\Device\\MountPointManager");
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
