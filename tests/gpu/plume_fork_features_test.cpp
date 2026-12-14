// Cases for the features the local Plume fork adds for the native executor: sample mask, dynamic blend constants, border
// colors, castable formats, stencil plane views, mapped range flush, Vulkan checked resize, the validation switch, device
// lost reporting and named feature checks. Each GPU case runs on D3D12 and, where a Vulkan runtime and device exist, on
// Vulkan. The Vulkan shaders are SPIR-V compiled from the HLSL in the comments with dxc -spirv -fspv-target-env=vulkan1.1.

#include "native_plume_backend_probe.h"
#include "native_recording_vulkan_helpers.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <plume_d3d12.h>
#include <plume_vulkan.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateVulkanInterface();
std::unique_ptr<RenderInterface> CreateD3D12Interface();

} // namespace plume

namespace
{

namespace vkb = rerevved::tests::vulkan_bench;
using namespace plume;

// vs: float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }
// white: float4 main() : SV_Target { return float4(1.0, 1.0, 1.0, 1.0); }
// load: Texture2D<float4> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return tex.Load(int3(0, 0, 0)); }
// stencil: Texture2D<uint> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return float4(float(tex.Load(int3(0, 0, 0)).x) / 255.0, 0.0, 0.0, 1.0); }
// border: Texture2D<float4> tex : register(t0, space0); SamplerState samp : register(s0, space1); float4 main(float4 position : SV_Position) : SV_Target { return tex.SampleLevel(samp, float2(-0.5, -0.5), 0.0); }
const std::vector<std::uint32_t> kVertexSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x0000001f,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0007000f,
    0x00000000,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00000003,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000000b,
    0x0000002a,
    0x00040047,
    0x00000003,
    0x0000000b,
    0x00000000,
    0x00040015,
    0x00000004,
    0x00000020,
    0x00000000,
    0x0004002b,
    0x00000004,
    0x00000005,
    0x00000001,
    0x0004002b,
    0x00000004,
    0x00000006,
    0x00000002,
    0x00030016,
    0x00000007,
    0x00000020,
    0x0004002b,
    0x00000007,
    0x00000008,
    0x40000000,
    0x0004002b,
    0x00000007,
    0x00000009,
    0x3f800000,
    0x00040017,
    0x0000000a,
    0x00000007,
    0x00000002,
    0x0005002c,
    0x0000000a,
    0x0000000b,
    0x00000009,
    0x00000009,
    0x0004002b,
    0x00000007,
    0x0000000c,
    0x00000000,
    0x00040020,
    0x0000000d,
    0x00000001,
    0x00000004,
    0x00040017,
    0x0000000e,
    0x00000007,
    0x00000004,
    0x00040020,
    0x0000000f,
    0x00000003,
    0x0000000e,
    0x00020013,
    0x00000010,
    0x00030021,
    0x00000011,
    0x00000010,
    0x0004003b,
    0x0000000d,
    0x00000002,
    0x00000001,
    0x0004003b,
    0x0000000f,
    0x00000003,
    0x00000003,
    0x00050036,
    0x00000010,
    0x00000001,
    0x00000000,
    0x00000011,
    0x000200f8,
    0x00000012,
    0x0004003d,
    0x00000004,
    0x00000013,
    0x00000002,
    0x000500c4,
    0x00000004,
    0x00000014,
    0x00000013,
    0x00000005,
    0x000500c7,
    0x00000004,
    0x00000015,
    0x00000014,
    0x00000006,
    0x00040070,
    0x00000007,
    0x00000016,
    0x00000015,
    0x000500c7,
    0x00000004,
    0x00000017,
    0x00000013,
    0x00000006,
    0x00040070,
    0x00000007,
    0x00000018,
    0x00000017,
    0x00050050,
    0x0000000a,
    0x00000019,
    0x00000016,
    0x00000018,
    0x0005008e,
    0x0000000a,
    0x0000001a,
    0x00000019,
    0x00000008,
    0x00050083,
    0x0000000a,
    0x0000001b,
    0x0000001a,
    0x0000000b,
    0x00050051,
    0x00000007,
    0x0000001c,
    0x0000001b,
    0x00000000,
    0x00050051,
    0x00000007,
    0x0000001d,
    0x0000001b,
    0x00000001,
    0x00070050,
    0x0000000e,
    0x0000001e,
    0x0000001c,
    0x0000001d,
    0x0000000c,
    0x00000009,
    0x0003003e,
    0x00000003,
    0x0000001e,
    0x000100fd,
    0x00010038,
};

const std::vector<std::uint32_t> kWhiteSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x0000000b,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0006000f,
    0x00000004,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00030010,
    0x00000001,
    0x00000007,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00070005,
    0x00000002,
    0x2e74756f,
    0x2e726176,
    0x545f5653,
    0x65677261,
    0x00000074,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000001e,
    0x00000000,
    0x00030016,
    0x00000003,
    0x00000020,
    0x0004002b,
    0x00000003,
    0x00000004,
    0x3f800000,
    0x00040017,
    0x00000005,
    0x00000003,
    0x00000004,
    0x0007002c,
    0x00000005,
    0x00000006,
    0x00000004,
    0x00000004,
    0x00000004,
    0x00000004,
    0x00040020,
    0x00000007,
    0x00000003,
    0x00000005,
    0x00020013,
    0x00000008,
    0x00030021,
    0x00000009,
    0x00000008,
    0x0004003b,
    0x00000007,
    0x00000002,
    0x00000003,
    0x00050036,
    0x00000008,
    0x00000001,
    0x00000000,
    0x00000009,
    0x000200f8,
    0x0000000a,
    0x0003003e,
    0x00000002,
    0x00000006,
    0x000100fd,
    0x00010038,
};

const std::vector<std::uint32_t> kLoadSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x00000012,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0006000f,
    0x00000004,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00030010,
    0x00000001,
    0x00000007,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00060005,
    0x00000003,
    0x65707974,
    0x2e64322e,
    0x67616d69,
    0x00000065,
    0x00030005,
    0x00000004,
    0x00786574,
    0x00070005,
    0x00000002,
    0x2e74756f,
    0x2e726176,
    0x545f5653,
    0x65677261,
    0x00000074,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000001e,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000022,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000021,
    0x00000000,
    0x00040015,
    0x00000005,
    0x00000020,
    0x00000001,
    0x0004002b,
    0x00000005,
    0x00000006,
    0x00000000,
    0x00030016,
    0x00000007,
    0x00000020,
    0x00090019,
    0x00000003,
    0x00000007,
    0x00000001,
    0x00000002,
    0x00000000,
    0x00000000,
    0x00000001,
    0x00000000,
    0x00040020,
    0x00000008,
    0x00000000,
    0x00000003,
    0x00040017,
    0x00000009,
    0x00000007,
    0x00000004,
    0x00040020,
    0x0000000a,
    0x00000003,
    0x00000009,
    0x00020013,
    0x0000000b,
    0x00030021,
    0x0000000c,
    0x0000000b,
    0x00040017,
    0x0000000d,
    0x00000005,
    0x00000002,
    0x0004003b,
    0x00000008,
    0x00000004,
    0x00000000,
    0x0004003b,
    0x0000000a,
    0x00000002,
    0x00000003,
    0x0005002c,
    0x0000000d,
    0x0000000e,
    0x00000006,
    0x00000006,
    0x00050036,
    0x0000000b,
    0x00000001,
    0x00000000,
    0x0000000c,
    0x000200f8,
    0x0000000f,
    0x0004003d,
    0x00000003,
    0x00000010,
    0x00000004,
    0x0007005f,
    0x00000009,
    0x00000011,
    0x00000010,
    0x0000000e,
    0x00000002,
    0x00000006,
    0x0003003e,
    0x00000002,
    0x00000011,
    0x000100fd,
    0x00010038,
};

