/* Minimal Win32 ABI declarations for the Calx runtime on 64-bit Windows.
 *
 * Parsing mingw-w64's full <windows.h> + <dbghelp.h> + <psapi.h> takes 350-650 ms per C file
 * even with WIN32_LEAN_AND_MEAN. This header declares only the exact frozen Win64 ABI types,
 * constants and imported functions the core runtime calls, cutting runtime compile times by
 * ~5-12x with identical object code. */
#ifndef CALX_WIN32_MIN_H
#define CALX_WIN32_MIN_H

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef NTAPI
#define NTAPI __stdcall
#endif
#ifndef WINBASEAPI
#define WINBASEAPI __declspec(dllimport)
#endif
#ifndef CX_WINAPI
#define CX_WINAPI __declspec(dllimport)
#endif

typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned char BOOLEAN;
typedef unsigned short WORD;
typedef unsigned short USHORT;
typedef short SHORT;
typedef long LONG;
typedef unsigned long ULONG;
typedef unsigned long DWORD;
typedef unsigned long long DWORD64;
typedef unsigned long long ULONG64;
typedef unsigned long long ULONGLONG;
typedef long long LONGLONG;
typedef uintptr_t ULONG_PTR;
typedef uintptr_t DWORD_PTR;
typedef size_t SIZE_T;
typedef void VOID;
typedef void* PVOID;
typedef void* LPVOID;
typedef const void* LPCVOID;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void* HLOCAL;
typedef wchar_t WCHAR;
typedef WCHAR* PWSTR;
typedef WCHAR* LPWSTR;
typedef const WCHAR* PCWSTR;
typedef const WCHAR* LPCWSTR;
typedef const char* LPCSTR;
typedef char* LPSTR;
typedef DWORD* LPDWORD;
typedef DWORD* PDWORD;
typedef ULONG* PULONG;
typedef DWORD64* PDWORD64;
typedef ULONG64* PULONG64;
typedef ULONG_PTR* PULONG_PTR;
typedef LONG HRESULT;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#ifndef UNLEN
#define UNLEN 256
#endif
#ifndef CP_UTF8
#define CP_UTF8 65001u
#endif
#ifndef MB_ERR_INVALID_CHARS
#define MB_ERR_INVALID_CHARS 0x00000008u
#endif
#ifndef INFINITE
#define INFINITE 0xFFFFFFFFu
#endif
#define WAIT_OBJECT_0 0u
#define SYNCHRONIZE 0x00100000u
#define TIMER_MODIFY_STATE 0x0002u

/* Memory management */
#define MEM_COMMIT 0x00001000u
#define MEM_RESERVE 0x00002000u
#define MEM_DECOMMIT 0x00004000u
#define MEM_RELEASE 0x00008000u
#define MEM_LARGE_PAGES 0x20000000u
#define PAGE_NOACCESS 0x01u
#define PAGE_READWRITE 0x04u
#define FLS_OUT_OF_INDEXES 0xFFFFFFFFu

/* Errors */
#define ERROR_INVALID_HANDLE 6u
#define ERROR_NOT_ENOUGH_MEMORY 8u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_BROKEN_PIPE 109u
#define ERROR_ENVVAR_NOT_FOUND 203u
#define ERROR_BAD_PATHNAME 161u
#define ERROR_NO_DATA 232u
#define ERROR_PIPE_NOT_CONNECTED 233u
#define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x00000100u
#define FORMAT_MESSAGE_IGNORE_INSERTS 0x00000200u
#define FORMAT_MESSAGE_FROM_SYSTEM 0x00001000u
#define LANG_ENGLISH 0x09u
#define SUBLANG_ENGLISH_US 0x01u
#define MAKELANGID(p, s) ((((WORD)(s)) << 10) | (WORD)(p))
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100u
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000u

