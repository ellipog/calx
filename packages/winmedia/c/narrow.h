/* What mingw-w64's headers leave out, and what the Windows SDK's leave out for C, under names of
 * its own so it meets neither. The IIDs and the order of the calls are those of microsoft/windows-rs. */
#pragma once
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <dxgi1_2.h>
#include <mfidl.h>
#include <inspectable.h>

DEFINE_GUID(NIID_ItemInterop, 0x3628e81b, 0x3cac, 0x4c60, 0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56);
DEFINE_GUID(NIID_DxgiAccess, 0xa9b3d012, 0x3df2, 0x4ee3, 0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1);
DEFINE_GUID(NIID_Session4, 0xae99813c, 0xc257, 0x5759, 0x8e, 0xd0, 0x66, 0x8c, 0x9b, 0x55, 0x7e, 0xd4);
DEFINE_GUID(NIID_Session5, 0x67c0ea62, 0x1f85, 0x5061, 0x92, 0x5a, 0x23, 0x9b, 0xe0, 0xac, 0x09, 0xcb);
DEFINE_GUID(NIID_Session6, 0xd7419236, 0xbe20, 0x5e9f, 0xbc, 0xd6, 0xc4, 0xe9, 0x8f, 0xd6, 0xaf, 0xdc);
DEFINE_GUID(NIID_AccessStatics, 0x743ed370, 0x06ec, 0x5040, 0xa5, 0x8a, 0x90, 0x1f, 0x0f, 0x75, 0x70, 0x95);

#define N_UNKNOWN(T)                                                      \
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(T*, REFIID, void**);       \
    ULONG(STDMETHODCALLTYPE* AddRef)(T*);                                 \
    ULONG(STDMETHODCALLTYPE* Release)(T*);
#define N_INSPECTABLE(T)                                                  \
    N_UNKNOWN(T)                                                          \
    HRESULT(STDMETHODCALLTYPE* GetIids)(T*, ULONG*, IID**);               \
    HRESULT(STDMETHODCALLTYPE* GetRuntimeClassName)(T*, HSTRING*);        \
    HRESULT(STDMETHODCALLTYPE* GetTrustLevel)(T*, TrustLevel*);
#define N_INTERFACE(T, ...)                                               \
    typedef struct T T;                                                   \
    typedef struct T##Vtbl { __VA_ARGS__ } T##Vtbl;                       \
    struct T { const T##Vtbl* lpVtbl; };

N_INTERFACE(NItemInterop, N_UNKNOWN(NItemInterop)
    HRESULT(STDMETHODCALLTYPE* CreateForWindow)(NItemInterop*, HWND, REFIID, void**);
    HRESULT(STDMETHODCALLTYPE* CreateForMonitor)(NItemInterop*, HMONITOR, REFIID, void**);)
N_INTERFACE(NDxgiAccess, N_UNKNOWN(NDxgiAccess)
    HRESULT(STDMETHODCALLTYPE* GetInterface)(NDxgiAccess*, REFIID, void**);)
N_INTERFACE(NSession4, N_INSPECTABLE(NSession4)
    HRESULT(STDMETHODCALLTYPE* get_DirtyRegionMode)(NSession4*, INT32*);
    HRESULT(STDMETHODCALLTYPE* put_DirtyRegionMode)(NSession4*, INT32);)
/* TimeSpan is one INT64 of 100 ns, which Win64 passes as the INT64 it is. */
N_INTERFACE(NSession5, N_INSPECTABLE(NSession5)
    HRESULT(STDMETHODCALLTYPE* get_MinUpdateInterval)(NSession5*, INT64*);
    HRESULT(STDMETHODCALLTYPE* put_MinUpdateInterval)(NSession5*, INT64);)
N_INTERFACE(NSession6, N_INSPECTABLE(NSession6)
    HRESULT(STDMETHODCALLTYPE* get_IncludeSecondaryWindows)(NSession6*, boolean*);
    HRESULT(STDMETHODCALLTYPE* put_IncludeSecondaryWindows)(NSession6*, boolean);)
N_INTERFACE(NAccessStatics, N_INSPECTABLE(NAccessStatics)
    HRESULT(STDMETHODCALLTYPE* RequestAccessAsync)(NAccessStatics*, INT32 kind, IInspectable** operation);)

/* audioclientactivationparams.h */
#define N_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
typedef struct NLoopbackParams {
    INT32 activation; /* 1: process loopback */
    DWORD process;
    INT32 mode; /* 0: the process and its children, 1: everything but them */
} NLoopbackParams;
_Static_assert(sizeof(NLoopbackParams) == 12, "AUDIOCLIENT_ACTIVATION_PARAMS");

#ifdef __MINGW32__
EXTERN_C HRESULT WINAPI MFTEnum2(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*, IMFAttributes*,
                                 IMFActivate***, UINT32*);
EXTERN_C HRESULT WINAPI MFCreateFMPEG4MediaSink(IMFByteStream*, IMFMediaType*, IMFMediaType*, IMFMediaSink**);
#endif