const std::vector<std::uint32_t> kStencilSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x0000001b,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0006000f,
    0x00000004,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00030010,
    0x00000001,
    0x00000007,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00060005,
    0x00000003,
    0x65707974,
    0x2e64322e,
    0x67616d69,
    0x00000065,
    0x00030005,
    0x00000004,
    0x00786574,
    0x00070005,
    0x00000002,
    0x2e74756f,
    0x2e726176,
    0x545f5653,
    0x65677261,
    0x00000074,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000001e,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000022,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000021,
    0x00000000,
    0x00040015,
    0x00000005,
    0x00000020,
    0x00000001,
    0x0004002b,
    0x00000005,
    0x00000006,
    0x00000000,
    0x00030016,
    0x00000007,
    0x00000020,
    0x0004002b,
    0x00000007,
    0x00000008,
    0x00000000,
    0x0004002b,
    0x00000007,
    0x00000009,
    0x3f800000,
    0x00040015,
    0x0000000a,
    0x00000020,
    0x00000000,
    0x00090019,
    0x00000003,
    0x0000000a,
    0x00000001,
    0x00000002,
    0x00000000,
    0x00000000,
    0x00000001,
    0x00000000,
    0x00040020,
    0x0000000b,
    0x00000000,
    0x00000003,
    0x00040017,
    0x0000000c,
    0x00000007,
    0x00000004,
    0x00040020,
    0x0000000d,
    0x00000003,
    0x0000000c,
    0x00020013,
    0x0000000e,
    0x00030021,
    0x0000000f,
    0x0000000e,
    0x00040017,
    0x00000010,
    0x00000005,
    0x00000002,
    0x00040017,
    0x00000011,
    0x0000000a,
    0x00000004,
    0x0004003b,
    0x0000000b,
    0x00000004,
    0x00000000,
    0x0004003b,
    0x0000000d,
    0x00000002,
    0x00000003,
    0x0005002c,
    0x00000010,
    0x00000012,
    0x00000006,
    0x00000006,
    0x0004002b,
    0x00000007,
    0x00000013,
    0x3b808081,
    0x00050036,
    0x0000000e,
    0x00000001,
    0x00000000,
    0x0000000f,
    0x000200f8,
    0x00000014,
    0x0004003d,
    0x00000003,
    0x00000015,
    0x00000004,
    0x0007005f,
    0x00000011,
    0x00000016,
    0x00000015,
    0x00000012,
    0x00000002,
    0x00000006,
    0x00050051,
    0x0000000a,
    0x00000017,
    0x00000016,
    0x00000000,
    0x00040070,
    0x00000007,
    0x00000018,
    0x00000017,
    0x00050085,
    0x00000007,
    0x00000019,
    0x00000018,
    0x00000013,
    0x00070050,
    0x0000000c,
    0x0000001a,
    0x00000019,
    0x00000008,
    0x00000008,
    0x00000009,
    0x0003003e,
    0x00000002,
    0x0000001a,
    0x000100fd,
    0x00010038,
};

const std::vector<std::uint32_t> kBorderSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x00000018,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0006000f,
    0x00000004,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00030010,
    0x00000001,
    0x00000007,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00060005,
    0x00000003,
    0x65707974,
    0x2e64322e,
    0x67616d69,
    0x00000065,
    0x00030005,
    0x00000004,
    0x00786574,
    0x00060005,
    0x00000005,
    0x65707974,
    0x6d61732e,
    0x72656c70,
    0x00000000,
    0x00040005,
    0x00000006,
    0x706d6173,
    0x00000000,
    0x00070005,
    0x00000002,
    0x2e74756f,
    0x2e726176,
    0x545f5653,
    0x65677261,
    0x00000074,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00070005,
    0x00000007,
    0x65707974,
    0x6d61732e,
    0x64656c70,
    0x616d692e,
    0x00006567,
    0x00040047,
    0x00000002,
    0x0000001e,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000022,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000021,
    0x00000000,
    0x00040047,
    0x00000006,
    0x00000022,
    0x00000001,
    0x00040047,
    0x00000006,
    0x00000021,
    0x00000000,
    0x00030016,
    0x00000008,
    0x00000020,
    0x0004002b,
    0x00000008,
    0x00000009,
    0xbf000000,
    0x00040017,
    0x0000000a,
    0x00000008,
    0x00000002,
    0x0005002c,
    0x0000000a,
    0x0000000b,
    0x00000009,
    0x00000009,
    0x0004002b,
    0x00000008,
    0x0000000c,
    0x00000000,
    0x00090019,
    0x00000003,
    0x00000008,
    0x00000001,
    0x00000002,
    0x00000000,
    0x00000000,
    0x00000001,
    0x00000000,
    0x00040020,
    0x0000000d,
    0x00000000,
    0x00000003,
    0x0002001a,
    0x00000005,
    0x00040020,
    0x0000000e,
    0x00000000,
    0x00000005,
    0x00040017,
    0x0000000f,
    0x00000008,
    0x00000004,
    0x00040020,
    0x00000010,
    0x00000003,
    0x0000000f,
    0x00020013,
    0x00000011,
    0x00030021,
    0x00000012,
    0x00000011,
    0x0003001b,
    0x00000007,
    0x00000003,
    0x0004003b,
    0x0000000d,
    0x00000004,
    0x00000000,
    0x0004003b,
    0x0000000e,
    0x00000006,
    0x00000000,
    0x0004003b,
    0x00000010,
    0x00000002,
    0x00000003,
    0x00050036,
    0x00000011,
    0x00000001,
    0x00000000,
    0x00000012,
    0x000200f8,
    0x00000013,
    0x0004003d,
    0x00000003,
    0x00000014,
    0x00000004,
    0x0004003d,
    0x00000005,
    0x00000015,
    0x00000006,
    0x00050056,
    0x00000007,
    0x00000016,
    0x00000014,
    0x00000015,
    0x00070058,
    0x0000000f,
    0x00000017,
    0x00000016,
    0x0000000b,
    0x00000002,
    0x0000000c,
    0x0003003e,
    0x00000002,
    0x00000017,
    0x000100fd,
    0x00010038,
};

enum class Shader
{
    Vertex,
    White,
    Load,
    Stencil,
    Border
};

const char* HlslSource(Shader shader)
{
    switch (shader)
    {
        case Shader::Vertex:
            return "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }";
        case Shader::White:
            return "float4 main() : SV_Target { return float4(1.0, 1.0, 1.0, 1.0); }";
        case Shader::Load:
            return "Texture2D<float4> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return tex.Load(int3(0, 0, 0)); }";
        case Shader::Stencil:
            return "Texture2D<uint2> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return float4(float(tex.Load(int3(0, 0, 0)).g) / 255.0, 0.0, 0.0, 1.0); }";
        case Shader::Border:
            return "Texture2D<float4> tex : register(t0, space0); SamplerState samp : register(s0, space1); float4 main(float4 position : SV_Position) : SV_Target { return tex.SampleLevel(samp, float2(-0.5, -0.5), 0.0); }";
    }
    return "";
}

const std::vector<std::uint32_t>& SpirvWords(Shader shader)
{
    switch (shader)
    {
        case Shader::Vertex:
            return kVertexSpirv;
        case Shader::White:
            return kWhiteSpirv;
        case Shader::Load:
            return kLoadSpirv;
        case Shader::Stencil:
            return kStencilSpirv;
        case Shader::Border:
            return kBorderSpirv;
    }
    return kVertexSpirv;
}

struct Gpu
{
    bool                                       vulkan = false;
    std::unique_ptr<RenderInterface>           iface;
    std::unique_ptr<RenderDevice>              device;
    std::unique_ptr<RenderCommandQueue>        queue;
    std::unique_ptr<RenderCommandList>         list;
    std::unique_ptr<RenderCommandFence>        fence;
    std::vector<std::unique_ptr<RenderShader>> shaders;

    bool Open(bool useVulkan)
    {
        vulkan = useVulkan;
        if (vulkan)
        {
            if (!vkb::RuntimePresent())
                return false;
            // The fork cases opt in to the swapchain maintenance extensions; the default interface requests neither.
            VulkanInterfaceOptions options;
            options.swapChainMaintenance = true;
            iface                        = CreateVulkanInterface(options, nullptr);
        }
        else
            iface = CreateD3D12Interface();
        if (!iface)
            return false;
        device = iface->createDevice();
        if (!device)
            return false;
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        list  = queue->createCommandList();
        fence = device->createCommandFence();
        return queue && list && fence;
    }

    RenderShader* MakeShader(Shader shader)
    {
        std::vector<std::uint8_t> bytes;
        if (vulkan)
        {
            const auto& words = SpirvWords(shader);
            bytes.resize(words.size() * 4);
            std::memcpy(bytes.data(), words.data(), bytes.size());
        }
        else
        {
            const bool                       vertex = shader == Shader::Vertex;
            Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
            const auto                       source = HlslSource(shader);
            const auto                       hr     = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", vertex ? "vs_5_1" : "ps_5_1", 0, 0, &code, &errors);
            INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
            REQUIRE(SUCCEEDED(hr));
            const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            bytes.assign(data, data + code->GetBufferSize());
        }
        auto created = device->createShader(bytes.data(), bytes.size(), "main", vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL);
        REQUIRE(created);
        shaders.push_back(std::move(created));
        return shaders.back().get();
    }

    void Submit(const std::function<void(RenderCommandList&)>& record)
    {
        list->begin();
        record(*list);
        list->end();
        queue->executeCommandLists(list.get(), fence.get());
        queue->waitForCommandFence(fence.get());
    }

