#pragma once

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#ifdef small
#undef small
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rerevved::tests::pipeline_cost
{

using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;

struct State
{
    D3D12_BLEND_DESC         blend{};
    D3D12_RASTERIZER_DESC    raster{};
    D3D12_DEPTH_STENCIL_DESC depth{};
    DXGI_FORMAT              dsv        = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT              rtv[4]     = {};
    UINT                     samples    = 4;
    UINT                     sampleMask = 15;
    UINT                     attributes = 1;
    UINT                     textures   = 0;
    bool                     depthOnly  = false;
};

struct Spec
{
    std::string id;
    std::string vsId, psId;
    Bytes       vs, ps;
    State       state;
};

inline State DefaultState()
{
    State state;
    for (auto& target : state.blend.RenderTarget)
    {
        target.SrcBlend = target.SrcBlendAlpha = D3D12_BLEND_ONE;
        target.DestBlend = target.DestBlendAlpha = D3D12_BLEND_ZERO;
        target.BlendOp = target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        target.RenderTargetWriteMask         = 15;
    }
    state.raster.FillMode          = D3D12_FILL_MODE_SOLID;
    state.raster.CullMode          = D3D12_CULL_MODE_BACK;
    state.raster.DepthClipEnable   = TRUE;
    state.raster.MultisampleEnable = TRUE;
    state.depth.DepthEnable        = TRUE;
    state.depth.DepthWriteMask     = D3D12_DEPTH_WRITE_MASK_ALL;
    state.depth.DepthFunc          = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    state.dsv                      = DXGI_FORMAT_D24_UNORM_S8_UINT;
    for (auto& format : state.rtv)
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
    return state;
}

// The bytes that decide whether two pipelines share a renderer cache entry.
inline std::string StateKey(const State& state)
{
    std::string key;
    const auto  add = [&](const auto& value)
    {
        key.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    add(state.blend);
    add(state.raster);
    add(state.depth);
    add(state.dsv);
    add(state.rtv);
    add(state.samples);
    add(state.sampleMask);
    add(state.attributes);
    add(state.textures);
    add(state.depthOnly);
    return key;
}

inline double Milliseconds(std::chrono::steady_clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

class Device
{
public:
    bool Create(std::string& error)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
            return error = "factory", false;
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
            return error = "adapter", false;
        DXGI_ADAPTER_DESC1 description{};
        adapter->GetDesc1(&description);
        adapterName = std::wstring(description.Description);
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
            return error = "device", false;
        device.As(&device9);
        return true;
    }

    bool HasShaderCacheControl() const
    {
        return device9 != nullptr;
    }

    // Disables or enables the implicit cache kinds one at a time, never clearing;
    // true when at least one kind was accepted.
    bool SetImplicitCaches(bool enabled)
    {
        bool accepted = false;
        for (const auto kind : { D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CACHE_FOR_DRIVER, D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CONVERSIONS, D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED })
            accepted |= SUCCEEDED(ShaderCache(kind, enabled));
        return accepted;
    }

    HRESULT ShaderCache(D3D12_SHADER_CACHE_KIND_FLAGS kind, bool enabled)
    {
        return device9 ? device9->ShaderCacheControl(kind, enabled ? D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE : D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE) : E_NOINTERFACE;
    }

    bool Describe(const Spec& spec, std::vector<D3D12_INPUT_ELEMENT_DESC>& inputs, D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
    {
        auto* signature = RootSignature(spec.state.textures);
        if (!signature)
            return false;
        inputs.resize(spec.state.attributes);
        for (UINT index = 0; index < spec.state.attributes; ++index)
            inputs[index] = { "TEXCOORD", index, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, index * 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
        desc                = {};
        desc.pRootSignature = signature;
        desc.VS             = { spec.vs->data(), spec.vs->size() };
        if (!spec.state.depthOnly)
            desc.PS = { spec.ps->data(), spec.ps->size() };
        desc.BlendState            = spec.state.blend;
        desc.SampleMask            = spec.state.sampleMask;
        desc.RasterizerState       = spec.state.raster;
        desc.DepthStencilState     = spec.state.depth;
        desc.DSVFormat             = spec.state.dsv;
        desc.InputLayout           = { inputs.data(), UINT(inputs.size()) };
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets      = 4;
        desc.SampleDesc            = { spec.state.samples, 0 };
        std::copy(std::begin(spec.state.rtv), std::end(spec.state.rtv), desc.RTVFormats);
        return true;
    }

    // Milliseconds for one CreateGraphicsPipelineState, negative on failure.
    double Create(const Spec& spec)
    {
        using Microsoft::WRL::ComPtr;
        std::vector<D3D12_INPUT_ELEMENT_DESC> inputs;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC    desc;
        if (!Describe(spec, inputs, desc))
            return -1;
        ComPtr<ID3D12PipelineState> pipeline;
        const auto                  start = std::chrono::steady_clock::now();
        const HRESULT               hr    = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
        const auto                  ms    = Milliseconds(start);
        return SUCCEEDED(hr) ? ms : -1;
    }

    // Stores each spec's pipeline in a pipeline library, serializes it, and loads every pipeline back
    // from a library built from those bytes; returns the serialized bytes, the load times in ms.
    std::vector<std::uint8_t> LibraryRoundTrip(const std::vector<const Spec*>& specs, std::vector<double>& loadMs, std::string& error)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12Device1> device1;
        if (FAILED(device.As(&device1)))
            return error = "ID3D12Device1 missing", std::vector<std::uint8_t>{};
        ComPtr<ID3D12PipelineLibrary> library;
        if (FAILED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library))))
            return error = "CreatePipelineLibrary failed", std::vector<std::uint8_t>{};
        for (std::size_t index = 0; index < specs.size(); ++index)
        {
            std::vector<D3D12_INPUT_ELEMENT_DESC> inputs;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC    desc;
            ComPtr<ID3D12PipelineState>           pipeline;
            if (!Describe(*specs[index], inputs, desc) || FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))) || FAILED(library->StorePipeline(std::to_wstring(index).c_str(), pipeline.Get())))
                return error = "store failed", std::vector<std::uint8_t>{};
        }
        std::vector<std::uint8_t> blob(library->GetSerializedSize());
        if (FAILED(library->Serialize(blob.data(), blob.size())))
            return error = "Serialize failed", std::vector<std::uint8_t>{};
        ComPtr<ID3D12PipelineLibrary> loaded;
        if (FAILED(device1->CreatePipelineLibrary(blob.data(), blob.size(), IID_PPV_ARGS(&loaded))))
            return error = "CreatePipelineLibrary from bytes failed", std::vector<std::uint8_t>{};
        loadMs.assign(specs.size(), -1);
        for (std::size_t index = 0; index < specs.size(); ++index)
        {
            std::vector<D3D12_INPUT_ELEMENT_DESC> inputs;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC    desc;
            ComPtr<ID3D12PipelineState>           pipeline;
            if (!Describe(*specs[index], inputs, desc))
                continue;
            const auto start = std::chrono::steady_clock::now();
            if (SUCCEEDED(loaded->LoadGraphicsPipeline(std::to_wstring(index).c_str(), &desc, IID_PPV_ARGS(&pipeline))))
                loadMs[index] = Milliseconds(start);
        }
        return blob;
    }

    std::wstring adapterName;

    ID3D12Device* Raw() const
    {
        return device.Get();
    }

