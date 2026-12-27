#include "native_d3d12_pipeline.h"

#if defined(_WIN32)

#include "native_backend_formats.h"

namespace rerevved::gpu
{

void BuildNativeGraphicsPipelineD3D12(ID3D12RootSignature* rootSignature, const NativeGraphicsPipelineDesc& desc, NativeD3D12GraphicsPipeline& out)
{
    out.inputElements = NativeReplayInputLayout(desc.vertexAttributeCount);

    D3D12_BLEND_DESC blend{};
    blend.AlphaToCoverageEnable  = desc.blend.alphaToCoverage ? TRUE : FALSE;
    const auto slotBlends        = NativeDrawReplayPsoBlends(desc.blend, desc.extraTargetCount, desc.extraTargets, desc.maskUnboundTargets);
    blend.IndependentBlendEnable = slotBlends.independent ? TRUE : FALSE;
    for (std::size_t index = 0; index < std::size(blend.RenderTarget); ++index)
    {
        const auto& slot             = slotBlends.slots[index];
        auto&       target           = blend.RenderTarget[index];
        target.BlendEnable           = slot.enabled ? TRUE : FALSE;
        target.SrcBlend              = NativeBlendFactorD3D12(slot.sourceColor);
        target.DestBlend             = NativeBlendFactorD3D12(slot.destinationColor);
        target.BlendOp               = NativeBlendOpD3D12(slot.colorOp);
        target.SrcBlendAlpha         = NativeBlendFactorD3D12(slot.sourceAlpha);
        target.DestBlendAlpha        = NativeBlendFactorD3D12(slot.destinationAlpha);
        target.BlendOpAlpha          = NativeBlendOpD3D12(slot.alphaOp);
        target.RenderTargetWriteMask = slot.writeMask;
    }
    D3D12_RASTERIZER_DESC raster{};
    raster.FillMode              = D3D12_FILL_MODE_SOLID;
    raster.CullMode              = static_cast<D3D12_CULL_MODE>(desc.cull + 1);
    raster.FrontCounterClockwise = desc.frontCounterClockwise;
    raster.DepthClipEnable       = desc.depthClip ? TRUE : FALSE;
    raster.MultisampleEnable     = desc.multisampleRaster ? TRUE : FALSE;
    D3D12_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable      = desc.depthEnabled;
    depth.DepthWriteMask   = desc.depthWriteEnabled ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc        = static_cast<D3D12_COMPARISON_FUNC>(desc.depthCompare);
    depth.StencilEnable    = desc.stencilEnabled;
    depth.StencilReadMask  = desc.stencilReadMask;
    depth.StencilWriteMask = desc.stencilWriteMask;
    const auto stencilFace = [](const NativeDrawReplayStencilState::Face& face)
    {
        return D3D12_DEPTH_STENCILOP_DESC{ static_cast<D3D12_STENCIL_OP>(face.fail),
                                           static_cast<D3D12_STENCIL_OP>(face.depthFail),
                                           static_cast<D3D12_STENCIL_OP>(face.pass),
                                           static_cast<D3D12_COMPARISON_FUNC>(face.compare) };
    };
    depth.FrontFace = stencilFace(desc.stencilFront);
    depth.BackFace  = stencilFace(desc.stencilBack);

    auto& pso          = out.pso;
    pso                = {};
    pso.pRootSignature = rootSignature;
    pso.VS             = { desc.vertexShader.data(), desc.vertexShader.size() };
    if (!desc.noPixelStage)
        pso.PS = { desc.pixelShader.data(), desc.pixelShader.size() };
    pso.BlendState        = blend;
    pso.SampleMask        = desc.rasterSampleMask;
    pso.RasterizerState   = raster;
    pso.DepthStencilState = depth;
    pso.DSVFormat         = desc.depthFormat ? NativeDepthFormatD3D12(*desc.depthFormat) : DXGI_FORMAT_UNKNOWN;
    pso.InputLayout       = { out.inputElements.data(), static_cast<UINT>(out.inputElements.size()) };
    switch (desc.topology)
    {
        case NativePrimitiveTopologyClass::Triangle:
            pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            break;
    }
    pso.NumRenderTargets = desc.renderTargetCount;
    pso.SampleDesc       = { desc.sampleCount, 0 };
    for (std::size_t slot = 0; slot < desc.targetFormats.size(); ++slot)
        pso.RTVFormats[slot] = desc.targetFormats[slot] ? NativeTargetFormatD3D12(*desc.targetFormats[slot]) : DXGI_FORMAT_UNKNOWN;
}

HRESULT CreateNativeGraphicsPipelineD3D12(ID3D12Device* device, const NativeD3D12GraphicsPipeline& pipeline, Microsoft::WRL::ComPtr<ID3D12PipelineState>& created)
{
    return device->CreateGraphicsPipelineState(&pipeline.pso, IID_PPV_ARGS(&created));
}

using Microsoft::WRL::ComPtr;

bool CreateNativeReplayDrawRootSignature(ID3D12Device* device, std::uint32_t textureCount, ComPtr<ID3D12RootSignature>& signature, std::string& error)
{
    D3D12_ROOT_PARAMETER1 parameters[5]{};
    parameters[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_VERTEX;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[0].Descriptor.RegisterSpace  = 4;
    parameters[1].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[1].ShaderVisibility          = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].Descriptor.ShaderRegister = 1;
    parameters[1].Descriptor.RegisterSpace  = 4;
    parameters[2].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[2].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
    parameters[2].Descriptor.ShaderRegister = 2;
    parameters[2].Descriptor.RegisterSpace  = 4;
    D3D12_DESCRIPTOR_RANGE1 textureRanges[2]{};
    textureRanges[0].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    textureRanges[0].NumDescriptors                    = textureCount;
    textureRanges[0].BaseShaderRegister                = 0;
    textureRanges[0].RegisterSpace                     = 0;
    textureRanges[0].Flags                             = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
    textureRanges[1].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    textureRanges[1].NumDescriptors                    = textureCount;
    textureRanges[1].BaseShaderRegister                = 0;
    textureRanges[1].RegisterSpace                     = 2;
    textureRanges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    textureRanges[1].Flags                             = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
    D3D12_DESCRIPTOR_RANGE1 samplerRange{};
    samplerRange.RangeType         = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplerRange.NumDescriptors    = textureCount;
    samplerRange.RegisterSpace     = 3;
    parameters[3].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[3].DescriptorTable  = { 2, textureRanges };
    parameters[4].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[4].DescriptorTable  = { 1, &samplerRange };
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.Version                = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rootDesc.Desc_1_1.NumParameters = textureCount ? 5 : 3;
    rootDesc.Desc_1_1.pParameters   = parameters;
    rootDesc.Desc_1_1.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rootDesc, &serialized, &errors)))
    {
        error = "could not serialize replay draw root signature";
        return false;
    }
    if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&signature))))
    {
        error = "could not create replay draw root signature";
        return false;
    }
    return true;
}

std::vector<D3D12_INPUT_ELEMENT_DESC> NativeReplayInputLayout(std::uint32_t attributeCount)
{
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements(attributeCount);
    for (std::uint32_t attribute = 0; attribute < attributeCount; ++attribute)
        elements[attribute] = { "TEXCOORD", attribute, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, attribute * 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
    return elements;
}

} // namespace rerevved::gpu

#endif