    // Returns the texels of a width x height texture whose rows are exactly 256 bytes (width 64 of a four-byte format).
    std::vector<std::uint8_t> Read(RenderTexture& texture, RenderFormat format, std::uint32_t width, std::uint32_t height)
    {
        auto readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(width) * height * 4));
        REQUIRE(readback);
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::COPY, RenderTextureBarrier(&texture, RenderTextureLayout::COPY_SOURCE));
                commands.copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(readback.get(), format, width, height, 1, width), RenderTextureCopyLocation::Subresource(&texture), 0, 0, 0);
                if (vulkan)
                    REQUIRE(vkb::RecordHostReadBarrier(commands, *readback));
            });
        std::vector<std::uint8_t> texels(std::size_t(width) * height * 4);
        const void*               mapped = readback->map();
        REQUIRE(mapped);
        REQUIRE(readback->invalidateMappedRange());
        std::memcpy(texels.data(), mapped, texels.size());
        readback->unmap();
        return texels;
    }

    // Fills a 64x64 four-byte-per-texel texture from a repeated value.
    void Upload(RenderTexture& texture, RenderFormat format, std::uint32_t word)
    {
        auto upload = device->createBuffer(RenderBufferDesc::UploadBuffer(64 * 64 * 4));
        REQUIRE(upload);
        auto* mapped = static_cast<std::uint32_t*>(upload->map());
        REQUIRE(mapped);
        std::fill(mapped, mapped + 64 * 64, word);
        REQUIRE(upload->flushMappedRange());
        upload->unmap();
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::COPY, RenderTextureBarrier(&texture, RenderTextureLayout::COPY_DEST));
                commands.copyTextureRegion(RenderTextureCopyLocation::Subresource(&texture), RenderTextureCopyLocation::PlacedFootprint(upload.get(), format, 64, 64, 1, 64), 0, 0, 0);
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::SHADER_READ));
            });
    }
};

void ForEachBackend(const std::function<void(Gpu&)>& body)
{
    for (const bool useVulkan : { false, true })
    {
        INFO(std::format("backend {}", useVulkan ? "Vulkan" : "D3D12"));
        if (useVulkan && !rerevved::tests::plume_probe::VulkanPresent())
        {
            std::cout << "no Vulkan loader or driver on this machine; Vulkan half skipped\n";
            continue;
        }
        Gpu gpu;
        REQUIRE(gpu.Open(useVulkan));
        body(gpu);
    }
}

struct Pipeline
{
    std::unique_ptr<RenderPipelineLayout> layout;
    std::unique_ptr<RenderPipeline>       pipeline;
    std::vector<RenderDescriptorRange>    ranges;
};

// A full-screen triangle pipeline into one R8G8B8A8_UNORM target. Sets are the descriptor sets of the layout.
Pipeline MakePipeline(Gpu& gpu, Shader pixel, const std::vector<std::vector<RenderDescriptorRange>>& sets, const std::function<void(RenderGraphicsPipelineDesc&)>& tweak = nullptr)
{
    Pipeline                             made;
    std::vector<RenderDescriptorSetDesc> setDescs;
    for (const auto& ranges : sets)
        setDescs.emplace_back(ranges.data(), std::uint32_t(ranges.size()));
    RenderPipelineLayoutDesc layoutDesc;
    layoutDesc.descriptorSetDescs      = setDescs.data();
    layoutDesc.descriptorSetDescsCount = std::uint32_t(setDescs.size());
    made.layout                        = gpu.device->createPipelineLayout(layoutDesc);
    REQUIRE(made.layout);
    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout        = made.layout.get();
    desc.vertexShader          = gpu.MakeShader(Shader::Vertex);
    desc.pixelShader           = gpu.MakeShader(pixel);
    desc.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
    desc.renderTargetBlend[0]  = RenderBlendDesc::Copy();
    desc.renderTargetCount     = 1;
    if (tweak)
        tweak(desc);
    made.pipeline = gpu.device->createGraphicsPipeline(desc);
    REQUIRE(made.pipeline);
    if (gpu.vulkan)
        REQUIRE(vkb::PipelineValid(made.pipeline.get()));
    return made;
}

void BindAndDraw(RenderCommandList& commands, const Pipeline& pipeline, std::uint32_t size, const std::vector<RenderDescriptorSet*>& sets = {})
{
    commands.setGraphicsPipelineLayout(pipeline.layout.get());
    commands.setPipeline(pipeline.pipeline.get());
    for (std::uint32_t index = 0; index < sets.size(); ++index)
        commands.setGraphicsDescriptorSet(sets[index], index);
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(size), float(size)));
    commands.setScissors(RenderRect(0, 0, int32_t(size), int32_t(size)));
    commands.drawInstanced(3, 1, 0, 0);
}

std::unique_ptr<RenderTexture> ColorTarget(Gpu& gpu, RenderMultisampling multisampling = RenderMultisampling())
{
    auto texture = gpu.device->createTexture(RenderTextureDesc::ColorTarget(64, 64, RenderFormat::R8G8B8A8_UNORM, multisampling));
    REQUIRE(texture);
    if (gpu.vulkan)
        REQUIRE(vkb::NativeValid(texture.get()));
    return texture;
}

bool Near(int a, int b, int tolerance = 1)
{
    return std::abs(a - b) <= tolerance;
}

} // namespace

TEST_CASE("plume_fork_feature_names", "[.][renderer-research][native-recording][timeout-300]")
{
    // A device with nothing reports the first missing feature by name; real devices report the fork's features.
    RenderDeviceCapabilities nothing;
    const std::array         all = { RenderFeature::SAMPLE_MASK, RenderFeature::DYNAMIC_BLEND_CONSTANTS, RenderFeature::DYNAMIC_STENCIL_REFERENCE, RenderFeature::DEPTH24_STENCIL8, RenderFeature::SAMPLER_BORDER_COLOR, RenderFeature::CASTABLE_FORMATS, RenderFeature::STENCIL_VIEW, RenderFeature::MAPPED_RANGE_FLUSH, RenderFeature::CHECKED_SWAP_CHAIN_RESIZE, RenderFeature::DEVICE_LOST_REPORTING, RenderFeature::VALIDATION_LAYER_SWITCH };
    for (const auto feature : all)
    {
        CHECK_FALSE(RenderFeatureSupported(nothing, feature));
        CHECK(std::string(RenderFeatureName(feature)) != "unknown feature");
    }
    // Each feature reads exactly its own capability: only that field set makes only that feature supported, and the names
    // are all different.
    const std::array<std::pair<RenderFeature, bool RenderDeviceCapabilities::*>, 11> fields = { {
        { RenderFeature::SAMPLE_MASK, &RenderDeviceCapabilities::sampleMaskSupported },
        { RenderFeature::DYNAMIC_BLEND_CONSTANTS, &RenderDeviceCapabilities::dynamicBlendConstants },
        { RenderFeature::DYNAMIC_STENCIL_REFERENCE, &RenderDeviceCapabilities::dynamicStencilReference },
        { RenderFeature::DEPTH24_STENCIL8, &RenderDeviceCapabilities::depth24Stencil8 },
        { RenderFeature::SAMPLER_BORDER_COLOR, &RenderDeviceCapabilities::samplerBorderColor },
        { RenderFeature::CASTABLE_FORMATS, &RenderDeviceCapabilities::castableFormats },
        { RenderFeature::STENCIL_VIEW, &RenderDeviceCapabilities::stencilView },
        { RenderFeature::MAPPED_RANGE_FLUSH, &RenderDeviceCapabilities::mappedRangeFlush },
        { RenderFeature::CHECKED_SWAP_CHAIN_RESIZE, &RenderDeviceCapabilities::checkedSwapChainResize },
        { RenderFeature::DEVICE_LOST_REPORTING, &RenderDeviceCapabilities::deviceLostReporting },
        { RenderFeature::VALIDATION_LAYER_SWITCH, &RenderDeviceCapabilities::validationLayerSwitch },
    } };
    std::set<std::string>                                                            names;
    for (const auto& [feature, field] : fields)
    {
        RenderDeviceCapabilities only;
        only.*field = true;
        for (const auto other : all)
            CHECK(RenderFeatureSupported(only, other) == (other == feature));
        CHECK(RenderFirstMissingFeature(only, &feature, 1) == nullptr);
        names.insert(RenderFeatureName(feature));
    }
    CHECK(names.size() == all.size());
    REQUIRE(RenderFirstMissingFeature(nothing, all.data(), all.size()) != nullptr);
    CHECK(std::string(RenderFirstMissingFeature(nothing, all.data(), all.size())) == "sample mask");
    CHECK(RenderFirstMissingFeature(nothing, nullptr, 0) == nullptr);

    ForEachBackend(
        [&](Gpu& gpu)
        {
            const auto& capabilities = gpu.device->getCapabilities();
            for (const auto feature : all)
                std::cout << std::format("{} {}: {}\n", gpu.vulkan ? "Vulkan" : "D3D12", RenderFeatureName(feature), RenderFeatureSupported(capabilities, feature));
            const std::array expected = { RenderFeature::SAMPLE_MASK, RenderFeature::DYNAMIC_BLEND_CONSTANTS, RenderFeature::DYNAMIC_STENCIL_REFERENCE, RenderFeature::SAMPLER_BORDER_COLOR, RenderFeature::MAPPED_RANGE_FLUSH, RenderFeature::CHECKED_SWAP_CHAIN_RESIZE, RenderFeature::DEVICE_LOST_REPORTING };
            const char*      missing  = RenderFirstMissingFeature(capabilities, expected.data(), expected.size());
            // Vulkan stencil sampling is optional (it depends on the depth-stencil format's features); D3D12 always has it.
            if (!gpu.vulkan)
                CHECK(RenderFeatureSupported(capabilities, RenderFeature::STENCIL_VIEW));
            INFO(std::string(missing ? missing : "none"));
            CHECK(missing == nullptr);
            CHECK(RenderFeatureSupported(capabilities, RenderFeature::VALIDATION_LAYER_SWITCH) == gpu.vulkan);
        });
}

