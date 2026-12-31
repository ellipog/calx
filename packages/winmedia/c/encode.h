/* What the video encoders share: one that takes a queue of textures and gives packets. encode.c has
 * the queue, the copies and the checks, and nvenc.c, amf.c, mf.c and vpl.c each have an EncApi, which is
 * what their makers' libraries need done differently. encoding.calx has the C structs of the same
 * shape as EncAsk and EncCan. */
#pragma once
#include "wm11.h"

/* Answers that aren't Windows' own. The first two carry the number a maker's library gave. */
#define ENC_NVENC(status) ((HRESULT)(0xA0E10000u | ((uint32_t)(status)&0xffff)))
#define ENC_AMF(result) ((HRESULT)(0xA0E20000u | ((uint32_t)(result)&0xffff)))
#define ENC_FULL ((HRESULT)0xA0E00001u)      /* no room: take a packet first */
#define ENC_OTHER_GPU ((HRESULT)0xA0E00002u) /* the device isn't one of this maker's */
#define ENC_NO_LIBRARY ((HRESULT)0xA0E00003u)
#define ENC_OLD_LIBRARY ((HRESULT)0xA0E00004u)
#define ENC_NO_ENCODER ((HRESULT)0xA0E00005u) /* the GPU has none, or none for H.264 */
#define ENC_ELSEWHERE ((HRESULT)0xA0E00006u)  /* the texture is another device's */
#define ENC_UNUSABLE ((HRESULT)0xA0E00007u)   /* it's mapped, or keyed and not acquired */
#define ENC_KILOBITS ((HRESULT)0xA0E00008u)   /* oneVPL's bitrate isn't of whole kilobits */
#define ENC_KEYFRAMES ((HRESULT)0xA0E00009u)  /* oneVPL can't count that far to a keyframe */
#define ENC_CHANGED ((HRESULT)0xA0E0000Au)    /* the driver would use other settings */

enum { ENC_BGRA = 1, ENC_NV12 = 2 };                   /* bits of formats */
enum { ENC_CONSTANT = 1, ENC_VARIABLE = 2, ENC_QUALITY = 4 }; /* bits of modes */
enum { ENC_FAST = 1, ENC_BALANCED = 2, ENC_BEST = 4 }; /* bits of presets */

typedef struct EncAsk {
    uint32_t width, height;
    uint32_t format; /* one bit of each */
    uint32_t mode;
    uint32_t preset;
    uint32_t rate_num, rate_den;
    uint32_t quality;
    uint32_t keyframe_every;
    uint32_t b_frames;
    uint32_t slots;
    uint32_t reserved;
    uint64_t bitrate, peak;
} EncAsk;

typedef struct EncCan {
    uint32_t formats, modes, presets; /* bits */
    uint32_t min_width, min_height, max_width, max_height;
    uint32_t b_frames;
    uint64_t pixel_rate; /* 0 when nothing says */
    uint64_t bitrate;
    uint64_t version; /* four parts of 16 bits, the highest first */
} EncCan;

/* A packet that lies in the encoder until it's told it was read. */
typedef struct EncOut {
    const uint8_t* data;
    size_t size;
    uint64_t number;
} EncOut;

enum { ENC_MOST_SLOTS = 32 };

typedef struct Enc Enc;

typedef struct EncApi {
    const wchar_t* library;
    /* Finds what it needs in e->dll, and which version that is. */
    HRESULT (*load)(Enc* e, uint64_t* version);
    HRESULT (*can)(Enc* e, EncCan* out);
    /* Starts with e->ask. The textures of e->in are there. */
    HRESULT (*open)(Enc* e);
    /* Gives it the texture in slot `at`. ENC_FULL if it has no room yet. */
    HRESULT (*put)(Enc* e, uint32_t at, int key);
    /* The next packet, waiting up to `ms` if it knows one will come. S_FALSE if there's none yet. */
    HRESULT (*next)(Enc* e, uint32_t ms, EncOut* out);
    /* What `next` gave was read. */
    void (*read)(Enc* e);
    /* Nothing follows for now: all that's inside comes out. */
    HRESULT (*end)(Enc* e);
    /* Ends it and gives back all it had, however far `open` or anything after it came. */
    void (*close)(Enc* e);
    /* The parameter sets, for a library that doesn't put them before each keyframe. May be null. */
    HRESULT (*header)(Enc* e, uint8_t* out, size_t room, size_t* n);
    /* It says when a packet's ready, so `next` needn't be asked again and again. */
    int waits;
    /* A driver that owns its input surfaces copies directly into one of those, instead of e->in. */
    HRESULT (*copy)(Enc* e, uint32_t at, Tex11* from);
} EncApi;

struct Enc {
    const EncApi* api;
    Dev11* dev;
    HMODULE dll;
    void* own; /* what the maker's file keeps */
    EncAsk ask;
    int open;
    Tex11* in[ENC_MOST_SLOTS];
    uint64_t number[ENC_MOST_SLOTS]; /* of the frame in each */
    uint8_t key[ENC_MOST_SLOTS];
    uint8_t used[ENC_MOST_SLOTS];
    /* Slots the library hasn't taken yet, in order. */
    uint8_t held[ENC_MOST_SLOTS];
    uint32_t held_from, held_count;
    int ending, ended; /* `end` was asked for, and passed on */
    uint32_t inside;
    uint64_t copied;
    EncOut out;
    int out_there; /* the library has given it, and not been told that it was read */
    int out_ready; /* and what comes before it is there too */
    uint8_t head[512]; /* parameter sets to put before the packet that's out */
    size_t head_size;
    int is_key;
    HRESULT lost; /* set once it's gone, and what every call says then */
};

extern const EncApi enc_nvenc, enc_amf, enc_mf, enc_vpl;

/* Each finds a function of a made-up library's, which a test puts in place of the maker's own. It then
 * runs on any GPU. Null but for that. */
extern void* (*enc_nvenc_find)(const char* name);
extern void* (*enc_amf_find)(const char* name);
extern void* (*enc_mf_find)(const char* name);

/* From d3d11.c, which declares them nowhere else. */
int32_t wm11_texture_new(Dev11* d, uint32_t width, uint32_t height, uint32_t format, uint32_t kind, uint32_t encoder, Tex11** out);
int32_t wm11_copy(Tex11* from, Tex11* into);
int32_t wm11_copy_corner(Tex11* from, Tex11* into, uint32_t width, uint32_t height);

/* The most bits a second H.264's High profile has at a level, written as 10 times it. */
uint64_t enc_level_bits(uint32_t level);
/* About a millisecond, whatever the system's clock ticks at. */
void enc_nap(void);
