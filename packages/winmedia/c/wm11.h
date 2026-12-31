/* A Direct3D 11 device and its textures, as d3d11.c keeps them, for the files that take frames from
 * them: capture.c and the encoders. It can't be called d3d11.h, which d3d11_4.h would then find. */
#pragma once
#include "win.h"
#include <d3d11_4.h>

typedef struct Dev11 {
    volatile LONG owners; /* the values Calx holds, and one for each texture and fence */
    ID3D11Device* dev;
    ID3D11DeviceContext1* ctx;
    ID3D11Multithread* lock; /* held over a run of calls that belong together */
    ID3D11Device1* dev1;
    ID3D11Device5* dev5;         /* null before Windows 10 1703, which has no fences */
    ID3D11DeviceContext4* ctx4;  /* the same */
    IUnknown* under;             /* the Direct3D 12 device this one stands on, if any */
    ID3D11VertexShader* corner;  /* the shaders and what they need, made with the first pass */
    ID3D11PixelShader *compose, *luma, *chroma;
    ID3D11Buffer *look, *matrix;
    ID3D11SamplerState* mixing;
    LUID adapter;
    uint32_t level;
    volatile LONG64 moves[4]; /* CPU to GPU, GPU to CPU, copies on the GPU, passes of a shader */
} Dev11;

enum { WM11_UP, WM11_DOWN, WM11_ACROSS, WM11_DRAWN };

typedef struct Tex11 {
    volatile LONG owners;
    Dev11* dev;
    ID3D11Texture2D* tex;
    ID3D11RenderTargetView* plane[2]; /* the one of an ordinary texture; luma's and chroma's of NV12 */
    ID3D11ShaderResourceView* seen;
    IDXGIKeyedMutex* mutex;
    uint32_t width, height, format, kind;
    int held;     /* the mutex, by this device */
    uint64_t key; /* what it was acquired with, which a texture dropped while held gives it back with */
    int mapped;
    D3D11_MAPPED_SUBRESOURCE at;
} Tex11;

/* What a texture is for. */
enum { WM11_GPU, WM11_KEYED, WM11_SHARED, WM11_READ };

Dev11* wm11_retain(Dev11* d);
int32_t wm11_device_drop(Dev11* d);
/* A texture made elsewhere on this device, whose reference this takes over. */
int32_t wm11_adopt(Dev11* d, ID3D11Texture2D* tex, uint32_t kind, Tex11** out);
Tex11* wm11_texture_retain(Tex11* t);
int32_t wm11_texture_drop(Tex11* t);
/* S_OK, or why the device is gone. */
int32_t wm11_device_status(Dev11* d);