TEST_CASE("plume_fork_sample_mask", "[.][renderer-research][native-recording][timeout-300]")
{
    // A white full-screen triangle into a cleared 4x target, resolved: each mask bit that is set covers one of four samples.
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().sampleMaskSupported);
            const RenderMultisampling multisampling(RenderSampleCount::COUNT_4);
            struct Case
            {
                std::uint32_t mask;
                int           expected;
            };
            for (const Case test : { Case{ UINT32_MAX, 255 }, Case{ 0x5, 128 }, Case{ 0x1, 64 }, Case{ 0x0, 0 } })
            {
                INFO(std::format("mask 0x{:x}", test.mask));
                auto                 pipeline     = MakePipeline(gpu, Shader::White, {}, [&](RenderGraphicsPipelineDesc& desc)
                                                                 {
                                                 desc.multisampling = multisampling;
                                                 desc.sampleMask    = test.mask;
                                                                 });
                auto                 multisampled = ColorTarget(gpu, multisampling);
                auto                 resolved     = ColorTarget(gpu);
                const RenderTexture* targets[1]   = { multisampled.get() };
                auto                 framebuffer  = gpu.device->createFramebuffer(RenderFramebufferDesc(targets, 1));
                REQUIRE(framebuffer);
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(multisampled.get(), RenderTextureLayout::COLOR_WRITE));
                        commands.setFramebuffer(framebuffer.get());
                        commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
                        BindAndDraw(commands, pipeline, 64);
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(multisampled.get(), RenderTextureLayout::RESOLVE_SOURCE));
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(resolved.get(), RenderTextureLayout::RESOLVE_DEST));
                        commands.resolveTexture(resolved.get(), multisampled.get());
                    });
                const auto texels = gpu.Read(*resolved, RenderFormat::R8G8B8A8_UNORM, 64, 64);
                const auto offset = (10 * 64 + 10) * 4;
                std::cout << std::format("{} mask 0x{:x}: red {}\n", gpu.vulkan ? "Vulkan" : "D3D12", test.mask, texels[offset]);
                CHECK(Near(texels[offset], test.expected));
            }
        });
}

TEST_CASE("plume_fork_blend_constants", "[.][renderer-research][native-recording][timeout-300]")
{
    // Blend factor is the destination value: white times the constants. A list that never sets them gets (1, 1, 1, 1).
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().dynamicBlendConstants);
            auto                 pipeline    = MakePipeline(gpu, Shader::White, {}, [](RenderGraphicsPipelineDesc& desc)
                                                            {
                                             desc.dynamicBlendConstantsEnabled = true;
                                             auto& blend                       = desc.renderTargetBlend[0];
                                             blend.blendEnabled                = true;
                                             blend.srcBlend                    = RenderBlend::BLEND_FACTOR;
                                             blend.dstBlend                    = RenderBlend::ZERO;
                                             blend.srcBlendAlpha               = RenderBlend::BLEND_FACTOR;
                                             blend.dstBlendAlpha               = RenderBlend::ZERO;
                                                            });
            auto                 target      = ColorTarget(gpu);
            const RenderTexture* targets[1]  = { target.get() };
            auto                 framebuffer = gpu.device->createFramebuffer(RenderFramebufferDesc(targets, 1));
            REQUIRE(framebuffer);
            const auto draw = [&](bool setConstants, float r, float g, float b, float a)
            {
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                        commands.setFramebuffer(framebuffer.get());
                        commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
                        const float constants[4] = { r, g, b, a };
                        if (setConstants)
                            commands.setBlendConstants(constants);
                        BindAndDraw(commands, pipeline, 64);
                    });
                return gpu.Read(*target, RenderFormat::R8G8B8A8_UNORM, 64, 64);
            };
            const auto set = draw(true, 0.5f, 0.25f, 1.0f, 0.0f);
            const auto at  = (10 * 64 + 10) * 4;
            std::cout << std::format("{} constants: {} {} {} {}\n", gpu.vulkan ? "Vulkan" : "D3D12", set[at], set[at + 1], set[at + 2], set[at + 3]);
            CHECK(Near(set[at], 128));
            CHECK(Near(set[at + 1], 64));
            CHECK(Near(set[at + 2], 255));
            CHECK(Near(set[at + 3], 0));
            const auto unset = draw(false, 0.0f, 0.0f, 0.0f, 0.0f);
            CHECK(Near(unset[at], 255));
            CHECK(Near(unset[at + 1], 255));
            CHECK(Near(unset[at + 2], 255));
            CHECK(Near(unset[at + 3], 255));

            // A pipeline that did not declare dynamic constants is unaffected by setBlendConstants on both APIs, also after a
            // flagged pipeline drew with other constants in the same list.
            auto       plain     = MakePipeline(gpu, Shader::White, {}, [](RenderGraphicsPipelineDesc& desc)
                                                {
                                          auto& blend         = desc.renderTargetBlend[0];
                                          blend.blendEnabled  = true;
                                          blend.srcBlend      = RenderBlend::BLEND_FACTOR;
                                          blend.dstBlend      = RenderBlend::ZERO;
                                          blend.srcBlendAlpha = RenderBlend::BLEND_FACTOR;
                                          blend.dstBlendAlpha = RenderBlend::ZERO;
                                                });
            const auto drawPlain = [&](bool afterFlagged)
            {
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                        commands.setFramebuffer(framebuffer.get());
                        commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
                        const float constants[4] = { 0.5f, 0.25f, 1.0f, 0.0f };
                        if (afterFlagged)
                        {
                            commands.setBlendConstants(constants);
                            BindAndDraw(commands, pipeline, 64);
                            commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
                            commands.setBlendConstants(constants);
                        }
                        BindAndDraw(commands, plain, 64);
                    });
                return gpu.Read(*target, RenderFormat::R8G8B8A8_UNORM, 64, 64);
            };
            const auto baseline = drawPlain(false);
            const auto after    = drawPlain(true);
            for (int channel = 0; channel < 4; ++channel)
                CHECK(Near(after[at + channel], baseline[at + channel]));
        });
}