/* Console & stdio handles */
#define STD_INPUT_HANDLE ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE ((DWORD)-12)
#define ENABLE_PROCESSED_INPUT 0x0001u
#define ENABLE_LINE_INPUT 0x0002u
#define ENABLE_ECHO_INPUT 0x0004u
#define ENABLE_WINDOW_INPUT 0x0008u
#define ENABLE_MOUSE_INPUT 0x0010u
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200u
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004u
#define CTRL_C_EVENT 0u
#define CTRL_BREAK_EVENT 1u
#define CTRL_CLOSE_EVENT 2u
#define CTRL_LOGOFF_EVENT 5u
#define CTRL_SHUTDOWN_EVENT 6u
#define STATUS_CONTROL_C_EXIT 0xC000013Au
#define NO_ERROR 0u
#define ERROR_CALL_NOT_IMPLEMENTED 120u
#define ERROR_SERVICE_SPECIFIC_ERROR 1066u
#define SERVICE_WIN32_OWN_PROCESS 0x00000010u
#define SERVICE_STOPPED 0x00000001u
#define SERVICE_STOP_PENDING 0x00000003u
#define SERVICE_RUNNING 0x00000004u
#define SERVICE_CONTROL_STOP 0x00000001u
#define SERVICE_CONTROL_INTERROGATE 0x00000004u
#define SERVICE_CONTROL_SHUTDOWN 0x00000005u
#define SERVICE_CONTROL_PRESHUTDOWN 0x0000000Fu
#define SERVICE_ACCEPT_STOP 0x00000001u
#define SERVICE_ACCEPT_PRESHUTDOWN 0x00000100u

/* Processes, threads, tokens, jobs */
#define DUPLICATE_SAME_ACCESS 0x00000002u
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000u
#define ALL_PROCESSOR_GROUPS 0xFFFFu
#define TOKEN_QUERY 0x0008u
#define TokenElevation 20
#define JobObjectExtendedLimitInformation 9
#define JOB_OBJECT_LIMIT_PROCESS_MEMORY 0x00000100u
#define JOB_OBJECT_LIMIT_JOB_MEMORY 0x00000200u
#define IMAGE_FILE_MACHINE_ARM64 0xAA64u

/* Module lookup */
#define GET_MODULE_HANDLE_EX_FLAG_PIN 0x00000001u
#define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT 0x00000002u
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 0x00000004u

/* Exceptions & unwinding */
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_IN_PAGE_ERROR 0xC0000006u
#define EXCEPTION_ILLEGAL_INSTRUCTION 0xC000001Du
#define EXCEPTION_INT_DIVIDE_BY_ZERO 0xC0000094u
#define EXCEPTION_INT_OVERFLOW 0xC0000095u
#define EXCEPTION_PRIV_INSTRUCTION 0xC0000096u
#define EXCEPTION_STACK_OVERFLOW 0xC00000FDu
#define EXCEPTION_CONTINUE_SEARCH 0L
#define EXCEPTION_CONTINUE_EXECUTION (-1L)
#define UNW_FLAG_NHANDLER 0x0u

/* DbgHelp */
#define SYMOPT_DEFERRED_LOADS 0x00000004u
#define SYMOPT_LOAD_LINES 0x00000010u
#define SYMOPT_FAIL_CRITICAL_ERRORS 0x00000200u
#define SYMOPT_NO_PROMPTS 0x00080000u
#define SYMFLAG_EXPORT 0x00000200u

/* Structs (exact Win64 LLP64 ABI layouts) */
typedef struct {
    PVOID Ptr;
} SRWLOCK;
#define SRWLOCK_INIT { 0 }

typedef struct {
    PVOID Ptr;
} CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT { 0 }

typedef struct {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
} FILETIME;

typedef union {
    struct {
        DWORD LowPart;
        LONG HighPart;
    };
    LONGLONG QuadPart;
} LARGE_INTEGER;

typedef union {
    struct {
        DWORD LowPart;
        DWORD HighPart;
    };
    ULONGLONG QuadPart;
} ULARGE_INTEGER;

typedef struct {
    DWORD dwOemId;
    DWORD dwPageSize;
    LPVOID lpMinimumApplicationAddress;
    LPVOID lpMaximumApplicationAddress;
    DWORD_PTR dwActiveProcessorMask;
    DWORD dwNumberOfProcessors;
    DWORD dwProcessorType;
    DWORD dwAllocationGranularity;
    WORD wProcessorLevel;
    WORD wProcessorRevision;
} SYSTEM_INFO;

