// Plume resolve shaders for DXIL and SPIR-V. Same HLSL body as the raw executor's runtime-compiled
// helper of the same name (native_renderer_d3d12.cpp); the raw copy stays FXC.
#ifdef SINGLE_SAMPLE
Texture2D<float4> source_texture : register(t0);
#else
Texture2DMS<float4> source_texture : register(t0);
#endif
cbuffer ResolveConstants : register(b0) {
    uint sample_a; uint sample_b; float value_scale; uint swap_red_blue;
    int offset_x; int offset_y; uint round_unorm8; uint fixed16;
};
// k_16_16 to format 31 as the SDK's resolve_full_32bpp: the signed code times
// 0x3A800100 (32 / 32767), clamped below at -1.0 before samples average.
float2 fixed16_value(float4 loaded) {
    precise float2 value = max(float2(int2(round(loaded.rg * 32767.0))) * asfloat(0x3A800100), -1.0);
    return value;
}
float4 resolve_frame(float4 position : SV_Position) : SV_Target0 {
    int2 xy = int2(position.xy) + int2(offset_x, offset_y);
#ifdef SINGLE_SAMPLE
    float4 value = source_texture.Load(int3(xy, 0));
    float4 other = value;
#else
    float4 value = source_texture.Load(xy, sample_a);
    float4 other = source_texture.Load(xy, sample_b);
#endif
    if (fixed16)
    {
        precise float2 halves = fixed16_value(value);
        if (sample_b != sample_a)
            halves = (halves + fixed16_value(other)) * 0.5;
        // The SDK packs with f32tof16; f16tof32 is exact, so the float16
        // target stores those halves rather than its own rounding.
        return float4(f16tof32(f32tof16(halves)), 0.0, 0.0);
    }
#ifndef SINGLE_SAMPLE
    if (sample_b != sample_a)
    {
        // Preserve the exercised RGBA8 two-sample half-up resolve. A plain
        // UNORM store would round halfway values to even instead.
        if (round_unorm8)
            value = float4((uint4(round(value * 255.0)) + uint4(round(other * 255.0)) + 1) >> 1) / 255.0;
        else
            value = 0.5 * (value + other);
    }
#endif
    value *= value_scale;
    return swap_red_blue ? value.bgra : value;
}