TEST_CASE("plume_fork_border_color", "[.][renderer-research][native-recording][timeout-300]")
{
    // Sampling outside a red texture with BORDER addressing returns each fixed border color.
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().samplerBorderColor);
            auto texture = gpu.device->createTexture(RenderTextureDesc::Texture2D(64, 64, 1, RenderFormat::R8G8B8A8_UNORM));
            REQUIRE(texture);
            gpu.Upload(*texture, RenderFormat::R8G8B8A8_UNORM, 0xFF0000FFu);
            const std::vector<std::vector<RenderDescriptorRange>> sets       = { { RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1) }, { RenderDescriptorRange(RenderDescriptorRangeType::SAMPLER, 0, 1) } };
            auto                                                  pipeline   = MakePipeline(gpu, Shader::Border, sets);
            auto                                                  textureSet = gpu.device->createDescriptorSet(RenderDescriptorSetDesc(sets[0].data(), 1));
            auto                                                  samplerSet = gpu.device->createDescriptorSet(RenderDescriptorSetDesc(sets[1].data(), 1));
            REQUIRE(textureSet);
            REQUIRE(samplerSet);
            textureSet->setTexture(0, texture.get(), RenderTextureLayout::SHADER_READ);
            auto                 target      = ColorTarget(gpu);
            const RenderTexture* targets[1]  = { target.get() };
            auto                 framebuffer = gpu.device->createFramebuffer(RenderFramebufferDesc(targets, 1));
            struct Case
            {
                RenderBorderColor  color;
                std::array<int, 4> expected;
            };
            for (const Case test : { Case{ RenderBorderColor::TRANSPARENT_BLACK, { 0, 0, 0, 0 } }, Case{ RenderBorderColor::OPAQUE_BLACK, { 0, 0, 0, 255 } }, Case{ RenderBorderColor::OPAQUE_WHITE, { 255, 255, 255, 255 } } })
            {
                RenderSamplerDesc samplerDesc;
                samplerDesc.addressU    = RenderTextureAddressMode::BORDER;
                samplerDesc.addressV    = RenderTextureAddressMode::BORDER;
                samplerDesc.addressW    = RenderTextureAddressMode::BORDER;
                samplerDesc.borderColor = test.color;
                auto sampler            = gpu.device->createSampler(samplerDesc);
                REQUIRE(sampler);
                samplerSet->setSampler(0, sampler.get());
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                        commands.setFramebuffer(framebuffer.get());
                        commands.clearColor(0, RenderColor(0.5f, 0.5f, 0.5f, 0.5f));
                        BindAndDraw(commands, pipeline, 64, { textureSet.get(), samplerSet.get() });
                    });
                const auto texels = gpu.Read(*target, RenderFormat::R8G8B8A8_UNORM, 64, 64);
                const auto at     = (10 * 64 + 10) * 4;
                std::cout << std::format("{} border {}: {} {} {} {}\n", gpu.vulkan ? "Vulkan" : "D3D12", int(test.color), texels[at], texels[at + 1], texels[at + 2], texels[at + 3]);
                for (int channel = 0; channel < 4; ++channel)
                    CHECK(Near(texels[at + channel], test.expected[channel]));
            }
        });
}

TEST_CASE("plume_fork_castable_formats", "[.][renderer-research][native-recording][timeout-300]")
{
    // An R32_UINT texture created castable is sampled through an RGBA8 view and the bytes come out in order.
    ForEachBackend(
        [](Gpu& gpu)
        {
            const RenderFormat castable[1] = { RenderFormat::R8G8B8A8_UNORM };
            if (!gpu.device->getCapabilities().castableFormats)
            {
                // Vulkan 1.1 devices, portability devices without view reinterpretation and old SDK headers land here: the
                // texture is refused with a message and has no native handle.
                std::cout << std::format("{} castable formats absent; checking the refusal\n", gpu.vulkan ? "Vulkan" : "D3D12");
                auto refusedDesc                 = RenderTextureDesc::Texture2D(64, 64, 1, RenderFormat::R32_UINT);
                refusedDesc.castableFormats      = castable;
                refusedDesc.castableFormatsCount = 1;
                auto refused                     = gpu.device->createTexture(refusedDesc);
                if (refused)
                {
                    const bool native = gpu.vulkan ? vkb::NativeValid(refused.get()) : (static_cast<D3D12Texture&>(*refused).d3d != nullptr);
                    CHECK_FALSE(native);
                }
                return;
            }
            auto desc                 = RenderTextureDesc::Texture2D(64, 64, 1, RenderFormat::R32_UINT);
            desc.castableFormats      = castable;
            desc.castableFormatsCount = 1;
            auto texture              = gpu.device->createTexture(desc);
            REQUIRE(texture);
            if (gpu.vulkan)
                REQUIRE(vkb::NativeValid(texture.get()));
            gpu.Upload(*texture, RenderFormat::R32_UINT, 0xFF804020u);
            auto view = texture->createTextureView(RenderTextureViewDesc::Texture2D(RenderFormat::R8G8B8A8_UNORM));
            REQUIRE(view);
            if (gpu.vulkan)
                REQUIRE(vkb::NativeValid(view.get()));
            const std::vector<std::vector<RenderDescriptorRange>> sets     = { { RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1) } };
            auto                                                  pipeline = MakePipeline(gpu, Shader::Load, sets);
            auto                                                  set      = gpu.device->createDescriptorSet(RenderDescriptorSetDesc(sets[0].data(), 1));
            REQUIRE(set);
            set->setTexture(0, texture.get(), RenderTextureLayout::SHADER_READ, view.get());
            auto                 target      = ColorTarget(gpu);
            const RenderTexture* targets[1]  = { target.get() };
            auto                 framebuffer = gpu.device->createFramebuffer(RenderFramebufferDesc(targets, 1));
            gpu.Submit(
                [&](RenderCommandList& commands)
                {
                    commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                    commands.setFramebuffer(framebuffer.get());
                    BindAndDraw(commands, pipeline, 64, { set.get() });
                });
            const auto texels = gpu.Read(*target, RenderFormat::R8G8B8A8_UNORM, 64, 64);
            const auto at     = (10 * 64 + 10) * 4;
            std::cout << std::format("{} cast: {:02x} {:02x} {:02x} {:02x}\n", gpu.vulkan ? "Vulkan" : "D3D12", texels[at], texels[at + 1], texels[at + 2], texels[at + 3]);
            CHECK(texels[at] == 0x20);
            CHECK(texels[at + 1] == 0x40);
            CHECK(texels[at + 2] == 0x80);
            CHECK(texels[at + 3] == 0xFF);

            // A storage-capable texture still gets a view in a format that is sampled only.
            auto               storageDesc   = RenderTextureDesc::Texture2D(64, 64, 1, RenderFormat::R32_UINT, RenderTextureFlag::STORAGE);
            const RenderFormat bgra[1]       = { RenderFormat::B8G8R8A8_UNORM };
            storageDesc.castableFormats      = bgra;
            storageDesc.castableFormatsCount = 1;
            auto storage                     = gpu.device->createTexture(storageDesc);
            REQUIRE(storage);
            auto storageView = storage->createTextureView(RenderTextureViewDesc::Texture2D(RenderFormat::B8G8R8A8_UNORM));
            REQUIRE(storageView);
            if (gpu.vulkan)
            {
                CHECK(vkb::NativeValid(storage.get()));
                CHECK(vkb::NativeValid(storageView.get()));

                // Depth formats are compatible only with themselves: refused by name, no native handle.
                auto               depthDesc    = RenderTextureDesc::Texture2D(64, 64, 1, RenderFormat::D32_FLOAT, RenderTextureFlag::DEPTH_TARGET);
                const RenderFormat depthCast[1] = { RenderFormat::R32_FLOAT };
                depthDesc.castableFormats       = depthCast;
                depthDesc.castableFormatsCount  = 1;
                auto depth                      = gpu.device->createTexture(depthDesc);
                if (depth)
                    CHECK_FALSE(vkb::NativeValid(depth.get()));
            }
        });
}