typedef struct {
    PVOID BaseAddress;
    PVOID AllocationBase;
    DWORD AllocationProtect;
    WORD PartitionId;
    SIZE_T RegionSize;
    DWORD State;
    DWORD Protect;
    DWORD Type;
} MEMORY_BASIC_INFORMATION;

typedef struct {
    SHORT X;
    SHORT Y;
} COORD;

typedef struct {
    SHORT Left;
    SHORT Top;
    SHORT Right;
    SHORT Bottom;
} SMALL_RECT;

typedef struct {
    COORD dwSize;
    COORD dwCursorPosition;
    WORD wAttributes;
    SMALL_RECT srWindow;
    COORD dwMaximumWindowSize;
} CONSOLE_SCREEN_BUFFER_INFO;

typedef struct {
    DWORD dwLength;
    DWORD dwMemoryLoad;
    DWORD64 ullTotalPhys;
    DWORD64 ullAvailPhys;
    DWORD64 ullTotalPageFile;
    DWORD64 ullAvailPageFile;
    DWORD64 ullTotalVirtual;
    DWORD64 ullAvailVirtual;
    DWORD64 ullAvailExtendedVirtual;
} MEMORYSTATUSEX;

typedef struct {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
} PROCESS_MEMORY_COUNTERS;

typedef struct {
    LARGE_INTEGER PerProcessUserTimeLimit;
    LARGE_INTEGER PerJobUserTimeLimit;
    DWORD LimitFlags;
    SIZE_T MinimumWorkingSetSize;
    SIZE_T MaximumWorkingSetSize;
    DWORD ActiveProcessLimit;
    ULONG_PTR Affinity;
    DWORD PriorityClass;
    DWORD SchedulingClass;
} JOBOBJECT_BASIC_LIMIT_INFORMATION;

typedef struct {
    ULONGLONG ReadOperationCount;
    ULONGLONG WriteOperationCount;
    ULONGLONG OtherOperationCount;
    ULONGLONG ReadTransferCount;
    ULONGLONG WriteTransferCount;
    ULONGLONG OtherTransferCount;
} IO_COUNTERS;

typedef struct {
    JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
    IO_COUNTERS IoInfo;
    SIZE_T ProcessMemoryLimit;
    SIZE_T JobMemoryLimit;
    SIZE_T PeakProcessMemoryUsed;
    SIZE_T PeakJobMemoryUsed;
} JOBOBJECT_EXTENDED_LIMIT_INFORMATION;

typedef struct {
    DWORD TokenIsElevated;
} TOKEN_ELEVATION;

