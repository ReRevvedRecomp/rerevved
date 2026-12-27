#pragma once

#include "native_graphics_pipeline_desc.h"

#if defined(_WIN32)

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace rerevved::gpu
{

// The D3D12 pipeline state description of a neutral description. The input
// layout storage travels with it, so keep it as built.
struct NativeD3D12GraphicsPipeline
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC    pso{};
    std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements;

    NativeD3D12GraphicsPipeline()                                              = default;
    NativeD3D12GraphicsPipeline(const NativeD3D12GraphicsPipeline&)            = delete;
    NativeD3D12GraphicsPipeline& operator=(const NativeD3D12GraphicsPipeline&) = delete;
};

void BuildNativeGraphicsPipelineD3D12(ID3D12RootSignature* rootSignature, const NativeGraphicsPipelineDesc& desc, NativeD3D12GraphicsPipeline& out);

HRESULT CreateNativeGraphicsPipelineD3D12(ID3D12Device* device, const NativeD3D12GraphicsPipeline& pipeline, Microsoft::WRL::ComPtr<ID3D12PipelineState>& created);

bool CreateNativeReplayDrawRootSignature(ID3D12Device* device, std::uint32_t textureCount, Microsoft::WRL::ComPtr<ID3D12RootSignature>& signature, std::string& error);

std::vector<D3D12_INPUT_ELEMENT_DESC> NativeReplayInputLayout(std::uint32_t attributeCount);

} // namespace rerevved::gpu

#endif