TEST_CASE("plume_fork_stencil_view", "[.][renderer-research][native-recording][timeout-300]")
{
    // The stencil plane of a depth-stencil texture cleared to 42 is read by a pixel shader through a stencil view.
    ForEachBackend(
        [](Gpu& gpu)
        {
            if (!gpu.device->getCapabilities().stencilView)
            {
                // Callers check the capability first; there is nothing to sample on a device without it.
                std::cout << std::format("{} stencil view absent; skipped\n", gpu.vulkan ? "Vulkan" : "D3D12");
                CHECK(gpu.vulkan);
                return;
            }
            for (const auto format : { RenderFormat::D24_UNORM_S8_UINT, RenderFormat::D32_FLOAT_S8_UINT })
            {
                INFO(std::format("format {}", int(format)));
                const auto clear   = RenderClearValue::Depth(RenderDepth(1.0f), format);
                auto       texture = gpu.device->createTexture(RenderTextureDesc::DepthTarget(64, 64, format, RenderMultisampling(), &clear));
                REQUIRE(texture);
                if (gpu.vulkan)
                    REQUIRE(vkb::NativeValid(texture.get()));
                auto framebuffer = gpu.device->createFramebuffer(RenderFramebufferDesc(nullptr, 0, texture.get()));
                REQUIRE(framebuffer);
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(texture.get(), RenderTextureLayout::DEPTH_WRITE));
                        commands.setFramebuffer(framebuffer.get());
                        commands.clearDepthStencil(true, true, 1.0f, 42);
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(texture.get(), RenderTextureLayout::SHADER_READ));
                    });
                RenderTextureViewDesc viewDesc = RenderTextureViewDesc::Texture2D(format);
                viewDesc.stencilPlane          = true;
                auto view                      = texture->createTextureView(viewDesc);
                REQUIRE(view);
                if (gpu.vulkan)
                    REQUIRE(vkb::NativeValid(view.get()));
                const std::vector<std::vector<RenderDescriptorRange>> sets     = { { RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1) } };
                auto                                                  pipeline = MakePipeline(gpu, Shader::Stencil, sets, [&](RenderGraphicsPipelineDesc& desc)
                                                                                              {
                                                 desc.depthTargetFormat = format;
                                                                                              });
                auto                                                  set      = gpu.device->createDescriptorSet(RenderDescriptorSetDesc(sets[0].data(), 1));
                REQUIRE(set);
                set->setTexture(0, texture.get(), RenderTextureLayout::DEPTH_READ, view.get());
                auto                 target     = ColorTarget(gpu);
                const RenderTexture* targets[1] = { target.get() };
                // The depth-stencil texture stays bound read-only, both planes, while its stencil view is sampled.
                RenderFramebufferDesc readOnlyDesc(targets, 1, texture.get(), true);
                readOnlyDesc.depthAttachmentStencilReadOnly = true;
                auto colorBuffer                            = gpu.device->createFramebuffer(readOnlyDesc);
                REQUIRE(colorBuffer);
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(texture.get(), RenderTextureLayout::DEPTH_READ));
                        commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                        commands.setFramebuffer(colorBuffer.get());
                        BindAndDraw(commands, pipeline, 64, { set.get() });
                    });
                const auto texels = gpu.Read(*target, RenderFormat::R8G8B8A8_UNORM, 64, 64);
                const auto at     = (10 * 64 + 10) * 4;
                std::cout << std::format("{} stencil format {}: {}\n", gpu.vulkan ? "Vulkan" : "D3D12", int(format), texels[at]);
                CHECK(Near(texels[at], 42));
            }
        });
}

TEST_CASE("plume_fork_mapped_flush", "[.][renderer-research][native-recording][timeout-300]")
{
    // A flushed upload copied into a readback buffer is read back after an invalidate; both calls succeed on every backend.
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().mappedRangeFlush);
            constexpr std::uint64_t size   = 4096;
            auto                    upload = gpu.device->createBuffer(RenderBufferDesc::UploadBuffer(size));
            auto                    read   = gpu.device->createBuffer(RenderBufferDesc::ReadbackBuffer(size));
            REQUIRE(upload);
            REQUIRE(read);
            auto* bytes = static_cast<std::uint8_t*>(upload->map());
            REQUIRE(bytes);
            for (std::uint64_t index = 0; index < size; ++index)
                bytes[index] = std::uint8_t(index * 7 + 3);
            CHECK(upload->flushMappedRange(0, size));
            const auto copyToRead = [&]()
            {
                gpu.Submit(
                    [&](RenderCommandList& commands)
                    {
                        commands.copyBufferRegion(RenderBufferReference(read.get()), RenderBufferReference(upload.get()), size);
                        if (gpu.vulkan)
                            REQUIRE(vkb::RecordHostReadBarrier(commands, *read));
                    });
            };
            copyToRead();
            const auto* mapped = static_cast<const std::uint8_t*>(read->map());
            REQUIRE(mapped);
            CHECK(read->invalidateMappedRange(0, size));
            bool same = true;
            for (std::uint64_t index = 0; index < size; ++index)
                same = same && mapped[index] == std::uint8_t(index * 7 + 3);
            CHECK(same);

            // Rewrite only [256, 768) after the full flush and flush just that range. On non-coherent memory the new bytes
            // reach the device only if the partial flush works; likewise only that range of the readback is invalidated
            // before it is compared. On coherent memory neither call has an effect to detect.
            for (std::uint64_t index = 256; index < 768; ++index)
                bytes[index] = std::uint8_t(index * 5 + 11);
            CHECK(upload->flushMappedRange(256, 512));
            copyToRead();
            CHECK(read->invalidateMappedRange(256, 512));
            bool partial = true;
            for (std::uint64_t index = 256; index < 768; ++index)
                partial = partial && mapped[index] == std::uint8_t(index * 5 + 11);
            CHECK(partial);
            CHECK(read->invalidateMappedRange());
            bool rest = true;
            for (std::uint64_t index = 0; index < size; ++index)
                if (index < 256 || index >= 768)
                    rest = rest && mapped[index] == std::uint8_t(index * 7 + 3);
            CHECK(rest);
            read->unmap();
            upload->unmap();
            if (gpu.vulkan)
                std::cout << "Vulkan readback memory: " << vkb::DescribeBufferMemory(*read) << "\n";
        });
}