typedef struct _EXCEPTION_RECORD {
    DWORD ExceptionCode;
    DWORD ExceptionFlags;
    struct _EXCEPTION_RECORD* ExceptionRecord;
    PVOID ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD;

typedef struct {
    DWORD BeginAddress;
    DWORD EndAddress;
    DWORD UnwindData;
} RUNTIME_FUNCTION, *PRUNTIME_FUNCTION;

#if defined(__x86_64__) || defined(_M_X64)
typedef struct __attribute__((aligned(16))) {
    DWORD64 P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
    DWORD ContextFlags;
    DWORD MxCsr;
    WORD SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
    DWORD EFlags;
    DWORD64 Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    DWORD64 Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi;
    DWORD64 R8, R9, R10, R11, R12, R13, R14, R15;
    DWORD64 Rip;
    unsigned char _tail[1232 - 256];
} CONTEXT;
#endif

typedef struct {
    EXCEPTION_RECORD* ExceptionRecord;
    CONTEXT* ContextRecord;
} EXCEPTION_POINTERS;

typedef struct {
    ULONG SizeOfStruct;
    ULONG TypeIndex;
    ULONG64 Reserved[2];
    ULONG Index;
    ULONG Size;
    ULONG64 ModBase;
    ULONG Flags;
    ULONG64 Value;
    ULONG64 Address;
    ULONG Register;
    ULONG Scope;
    ULONG Tag;
    ULONG NameLen;
    ULONG MaxNameLen;
    WCHAR Name[1];
} SYMBOL_INFOW, *PSYMBOL_INFOW;

typedef struct {
    DWORD SizeOfStruct;
    PVOID Key;
    DWORD LineNumber;
    PWSTR FileName;
    DWORD64 Address;
} IMAGEHLP_LINEW64, *PIMAGEHLP_LINEW64;

typedef struct {
    DWORD SizeOfStruct;
    DWORD64 BaseOfImage;
    DWORD ImageSize;
    DWORD TimeDateStamp;
    DWORD CheckSum;
    DWORD NumSyms;
    int SymType;
    WCHAR ModuleName[32];
    WCHAR ImageName[256];
    WCHAR LoadedImageName[256];
    WCHAR LoadedPdbName[256];
    DWORD CVDword;
    WCHAR CVData[MAX_PATH * 3];
    DWORD PdbSig;
    unsigned char PdbSig70[16];
    DWORD PdbAge;
    BOOL PdbUnmatched;
    BOOL DbgUnmatched;
    BOOL LineNumbers;
    BOOL GlobalSymbols;
    BOOL TypeInfo;
    BOOL SourceIndexed;
    BOOL Publics;
    DWORD MachineType;
    DWORD Reserved;
} IMAGEHLP_MODULEW64, *PIMAGEHLP_MODULEW64;

typedef DWORD(WINAPI* LPTHREAD_START_ROUTINE)(LPVOID);
typedef VOID(WINAPI* PTIMERAPCROUTINE)(LPVOID, DWORD, DWORD);
typedef VOID(NTAPI* PFLS_CALLBACK_FUNCTION)(PVOID);
typedef LONG(WINAPI* PVECTORED_EXCEPTION_HANDLER)(EXCEPTION_POINTERS*);
typedef LONG(WINAPI* PTOP_LEVEL_EXCEPTION_FILTER)(EXCEPTION_POINTERS*);
typedef BOOL(WINAPI* PHANDLER_ROUTINE)(DWORD);
typedef intptr_t(WINAPI* FARPROC)(void);

/* Kernel32 / Synchronization / Advapi32 / Ntdll imports */
CX_WINAPI LPVOID WINAPI VirtualAlloc(LPVOID, SIZE_T, DWORD, DWORD);
CX_WINAPI BOOL WINAPI VirtualFree(LPVOID, SIZE_T, DWORD);
CX_WINAPI SIZE_T WINAPI VirtualQuery(LPCVOID, MEMORY_BASIC_INFORMATION*, SIZE_T);
CX_WINAPI SIZE_T WINAPI GetLargePageMinimum(void);
CX_WINAPI VOID WINAPI GetSystemInfo(SYSTEM_INFO*);
CX_WINAPI ULONGLONG WINAPI GetTickCount64(void);
CX_WINAPI VOID WINAPI InitializeSRWLock(SRWLOCK*);
CX_WINAPI VOID WINAPI AcquireSRWLockExclusive(SRWLOCK*);
CX_WINAPI BOOLEAN WINAPI TryAcquireSRWLockExclusive(SRWLOCK*);
CX_WINAPI VOID WINAPI ReleaseSRWLockExclusive(SRWLOCK*);
CX_WINAPI VOID WINAPI InitializeConditionVariable(CONDITION_VARIABLE*);
CX_WINAPI BOOL WINAPI SleepConditionVariableSRW(CONDITION_VARIABLE*, SRWLOCK*, DWORD, ULONG);
CX_WINAPI VOID WINAPI WakeConditionVariable(CONDITION_VARIABLE*);
CX_WINAPI VOID WINAPI WakeAllConditionVariable(CONDITION_VARIABLE*);
CX_WINAPI DWORD WINAPI FlsAlloc(PFLS_CALLBACK_FUNCTION);
CX_WINAPI BOOL WINAPI FlsFree(DWORD);
CX_WINAPI BOOL WINAPI FlsSetValue(DWORD, PVOID);
CX_WINAPI BOOL WINAPI SwitchToThread(void);
CX_WINAPI VOID WINAPI Sleep(DWORD);

CX_WINAPI HMODULE WINAPI GetModuleHandleW(LPCWSTR);
CX_WINAPI BOOL WINAPI GetModuleHandleExW(DWORD, LPCWSTR, HMODULE*);
CX_WINAPI DWORD WINAPI GetModuleFileNameW(HMODULE, LPWSTR, DWORD);
CX_WINAPI HMODULE WINAPI LoadLibraryW(LPCWSTR);
CX_WINAPI HMODULE WINAPI LoadLibraryExW(LPCWSTR, HANDLE, DWORD);
CX_WINAPI BOOL WINAPI FreeLibrary(HMODULE);
CX_WINAPI VOID WINAPI FreeLibraryAndExitThread(HMODULE, DWORD);
CX_WINAPI FARPROC WINAPI GetProcAddress(HMODULE, LPCSTR);
CX_WINAPI DWORD WINAPI GetFullPathNameW(LPCWSTR, DWORD, LPWSTR, LPWSTR*);
CX_WINAPI DWORD WINAPI FormatMessageW(DWORD, LPCVOID, DWORD, DWORD, LPWSTR, DWORD, void*);
CX_WINAPI HLOCAL WINAPI LocalFree(HLOCAL);
CX_WINAPI DWORD WINAPI GetCurrentDirectoryW(DWORD, LPWSTR);
CX_WINAPI DWORD WINAPI GetLastError(void);
CX_WINAPI VOID WINAPI SetLastError(DWORD);
CX_WINAPI HANDLE WINAPI GetCurrentProcess(void);
CX_WINAPI DWORD WINAPI GetCurrentProcessId(void);
CX_WINAPI HANDLE WINAPI GetCurrentThread(void);
CX_WINAPI DWORD WINAPI GetCurrentThreadId(void);
CX_WINAPI BOOL WINAPI CloseHandle(HANDLE);
CX_WINAPI BOOL WINAPI DuplicateHandle(HANDLE, HANDLE, HANDLE, HANDLE*, DWORD, BOOL, DWORD);
CX_WINAPI HANDLE WINAPI CreateThread(LPVOID, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
CX_WINAPI HANDLE WINAPI CreateEventW(LPVOID, BOOL, BOOL, LPCWSTR);
CX_WINAPI HANDLE WINAPI CreateWaitableTimerExW(LPVOID, LPCWSTR, DWORD, DWORD);
CX_WINAPI BOOL WINAPI SetWaitableTimer(HANDLE, const LARGE_INTEGER*, LONG, PTIMERAPCROUTINE, LPVOID, BOOL);
CX_WINAPI BOOL WINAPI SetEvent(HANDLE);
CX_WINAPI DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
CX_WINAPI VOID WINAPI ExitProcess(unsigned int);
CX_WINAPI BOOL WINAPI TerminateProcess(HANDLE, unsigned int);

CX_WINAPI HANDLE WINAPI GetStdHandle(DWORD);
CX_WINAPI BOOL WINAPI ReadFile(HANDLE, LPVOID, DWORD, LPDWORD, LPVOID);
CX_WINAPI BOOL WINAPI WriteFile(HANDLE, LPCVOID, DWORD, LPDWORD, LPVOID);
CX_WINAPI BOOL WINAPI GetConsoleMode(HANDLE, LPDWORD);
CX_WINAPI BOOL WINAPI SetConsoleMode(HANDLE, DWORD);
CX_WINAPI BOOL WINAPI GetConsoleScreenBufferInfo(HANDLE, CONSOLE_SCREEN_BUFFER_INFO*);
CX_WINAPI BOOL WINAPI SetConsoleOutputCP(unsigned int);
CX_WINAPI BOOL WINAPI SetConsoleCtrlHandler(PHANDLER_ROUTINE, BOOL);
CX_WINAPI BOOL WINAPI ReadConsoleW(HANDLE, LPVOID, DWORD, LPDWORD, LPVOID);

CX_WINAPI LPWSTR WINAPI GetCommandLineW(void);
CX_WINAPI DWORD WINAPI GetEnvironmentVariableW(LPCWSTR, LPWSTR, DWORD);
CX_WINAPI BOOL WINAPI SetEnvironmentVariableW(LPCWSTR, LPCWSTR);
CX_WINAPI int WINAPI MultiByteToWideChar(unsigned int, DWORD, LPCSTR, int, LPWSTR, int);
CX_WINAPI int WINAPI WideCharToMultiByte(unsigned int, DWORD, LPCWSTR, int, LPSTR, int, LPCSTR, BOOL*);

CX_WINAPI BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER*);
CX_WINAPI BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER*);
CX_WINAPI VOID WINAPI GetSystemTimePreciseAsFileTime(FILETIME*);
CX_WINAPI BOOL WINAPI GetProcessTimes(HANDLE, FILETIME*, FILETIME*, FILETIME*, FILETIME*);
CX_WINAPI BOOL WINAPI GetThreadTimes(HANDLE, FILETIME*, FILETIME*, FILETIME*, FILETIME*);
CX_WINAPI BOOL WINAPI QueryThreadCycleTime(HANDLE, PULONG64);

