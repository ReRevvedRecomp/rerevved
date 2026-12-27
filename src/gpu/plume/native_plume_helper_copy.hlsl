// Plume copy shaders for DXIL and SPIR-V. Same HLSL body as the raw executor's runtime-compiled
// helper of the same name (native_renderer_d3d12.cpp); the raw copy stays FXC.
struct VSOutput {
    float4 position : SV_Position;
};

VSOutput copy_vs(uint vertex_id : SV_VertexID) {
    VSOutput output;
    const float2 positions[3] = {
        float2(-1.0, -1.0),
        float2(-1.0, 3.0),
        float2(3.0, -1.0),
    };
    output.position = float4(positions[vertex_id], 0.0, 1.0);
    return output;
}

Texture2D<float4> source_texture : register(t0);

float4 copy_ps(VSOutput input) : SV_Target0 {
    const int2 pixel = int2(input.position.xy);
    return source_texture.Load(int3(pixel, 0));
}
