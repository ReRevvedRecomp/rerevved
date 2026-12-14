// Plume surface depth shader for DXIL and SPIR-V. Same HLSL body as the raw executor's runtime-compiled
// helper of the same name (native_renderer_d3d12.cpp); the raw copy stays FXC.
Texture2D<uint> words : register(t0);
cbuffer GuestWordConstants : register(b0) {
    uint sample_a; uint sample_b; uint packing; uint padding;
    int offset_x; int offset_y;
};
float convert_depth(float4 position : SV_Position) : SV_Target0 {
    uint depth = words.Load(int3(int2(position.xy) - int2(offset_x, offset_y), 0)) >> 8;
    precise float value = float(depth + (depth >> 23)) * asfloat(0x33800000);
    return value;
}