CX_WINAPI BOOL WINAPI GlobalMemoryStatusEx(MEMORYSTATUSEX*);
CX_WINAPI BOOL WINAPI K32GetProcessMemoryInfo(HANDLE, PROCESS_MEMORY_COUNTERS*, DWORD);
CX_WINAPI BOOL WINAPI QueryInformationJobObject(HANDLE, int, LPVOID, DWORD, LPDWORD);
CX_WINAPI BOOL WINAPI GetProcessAffinityMask(HANDLE, DWORD_PTR*, DWORD_PTR*);
CX_WINAPI DWORD WINAPI GetActiveProcessorCount(WORD);
CX_WINAPI BOOL WINAPI IsProcessorFeaturePresent(DWORD);
CX_WINAPI VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR, PULONG_PTR);
CX_WINAPI BOOL WINAPI SetThreadStackGuarantee(ULONG*);

CX_WINAPI PVOID WINAPI AddVectoredExceptionHandler(ULONG, PVECTORED_EXCEPTION_HANDLER);
CX_WINAPI PTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilter(PTOP_LEVEL_EXCEPTION_FILTER);
CX_WINAPI USHORT WINAPI RtlCaptureStackBackTrace(ULONG, ULONG, PVOID*, PULONG);
CX_WINAPI PRUNTIME_FUNCTION WINAPI RtlLookupFunctionEntry(DWORD64, PDWORD64, PVOID);
CX_WINAPI PVOID WINAPI RtlVirtualUnwind(DWORD, DWORD64, DWORD64, PRUNTIME_FUNCTION, CONTEXT*, PVOID*, PDWORD64, PVOID);

