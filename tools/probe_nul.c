/* Temporary probe for CLX-487. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <sddl.h>
#include <userenv.h>
#include <winsafer.h>
#include <aclapi.h>
#include <stdio.h>
#include <wchar.h>

static void try_open(const wchar_t* name, DWORD access) {
    HANDLE h = CreateFileW(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) wprintf(L"    open %ls %08lx: error %lu\n", name, access, GetLastError());
    else {
        wprintf(L"    open %ls %08lx: ok\n", name, access);
        CloseHandle(h);
    }
}

static void token_info(const wchar_t* who) {
    HANDLE t;
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t);
    TOKEN_ELEVATION e = {0};
    DWORD n;
    GetTokenInformation(t, TokenElevation, &e, sizeof e, &n);
    BYTE buf[256];
    GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n);
    wchar_t* il = NULL;
    ConvertSidToStringSidW(((TOKEN_MANDATORY_LABEL*)buf)->Label.Sid, &il);
    DWORD ac = 0;
    GetTokenInformation(t, TokenIsAppContainer, &ac, sizeof ac, &n);
    TOKEN_STATISTICS st;
    GetTokenInformation(t, TokenStatistics, &st, sizeof st, &n);
    wprintf(L"  %ls: elevated %lu, integrity %ls, appcontainer %lu, logon %lx:%lx\n", who, e.TokenIsElevated, il, ac,
            st.AuthenticationId.HighPart, st.AuthenticationId.LowPart);
    CloseHandle(t);
}

static void child(void) {
    token_info(L"child");
    try_open(L"NUL", GENERIC_READ | GENERIC_WRITE);
    try_open(L"NUL", GENERIC_READ);
    try_open(L"NUL", FILE_READ_ATTRIBUTES);
    try_open(L"\\\\.\\NUL", GENERIC_READ | GENERIC_WRITE);
    try_open(L"\\\\?\\GLOBALROOT\\Device\\Null", GENERIC_READ | GENERIC_WRITE);
    try_open(L"\\\\?\\GLOBALROOT\\GLOBAL??\\NUL", GENERIC_READ | GENERIC_WRITE);
    fflush(stdout);
}

static PSID container(void) {
    PSID sid = NULL;
    HRESULT hr = CreateAppContainerProfile(L"calx-probe-nul", L"p", L"p", NULL, 0, &sid);
    if (FAILED(hr)) DeriveAppContainerSidFromAppContainerName(L"calx-probe-nul", &sid);
    return sid;
}

/* Starts `self child` in the AppContainer, plain CreateProcess. */
static void run_confined(const wchar_t* self) {
    SECURITY_CAPABILITIES sc = {0};
    sc.AppContainerSid = container();
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST a = HeapAlloc(GetProcessHeap(), 0, size);
    InitializeProcThreadAttributeList(a, 1, 0, &size);
    UpdateProcThreadAttribute(a, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &sc, sizeof sc, NULL, NULL);
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = a;
    wchar_t line[1024];
    swprintf(line, 1024, L"\"%ls\" child", self);
    PROCESS_INFORMATION pi;
    fflush(stdout);
    if (!CreateProcessW(self, line, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi)) {
        wprintf(L"  confined CreateProcess: error %lu\n", GetLastError());
        return;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
}

static void run_with(const wchar_t* self, const wchar_t* mode, HANDLE token, int logon) {
    wchar_t line[1024];
    swprintf(line, 1024, L"\"%ls\" %ls", self, mode);
    STARTUPINFOW si = {0};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    fflush(stdout);
    BOOL ok;
    if (logon) ok = CreateProcessWithLogonW(L"x", L"x", L"", LOGON_NETCREDENTIALS_ONLY, self, line, 0, NULL, NULL, &si, &pi);
    else {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        ok = CreateProcessAsUserW(token, self, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    }
    if (!ok) {
        wprintf(L"  start %ls: error %lu\n", mode, GetLastError());
        return;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
}

static void show_sd(const wchar_t* name) {
    HANDLE h = CreateFileW(name, READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wprintf(L"  sd %ls: error %lu\n", name, GetLastError());
        return;
    }
    PSECURITY_DESCRIPTOR sd;
    DWORD e = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL, &sd);
    wchar_t* s = NULL;
    if (!e) ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, &s, NULL);
    wprintf(L"  sd %ls: %lu %ls\n", name, e, s ? s : L"-");
}

int wmain(int argc, wchar_t** argv) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    const wchar_t* mode = argc > 1 ? argv[1] : L"top";
    if (!wcscmp(mode, L"child")) {
        child();
        return 0;
    }
    if (!wcscmp(mode, L"logon")) {
        /* As the launcher: in a netonly logon session; writes to a file since it has no console. */
        wchar_t out[MAX_PATH];
        swprintf(out, MAX_PATH, L"%ls.logon.txt", self);
        _wfreopen(out, L"w", stdout);
        token_info(L"launcher");
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        HANDLE f = CreateFileW(out, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, 0, NULL);
        SetStdHandle(STD_OUTPUT_HANDLE, f);
        fflush(stdout);
        run_confined(self);
        return 0;
    }
    token_info(mode);
    show_sd(L"\\\\.\\NUL");
    show_sd(L"\\\\?\\GLOBALROOT\\Device\\Null");
    wprintf(L"  in a container, plain:\n");
    run_confined(self);
    if (!wcscmp(mode, L"top")) {
        wprintf(L"  through Secondary Logon:\n");
        run_with(self, L"logon", NULL, 1);
        wchar_t out[MAX_PATH];
        swprintf(out, MAX_PATH, L"%ls.logon.txt", self);
        FILE* f = _wfopen(out, L"r");
        if (f) {
            char b[512];
            while (fgets(b, sizeof b, f)) printf("%s", b);
            fclose(f);
        }
        SAFER_LEVEL_HANDLE lv;
        HANDLE t = NULL;
        if (SaferCreateLevel(SAFER_SCOPEID_USER, SAFER_LEVELID_NORMALUSER, SAFER_LEVEL_OPEN, &lv, NULL) &&
            SaferComputeTokenFromLevel(lv, NULL, &t, 0, NULL)) {
            /* Medium integrity, as a filtered admin token is. */
            SID_IDENTIFIER_AUTHORITY ma = SECURITY_MANDATORY_LABEL_AUTHORITY;
            PSID med;
            AllocateAndInitializeSid(&ma, 1, SECURITY_MANDATORY_MEDIUM_RID, 0, 0, 0, 0, 0, 0, 0, &med);
            TOKEN_MANDATORY_LABEL tml = {{med, SE_GROUP_INTEGRITY}};
            SetTokenInformation(t, TokenIntegrityLevel, &tml, sizeof tml + GetLengthSid(med));
            wprintf(L"  as a normal user:\n");
            run_with(self, L"normal", t, 0);
        } else {
            wprintf(L"  safer: error %lu\n", GetLastError());
        }
        DeleteAppContainerProfile(L"calx-probe-nul");
    }
    return 0;
}
