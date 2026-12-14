// Plume gamma shader for DXIL and SPIR-V. Same HLSL body as the raw executor's runtime-compiled
// helper of the same name (native_renderer_d3d12.cpp); the raw copy stays FXC.
Texture2D<float4> source_texture : register(t0);
cbuffer GammaTable : register(b0) { uint4 ramp[64]; };
uint entry(uint index) { return ramp[index >> 2][index & 3]; }
float4 gamma_ps(float4 position : SV_Position) : SV_Target0 {
    int2 xy = int2(position.xy);
    uint3 index = uint3(round(source_texture.Load(int3(xy, 0)).rgb * 255.0));
    uint3 color = uint3((entry(index.r) >> 20) & 1023,
                       (entry(index.g) >> 10) & 1023, entry(index.b) & 1023);
    return float4(float3(color) / 1023.0, 1.0);
}