CX_WINAPI BOOL WINAPI WaitOnAddress(volatile VOID*, PVOID, SIZE_T, DWORD);
CX_WINAPI VOID WINAPI WakeByAddressAll(PVOID);

typedef HANDLE SERVICE_STATUS_HANDLE;
typedef struct {
    DWORD dwServiceType;
    DWORD dwCurrentState;
    DWORD dwControlsAccepted;
    DWORD dwWin32ExitCode;
    DWORD dwServiceSpecificExitCode;
    DWORD dwCheckPoint;
    DWORD dwWaitHint;
} SERVICE_STATUS;
typedef VOID(WINAPI* LPSERVICE_MAIN_FUNCTIONW)(DWORD, LPWSTR*);
typedef DWORD(WINAPI* LPHANDLER_FUNCTION_EX)(DWORD, DWORD, LPVOID, LPVOID);
typedef struct {
    LPWSTR lpServiceName;
    LPSERVICE_MAIN_FUNCTIONW lpServiceProc;
} SERVICE_TABLE_ENTRYW;

CX_WINAPI BOOL WINAPI OpenProcessToken(HANDLE, DWORD, HANDLE*);
CX_WINAPI BOOL WINAPI GetTokenInformation(HANDLE, int, LPVOID, DWORD, PDWORD);
CX_WINAPI BOOL WINAPI GetUserNameW(LPWSTR, LPDWORD);
CX_WINAPI SERVICE_STATUS_HANDLE WINAPI RegisterServiceCtrlHandlerExW(LPCWSTR, LPHANDLER_FUNCTION_EX, LPVOID);
CX_WINAPI BOOL WINAPI SetServiceStatus(SERVICE_STATUS_HANDLE, SERVICE_STATUS*);
CX_WINAPI BOOL WINAPI StartServiceCtrlDispatcherW(const SERVICE_TABLE_ENTRYW*);