private:
    ID3D12RootSignature* RootSignature(UINT textures)
    {
        using Microsoft::WRL::ComPtr;
        textures = std::min<UINT>(textures, 31);
        std::lock_guard lock(mutex);
        if (signatures[textures])
            return signatures[textures].Get();
        D3D12_ROOT_PARAMETER1         parameters[5]{};
        const D3D12_SHADER_VISIBILITY visibility[3] = { D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_ALL };
        for (UINT index = 0; index < 3; ++index)
        {
            parameters[index].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
            parameters[index].ShaderVisibility          = visibility[index];
            parameters[index].Descriptor.ShaderRegister = index;
            parameters[index].Descriptor.RegisterSpace  = 4;
        }
        D3D12_DESCRIPTOR_RANGE1 textureRanges[2]{};
        textureRanges[0].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        textureRanges[0].NumDescriptors                    = textures;
        textureRanges[0].Flags                             = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
        textureRanges[1]                                   = textureRanges[0];
        textureRanges[1].RegisterSpace                     = 2;
        textureRanges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_DESCRIPTOR_RANGE1 samplerRange{};
        samplerRange.RangeType         = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        samplerRange.NumDescriptors    = textures;
        samplerRange.RegisterSpace     = 3;
        parameters[3].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[3].DescriptorTable  = { 2, textureRanges };
        parameters[4].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[4].DescriptorTable  = { 1, &samplerRange };
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC root{};
        root.Version                = D3D_ROOT_SIGNATURE_VERSION_1_1;
        root.Desc_1_1.NumParameters = textures ? 5 : 3;
        root.Desc_1_1.pParameters   = parameters;
        root.Desc_1_1.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeVersionedRootSignature(&root, &blob, &errors)))
            return nullptr;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signatures[textures]))))
            return nullptr;
        return signatures[textures].Get();
    }

    Microsoft::WRL::ComPtr<ID3D12Device>        device;
    Microsoft::WRL::ComPtr<ID3D12Device9>       device9;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> signatures[32];
    std::mutex                                  mutex;
};

// Creates every spec once, on `threads` threads, and returns the wall time in ms.
// A failure is counted, not fatal.
inline double CreateAll(Device& device, const std::vector<const Spec*>& specs, unsigned threads, std::vector<double>* each, unsigned& failures)
{
    std::atomic<std::size_t> next{ 0 };
    std::atomic<unsigned>    failed{ 0 };
    if (each)
        each->assign(specs.size(), -1);
    const auto work = [&]
    {
        for (;;)
        {
            const auto index = next.fetch_add(1);
            if (index >= specs.size())
                return;
            const auto ms = device.Create(*specs[index]);
            if (ms < 0)
                ++failed;
            if (each)
                (*each)[index] = ms;
        }
    };
    const auto start = std::chrono::steady_clock::now();
    if (threads <= 1)
        work();
    else
    {
        std::vector<std::thread> pool;
        for (unsigned index = 0; index < threads; ++index)
            pool.emplace_back(work);
        for (auto& thread : pool)
            thread.join();
    }
    failures = failed;
    return Milliseconds(start);
}

// Fraction of logical CPU time the machine spends busy over `milliseconds`,
// counting this process too (call it while the test is idle).
inline double MachineBusyPercent(unsigned milliseconds)
{
    const auto read = [](ULONGLONG& idle, ULONGLONG& total)
    {
        FILETIME i, k, u;
        GetSystemTimes(&i, &k, &u);
        const auto value = [](FILETIME t)
        {
            return (ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        };
        idle  = value(i);
        total = value(k) + value(u);
    };
    ULONGLONG idle0, total0, idle1, total1;
    read(idle0, total0);
    Sleep(milliseconds);
    read(idle1, total1);
    const auto total = total1 - total0;
    return total ? 100.0 * double(total - (idle1 - idle0)) / double(total) : 0.0;
}

} // namespace rerevved::tests::pipeline_cost
