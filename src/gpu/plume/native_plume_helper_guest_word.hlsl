// Plume guest-word shaders for DXIL and SPIR-V. Same HLSL body as the raw executor's runtime-compiled
// helper of the same name (native_renderer_d3d12.cpp); the raw copy stays FXC.
#ifdef SINGLE_SAMPLE
#define LOAD(source, xy, sample) source.Load(int3(xy, 0))
#define TEXTURE(type) Texture2D<type>
#else
#define LOAD(source, xy, sample) source.Load(xy, sample)
#define TEXTURE(type) Texture2DMS<type>
#endif
#ifdef DEPTH
TEXTURE(float) source_depth : register(t0);
TEXTURE(uint2) source_stencil : register(t1);
#else
TEXTURE(float4) source_color : register(t0);
#endif
cbuffer GuestWordConstants : register(b0) {
    uint sample_a; uint sample_b; uint packing; uint padding;
    int offset_x; int offset_y;
};
uint resolve_guest_words(float4 position : SV_Position) : SV_Target0 {
    int2 xy = int2(position.xy) + int2(offset_x, offset_y);
#ifdef DEPTH
    // The nearest 24-bit unit, exact at integer-valued floats.
    uint depth = uint(round(saturate(LOAD(source_depth, xy, sample_a)) * 16777215.0));
    return (depth << 8) | LOAD(source_stencil, xy, sample_a).y;
#else
    if (packing == 4)
    {
        precise float2 value = max(float2(int2(round(LOAD(source_color, xy, sample_a).rg * 32767.0))) * asfloat(0x3A800100), -1.0);
        if (sample_b != sample_a)
        {
            precise float2 other = max(float2(int2(round(LOAD(source_color, xy, sample_b).rg * 32767.0))) * asfloat(0x3A800100), -1.0);
            value = (value + other) * 0.5;
        }
        uint2 halves = f32tof16(value);
        return halves.r | (halves.g << 16);
    }
    bool wide = packing == 2;
    float4 maximum = wide ? float4(1023.0, 1023.0, 1023.0, 3.0) : float4(255.0, 255.0, 255.0, 255.0);
    float4 unpack = wide ? float4(asfloat(0x3A802008), asfloat(0x3A802008), asfloat(0x3A802008), asfloat(0x3EAAAAAB))
                         : asfloat(0x3B808081).xxxx;
    precise float4 value = float4(uint4(round(LOAD(source_color, xy, sample_a) * maximum))) * unpack;
    if (sample_b != sample_a)
    {
        precise float4 other = float4(uint4(round(LOAD(source_color, xy, sample_b) * maximum))) * unpack;
        value = (value + other) * 0.5;
    }
    // precise keeps the multiply and add unfused, as the CPU model computes them.
    precise float4 scaled = saturate(value) * maximum + 0.5;
    uint4 word = uint4(scaled);
    return wide ? word.r | (word.g << 10) | (word.b << 20) | (word.a << 30)
                : word.r | (word.g << 8) | (word.b << 16) | (word.a << 24);
#endif
}