#ifdef CALX_WIN32_FS
/* The DLL loader reads the signature and PE offset of a file Windows couldn't load. */
#define ERROR_BAD_EXE_FORMAT 193L
#define IMAGE_DOS_SIGNATURE 0x5A4Du
#define IMAGE_NT_SIGNATURE 0x00004550u
#define IMAGE_FILE_MACHINE_AMD64 0x8664u
#define IMAGE_FILE_MACHINE_I386 0x014Cu
typedef struct {
    WORD e_magic;
    WORD unused[29];
    LONG e_lfanew;
} IMAGE_DOS_HEADER;
_Static_assert(offsetof(IMAGE_DOS_HEADER, e_lfanew) == 60 && sizeof(IMAGE_DOS_HEADER) == 64, "DOS header layout");

#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_APPEND_DATA 0x0004u
#define FILE_WRITE_ATTRIBUTES 0x0100u
#define FILE_SHARE_READ 0x00000001u
#define FILE_SHARE_WRITE 0x00000002u
#define FILE_SHARE_DELETE 0x00000004u
#define CREATE_NEW 1u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u
#define OPEN_ALWAYS 4u
#define FILE_ATTRIBUTE_READONLY 0x00000001u
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_DEVICE 0x00000040u
#define FILE_ATTRIBUTE_NORMAL 0x00000080u
#define FILE_ATTRIBUTE_REPARSE_POINT 0x00000400u
#define INVALID_FILE_ATTRIBUTES ((DWORD)0xFFFFFFFFu)
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u
#define FILE_FLAG_OPEN_REPARSE_POINT 0x00200000u
#define FILE_BEGIN 0u
#define LOCKFILE_FAIL_IMMEDIATELY 0x00000001u
#define LOCKFILE_EXCLUSIVE_LOCK 0x00000002u
#define MOVEFILE_REPLACE_EXISTING 0x00000001u
#define MOVEFILE_WRITE_THROUGH 0x00000008u
#define IO_REPARSE_TAG_SYMLINK 0xA000000Cu
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003u
#define FSCTL_GET_REPARSE_POINT 0x000900A8u
#define MAXIMUM_REPARSE_DATA_BUFFER_SIZE 16384u
#define FindExInfoBasic 1
#define FindExSearchNameMatch 0
#define FIND_FIRST_EX_LARGE_FETCH 0x00000002u
#define FILE_NAME_NORMALIZED 0x0u
#define VOLUME_NAME_DOS 0x0u
#define SYMBOLIC_LINK_FLAG_DIRECTORY 0x1u
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2u
#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_PATH_NOT_FOUND 3u
#define ERROR_ACCESS_DENIED 5u
#define ERROR_INVALID_DRIVE 15u
#define ERROR_NO_MORE_FILES 18u
#define ERROR_LOCK_VIOLATION 33u
#define ERROR_BAD_NETPATH 53u
#define ERROR_FILE_EXISTS 80u
#define ERROR_BUFFER_OVERFLOW 111u
#define ERROR_INVALID_NAME 123u
#define ERROR_DIR_NOT_EMPTY 145u
#define ERROR_ALREADY_EXISTS 183u
#define ERROR_DIRECTORY 267u
#define ERROR_PRIVILEGE_NOT_HELD 1314u
#define ERROR_NOT_A_REPARSE_POINT 4390u

typedef struct {
    ULONG_PTR Internal;
    ULONG_PTR InternalHigh;
    union {
        struct {
            DWORD Offset;
            DWORD OffsetHigh;
        };
        PVOID Pointer;
    };
    HANDLE hEvent;
} OVERLAPPED;
_Static_assert(sizeof(OVERLAPPED) == 32, "OVERLAPPED Win64 ABI size");

typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD dwVolumeSerialNumber;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
    DWORD nNumberOfLinks;
    DWORD nFileIndexHigh;
    DWORD nFileIndexLow;
} BY_HANDLE_FILE_INFORMATION;
_Static_assert(sizeof(BY_HANDLE_FILE_INFORMATION) == 52, "BY_HANDLE_FILE_INFORMATION Win64 ABI size");

typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
    DWORD dwReserved0;
    DWORD dwReserved1;
    WCHAR cFileName[MAX_PATH];
    WCHAR cAlternateFileName[14];
} WIN32_FIND_DATAW;
_Static_assert(sizeof(WIN32_FIND_DATAW) == 592, "WIN32_FIND_DATAW Win64 ABI size");

static inline LONG InterlockedIncrement(volatile LONG* addend) {
    return __atomic_add_fetch(addend, 1, __ATOMIC_SEQ_CST);
}

CX_WINAPI HANDLE WINAPI CreateFileW(LPCWSTR, DWORD, DWORD, LPVOID, DWORD, DWORD, HANDLE);
CX_WINAPI BOOL WINAPI FlushFileBuffers(HANDLE);
CX_WINAPI BOOL WINAPI SetFilePointerEx(HANDLE, LARGE_INTEGER, LARGE_INTEGER*, DWORD);
CX_WINAPI BOOL WINAPI GetFileSizeEx(HANDLE, LARGE_INTEGER*);
CX_WINAPI BOOL WINAPI GetFileInformationByHandle(HANDLE, BY_HANDLE_FILE_INFORMATION*);
CX_WINAPI BOOL WINAPI SetFileTime(HANDLE, const FILETIME*, const FILETIME*, const FILETIME*);
CX_WINAPI BOOL WINAPI LockFileEx(HANDLE, DWORD, DWORD, DWORD, DWORD, OVERLAPPED*);
CX_WINAPI BOOL WINAPI UnlockFileEx(HANDLE, DWORD, DWORD, DWORD, OVERLAPPED*);
CX_WINAPI DWORD WINAPI GetFileAttributesW(LPCWSTR);
CX_WINAPI BOOL WINAPI SetFileAttributesW(LPCWSTR, DWORD);
CX_WINAPI BOOL WINAPI DeleteFileW(LPCWSTR);
CX_WINAPI BOOL WINAPI CopyFileW(LPCWSTR, LPCWSTR, BOOL);
CX_WINAPI BOOL WINAPI MoveFileExW(LPCWSTR, LPCWSTR, DWORD);
CX_WINAPI BOOL WINAPI CreateDirectoryW(LPCWSTR, LPVOID);
CX_WINAPI BOOL WINAPI RemoveDirectoryW(LPCWSTR);
CX_WINAPI BOOL WINAPI SetCurrentDirectoryW(LPCWSTR);
CX_WINAPI DWORD WINAPI GetTempPathW(DWORD, LPWSTR);
CX_WINAPI BOOL WINAPI GetDiskFreeSpaceExW(LPCWSTR, ULARGE_INTEGER*, ULARGE_INTEGER*, ULARGE_INTEGER*);
CX_WINAPI HANDLE WINAPI FindFirstFileW(LPCWSTR, WIN32_FIND_DATAW*);
CX_WINAPI HANDLE WINAPI FindFirstFileExW(LPCWSTR, int, LPVOID, int, LPVOID, DWORD);
CX_WINAPI BOOL WINAPI FindNextFileW(HANDLE, WIN32_FIND_DATAW*);
CX_WINAPI BOOL WINAPI FindClose(HANDLE);
CX_WINAPI BOOL WINAPI DeviceIoControl(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, OVERLAPPED*);
CX_WINAPI DWORD WINAPI GetFinalPathNameByHandleW(HANDLE, LPWSTR, DWORD, DWORD);
CX_WINAPI BOOLEAN WINAPI CreateSymbolicLinkW(LPCWSTR, LPCWSTR, DWORD);
#endif /* CALX_WIN32_FS */

#endif /* CALX_WIN32_MIN_H */
