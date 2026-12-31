// The two passes a captured frame goes through on the GPU. `compose` puts a surface as the system
// gave it, turned, in HDR or without its cursor, upright into a BGRA texture. `luma` and `chroma`
// make the two planes of an NV12 texture from that one.
//
// The program never compiles this file: c/shaders.h holds its bytecode. After a change here, run
// `calx run packages/winmedia/tools/shaders.calx`, on Windows.

cbuffer Look : register(b0) {
    float2 crop;        // the first pixel shown, counted on the upright picture
    float2 scale;       // the picture's pixels for each pixel drawn
    float2 origin;      // where the picture starts in the output
    float2 surface;     // the size of what's in the source texture, as it lies there
    uint rotation;      // the turns of 90 degrees the display is rotated by, as DXGI counts them
    uint hdr;           // whether the source is scRGB
    float gain;         // what makes SDR white 1.0
    float knee;         // where bright light starts to be rolled off; 1 clips it
    int2 cursor_at;     // on the upright picture
    int2 cursor_size;   // nothing if it's 0
    uint scaled;        // whether pixels are mixed, or taken as they are
    uint3 unused;
};

Texture2D<float4> source : register(t0);
Texture2D<float4> cursor : register(t1);    // what's blended, over what's then xored
SamplerState mixing : register(s0);

float4 corner(uint i : SV_VertexID) : SV_Position {
    // One triangle over the whole output.
    return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1);
}

// Where the upright picture's point `u` lies in a surface of a turned display.
float2 turned(float2 u) {
    if (rotation == 1) return float2(u.y, surface.y - u.x);
    if (rotation == 2) return surface - u;
    if (rotation == 3) return float2(surface.x - u.y, u.x);
    return u;
}

// One channel of scRGB, linear with 1.0 at 80 nits, as SDR's sRGB code.
float3 to_sdr(float3 c) {
    float3 x = max(c * gain, 0);
    if (knee < 1) {
        float3 t = max(x - knee, 0) / (1 - knee);
        x = min(x, knee) + (1 - knee) * t / (1 + t);
    }
    x = min(x, 1);
    return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(max(x, 0.0031308), 1 / 2.4) - 0.055;
}

float3 with_cursor(float3 c, float2 u) {
    int2 at = int2(floor(u)) - cursor_at;
    if (any(at < 0) || any(at >= cursor_size)) return c;
    float4 over = cursor.Load(int3(at, 0));
    float3 flip = cursor.Load(int3(at.x, at.y + cursor_size.y, 0)).rgb;
    c = lerp(c, over.rgb, over.a);
    return float3(uint3(round(c * 255)) ^ uint3(round(flip * 255))) / 255;
}

float3 seen(float2 u) {
    float2 at = turned(u);
    float3 c;
    if (scaled) {
        float2 size;
        source.GetDimensions(size.x, size.y);
        c = source.SampleLevel(mixing, clamp(at, 0.5, surface - 0.5) / size, 0).rgb;
    } else {
        c = source.Load(int3(floor(at), 0)).rgb;
    }
    if (hdr) c = to_sdr(c);
    return with_cursor(c, u);
}

float4 compose(float4 position : SV_Position) : SV_Target {
    float2 u = crop + (position.xy - origin) * scale;
    // A picture whose size changes takes four points spread over the pixel, so that one made
    // smaller doesn't skip what lies between.
    uint points = scaled ? 4 : 1;
    float2 apart = scaled ? scale / 4 : 0;
    float3 sum = 0;
    [loop] for (uint i = 0; i < points; i++) {
        sum += seen(u + apart * float2(i & 1 ? 1 : -1, i & 2 ? 1 : -1));
    }
    return float4(sum / points, 1);
}

cbuffer Matrix : register(b1) {
    float4 y_row;    // red, green, blue and what's added
    float4 u_row;
    float4 v_row;
};

float luma(float4 position : SV_Position) : SV_Target {
    float3 c = source.Load(int3(position.xy, 0)).rgb;
    return dot(y_row, float4(c, 1));
}

// A chroma sample lies on the left column of its four pixels, halfway down, where H.264 puts it
// unless told otherwise: so it's a quarter, a half and a quarter of three columns, over both rows.
float2 chroma(float4 position : SV_Position) : SV_Target {
    uint2 size;
    source.GetDimensions(size.x, size.y);
    int2 at = int2(position.xy) * 2;
    int left = max(at.x - 1, 0);
    int right = min(at.x + 1, int(size.x) - 1);
    int below = min(at.y + 1, int(size.y) - 1);
    float3 c = source.Load(int3(left, at.y, 0)).rgb + source.Load(int3(left, below, 0)).rgb;
    c += 2 * (source.Load(int3(at.x, at.y, 0)).rgb + source.Load(int3(at.x, below, 0)).rgb);
    c += source.Load(int3(right, at.y, 0)).rgb + source.Load(int3(right, below, 0)).rgb;
    float4 mean = float4(c / 8, 1);
    return float2(dot(u_row, mean), dot(v_row, mean));
}
