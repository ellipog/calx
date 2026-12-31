/* What the made-up AMF and Media Foundation share: a list of what went wrong, memory, and a look at a
 * picture. Each is used by one thread. */
#pragma once
#include "../c/encode.h"
#include <stdarg.h>

static char text[8192];
static size_t used;
static LONG objects; /* that aren't let go of */

static void say(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = wvsprintfA(line, format, args);
    va_end(args);
    if (used + (size_t)n + 1 > sizeof text) return;
    CopyMemory(text + used, line, (size_t)n);
    used += (size_t)n;
    text[used++] = '\n';
}

static void* make(size_t size) {
    void* p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
    if (!p) ExitProcess(99);
    objects++;
    return p;
}

static void unmake(void* p) {
    objects--;
    HeapFree(GetProcessHeap(), 0, p);
}

static uint8_t first_byte(ID3D11Texture2D* t) {
    ID3D11Texture2D* copy = NULL;
    ID3D11Device* d = NULL;
    ID3D11DeviceContext* x = NULL;
    D3D11_TEXTURE2D_DESC desc;
    D3D11_MAPPED_SUBRESOURCE at;
    uint8_t out = 0;
    ID3D11Texture2D_GetDesc(t, &desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D_GetDevice(t, &d);
    ID3D11Device_GetImmediateContext(d, &x);
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(d, &desc, NULL, &copy))) {
        ID3D11DeviceContext_CopyResource(x, (ID3D11Resource*)copy, (ID3D11Resource*)t);
        if (SUCCEEDED(ID3D11DeviceContext_Map(x, (ID3D11Resource*)copy, 0, D3D11_MAP_READ, 0, &at))) {
            out = *(const uint8_t*)at.pData;
            ID3D11DeviceContext_Unmap(x, (ID3D11Resource*)copy, 0);
        }
        ID3D11Texture2D_Release(copy);
    }
    ID3D11DeviceContext_Release(x);
    ID3D11Device_Release(d);
    return out;
}

/* What the tests call. */

int32_t fake_objects(void) { return objects; }

size_t fake_said(uint8_t* out, size_t room) {
    size_t n = used < room ? used : room;
    CopyMemory(out, text, n);
    used = 0;
    return n;
}
