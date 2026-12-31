/* What wasapi.c gets from the system, in one place, so a test can hand it devices of its own. The
 * code between these and Calx is the same for both. */
#pragma once
#include "win.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

typedef struct SoundSystem {
    HRESULT(STDMETHODCALLTYPE* devices)(IMMDeviceEnumerator** out);
    /* ActivateAudioInterfaceAsync. */
    HRESULT(STDMETHODCALLTYPE* activate)(LPCWSTR device, REFIID iid, PROPVARIANT* params,
                                         IActivateAudioInterfaceCompletionHandler* done,
                                         IActivateAudioInterfaceAsyncOperation** out);
    /* How long to wait for that, in ms. */
    DWORD patience;
} SoundSystem;
