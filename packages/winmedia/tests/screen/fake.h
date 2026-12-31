/* What the two halves of the made-up system ask each other: fake.c has its captures, and system.c its
 * displays and windows. */
#pragma once
#include "screen.h"

/* A duplication whose frames show `tex`. */
HRESULT fake_duplicate(ID3D11Texture2D* tex, IDXGIOutputDuplication** out);
/* The made-up RoGetActivationFactory. */
HRESULT WINAPI fake_factory(HSTRING type, REFIID iid, void** out);
/* What a window's frames, or a display's, show, and how large they are. */
HRESULT fake_target(HWND window, HMONITOR display, ID3D11Texture2D** shows, int32_t* width, int32_t* height);
/* Frees all that was made, and says how much of it was still held or used wrongly. */
LONG fake_captures_over(void);