TEST_CASE("plume_fork_swapchain_resize", "[.][renderer-research][native-recording][timeout-300]")
{
    // resizeChecked builds the swap chain, follows the window, reports ZERO_AREA without touching it and recovers; the
    // legacy resize reports the same. The window is never shown.
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().checkedSwapChainResize);
            HWND window = CreateWindowExW(0, L"STATIC", L"plume_fork", WS_POPUP, 0, 0, 320, 200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            REQUIRE(window);
            auto chain = gpu.queue->createSwapChain(RenderSwapChainDesc(window, RenderFormat::B8G8R8A8_UNORM, 2));
            REQUIRE(chain);
            const auto resizeChecked = [&]()
            {
                return gpu.vulkan ? static_cast<VulkanSwapChain&>(*chain).resizeChecked() : static_cast<D3D12SwapChain&>(*chain).resizeChecked();
            };
            const auto isValid = [&]()
            {
                return gpu.vulkan ? static_cast<VulkanSwapChain&>(*chain).isValid() : static_cast<D3D12SwapChain&>(*chain).isValid();
            };
            auto first = resizeChecked();
            REQUIRE(first.status == RenderResizeStatus::RESIZED);
            CHECK(chain->getWidth() == 320);
            CHECK(chain->getHeight() == 200);
            CHECK(isValid());
            CHECK_FALSE(chain->needsResize());
            SetWindowPos(window, nullptr, 0, 0, 400, 240, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            CHECK(chain->needsResize());
            if (gpu.vulkan)
                static_cast<VulkanSwapChain&>(*chain).currentPresentId = 5;
            auto second = resizeChecked();
            REQUIRE(second.status == RenderResizeStatus::RESIZED);
            if (gpu.vulkan)
                CHECK(static_cast<VulkanSwapChain&>(*chain).currentPresentId == 0);
            CHECK(chain->getWidth() == 400);
            CHECK(chain->getHeight() == 240);
            CHECK(chain->getTextureCount() >= 2);
            SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            RECT rect = {};
            GetClientRect(window, &rect);
            REQUIRE(rect.right == rect.left);
            auto zero = resizeChecked();
            CHECK(zero.status == RenderResizeStatus::ZERO_AREA);
            CHECK(chain->getWidth() == 400);
            CHECK(chain->getHeight() == 240);
            CHECK(isValid());
            SetWindowPos(window, nullptr, 0, 0, 256, 128, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            CHECK(chain->resize());
            CHECK(chain->getWidth() == 256);
            CHECK(chain->getHeight() == 128);
            SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            CHECK_FALSE(chain->resize());
            CHECK(chain->getWidth() == 0);
            if (gpu.vulkan)
            {
                // A window with a zero width and a height keeps that size, as before the checked variant existed.
                SetWindowPos(window, nullptr, 0, 0, 0, 128, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                GetClientRect(window, &rect);
                if (rect.right == rect.left && rect.bottom > rect.top)
                {
                    CHECK_FALSE(chain->resize());
                    CHECK(chain->getWidth() == 0);
                    CHECK(chain->getHeight() == std::uint32_t(rect.bottom - rect.top));
                    CHECK_FALSE(chain->needsResize());
                }
            }
            // The failure paths (surface query, swap chain creation, images, views) need a driver that fails on demand and
            // are not reachable here without fault injection.
            chain.reset();
            DestroyWindow(window);
        });
}

TEST_CASE("plume_fork_validation_switch", "[.][renderer-research][native-recording][timeout-300]")
{
    // Validation is off unless asked for at run time; asking for it without the layer installed is refused with a message.
    if (!vkb::RuntimePresent())
    {
        INFO("no Vulkan runtime");
        CHECK(true);
        return;
    }
    // Creating an interface loads the Vulkan entry points that the layer query below needs, also when this case runs alone.
    auto plainDevice = vkb::CreateInterface();
    REQUIRE(plainDevice);
    const bool  installed = vkb::ValidationLayerPresent();
    std::string refusal   = "unset";
    {
        auto plain = plume::CreateVulkanInterface(VulkanInterfaceOptions{}, &refusal);
        REQUIRE(plain);
        CHECK(refusal.empty());
        CHECK_FALSE(static_cast<VulkanInterface&>(*plain).validationLayerEnabled);
    }
    refusal = "unset";
    VulkanInterfaceOptions options;
    options.validationLayer = true;
    auto validated          = plume::CreateVulkanInterface(options, &refusal);
    std::cout << std::format("validation layer installed: {}; interface {}; refusal: '{}'\n", installed, validated != nullptr, refusal);
    if (installed)
    {
        REQUIRE(validated);
        CHECK(static_cast<VulkanInterface&>(*validated).validationLayerEnabled);
        CHECK(refusal.empty());
    }
    else
    {
        CHECK(validated == nullptr);
        CHECK(refusal.find("validation") != std::string::npos);
    }
}

TEST_CASE("plume_fork_device_lost", "[.][renderer-research][native-recording][timeout-300]")
{
    // A healthy device reports no loss through the backend query, also after real submits, waits and readbacks. The Vulkan
    // query turns sticky once a call has returned VK_ERROR_DEVICE_LOST. A real loss cannot be provoked without fault
    // injection, so the production call sites that record it are not exercised: the result is fed to noteResult directly.
    ForEachBackend(
        [](Gpu& gpu)
        {
            REQUIRE(gpu.device->getCapabilities().deviceLostReporting);
            if (!gpu.vulkan)
            {
                CHECK(SUCCEEDED(static_cast<D3D12Device&>(*gpu.device).d3d->GetDeviceRemovedReason()));
                return;
            }
            auto& device = static_cast<VulkanDevice&>(*gpu.device);
            CHECK(device.getDeviceLostReason() == VK_SUCCESS);
            auto texture = gpu.device->createTexture(RenderTextureDesc::ColorTarget(64, 64, RenderFormat::R8G8B8A8_UNORM));
            REQUIRE(texture);
            gpu.Read(*texture, RenderFormat::R8G8B8A8_UNORM, 64, 64);
            CHECK(device.getDeviceLostReason() == VK_SUCCESS);
            device.noteResult(VK_ERROR_OUT_OF_HOST_MEMORY);
            CHECK(device.getDeviceLostReason() == VK_SUCCESS);
            device.noteResult(VK_ERROR_DEVICE_LOST);
            CHECK(device.getDeviceLostReason() == VK_ERROR_DEVICE_LOST);
        });
}

namespace
{

// A top-level window of a system class that is never shown.
struct ScratchWindow
{
    HWND handle = nullptr;

    ScratchWindow()
    {
        handle = CreateWindowExW(0, L"STATIC", L"plume fork test", WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }

    ~ScratchWindow()
    {
        if (handle)
            DestroyWindow(handle);
    }

    void Resize(int width, int height)
    {
        SetWindowPos(handle, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
};

// Submits an empty batch that waits on the semaphores, which consumes their acquire signals, and waits for it.
bool ConsumeSemaphores(Gpu& gpu, RenderCommandSemaphore** waits, std::uint32_t count)
{
    gpu.list->begin();
    gpu.list->end();
    const RenderCommandList* lists[]   = { gpu.list.get() };
    const auto               submitted = gpu.queue->executeCommandListsChecked(lists, 1, waits, count, nullptr, 0, gpu.fence.get());
    return submitted.status == RenderSubmitStatus::SUBMITTED && gpu.queue->waitForCommandFence(gpu.fence.get(), 5000000000ULL).status == RenderWaitStatus::SIGNALED;
}

// Acquires an image, moves it to the present layout in one batch that waits on the acquire and signals the release semaphore,
// and presents it.
bool AcquireAndPresent(Gpu& gpu, RenderSwapChain& chain, RenderCommandSemaphore* acquire, RenderCommandSemaphore* release)
{
    std::uint32_t index    = ~0U;
    const auto    acquired = chain.acquireTextureChecked(acquire, &index, 1000000000ULL);
    if ((acquired.status != RenderAcquireStatus::ACQUIRED && acquired.status != RenderAcquireStatus::SUBOPTIMAL) || index >= chain.getTextureCount())
        return false;
    gpu.list->begin();
    gpu.list->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(chain.getTexture(index), RenderTextureLayout::COLOR_WRITE));
    gpu.list->barriers(RenderBarrierStage::NONE, RenderTextureBarrier(chain.getTexture(index), RenderTextureLayout::PRESENT));
    gpu.list->end();
    const RenderCommandList* lists[]   = { gpu.list.get() };
    RenderCommandSemaphore*  waits[]   = { acquire };
    RenderCommandSemaphore*  signals[] = { release };
    const auto               submitted = gpu.queue->executeCommandListsChecked(lists, 1, waits, 1, signals, 1, gpu.fence.get());
    if (submitted.status != RenderSubmitStatus::SUBMITTED || gpu.queue->waitForCommandFence(gpu.fence.get(), 5000000000ULL).status != RenderWaitStatus::SIGNALED)
        return false;
    RenderCommandSemaphore* presentWaits[] = { release };
    const auto              presented      = chain.presentChecked(index, presentWaits, 1);
    return presented.status == RenderPresentStatus::PRESENTED || presented.status == RenderPresentStatus::OUT_OF_DATE_OR_SUBOPTIMAL;
}

} // namespace

TEST_CASE("plume_fork_checked_acquire", "[.][renderer-research][native-recording][timeout-300]")
{
    // The default body (D3D12) reports ACQUIRED. Vulkan reports the distinct outcomes: an image while some are free, and
    // TIMEOUT once every image is held and the timeout is short. OUT_OF_DATE, DEVICE_LOST and FAILED need a window or device
    // that fails on demand, which this case cannot provoke without fault injection; their mapping is a switch over the
    // VkResult and is not exercised. The queue idle wait is also checked.
    ForEachBackend(
        [](Gpu& gpu)
        {
            ScratchWindow window;
            REQUIRE(window.handle != nullptr);
            std::vector<std::unique_ptr<RenderCommandSemaphore>> semaphores;
            for (int index = 0; index < 8; ++index)
            {
                semaphores.push_back(gpu.device->createCommandSemaphore());
                REQUIRE(semaphores.back());
                CHECK(semaphores.back()->isValid());
            }
            auto chain = gpu.queue->createSwapChain(RenderSwapChainDesc(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0));
            REQUIRE(chain);
            if (!gpu.vulkan)
            {
                std::uint32_t index    = ~0U;
                const auto    acquired = chain->acquireTextureChecked(semaphores[0].get(), &index, 0);
                CHECK(acquired.status == RenderAcquireStatus::ACQUIRED);
                CHECK(index < chain->getTextureCount());
                return;
            }
            auto& vulkanChain = static_cast<VulkanSwapChain&>(*chain);
            REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
            // Every acquire is consumed by a batch that waits on its semaphore before the semaphore is reused or destroyed. A
            // conforming swap chain may keep supplying images, so the timeout is only checked when it was reached.
            bool                       timedOut = false;
            std::vector<std::uint32_t> held;
            for (std::size_t next = 0; next < 64 && !timedOut; ++next)
            {
                std::uint32_t index     = ~0U;
                auto*         semaphore = semaphores[next % semaphores.size()].get();
                const auto    result    = chain->acquireTextureChecked(semaphore, &index, next == 0 ? 1000000000ULL : 20000000ULL);
                std::cout << std::format("acquire {}: status {} native {}\n", next, int(result.status), result.nativeCode);
                timedOut = result.status == RenderAcquireStatus::TIMEOUT;
                if (result.status == RenderAcquireStatus::ACQUIRED || result.status == RenderAcquireStatus::SUBOPTIMAL)
                {
                    CHECK(index < chain->getTextureCount());
                    RenderCommandSemaphore* waits[] = { semaphore };
                    CHECK(ConsumeSemaphores(gpu, waits, 1));
                    held.push_back(index);
                }
                else
                {
                    CHECK(next != 0);
                    CHECK(timedOut);
                }
            }
            if (!timedOut)
                std::cout << "the swap chain kept supplying images across 64 acquires; the timeout outcome was not provoked\n";
            if (gpu.device->getCapabilities().swapChainMaintenance && !held.empty())
                CHECK(vulkanChain.releaseImages(held.data(), std::uint32_t(held.size())));
            CHECK(vulkanChain.waitPresentIdle().status == RenderWaitStatus::SIGNALED);
        });
}

TEST_CASE("plume_fork_swapchain_lifetime", "[.][renderer-research][native-recording][timeout-300]")
{
    // Vulkan only. Covers the opt-in transfer source usage, the deferred retirement of a replaced swap chain, the present fences
    // and the release of images that were acquired and never presented. Present fences and image release need
    // VK_EXT_swapchain_maintenance1; without it those parts print that they were skipped. A present that fails outright, or a
    // fence that never signals, cannot be provoked on a working device.
    ForEachBackend(
        [](Gpu& gpu)
        {
            if (!gpu.vulkan)
                return;
            const bool    maintenance = gpu.device->getCapabilities().swapChainMaintenance;
            ScratchWindow window;
            REQUIRE(window.handle != nullptr);
            auto acquire = gpu.device->createCommandSemaphore();
            auto release = gpu.device->createCommandSemaphore();
            REQUIRE((acquire && release));

            // Transfer source is off unless asked for; when asked for, the surface decides and the swap chain says.
            {
                auto plain = gpu.queue->createSwapChain(RenderSwapChainDesc(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0));
                REQUIRE(plain);
                REQUIRE(static_cast<VulkanSwapChain&>(*plain).resizeChecked().status == RenderResizeStatus::RESIZED);
                CHECK_FALSE(static_cast<VulkanSwapChain&>(*plain).transferSourceGranted);
                plain.reset(); // A surface holds one swap chain at a time.

                RenderSwapChainDesc asked(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0);
                asked.transferSource = true;
                auto wants           = gpu.queue->createSwapChain(asked);
                REQUIRE(wants);
                REQUIRE(static_cast<VulkanSwapChain&>(*wants).resizeChecked().status == RenderResizeStatus::RESIZED);
                std::cout << std::format("transfer source granted: {}\n", static_cast<VulkanSwapChain&>(*wants).transferSourceGranted);
            }

            // Present fences prove a present complete.
            if (maintenance)
            {
                RenderSwapChainDesc desc(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0);
                desc.enablePresentFences = true;
                auto chain               = gpu.queue->createSwapChain(desc);
                REQUIRE(chain);
                auto& vulkanChain = static_cast<VulkanSwapChain&>(*chain);
                REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
                CHECK(vulkanChain.presentFencesEnabled());
                REQUIRE(AcquireAndPresent(gpu, *chain, acquire.get(), release.get()));
                CHECK(vulkanChain.waitPresentsComplete(5000000000ULL).status == RenderWaitStatus::SIGNALED);
            }
            else
                std::cout << "no VK_EXT_swapchain_maintenance1 on this device; present fences skipped\n";

            // A replaced swap chain is kept until it is collected.
            for (const bool fences : { false, true })
            {
                if (fences && !maintenance)
                    continue;
                RenderSwapChainDesc desc(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0);
                desc.deferRetiredSwapChains = true;
                desc.enablePresentFences    = fences;
                auto chain                  = gpu.queue->createSwapChain(desc);
                REQUIRE(chain);
                auto& vulkanChain = static_cast<VulkanSwapChain&>(*chain);
                REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
                CHECK(vulkanChain.retiredSwapChainCount() == 0);
                window.Resize(220, 180);
                REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
                CHECK(vulkanChain.retiredSwapChainCount() == 1);
                if (fences)
                {
                    // No present is outstanding, so the fences prove it done.
                    CHECK(vulkanChain.collectRetired(false) == 1);
                }
                else
                {
                    // Without fences nothing proves it unless the caller says so.
                    CHECK(vulkanChain.collectRetired(false) == 0);
                    CHECK(vulkanChain.retiredSwapChainCount() == 1);
                    CHECK(vulkanChain.collectRetired(true) == 1);
                }
                CHECK(vulkanChain.retiredSwapChainCount() == 0);
                window.Resize(160, 120);
            }

            // An image acquired and never presented goes back to the swap chain.
            if (maintenance)
            {
                RenderSwapChainDesc desc(window.handle, RenderFormat::R8G8B8A8_UNORM, 2, false, 0);
                auto                chain = gpu.queue->createSwapChain(desc);
                REQUIRE(chain);
                auto& vulkanChain = static_cast<VulkanSwapChain&>(*chain);
                REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
                std::uint32_t index = ~0U;
                const auto    got   = chain->acquireTextureChecked(acquire.get(), &index, 1000000000ULL);
                REQUIRE((got.status == RenderAcquireStatus::ACQUIRED || got.status == RenderAcquireStatus::SUBOPTIMAL));
                RenderCommandSemaphore* waits[] = { acquire.get() };
                REQUIRE(ConsumeSemaphores(gpu, waits, 1));
                CHECK(vulkanChain.releaseImages(&index, 1));
            }

            // Several acquired semaphores consumed by one batch: the submit needs one wait stage mask for each.
            {
                auto chain = gpu.queue->createSwapChain(RenderSwapChainDesc(window.handle, RenderFormat::R8G8B8A8_UNORM, 3, false, 0));
                REQUIRE(chain);
                auto& vulkanChain = static_cast<VulkanSwapChain&>(*chain);
                REQUIRE(vulkanChain.resizeChecked().status == RenderResizeStatus::RESIZED);
                auto second = gpu.device->createCommandSemaphore();
                REQUIRE(second);
                std::uint32_t indices[2] = { ~0U, ~0U };
                const auto    first      = chain->acquireTextureChecked(acquire.get(), &indices[0], 1000000000ULL);
                const auto    next       = chain->acquireTextureChecked(second.get(), &indices[1], 200000000ULL);
                REQUIRE((first.status == RenderAcquireStatus::ACQUIRED || first.status == RenderAcquireStatus::SUBOPTIMAL));
                if (next.status == RenderAcquireStatus::ACQUIRED || next.status == RenderAcquireStatus::SUBOPTIMAL)
                {
                    RenderCommandSemaphore* waits[] = { acquire.get(), second.get() };
                    CHECK(ConsumeSemaphores(gpu, waits, 2));
                    if (maintenance)
                        CHECK(vulkanChain.releaseImages(indices, 2));
                }
                else
                {
                    std::cout << "a second image was not available; the multi-wait consume was not exercised\n";
                    RenderCommandSemaphore* waits[] = { acquire.get() };
                    CHECK(ConsumeSemaphores(gpu, waits, 1));
                }
            }

            // Nothing above left an object undestroyed. A swap chain that does (a present that cannot be proven done) cannot be
            // provoked on a working device.
            if (auto* vulkanDevice = dynamic_cast<VulkanDevice*>(gpu.device.get()))
                CHECK_FALSE(vulkanDevice->hasLeakedObjects());
        });
}

TEST_CASE("plume_fork_object_validity", "[.][renderer-research][native-recording][timeout-300]")
{
    // Healthy objects report valid on both backends. A failed vkCreateSemaphore, vkCreateFence, vkCreateImageView,
    // vkCreateRenderPass or vkCreateFramebuffer (or a failed D3D12 CreateFence) cannot be provoked on a working device without
    // fault injection or exhausting memory, so the false results are not exercised.
    ForEachBackend(
        [](Gpu& gpu)
        {
            CHECK(gpu.fence->isValid());
            auto semaphore = gpu.device->createCommandSemaphore();
            REQUIRE(semaphore);
            CHECK(semaphore->isValid());
            auto texture = gpu.device->createTexture(RenderTextureDesc::ColorTarget(64, 64, RenderFormat::R8G8B8A8_UNORM));
            REQUIRE(texture);
            RenderTextureViewDesc viewDesc;
            viewDesc.format    = RenderFormat::R8G8B8A8_UNORM;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            viewDesc.mipLevels = 1;
            auto view          = texture->createTextureView(viewDesc);
            REQUIRE(view);
            CHECK(view->isValid());
            CHECK(texture->isValid());
            CHECK(gpu.list->isValid());
            CHECK_FALSE(gpu.device->isDeviceLost());
            // A healthy submit never reports nothingQueued; the cases where it is set (a list that failed to record, an
            // out-of-memory submit, a failed first queue wait) need fault injection.
            gpu.list->begin();
            gpu.list->end();
            const RenderCommandList* lists[]   = { gpu.list.get() };
            const auto               submitted = gpu.queue->executeCommandListsChecked(lists, 1, nullptr, 0, nullptr, 0, gpu.fence.get());
            CHECK(submitted.status == RenderSubmitStatus::SUBMITTED);
            CHECK_FALSE(submitted.nothingQueued);
            CHECK(gpu.queue->waitForCommandFence(gpu.fence.get(), 5000000000ULL).status == RenderWaitStatus::SIGNALED);
            const RenderTexture*  targets[1] = { texture.get() };
            RenderFramebufferDesc framebufferDesc;
            framebufferDesc.colorAttachments      = targets;
            framebufferDesc.colorAttachmentsCount = 1;
            auto framebuffer                      = gpu.device->createFramebuffer(framebufferDesc);
            REQUIRE(framebuffer);
            CHECK(framebuffer->isValid());
        });
}
