#include "native_renderer_d3d12.h"
#include "native_index_residency.h"
#include "native_pipeline_hints.h"
#include "native_resource_pool.h"
#include "native_sample_coverage.h"
#include "native_upload_buffer_d3d12.h"
#include "native_upload_pool.h"
#include "native_vertex_residency.h"

#include "gpu/diagnostics/native_renderer_guest_state.h"
#include "gpu/diagnostics/wait_windows.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <compare>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/ui/window.h>

#if defined(_WIN32)
#include "native_backend_formats.h"
#include "native_d3d12_bindings.h"
#include "native_d3d12_buffer.h"
#include "native_d3d12_copy_recorder.h"
#include "native_d3d12_draw_recorder.h"
#include "native_d3d12_pipeline.h"
#include "native_d3d12_texture.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <rex/ui/d3d12/d3d12_presenter.h>
#include <wrl/client.h>

#endif

REXCVAR_DEFINE_BOOL(native_vertex_residency, true, "ReRevved", "renderer=native: keep immutable shared vertex owners in persistent default-heap chunks and bind them on later draws instead of copying their bytes to upload memory every draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_vertex_residency_exact, false, "ReRevved", "With native_vertex_residency: compare the CPU bytes of every resident span with a snapshot before each hit and refuse a changed owner; no effect without native_vertex_residency")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_index_residency, true, "ReRevved", "renderer=native: keep immutable shared index payloads in persistent default-heap chunks and bind them on later draws instead of copying their indices to upload memory every draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_forecast_at_admission, true, "ReRevved", "renderer=native: sum each admitted draw's owner metadata forecast computed at admission instead of walking every draw of the frame")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_forecast_verify, false, "ReRevved", "Developer: also run the per-draw metadata forecast walk and the admission sum for every frame and count the frames whose forecasts differ")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_rtv_write_cache, true, "ReRevved", "renderer=native: skip rewriting a draw or clear color render-target view (slots 0-3) when its descriptor slot already views the same resource")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_srv_table_reuse, true, "ReRevved", "renderer=native: bind the previous frame draw's texture descriptor table in the same command owner recording instead of writing an identical one")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_texture_set_memo, true, "ReRevved", "renderer=native with native_executor=raw: with native_srv_table_reuse, skip resolving a frame draw's texture slots when they name the same resources as the previous draw in the same recording and nothing was uploaded since")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_skip_null_cube_srv, true, "ReRevved", "renderer=native: write a texture slot's null cube view only when the descriptor position does not already hold the same one")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_readback_pool, true, "ReRevved", "renderer=native: reuse resolve readback buffers through a fenced pool once every holder released them, instead of creating and destroying one per readback")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_surface_texture_pool, true, "ReRevved", "renderer=native: reuse the textures of assembled and depth-converted resolve surfaces through a fenced pool once every holder released them, restoring their zeroed start, instead of creating and destroying one per resolve version")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_skip_dead_draw_setup, true, "ReRevved", "renderer=native: omit a frame draw's copy-helper viewport, scissor, root signature and heap binds when no helper pass runs before the draw's own binds")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REREVVED_DEVELOPER && defined(_WIN32)
#define STREAM_STAGE_JOIN_(a, b)      a##b
#define STREAM_STAGE_NAME_(line)      STREAM_STAGE_JOIN_(streamStageScope, line)
#define STREAM_STAGE(renderer, stage) NativeRendererD3D12::Impl::StageScope STREAM_STAGE_NAME_(__LINE__)((renderer), NativeRendererD3D12::Impl::stage)
#else
#define STREAM_STAGE(renderer, stage)
#endif

namespace rerevved::gpu
{

constexpr std::size_t kMaxFrameCommandBatches     = 4;
constexpr std::size_t kDefaultFrameCommandBatches = 2;

#if defined(_WIN32)

using Microsoft::WRL::ComPtr;

namespace
{

constexpr std::uint32_t kFrameCount         = 2;
constexpr DWORD         kFenceWaitTimeoutMs = 5000;

// Holds a reference so a recycled pointer cannot match a different resource. Every
// holder releases it before the target leaves its owner.
struct ReplayColorRtvCache
{
    std::array<ComPtr<ID3D12Resource>, 4> written;

    void Invalidate(std::uint32_t slot) noexcept
    {
        written[slot].Reset();
    }

    void Reset() noexcept
    {
        for (auto& resource : written)
            resource.Reset();
    }

    // Device loss: leak the references with the objects they name.
    void Detach() noexcept
    {
        for (auto& resource : written)
            (void)resource.Detach();
    }
};

#if REREVVED_DEVELOPER
using DevClockPoint = std::chrono::steady_clock::time_point;

inline DevClockPoint DevNow() noexcept
{
    return std::chrono::steady_clock::now();
}
#else
struct DevClockPoint
{
};

inline DevClockPoint DevNow() noexcept
{
    return {};
}
#endif

bool logFailure(const char* operation, HRESULT result)
{
    REXLOG_ERROR("Native D3D12 {} failed: HRESULT 0x{:08X}", operation, static_cast<std::uint32_t>(result));
    return false;
}

void enableDred()
{
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
    const HRESULT                                    result = D3D12GetDebugInterface(IID_PPV_ARGS(&settings));
    if (FAILED(result))
    {
        REXLOG_WARN("Native D3D12 DRED settings unavailable: HRESULT 0x{:08X}",
                    static_cast<std::uint32_t>(result));
        return;
    }
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    REXLOG_INFO("Native D3D12 DRED enabled");
}

bool enableReplayDebugLayer()
{
    ComPtr<ID3D12Debug> debug;
    const HRESULT       result = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
    if (FAILED(result))
    {
        REXLOG_WARN("Native D3D12 replay debug layer unavailable: HRESULT 0x{:08X}",
                    static_cast<std::uint32_t>(result));
        return false;
    }
    debug->EnableDebugLayer();
    REXLOG_INFO("Native D3D12 replay debug layer enabled");
    return true;
}

bool compileReplayShader(const char*       source,
                         const char*       entryPoint,
                         const char*       profile,
                         ComPtr<ID3DBlob>& bytecode)
{
    ComPtr<ID3DBlob> errors;
    const HRESULT    result = D3DCompile(source,
                                         std::strlen(source),
                                         "native_draw_replay_helper",
                                         nullptr,
                                         nullptr,
                                         entryPoint,
                                         profile,
                                         D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                         0,
                                         &bytecode,
                                         &errors);
    if (FAILED(result))
    {
        if (errors)
        {
            REXLOG_ERROR("Native D3D12 replay helper shader failed: {}",
                         static_cast<const char*>(errors->GetBufferPointer()));
        }
        return logFailure("replay helper shader compilation", result);
    }
    return true;
}

bool equivalentWindowsPath(const std::filesystem::path& left,
                           const std::filesystem::path& right)
{
    const auto leftString  = left.wstring();
    const auto rightString = right.wstring();
    return leftString.size() == rightString.size() &&
           std::equal(leftString.begin(),
                      leftString.end(),
                      rightString.begin(),
                      [](wchar_t leftCharacter, wchar_t rightCharacter)
                      {
                          return std::towlower(leftCharacter) == std::towlower(rightCharacter);
                      });
}

constexpr std::uint64_t kMaxReplayTextureFootprintBytes = 512ULL * 1024ULL * 1024ULL;

D3D12_RESOURCE_DESC replayTextureDescription(const NativeDrawReplayTextureLayout& texture)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width            = texture.width;
    desc.Height           = texture.height;
    desc.DepthOrArraySize = texture.dimension == NativeDrawReplayTextureDimension::TextureCube ? 6 : 1;
    desc.MipLevels        = static_cast<UINT16>(texture.mipLevels);
    desc.Format           = NativeTextureFormatD3D12(texture.format);
    desc.SampleDesc.Count = 1;
    return desc;
}

D3D12_RESOURCE_DESC replayTextureDescription(const NativeDrawReplayTexture& texture)
{
    return replayTextureDescription(NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension });
}

struct ReplayTexturePreparation
{
    D3D12_RESOURCE_DESC                             description{};
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT>                               rows;
    std::vector<UINT64>                             rowBytes;
    UINT64                                          totalBytes  = 0;
    UINT64                                          packedBytes = 0;

    std::size_t StorageBytes() const noexcept
    {
        return sizeof(*this) + footprints.capacity() * sizeof(footprints[0]) +
               rows.capacity() * sizeof(rows[0]) + rowBytes.capacity() * sizeof(rowBytes[0]);
    }
};

std::shared_ptr<const ReplayTexturePreparation> prepareReplayTexture(ID3D12Device* device, const NativeDrawReplayTexture& texture)
{
    auto preparation         = std::make_shared<ReplayTexturePreparation>();
    preparation->description = replayTextureDescription(texture);
    const auto count         = static_cast<UINT>(preparation->description.DepthOrArraySize) * preparation->description.MipLevels;
    preparation->footprints.resize(count);
    preparation->rows.resize(count);
    preparation->rowBytes.resize(count);
    device->GetCopyableFootprints(&preparation->description, 0, count, 0, preparation->footprints.data(), preparation->rows.data(), preparation->rowBytes.data(), &preparation->totalBytes);
    for (UINT subresource = 0; subresource < count; ++subresource)
        preparation->packedBytes += preparation->rowBytes[subresource] * preparation->rows[subresource];
    return preparation;
}

constexpr const char* kReplayCopyShaderSource = R"hlsl(
struct VSOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOutput copy_vs(uint vertex_id : SV_VertexID) {
    VSOutput output;
    const float2 positions[3] = {
        float2(-1.0, -1.0),
        float2(-1.0, 3.0),
        float2(3.0, -1.0),
    };
    output.position = float4(positions[vertex_id], 0.0, 1.0);
    output.uv = positions[vertex_id] * 0.5 + 0.5;
    return output;
}

Texture2D<float4> source_texture : register(t0);
cbuffer CopyConstants : register(b0) {
    uint sample_a;
    uint sample_b;
    uint sample_count;
    uint padding;
};

float4 copy_ps(VSOutput input) : SV_Target0 {
    const int2 pixel = int2(input.position.xy);
    return source_texture.Load(int3(pixel, 0));
}
)hlsl";

constexpr const char* kReplayResolveShaderSource = R"hlsl(
struct VSOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOutput copy_vs(uint vertex_id : SV_VertexID) {
    VSOutput output;
    const float2 positions[3] = {
        float2(-1.0, -1.0),
        float2(-1.0, 3.0),
        float2(3.0, -1.0),
    };
    output.position = float4(positions[vertex_id], 0.0, 1.0);
    output.uv = positions[vertex_id] * 0.5 + 0.5;
    return output;
}

Texture2DMS<float4> source_texture : register(t0);
cbuffer CopyConstants : register(b0) {
    uint sample_a;
    uint sample_b;
    uint sample_count;
    uint padding;
};

float4 copy_ps(VSOutput input) : SV_Target0 {
    const int2 pixel = int2(input.position.xy);
    if (sample_a == sample_b) {
        return source_texture.Load(pixel, sample_a);
    }
    return 0.5 * (source_texture.Load(pixel, sample_a) + source_texture.Load(pixel, sample_b));
}
)hlsl";

constexpr const char* kFrameGammaShaderSource = R"hlsl(
#ifdef SINGLE_SAMPLE
Texture2D<float4> source_texture : register(t0);
#else
Texture2DMS<float4> source_texture : register(t0);
#endif
cbuffer GammaTable : register(b0) { uint4 ramp[64]; };
uint entry(uint index) { return ramp[index >> 2][index & 3]; }
float4 gamma_ps(float4 position : SV_Position) : SV_Target0 {
    int2 xy = int2(position.xy);
#ifdef SINGLE_SAMPLE
    uint3 index = uint3(round(source_texture.Load(int3(xy, 0)).rgb * 255.0));
#else
    uint3 a = uint3(round(source_texture.Load(xy, 0).rgb * 255.0));
    uint3 b = uint3(round(source_texture.Load(xy, 3).rgb * 255.0));
    uint3 index = (a + b + 1) >> 1;
#endif
    uint3 color = uint3((entry(index.r) >> 20) & 1023,
                       (entry(index.g) >> 10) & 1023, entry(index.b) & 1023);
    return float4(float3(color) / 1023.0, 1.0);
}
)hlsl";

constexpr const char* kReplayDepthCopyShaderSource = R"hlsl(
Texture2D<float4> source_texture : register(t0);
float copy_depth(float4 position : SV_Position) : SV_Depth {
    const uint3 bytes = uint3(round(source_texture.Load(int3(int2(position.xy), 0)).yzw * 255.0));
    const uint depth = bytes.x | (bytes.y << 8) | (bytes.z << 16);
    // A rounded reciprocal of 0xFFFFFF adds one D24 unit near the far plane.
    // Split the exact power-of-two scaling from its small correction.
    precise float scaled = float(depth) * (1.0 / 16777216.0);
    precise float correction = scaled * (1.0 / 16777215.0);
    precise float normalized = scaled + correction;
    return normalized;
}
)hlsl";

constexpr const char* kFrameResolveShaderSource = R"hlsl(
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
)hlsl";

// Guest EDRAM resolve decode and rounding: SDK e19035b src/graphics/shaders/bytecode/d3d12_5_1/
// resolve_full_32bpp_cs.h, from Xenia resolve.xesli and pixel_formats.xesli. Colour unpack uses 0x3B808081,
// 0x3A802008, 0x3EAAAAAB; k_16_16 uses 0x3A800100; k_24_8 depth is n + (n >> 23) scaled by 2^-24.
constexpr const char* kSurfaceDepthShaderSource = R"hlsl(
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
)hlsl";

constexpr const char* kFrameGuestWordShaderSource = R"hlsl(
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
    // As read_depth: the nearest 24-bit unit, exact at integer-valued floats.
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
)hlsl";

constexpr const char* kReplayDepthReadShaderSource = R"hlsl(
#ifdef SINGLE_SAMPLE
Texture2D<float> source_depth : register(t0);
#else
Texture2DMS<float> source_depth : register(t0);
#endif
cbuffer CopyConstants : register(b0) {
    uint sample_a; uint sample_b; uint sample_count; uint padding;
};
float4 read_depth(float4 position : SV_Position) : SV_Target0 {
#ifdef SINGLE_SAMPLE
    const float value = source_depth.Load(int3(int2(position.xy), 0));
#else
    const float value = source_depth.Load(int2(position.xy), sample_a);
#endif
    const uint depth = uint(round(saturate(value) * 16777215.0));
    return float4(0, depth & 255, (depth >> 8) & 255, depth >> 16) / 255.0;
}
)hlsl";

bool createReplayUploadBuffer(ID3D12Device*                        device,
                              std::size_t                          size,
                              ComPtr<ID3D12Resource>&              resource,
                              const detail::NativeCommandListHook* tap)
{
    if (size == 0)
    {
        return false;
    }
    return SUCCEEDED(CreateD3D12Buffer(device, { size, kNativeUploadBufferUsage, NativeBufferMemory::Upload }, resource, tap));
}

bool createReplayUploadBuffer(ID3D12Device*                        device,
                              const void*                          data,
                              std::size_t                          size,
                              ComPtr<ID3D12Resource>&              resource,
                              const detail::NativeCommandListHook* tap)
{
    if (!createReplayUploadBuffer(device, size, resource, tap))
    {
        return false;
    }
    void*         mapped = nullptr;
    const HRESULT result = resource->Map(0, nullptr, &mapped);
    if (FAILED(result))
    {
        resource.Reset();
        return false;
    }
    std::memcpy(mapped, data, size);
    resource->Unmap(0, nullptr);
    return true;
}

std::uint32_t alignConstantBytes(std::size_t size)
{
    return static_cast<std::uint32_t>((size + 255U) & ~std::size_t(255U));
}

template <typename T>
void appendReplayCacheKeyScalar(std::vector<std::uint8_t>& key, const T& value)
{
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    key.insert(key.end(), bytes, bytes + sizeof(value));
}

void appendReplayCacheKeyBytes(std::vector<std::uint8_t>&    key,
                               std::span<const std::uint8_t> bytes)
{
    appendReplayCacheKeyScalar(key, static_cast<std::uint64_t>(bytes.size()));
    key.insert(key.end(), bytes.begin(), bytes.end());
}

bool replayGuestPipelineKeyMatches(std::span<const std::uint8_t> key,
                                   std::span<const std::uint8_t> vertex,
                                   std::span<const std::uint8_t> pixel,
                                   std::span<const std::uint8_t> state)
{
    if (key.size() != 2 * sizeof(std::uint64_t) + vertex.size() + pixel.size() + state.size() ||
        !std::equal(state.begin(), state.end(), key.end() - state.size()))
        return false;
    std::size_t offset = 0;
    for (const auto bytes : { vertex, pixel })
    {
        const auto size = static_cast<std::uint64_t>(bytes.size());
        if (std::memcmp(key.data() + offset, &size, sizeof(size)) != 0 ||
            !std::equal(bytes.begin(), bytes.end(), key.begin() + offset + sizeof(size)))
            return false;
        offset += sizeof(size) + bytes.size();
    }
    return true;
}

struct ReplayHelperPipelineCacheEntry
{
    std::uint32_t                              sampleCount = 0;
    DXGI_FORMAT                                colorFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12PipelineState>                copy;
    ComPtr<ID3D12PipelineState>                copySample3;
    ComPtr<ID3D12PipelineState>                resolve;
    ComPtr<ID3D12PipelineState>                depthRead;
    std::array<ComPtr<ID3D12PipelineState>, 2> depthCopy;
    ComPtr<ID3D12PipelineState>                gamma;

    void detach()
    {
        (void)copy.Detach();
        (void)copySample3.Detach();
        (void)resolve.Detach();
        (void)depthRead.Detach();
        for (auto& pipeline : depthCopy)
            (void)pipeline.Detach();
        (void)gamma.Detach();
    }
};

struct ReplayAttachmentKey
{
    std::uint32_t              width, height, samples;
    DXGI_FORMAT                format;
    std::array<DXGI_FORMAT, 3> extraFormats{};
    bool                       presented                                    = false;
    bool                       operator==(const ReplayAttachmentKey&) const = default;
};

ReplayAttachmentKey replayAttachmentKey(ID3D12Resource* resource)
{
    const auto desc = resource->GetDesc();
    return { static_cast<std::uint32_t>(desc.Width), desc.Height, desc.SampleDesc.Count, desc.Format };
}

ReplayAttachmentKey replayColorKey(const NativeRenderFramePass::Target& target)
{
    ReplayAttachmentKey key{ target.width, target.height, target.sampleCount, NativeTargetFormatD3D12(target.format) };
    for (std::uint32_t slot = 1; slot < 4; ++slot)
        if (const auto format = NativeTargetFormatD3D12(NativeRenderFrameSlotFormat(target, slot)); format != key.format)
            key.extraFormats[slot - 1] = format;
    return key;
}

ReplayAttachmentKey replayColorKey(const std::array<ComPtr<ID3D12Resource>, 4>& resources)
{
    auto key = replayAttachmentKey(resources[0].Get());
    for (std::size_t slot = 1; slot < resources.size(); ++slot)
        if (resources[slot])
            if (const auto format = resources[slot]->GetDesc().Format; format != key.format)
                key.extraFormats[slot - 1] = format;
    return key;
}

struct ReplayColorAttachments
{
    ReplayAttachmentKey                   key;
    std::array<ComPtr<ID3D12Resource>, 4> resources;
};

struct ReplayDepthAttachment
{
    ReplayAttachmentKey    key;
    ComPtr<ID3D12Resource> resource;
    bool                   initialized = false;
};

using ReadbackPool    = FencedResourcePool<std::uint64_t, ComPtr<ID3D12Resource>>;
using ReadbackReturns = ResourceReturnQueue<std::uint64_t, ComPtr<ID3D12Resource>>;

// The renderer keeps its own reference through the frame's retirement. With the pool on, the last
// holder, on any thread, posts the buffer back to the draw stream's pool; a refused post releases it here.
struct D3D12RawReadback final : NativeRawReadback
{
    ComPtr<ID3D12Resource>             buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64                             bytes = 0;
    std::shared_ptr<ReadbackReturns>   returns;

    D3D12RawReadback() = default;

    ~D3D12RawReadback() override
    {
        if (returns && buffer)
            (void)returns->Post(bytes, buffer, std::max<std::uint64_t>(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT));
    }

    D3D12RawReadback(const D3D12RawReadback&)            = delete;
    D3D12RawReadback& operator=(const D3D12RawReadback&) = delete;

    std::uint64_t Bytes() const noexcept override
    {
        return bytes;
    }

    bool Read(std::vector<std::uint8_t>& texels, std::uint32_t& rowPitch, std::string& error) const override
    {
        const D3D12ReadbackMap mapped(buffer.Get(), { 0, bytes });
        if (!mapped)
        {
            error = "raw_readback_map_failed";
            return false;
        }
        rowPitch = footprint.Footprint.Width * 4;
        texels.resize(std::size_t(rowPitch) * footprint.Footprint.Height);
        for (UINT y = 0; y < footprint.Footprint.Height; ++y)
            std::memcpy(texels.data() + std::size_t(y) * rowPitch,
                        mapped.data() + footprint.Offset + std::size_t(y) * footprint.Footprint.RowPitch,
                        rowPitch);
        return true;
    }
};

struct ReplayGuestPipelineCacheEntry
{
    std::vector<std::uint8_t>                            key;
    NativeDrawReplayPipelineStateKey                     state;
    std::shared_ptr<const NativeDrawReplayShaderVersion> shaderVersion;
    ComPtr<ID3D12PipelineState>                          pipeline;
    std::uint64_t                                        lastUsed = 0;
    // The queue signals at least this value after the command list that last
    // bound it, so a completed fence at or above it means the GPU is done.
    std::uint64_t lastUsedFence = 0;

    std::uint64_t OwnedBytes() const noexcept
    {
        std::uint64_t bytes = key.capacity();
        if (shaderVersion)
        {
            bytes += sizeof(NativeDrawReplayShaderVersion);
            for (const auto& bytecode : { shaderVersion->VertexBytecode(), shaderVersion->PixelBytecode() })
                bytes += sizeof(*bytecode) + bytecode->capacity();
        }
        return bytes;
    }
};

struct IndexedGuestPipelineEntry : ReplayGuestPipelineCacheEntry
{
    std::uint64_t serial = 0;
};

constexpr std::size_t kMaxReplayHelperPipelineEntries = 8;
constexpr std::size_t kMaxReplayGuestPipelineEntries  = 32;
// A guest frame records each off-screen resolve as its own terminal frame,
// often after the queue drained, so a pipeline survives this many frame
// recordings without use.
constexpr std::uint64_t kFramePipelineRetention = 64;

// Two independent draw slots bound retained storage while sharing one command list.
// A slot is rewritten only after the preceding batch fence has completed.
constexpr std::size_t kReplayBatchDraws = 2;

constexpr std::size_t kFrameCommandDraws = 1024;
static_assert(kFrameCommandDraws <= NativeRenderBatchCommands);
static_assert(kFrameCommandDraws * kDrawViewRegion <= D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1);

constexpr std::uint64_t kSurfaceFillBytes = 1ULL << 20;

constexpr std::size_t frameSamplerEntriesFor(std::size_t owners)
{
    return (D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE - kReplayBatchDraws * kNativeDrawReplayTextureSlots) / owners;
}

static_assert(frameSamplerEntriesFor(kMaxFrameCommandBatches) >= kNativeDrawReplayTextureSlots);

constexpr std::size_t frameSamplerTableBytesFor(std::size_t entries)
{
    return entries * (sizeof(D3D12_SAMPLER_DESC) + sizeof(std::pair<const std::uint64_t, std::uint32_t>) + 4 * sizeof(void*));
}

#if REREVVED_DEVELOPER
static_assert(NativeBindSkips{}.size() == NativeDrawReplayTimingStats::kBindKinds.size());
#endif

struct FrameCommandBatch
{
    ComPtr<ID3D12CommandAllocator>              allocator;
    ComPtr<ID3D12GraphicsCommandList>           commandList;
    const detail::NativeCommandListHook*        tap        = nullptr;
    std::uint64_t                               fenceValue = 0;
    std::vector<ReplayHelperPipelineCacheEntry> helpers;
    ComPtr<ID3D12DescriptorHeap>                viewHeap, samplerHeap;
    FrameSamplerTables                          samplers;
    FrameTextureTable                           textureTable;
    NativeD3D12ListState                        listState;
#if REREVVED_DEVELOPER
    int gpuTimeSlot = -1;
#endif
};

struct FrameGpuOutputSlot
{
    ComPtr<ID3D12Resource>                                resource;
    std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket> ticket;
    std::shared_ptr<NativeOutputLease>                    lease;
    std::uint64_t                                         fenceValue  = 0;
    bool                                                  initialized = false;
};

using UploadPool  = FencedUploadPool<NativeUploadBuffer>;
using UploadLease = UploadPool::Lease;

void detachUpload(UploadLease& lease) noexcept
{
    lease.Detach([](NativeUploadBuffer& buffer) noexcept
                 {
                     (void)buffer.resource.Detach();
                 });
}

using TexturePool    = FencedResourcePool<PooledTextureKey, ComPtr<ID3D12Resource>>;
using TextureReturns = ResourceReturnQueue<PooledTextureKey, ComPtr<ID3D12Resource>>;

std::size_t frameCommandOwnersDefault() noexcept;

void detachPooled(TexturePool& pool) noexcept
{
    pool.DetachAll([](ComPtr<ID3D12Resource>& resource) noexcept
                   {
                       (void)resource.Detach();
                   });
}

struct ReplayDrawResources : D3D12DrawTables
{
    ComPtr<ID3D12Resource>                                            vertexBuffer;
    ComPtr<ID3D12Resource>                                            indexBuffer;
    ComPtr<ID3D12Resource>                                            vertexConstants;
    ComPtr<ID3D12Resource>                                            pixelConstants;
    ComPtr<ID3D12Resource>                                            sharedConstants;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 5>                          uploadAddresses{};
    std::array<ComPtr<ID3D12Resource>, kNativeDrawReplayTextureSlots> textures;
    std::array<UploadLease, kNativeDrawReplayTextureSlots>            textureUploads;
    // Cache eviction must not release a PSO referenced by an unsubmitted draw.
    ComPtr<ID3D12PipelineState> pipeline;

    void reset()
    {
        resetTables();
        vertexBuffer.Reset();
        indexBuffer.Reset();
        vertexConstants.Reset();
        pixelConstants.Reset();
        sharedConstants.Reset();
        for (auto& texture : textures)
        {
            texture.Reset();
        }
        for (auto& upload : textureUploads)
        {
            upload.reset();
        }
        pipeline.Reset();
    }

    void detach()
    {
        detachTables();
        (void)vertexBuffer.Detach();
        (void)indexBuffer.Detach();
        (void)vertexConstants.Detach();
        (void)pixelConstants.Detach();
        (void)sharedConstants.Detach();
        for (auto& texture : textures)
        {
            (void)texture.Detach();
        }
        for (auto& upload : textureUploads)
        {
            detachUpload(upload);
        }
        (void)pipeline.Detach();
    }
};

// Test-only command list tap, null in a normal run. A tapped list remembers the hook that wrapped it
// and submits through that hook's unwrap, so replacing the global hook cannot expose a wrapper to the queue.
std::atomic<const detail::NativeCommandListHook*> commandListHook{ nullptr };

void tapCommandList(ComPtr<ID3D12GraphicsCommandList>& list, const detail::NativeCommandListHook*& tap)
{
    tap = nullptr;
    if (const auto* hook = commandListHook.load(std::memory_order_acquire))
    {
        if (auto* wrapped = hook->wrap(hook->user, list.Get()))
        {
            list.Attach(wrapped);
            tap = hook;
        }
    }
}

void executeTappedList(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, const detail::NativeCommandListHook* tap)
{
    if (!tap)
    {
        ID3D12CommandList* lists[] = { list };
        queue->ExecuteCommandLists(1, lists);
        return;
    }
    ID3D12CommandList* lists[] = { tap->unwrap(tap->user, list) };
    queue->ExecuteCommandLists(1, lists);
    if (tap->submitted)
    {
        tap->submitted(tap->user, list);
    }
}

HRESULT signalTapped(ID3D12CommandQueue* queue, ID3D12Fence* fence, std::uint64_t value, const detail::NativeCommandListHook* tap)
{
    const HRESULT result = queue->Signal(fence, value);
    if (SUCCEEDED(result) && tap && tap->signaled)
    {
        tap->signaled(tap->user, queue, fence, value);
    }
    return result;
}

bool awaitGpuOutputTicket(const std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>& ticket, bool requireCopy, std::string& error, std::uint64_t* value = nullptr)
{
    if (!ticket)
    {
        if (!requireCopy)
            return true;
        error = "native GPU output has no admitted ticket";
        return false;
    }
    if (!ticket->AwaitRetirement(kFenceWaitTimeoutMs))
    {
        error = "native GPU output consumer copy did not retire";
        return false;
    }
    if (requireCopy && ticket->status() != rex::ui::d3d12::GpuGuestOutputTicket::Status::kCompleted)
    {
        error = "native GPU output was canceled before consumer copying";
        return false;
    }
    if (value)
        *value = ticket->copy_fence_value();
    return true;
}

// A title lease retires only by an actual consumer copy fence, or by
// cancellation before any consumer use.
bool awaitGpuOutputLease(const std::shared_ptr<NativeOutputLease>& lease, bool requireCopy, std::string& error, std::uint64_t* value = nullptr)
{
    if (!lease)
    {
        if (!requireCopy)
            return true;
        error = "native GPU output has no admitted lease";
        return false;
    }
    if (!lease->AwaitRetirement(std::chrono::milliseconds(kFenceWaitTimeoutMs)))
    {
        error = "native GPU output consumer copy did not retire";
        return false;
    }
    if (requireCopy && lease->State() != OutputLeaseState::Retired)
    {
        error = "native GPU output was canceled before consumer copying";
        return false;
    }
    if (value)
        *value = lease->CopySubmissionId();
    return true;
}

std::uint64_t resourceStorageBytes(ID3D12Device* device, ID3D12Resource* resource)
{
    const auto desc = resource->GetDesc();
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? desc.Width : D3D12ResourceAllocationBytes(device, desc);
}

struct ReplayOutputBundleKey
{
    std::uint32_t width         = 0;
    std::uint32_t height        = 0;
    DXGI_FORMAT   colorFormat   = DXGI_FORMAT_UNKNOWN;
    std::uint32_t sampleCount   = 0;
    std::uint32_t planeCount    = 0;
    std::uint64_t readbackBytes = 0;
    bool          includesGamma = false;

    bool operator==(const ReplayOutputBundleKey&) const = default;
};

} // namespace
#endif

#if defined(_WIN32)
struct SurfaceTextureCounts
{
    std::atomic<std::uint64_t> destroyed{ 0 };
};
#endif

struct NativeFrameResourceOwner
{
#if defined(_WIN32)
    ComPtr<ID3D12Resource>                resource;
    std::uint64_t                         resourceStorageBytes = 0;
    bool                                  castable             = false;
    std::uint64_t                         serial               = 0;
    std::shared_ptr<TextureReturns>       returns;
    std::shared_ptr<SurfaceTextureCounts> surfaceCounts;

    ~NativeFrameResourceOwner()
    {
        if (returns && resource)
            (void)returns->Post(pooledTextureKey(resource->GetDesc(), castable), resource, resourceStorageBytes);
        if (surfaceCounts && resource)
            surfaceCounts->destroyed.fetch_add(1, std::memory_order_relaxed);
    }
#endif
};

bool frameUsesTexture(const NativeRenderFrame& frame, std::uint64_t id)
{
    if (frame.outputTextureId == id)
        return true;
    for (const auto& pass : frame.passes)
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
            for (const auto& texture : pass.Draw(index).textures)
                if (texture.frameTextureId == id)
                    return true;
    return false;
}

struct NativeRenderFrameTextureVersion::Impl
{
    NativeRenderFrameTexture                             descriptor;
    std::weak_ptr<const void>                            generation;
    ID3D12CommandQueue*                                  queue      = nullptr;
    std::uint64_t                                        fenceValue = 0;
    std::weak_ptr<NativeFrameResourceOwner>              resource;
    std::weak_ptr<const NativeRenderFrameTextureVersion> canonical;
};

std::shared_ptr<const NativeRenderFrameTextureVersion> NativeRenderFrameTicket::Export(std::uint64_t persistentKey) const
{
    std::lock_guard lock(exportMutex);
    const auto      found = exports.find(persistentKey);
    return found == exports.end() ? nullptr : found->second;
}

struct NativeRendererD3D12::Impl
{
    detail::OwnedHeapBudget                                   ownedHeap;
    std::thread                                               rendererThread;
    std::mutex                                                stateMutex;
    std::condition_variable                                   stateCv;
    std::atomic<std::shared_ptr<const std::function<void()>>> completionNotify;
#if REREVVED_DEVELOPER
    std::atomic<std::uint64_t> completionGpuWakes{ 0 }, completionOtherNotifies{ 0 };
#endif
    bool                                                stopRequested           = false;
    bool                                                initializationDone      = false;
    bool                                                initializationSucceeded = false;
    bool                                                resizePending           = false;
    std::uint32_t                                       requestedWidth          = 0;
    std::uint32_t                                       requestedHeight         = 0;
    bool                                                runtimeFailed           = false;
    std::function<void()>                               requestDeferredQuit;
    std::atomic<bool>                                   initialized{ false };
    std::atomic<bool>                                   gpuObjectsAbandoned{ false };
    bool                                                drawStreamStarted       = false;
    bool                                                drawStreamPending       = false;
    bool                                                drawStreamInFlight      = false;
    bool                                                frameRecordingCancelled = false;
    std::string                                         initializationError;
    std::vector<NativeDrawReplayRecipe>                 drawStreamDraws;
    std::filesystem::path                               drawStreamSampleOutputPath;
    std::optional<NativeDrawStreamOutput>               drawStreamOutput;
    std::optional<NativeRenderFrame>                    drawStreamRenderFrame;
    bool                                                drawStreamPrefixRequest = false;
    bool                                                drawStreamHasPrefix     = false;
    std::optional<std::promise<NativeDrawReplayResult>> drawStreamPromise;

    struct TerminalRequest
    {
        std::shared_ptr<NativeRenderFrameTicket> ticket;
        std::promise<NativeDrawReplayResult>     recording;
        std::promise<NativeDrawReplayResult>     completion;
        std::atomic<bool>                        recordingSettled{ false }, completionSettled{ false }, submitted{ false };

        void SetRecording(NativeDrawReplayResult result)
        {
            if (!recordingSettled.exchange(true))
                recording.set_value(std::move(result));
        }

        void SetCompletion(NativeDrawReplayResult result)
        {
            if (!completionSettled.exchange(true))
                completion.set_value(std::move(result));
        }
    };

    std::shared_ptr<TerminalRequest> drawStreamTerminal;

    static constexpr std::uint64_t kOwnedByteBound      = 512ULL * 1024 * 1024;
    static constexpr std::size_t   kDirectHeldTerminals = 2;
    std::atomic<std::size_t>       directHeldLimit{ kDirectHeldTerminals };

    struct QueuedRequest
    {
        NativeRenderFrame                                   frame;
        std::optional<std::promise<NativeDrawReplayResult>> promise;
        std::shared_ptr<TerminalRequest>                    terminal;
        bool                                                prefix = false, allowAppend = false;
        std::uint64_t                                       directBytes = 0;
    };

    std::deque<QueuedRequest> drawStreamQueue;
    std::atomic<std::size_t>  drawStreamQueueDepth{ 1 };
    std::size_t               guestAdmissions  = 0;
    bool                      queuedPrefixOpen = false;
#if REREVVED_DEVELOPER
    std::atomic<std::uint64_t>                                                             streamQueueWaits{ 0 }, streamQueueWaitNanoseconds{ 0 }, streamFutureWaits{ 0 }, streamFutureWaitNanoseconds{ 0 };
    std::array<std::atomic<std::uint64_t>, 3>                                              streamQueueCauseWaits{}, streamQueueCauseNanoseconds{};
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kSlotHolds.size()> streamSlotHolds{};
    std::atomic<std::uint64_t>                                                             slotWaitStart{ 0 }, slotWaitEnd{ 0 };

    static std::uint64_t steadyNanoseconds(std::chrono::steady_clock::time_point time) noexcept
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
    }
#endif

    bool drawStreamSlotFilled() const noexcept
    {
        return drawStreamPromise.has_value() || drawStreamTerminal != nullptr;
    }

    std::size_t drawStreamHeld() const noexcept
    {
        return std::size_t(drawStreamSlotFilled()) + drawStreamQueue.size() + std::size_t(drawStreamInFlight);
    }

    void rebuildQueuedPrefixOpen()
    {
        queuedPrefixOpen = drawStreamHasPrefix;
        for (const auto& queued : drawStreamQueue)
            queuedPrefixOpen = queued.prefix;
    }

    template <class Ready>
    void waitCounted(std::unique_lock<std::mutex>& lock, Ready ready, [[maybe_unused]] std::size_t cause = 2)
    {
        if (ready())
            return;
#if REREVVED_DEVELOPER
        const auto start = std::chrono::steady_clock::now();
        if (cause == 0)
        {
            std::size_t queuedTerminals = 0;
            for (const auto& queued : drawStreamQueue)
                queuedTerminals += std::size_t(!queued.prefix);
            const std::array<std::size_t, NativeDrawReplayTimingStats::kSlotHolds.size()> held{
                std::size_t(drawStreamInFlight && directInFlightTerminal), std::size_t(drawStreamInFlight && !directInFlightTerminal), std::size_t(drawStreamSlotFilled() && !drawStreamPrefixRequest), std::size_t(drawStreamSlotFilled() && drawStreamPrefixRequest), queuedTerminals, drawStreamQueue.size() - queuedTerminals
            };
            for (std::size_t kind = 0; kind < held.size(); ++kind)
                streamSlotHolds[kind].fetch_add(held[kind], std::memory_order_relaxed);
            slotWaitEnd.store(0, std::memory_order_relaxed);
            slotWaitStart.store(steadyNanoseconds(start), std::memory_order_relaxed);
        }
#endif
        stateCv.wait(lock, ready);
#if REREVVED_DEVELOPER
        const auto end = std::chrono::steady_clock::now();
        if (cause == 0)
            slotWaitEnd.store(steadyNanoseconds(end), std::memory_order_relaxed);
        const auto waited = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        streamQueueWaits.fetch_add(1, std::memory_order_relaxed);
        streamQueueWaitNanoseconds.fetch_add(waited, std::memory_order_relaxed);
        streamQueueCauseWaits[cause].fetch_add(1, std::memory_order_relaxed);
        streamQueueCauseNanoseconds[cause].fetch_add(waited, std::memory_order_relaxed);
#endif
    }

    template <class Future>
    decltype(auto) getCounted(Future& future)
    {
#if REREVVED_DEVELOPER
        if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            const auto start = std::chrono::steady_clock::now();
            future.wait();
            streamFutureWaits.fetch_add(1, std::memory_order_relaxed);
            streamFutureWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
        }
#endif
        return future.get();
    }

    std::size_t directHeldTerminals() const noexcept
    {
        std::size_t held = std::size_t(drawStreamInFlight && directInFlightTerminal) + std::size_t(drawStreamSlotFilled() && !drawStreamPrefixRequest);
        for (const auto& queued : drawStreamQueue)
            held += std::size_t(!queued.prefix);
        return held;
    }

    // Waits for queue room and no admission. Defers an oversized direct request's refusal while an earlier
    // charge can still be released; sets tooLarge once none can, since a packet's own chain cannot end before it.
    bool awaitQueueRoom(std::unique_lock<std::mutex>& lock, bool packet = false, std::uint64_t directBytes = 0, bool* tooLarge = nullptr)
    {
        const auto unavailable = [&]
        {
            return !drawStreamStarted || stopRequested || runtimeFailed || gpuObjectsAbandoned.load(std::memory_order_acquire);
        };
        const auto slot = [&]
        {
            return directStream ? packet || directHeldTerminals() < directHeldLimit.load(std::memory_order_relaxed) : drawStreamHeld() < drawStreamQueueDepth.load(std::memory_order_relaxed);
        };
        const auto stuck = [&]
        {
            return directStream && !directFits(directBytes) && !directReleasePending();
        };
#if REREVVED_DEVELOPER
        const std::size_t cause = guestAdmissions != 0 ? 2 : !slot() ? 0
                                                                     : 1;
#else
        const std::size_t cause = 2;
#endif
        waitCounted(
            lock, [&]
            {
                return (guestAdmissions == 0 && slot() && (!directStream || directFits(directBytes) || stuck())) || unavailable();
            },
            cause);
        if (unavailable() || !initialized.load(std::memory_order_acquire))
            return false;
        if (stuck())
        {
            if (tooLarge)
                *tooLarge = true;
            return false;
        }
        return true;
    }

    void reserveDirect(std::uint64_t bytes) noexcept
    {
        if (!directStream)
            return;
        directChargeBytes.fetch_add(bytes, std::memory_order_relaxed);
        publishDirectCharge();
    }

    void refuseDirect(bool breaksChain)
    {
        if (!breaksChain)
            return;
        runtimeFailed = true;
        stopRequested = true;
        cancelQueuedRequests();
    }

    void cancelQueuedRequests()
    {
        NativeDrawReplayResult canceled;
        canceled.error = "native draw stream stopped before frame submission";
#if defined(_WIN32)
        canceled.submittedFenceValue = replayFenceValue;
#endif
        std::uint64_t reserved = 0;
        for (auto& queued : drawStreamQueue)
        {
            reserved += queued.directBytes;
            if (queued.promise)
                queued.promise->set_value(canceled);
            if (queued.terminal)
            {
                queued.terminal->SetRecording(canceled);
                queued.terminal->SetCompletion(canceled);
            }
        }
        drawStreamQueue.clear();
        drawStreamPending = drawStreamSlotFilled();
        if (reserved)
        {
            directChargeBytes.fetch_sub(reserved, std::memory_order_relaxed);
            publishDirectCharge();
        }
    }

    std::shared_ptr<TerminalRequest> recordingTerminalRequest;
    std::shared_ptr<TerminalRequest> activeTerminalRequest;
    std::function<void()>            beforeRequestTestHook;
    std::atomic<std::uint64_t>       ownedChargePublished{ 0 }, ownedChargePeak{ 0 };

    void publishOwnedCharge() noexcept
    {
        ownedChargePublished.store(ownedAdmissionBytes, std::memory_order_relaxed);
        if (ownedAdmissionBytes > ownedChargePeak.load(std::memory_order_relaxed))
            ownedChargePeak.store(ownedAdmissionBytes, std::memory_order_relaxed);
    }

    std::uint64_t                   ownedAdmissionBytes = 0, ownedAdmissionRevision = 0;
    std::optional<detail::OwnerSet> ownedAdmissionOwners;
    std::uint64_t                   ownedAdmissionFullCount = 0, ownedScanCeiling = 0, ownedLastScanFullCount = 0, ownedMaintenanceWork = 0;
    bool                            ownedRefreshRequested = false;
    std::string                     ownedCapacityError;
    bool                            ownedAdmissionBusy = false, ownedAdmissionSnapshotValid = false;
    std::atomic<std::uint64_t>      ownedStateWalks{ 0 }, ownedJoinWalks{ 0 };
    std::atomic<std::uint64_t>      replayHelperShaderCompilations{ 0 };
    std::atomic<std::uint64_t>      replayRootSignatureCreations{ 0 };
    std::atomic<std::uint64_t>      replayPipelineCreations{ 0 };
    std::atomic<std::uint64_t>      replayDescriptorHeapCreations{ 0 };
    std::atomic<std::uint64_t>      replayImmutableConstantCreations{ 0 };
    std::atomic<std::uint64_t>      replayOutputBundleCreations{ 0 };
    std::atomic<std::uint64_t>      replayOutputBundleReuses{ 0 };
    std::atomic<std::uint64_t>      replayDrawUploadCreations{ 0 };
    std::atomic<std::uint64_t>      replayDrawUploadReuses{ 0 };
    std::atomic<std::uint64_t>      replayTextureCreations{ 0 };
    std::atomic<std::uint64_t>      replayTextureReuses{ 0 };
    std::atomic<std::uint64_t>      replayTextureUploadCreations{ 0 };
    std::atomic<std::uint64_t>      replayTextureUploadReuses{ 0 };
    std::atomic<std::uint64_t>      replayTexturePayloadReuses{ 0 };
    std::atomic<std::uint64_t>      replayTexturePreparationCreations{ 0 };
    std::atomic<std::uint64_t>      replayTextureVersionReuses{ 0 };
    std::atomic<std::uint64_t>      replayDescriptorReuses{ 0 };
    std::atomic<std::uint64_t>      replayTextureContentReuses{ 0 };
    std::atomic<std::uint64_t>      replaySamplerTables{ 0 };
    std::atomic<std::uint64_t>      replaySamplerTableHits{ 0 };
    std::atomic<std::uint64_t>      replaySamplerTableFlushes{ 0 };
    std::atomic<std::uint64_t>      frameCpuTexturePayloadBytes{ 0 };
    std::atomic<std::uint64_t>      replayColorTargetCreations{ 0 };
    std::atomic<std::uint64_t>      replayColorTargetReuses{ 0 };
    std::atomic<std::uint64_t>      replayDepthTargetCreations{ 0 };
    std::atomic<std::uint64_t>      replayDepthTargetReuses{ 0 };
    std::atomic<std::uint64_t>      frameAttachmentReuses{ 0 };
    std::atomic<std::uint64_t>      frameAttachmentByteBound{ 0 };
    std::atomic<std::uint64_t>      attachmentSeamBytes{ 0 };
    std::atomic<std::uint64_t>      replayRecordedDraws{ 0 };
    std::atomic<std::uint64_t>      replayQueueSubmissions{ 0 };
    std::atomic<std::uint64_t>      replayChunkSubmissions{ 0 };
#if REREVVED_DEVELOPER
    std::atomic<std::uint64_t> replayRecordingNanoseconds{ 0 };
    std::atomic<std::uint64_t> replayTextureUploadNanoseconds{ 0 };
    std::atomic<std::uint64_t> replayDrawUploadNanoseconds{ 0 };
    std::atomic<std::uint64_t> replayFenceWaitNanoseconds{ 0 };
    std::atomic<std::uint64_t> replayPipelineNanoseconds{ 0 };
    std::atomic<std::uint64_t> surfaceConversions{ 0 }, surfaceConversionNanoseconds{ 0 };
    std::atomic<bool>          replayPipelineTiming{ false };
    static constexpr UINT      kGpuTimeSlots = 64;

    struct GpuTimePending
    {
        UINT          slot       = 0;
        std::uint64_t fenceValue = 0;
    };

    ComPtr<ID3D12QueryHeap>                   gpuTimeHeap;
    ComPtr<ID3D12Resource>                    gpuTimeReadback;
    UINT64                                    gpuTimeFrequency = 0;
    UINT                                      gpuTimeNext      = 0;
    std::deque<GpuTimePending>                gpuTimePending;
    std::deque<std::uint64_t>                 gpuTimeFrameEnds;
    std::uint64_t                             gpuTimeLastFence = 0;
    std::atomic<std::uint64_t>                replayGpuNanoseconds{ 0 }, replayGpuSubmissions{ 0 }, replayGpuFrames{ 0 };
    std::atomic<std::uint64_t>                streamBusyNanoseconds{ 0 };
    std::atomic<std::uint32_t>                streamThreadId{ 0 };
    std::array<std::atomic<std::uint64_t>, 2> replayResidentGeometryBytes{};
#endif
    std::atomic<bool> castableGuestWords{ false };
    using UploadedVertexOwners                              = std::unordered_map<const void*, std::weak_ptr<const std::vector<std::uint8_t>>>;
    static constexpr std::size_t kUploadedVertexOwners      = 4096;
    static constexpr std::size_t kUploadedVertexOwnerBucket = 2 * sizeof(void*);
    static constexpr std::size_t kUploadedVertexOwnerBytes  = sizeof(UploadedVertexOwners::value_type) + 4 * sizeof(void*) + sizeof(std::vector<std::uint8_t>) + 4 * sizeof(void*);
    UploadedVertexOwners         uploadedVertexOwners       = []
    {
        UploadedVertexOwners owners;
        owners.reserve(kUploadedVertexOwners);
        return owners;
    }();
#if REREVVED_DEVELOPER && defined(_WIN32)
    static constexpr std::size_t                    kChunkConstantSlots = 8 * kFrameCommandDraws;
    std::array<std::uint64_t, kChunkConstantSlots>  chunkConstantHashes{};
    std::size_t                                     chunkConstantCount = 0;
    std::array<std::uint64_t, 3>                    chunkPreviousConstants{};
    std::array<const std::vector<std::uint8_t>*, 3> chunkPreviousBlocks{};
    std::weak_ptr<const std::vector<std::uint8_t>>  lastVertexOwner;
    const void*                                     lastVertexData = nullptr;
    std::array<std::atomic<std::uint64_t>, 3>       replayConstantRepeatPreviousBytes{}, replayConstantRepeatChunkBytes{};
    std::atomic<std::uint64_t>                      replayTextureDescriptorReuses{ 0 }, replayTextureSrvWrites{ 0 }, replayRtvWrites{ 0 }, replaySrvTableReuses{ 0 }, replayTextureSetMemoHits{ 0 };
    static_assert(std::has_single_bit(kChunkConstantSlots));
#endif

    enum ResidencySeam
    {
        SeamInit,
        SeamDetach,
        SeamShutdown,
        SeamFailure,
        SeamCount
    };

    std::unique_ptr<vertex_residency::VertexResidency> vertexResidency;
    std::unique_ptr<vertex_residency::IndexResidency>  indexResidency;
#if defined(_WIN32)
    std::array<ComPtr<ID3D12Resource>, 4>                                     residencyChunks;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 4>                                  residencyChunkAddresses{};
    std::array<ComPtr<ID3D12Resource>, vertex_residency::kIndexChunkCount>    indexChunks;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, vertex_residency::kIndexChunkCount> indexChunkAddresses{};
#endif
    std::uint64_t residencyGeneration = 0, indexResidencyGeneration = 0;
    bool          indexInitFailed = false;
#if REREVVED_DEVELOPER
    vertex_residency::Counters                                        residencyRetiredTotals;
    static constexpr std::size_t                                      kResidencyFallbackReasons = vertex_residency::kReasonCount;
    std::atomic<std::uint64_t>                                        residentHits{ 0 }, residentBytesAvoided{ 0 }, residentMisses{ 0 }, residentCopyBytes{ 0 }, residentFallbacks{ 0 };
    std::array<std::atomic<std::uint64_t>, kResidencyFallbackReasons> residentFallbackReasons{};
    std::atomic<std::uint64_t>                                        residentEvictions{ 0 }, residentExpiries{ 0 }, residentClears{ 0 }, residentUploadFailures{ 0 }, residentInitFailures{ 0 };
    std::atomic<std::uint64_t>                                        residentFootprint{ 0 }, residentEntries{ 0 }, residentPayloadBytes{ 0 }, residentRetiredBytes{ 0 };
    vertex_residency::Counters                                        indexRetiredTotals;
    std::atomic<std::uint64_t>                                        residentIndexHits{ 0 }, residentIndexBytesAvoided{ 0 }, residentIndexMisses{ 0 }, residentIndexCopyBytes{ 0 }, residentIndexFallbacks{ 0 };
    std::array<std::atomic<std::uint64_t>, kResidencyFallbackReasons> residentIndexFallbackReasons{};
    std::atomic<std::uint64_t>                                        residentIndexEvictions{ 0 }, residentIndexExpiries{ 0 }, residentIndexClears{ 0 }, residentIndexUploadFailures{ 0 }, residentIndexInitFailures{ 0 };
    std::atomic<std::uint64_t>                                        residentIndexFootprint{ 0 }, residentIndexEntries{ 0 }, residentIndexPayloadBytes{ 0 }, residentIndexRetiredBytes{ 0 };
#endif
    std::atomic<std::uint64_t>                        residencyBarriers{ 0 }, residencyAdmissions{ 0 }, residencyPreBarriers{ 0 };
    std::array<std::atomic<std::uint64_t>, SeamCount> residencySeamEntries{ ~std::uint64_t(0), ~std::uint64_t(0), ~std::uint64_t(0), ~std::uint64_t(0) };
    // Faults 1-2 fail metadata/chunk setup; 3-5 fail staging/close/signal, 6
    // scheduling, 7 clears keys, 8 throws on the next draw.
    std::atomic<int> residencyInitFault{ 0 }, residencyStagingFault{ 0 }, residencyCloseFault{ 0 }, residencySignalFault{ 0 }, residencySchedulingFault{ 0 }, residencyClearFault{ 0 }, residencyThrowFault{ 0 };

    // Per-stage prior constant block holds recipe bytes and arena address while
    // recording. Arena epoch changes whenever storage may be rewritten/swapped,
    // invalidating every older block.
#if defined(_WIN32)
    struct UploadedConstants
    {
        const std::vector<std::uint8_t>* source  = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS        address = 0;
        std::uint64_t                    epoch   = 0;
    };

    std::array<UploadedConstants, 3> uploadedConstants{};
#endif
    std::uint64_t frameUploadEpoch = 1;

#if REREVVED_DEVELOPER && defined(_WIN32)
    void resetChunkConstants() noexcept
    {
        if (chunkConstantCount)
            chunkConstantHashes.fill(0);
        chunkConstantCount = 0;
        chunkPreviousConstants.fill(0);
        chunkPreviousBlocks.fill(nullptr);
    }
#else
    void resetChunkConstants() noexcept
    {
    }
#endif

#if REREVVED_DEVELOPER && defined(_WIN32)
    // Whether the chunk already held this nonzero hash. The table stops
    // taking hashes at three quarters, so a probe always reaches a hole.
    bool noteChunkConstant(std::uint64_t hash) noexcept
    {
        for (std::size_t slot = hash & (kChunkConstantSlots - 1);; slot = (slot + 1) & (kChunkConstantSlots - 1))
        {
            if (chunkConstantHashes[slot] == hash)
                return true;
            if (!chunkConstantHashes[slot])
            {
                if (4 * (chunkConstantCount + 1) <= 3 * kChunkConstantSlots)
                {
                    chunkConstantHashes[slot] = hash;
                    ++chunkConstantCount;
                }
                return false;
            }
        }
    }
#endif

    std::atomic<std::uint64_t> frameCpuTextureOwnedBytes{ 0 }, pipelineCacheBytes{ 0 };

    bool                       directStream = false, directInFlightTerminal = false;
    std::atomic<std::uint64_t> directChargeBytes{ 0 }, directDeleterBytes{ 0 }, directStructureBytes{ 0 };
    std::atomic<std::uint64_t> ownedSeamBytes{ 0 };
    std::atomic<std::uint64_t> heapSeamBytes{ 0 };
    std::uint64_t              directAdmittedBytes = 0, directChainBytes = 0;

    std::uint64_t directPersistentBytes() const noexcept
    {
        return detail::OwnedAdd(detail::OwnedAdd(detail::OwnedAdd(frameCpuTextureOwnedBytes.load(std::memory_order_relaxed), pipelineCacheBytes.load(std::memory_order_relaxed)),
                                                 directStructureBytes.load(std::memory_order_relaxed)),
                                ownedSeamBytes.load(std::memory_order_relaxed));
    }

    std::uint64_t directOwnedBytes() const noexcept
    {
        return detail::OwnedAdd(detail::OwnedAdd(directChargeBytes.load(std::memory_order_relaxed), directPersistentBytes()),
                                ownedHeap.live.load(std::memory_order_relaxed));
    }

    static bool directFits(std::uint64_t bytes) noexcept
    {
        return bytes <= kOwnedByteBound;
    }

    bool directSyncIdle() const noexcept
    {
#if defined(_WIN32)
        return !drawStreamPending && !drawStreamInFlight && !ownedAdmissionBusy && !admissionImports;
#else
        return !drawStreamPending && !drawStreamInFlight && !ownedAdmissionBusy;
#endif
    }

    bool directReleasePending() const noexcept
    {
        return directHeldTerminals() || directDeleterBytes.load(std::memory_order_relaxed);
    }

    void publishDirectCharge() noexcept
    {
        ownedAdmissionBytes = detail::OwnedAdd(directChargeBytes.load(std::memory_order_relaxed), directPersistentBytes());
        publishOwnedCharge();
    }

    void releaseDirect(std::uint64_t bytes)
    {
        {
            std::lock_guard lock(stateMutex);
            directChargeBytes.fetch_sub(bytes, std::memory_order_relaxed);
            directDeleterBytes.fetch_sub(bytes, std::memory_order_relaxed);
            publishDirectCharge();
        }
        stateCv.notify_all();
    }

    enum RecordingPhase : std::size_t
    {
        PhaseSetup,
        PhaseTextures,
        PhaseTextureCompare,
        PhaseTextureUpload,
        PhaseTextureRetain,
        PhaseSamplers,
        PhaseDrawUpload,
        PhaseViews,
        PhasePipeline,
        PhaseDraw,
        PhaseTail,
    };

#if REREVVED_DEVELOPER
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kRecordingPhases.size()> replayRecordingPhaseNanoseconds{};
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kDrawUploadKinds.size()> replayDrawUploadBytes{};
    std::atomic<std::uint64_t>                                                                   replayTexturePrepareNanoseconds{ 0 };
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kStreamStages.size()>    replayStageNanoseconds{}, replayStageSlotWaitNanoseconds{}, replayStageFenceWaitNanoseconds{};
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kUploadSplits.size()>    replayUploadSplitNanoseconds{};
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kBindKinds.size()>       replayBindCounts{}, replayBindRepeats{}, replayBindSkips{};
    std::atomic<std::uint64_t>                                                                   replayPipelineLookups{ 0 }, replayPipelineLookupSteps{ 0 };

    enum StreamStage : std::size_t
    {
        StageOther,
        StageRetire,
        StageAdmission,
        StageFrameSetup,
        StageAttachments,
        StageCpuTextures,
        StageUploads,
        StageAcquire,
        StageDraw,
        StageClears,
        StageResolves,
        StageSubmit,
        StagePresent,
        StageWait,
        StagePost,
        StageIdle,
        StageReadbacks,
        StagePrefix,
        StageExport,
        StagePassLoop,
        StageForecast,
        StageIdleGpu,
    };

    static_assert(StageIdleGpu + 1 == NativeDrawReplayTimingStats::kStreamStages.size());
#if defined(_WIN32)
    std::size_t                           stageCurrent = StageOther;
    std::chrono::steady_clock::time_point stageSince{};
    std::uint32_t                         stageEpochSeen = 0;
    std::atomic<std::uint32_t>            stageEpoch{ 1 };

    class StageScope
    {
    public:
        StageScope(Impl& renderer, std::size_t stage) noexcept
        {
            if (!renderer.replayPipelineTiming.load(std::memory_order_relaxed) || GetCurrentThreadId() != renderer.streamThreadId.load(std::memory_order_relaxed))
                return;
            renderer_      = &renderer;
            const auto now = std::chrono::steady_clock::now();
            if (const auto epoch = renderer.stageEpoch.load(std::memory_order_relaxed); renderer.stageEpochSeen != epoch)
            {
                renderer.stageEpochSeen = epoch;
                renderer.stageCurrent   = StageOther;
                renderer.stageSince     = now;
            }
            previous_ = renderer.stageCurrent;
            renderer.chargeStage(now);
            renderer.stageCurrent = stage;
        }

        ~StageScope()
        {
            if (!renderer_)
                return;
            renderer_->chargeStage(std::chrono::steady_clock::now());
            renderer_->stageCurrent = previous_;
        }

        StageScope(const StageScope&)            = delete;
        StageScope& operator=(const StageScope&) = delete;

    private:
        Impl*       renderer_ = nullptr;
        std::size_t previous_ = StageOther;
    };

    void chargeStage(std::chrono::steady_clock::time_point now) noexcept
    {
        replayStageNanoseconds[stageCurrent].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - stageSince).count()), std::memory_order_relaxed);
        if (const auto waitStart = slotWaitStart.load(std::memory_order_relaxed))
        {
            const auto waitEnd = slotWaitEnd.load(std::memory_order_relaxed);
            const auto from    = std::max(waitStart, steadyNanoseconds(stageSince));
            const auto to      = waitEnd ? std::min(waitEnd, steadyNanoseconds(now)) : steadyNanoseconds(now);
            if (to > from)
                replayStageSlotWaitNanoseconds[stageCurrent].fetch_add(to - from, std::memory_order_relaxed);
        }
        if (const auto overlap = diagnostics::fenceWaitWindows.Overlap(steadyNanoseconds(stageSince), steadyNanoseconds(now)))
            replayStageFenceWaitNanoseconds[stageCurrent].fetch_add(overlap, std::memory_order_relaxed);
        stageSince = now;
    }

    struct BindTrack
    {
        bool                                     valid = false;
        const void*                              owner = nullptr;
        D3D12_VIEWPORT                           viewport{};
        D3D12_RECT                               scissor{};
        const void*                              rootSignature = nullptr;
        const void*                              pipeline      = nullptr;
        std::array<std::size_t, 4>               targets{};
        bool                                     depth         = false;
        std::uint32_t                            stencilRef    = 0;
        D3D12_GPU_VIRTUAL_ADDRESS                vertexAddress = 0, indexAddress = 0;
        UINT                                     vertexBytes = 0, vertexStride = 0, indexBytes = 0;
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, 3> constants{};
        UINT64                                   textureTable = 0, samplerTable = 0;
    } bindTrack;
#endif
    // Held by a timed draw while it publishes its phases, upload bytes and texture outcomes, so a
    // ReplayTimingStats snapshot holds all of them or none.
    std::mutex replayTimingMutex;
#endif

    enum TextureOutcome : std::size_t
    {
        TextureRepeat,
        TextureMatch,
        TextureFrame,
        TextureNew,
        TextureChanged,
        TextureUnretained,
        TextureUncached,
    };

#if REREVVED_DEVELOPER
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayTimingStats::kTextureOutcomes.size()> replayTextureOutcomes{}, replayTextureOutcomeBytes{};

    bool recordingTimed = false;

    std::uint32_t recordingSampleSeen = 0, recordingSampleEpoch = 0;
    std::uint32_t recordingSamplePick  = 0;
    std::uint64_t recordingSampleState = 0;

#if defined(_WIN32)
    bool prepareFrameCpuTexturesTimed(const NativeRenderFrame& frame, std::string& error, bool keepUnused, bool preserveRecorded)
    {
        if (!recordingTimed || !(recordingTimed = replayPipelineTiming.load(std::memory_order_relaxed)))
            return prepareFrameCpuTextures(frame, error, keepUnused, preserveRecorded);
        const auto start    = std::chrono::steady_clock::now();
        const bool prepared = prepareFrameCpuTextures(frame, error, keepUnused, preserveRecorded);
        replayTexturePrepareNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
        return prepared;
    }
#endif
#elif defined(_WIN32)
    bool prepareFrameCpuTexturesTimed(const NativeRenderFrame& frame, std::string& error, bool keepUnused, bool preserveRecorded)
    {
        return prepareFrameCpuTextures(frame, error, keepUnused, preserveRecorded);
    }
#endif

    void notifyStream()
    {
        stateCv.notify_all();
#if defined(_WIN32)
        std::lock_guard eventLock(requestEventMutex);
        if (requestEvent)
            SetEvent(requestEvent);
#endif
    }

    void notifyCompletion(bool gpuWake = false) noexcept
    {
        try
        {
            if (const auto hook = completionNotify.load(std::memory_order_acquire))
                (*hook)();
        }
        catch (...)
        {
        }
#if REREVVED_DEVELOPER
        (gpuWake ? completionGpuWakes : completionOtherNotifies).fetch_add(1, std::memory_order_relaxed);
#else
        static_cast<void>(gpuWake);
#endif
    }

#if defined(_WIN32)
    ComPtr<IDXGIFactory6>                                                     factory;
    ComPtr<IDXGIAdapter1>                                                     adapter;
    ComPtr<ID3D12Device>                                                      device;
    ComPtr<ID3D12Device10>                                                    castingDevice;
    ComPtr<ID3D12CommandQueue>                                                queue;
    ComPtr<IDXGISwapChain3>                                                   swapChain;
    ComPtr<ID3D12DescriptorHeap>                                              rtvHeap;
    std::array<ComPtr<ID3D12Resource>, kFrameCount>                           backBuffers;
    std::array<ComPtr<ID3D12CommandAllocator>, kFrameCount>                   allocators;
    ComPtr<ID3D12GraphicsCommandList>                                         commandList;
    const detail::NativeCommandListHook*                                      tap       = nullptr;
    const detail::NativeCommandListHook*                                      bufferTap = nullptr;
    ComPtr<ID3D12Fence>                                                       fence;
    std::shared_ptr<D3D12GpuTimeline>                                         publishTimeline;
    ComPtr<ID3D12Device>                                                      sharedStreamDevice;
    NativeGpuOutputPublisher                                                  streamOutputPublisher;
    NativeTitleOutputPublisher                                                streamTitlePublisher;
    std::atomic<std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>>        gpuOutputTicket;
    std::atomic<std::shared_ptr<NativeOutputLease>>                           gpuOutputLease;
    std::array<FrameGpuOutputSlot, NativeRendererD3D12::MaxPendingGpuOutputs> frameGpuOutputs;
    std::size_t                                                               frameGpuOutputIndex = 0;
    FrameGpuOutputSlot*                                                       recordingGpuOutput  = nullptr;
    ComPtr<ID3D12InfoQueue>                                                   replayInfoQueue;
    std::array<std::uint64_t, kFrameCount>                                    fenceValues{};
    std::uint64_t                                                             nextFenceValue = 1;
    HANDLE                                                                    fenceEvent     = nullptr;
    HANDLE                                                                    terminalEvent  = nullptr;
    HANDLE                                                                    requestEvent   = nullptr;
    std::mutex                                                                requestEventMutex;
    // No terminal frame retires a prefix, so this wakes the completion worker when the stream fence reaches a
    // recorded prefix's value. The event closes with the others, after the drain.
    HANDLE                                                          gpuWakeEvent  = nullptr;
    HANDLE                                                          gpuWakeSignal = nullptr;
    std::thread                                                     gpuWakeThread;
    std::mutex                                                      gpuWakeMutex;
    std::deque<std::uint64_t>                                       gpuWakeValues;
    static constexpr std::size_t                                    kGpuWakeCap = 256;
    bool                                                            gpuWakeStop = false;
    void                                                            startGpuWake();
    void                                                            stopGpuWake() noexcept;
    void                                                            queueGpuWake(std::uint64_t value) noexcept;
    void                                                            gpuWakeMain();
    std::uint32_t                                                   rtvStride       = 0;
    const ID3D12Device*                                             incrementDevice = nullptr;
    std::array<std::uint32_t, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> incrementSizes{};

    void clearDescriptorIncrements() noexcept
    {
        incrementDevice = nullptr;
        incrementSizes.fill(0);
    }

    std::uint32_t descriptorIncrement(D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
    {
        if (incrementDevice != device.Get())
        {
            for (std::uint32_t index = 0; index < incrementSizes.size(); ++index)
                incrementSizes[index] = device->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(index));
            incrementDevice = device.Get();
        }
        return incrementSizes[type];
    }

    D3D12BindingCounters atomicBindingCounters() noexcept
    {
        D3D12BindingCounters counters;
        counters.heapCreations    = &replayDescriptorHeapCreations;
        counters.descriptorReuses = &replayDescriptorReuses;
        counters.samplerTableHits = &replaySamplerTableHits;
        counters.samplerTables    = &replaySamplerTables;
        return counters;
    }

    D3D12Bindings bindings(const D3D12BindingCounters& counters, const detail::NativeCommandListHook* listTap = nullptr) noexcept
    {
        return { device.Get(), descriptorIncrement(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), descriptorIncrement(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER), skipNullCubeSrv, counters, listTap };
    }

    D3D12Bindings bindings() noexcept
    {
        return bindings(atomicBindingCounters());
    }

    std::uint32_t width  = 0;
    std::uint32_t height = 0;

    // Unknown live-device completion detaches every outstanding owner.
    ComPtr<ID3D12RootSignature>                                                  replayCopyRootSignature;
    std::array<ComPtr<ID3D12RootSignature>, kNativeDrawReplayTextureSlots + 1>   replayDrawRootSignatures;
    ComPtr<ID3DBlob>                                                             replayCopyVertexShader;
    ComPtr<ID3DBlob>                                                             replayCopyPixelShader;
    ComPtr<ID3DBlob>                                                             replayResolvePixelShader;
    ComPtr<ID3DBlob>                                                             replayGammaShader;
    ComPtr<ID3DBlob>                                                             replaySingleSampleGammaShader;
    ComPtr<ID3DBlob>                                                             replayDepthReadShader;
    ComPtr<ID3DBlob>                                                             replaySingleSampleDepthReadShader;
    ComPtr<ID3DBlob>                                                             replayDepthCopyShader;
    ComPtr<ID3DBlob>                                                             frameResolveShader;
    ComPtr<ID3DBlob>                                                             frameResolveSingleShader;
    std::map<std::pair<std::uint32_t, DXGI_FORMAT>, ComPtr<ID3D12PipelineState>> frameResolvePipelines;
    ComPtr<ID3D12RootSignature>                                                  frameGuestWordRootSignature;
    std::array<ComPtr<ID3DBlob>, 4>                                              frameGuestWordShaders;
    std::map<std::pair<std::uint32_t, bool>, ComPtr<ID3D12PipelineState>>        frameGuestWordPipelines;
    ComPtr<ID3DBlob>                                                             surfaceDepthShader;
    ComPtr<ID3D12PipelineState>                                                  surfaceDepthPipeline;
    std::map<std::uint64_t, ComPtr<ID3D12Resource>>                              frameTextures;

    struct RetainedFrameTexture
    {
        NativeRenderFrameTexture                               descriptor;
        ComPtr<ID3D12Resource>                                 resource;
        std::shared_ptr<NativeFrameResourceOwner>              owner;
        std::shared_ptr<const NativeRenderFrameTextureVersion> version;
    };

    struct PinnedFrameTexture
    {
        NativeRenderFrameTexture                  descriptor;
        std::shared_ptr<NativeFrameResourceOwner> owner;
    };

    using FrameImports = std::map<std::uint64_t, PinnedFrameTexture>;
    FrameImports        drawStreamImports, recordingImports;
    const FrameImports* admissionImports              = nullptr;
    const FrameImports* ownedAdmissionSnapshotImports = nullptr;

    // Held passes move without copying, so their draw storage, whose
    // addresses key inline payloads, stays where the packet recorded it.
    static_assert(std::is_nothrow_move_constructible_v<NativeRenderFramePass>);

    struct RecordedRenderPrefix
    {
        explicit RecordedRenderPrefix(detail::OwnedHeapBudget* budget)
        : validation(NativeRenderFramePrefixState(budget))
        {
        }

        NativeRenderFramePrefixState          validation;
        std::size_t                           passCount = 0;
        std::vector<NativeRenderFramePass>    passes;
        std::vector<NativeRenderFrameTexture> textures;
        bool                                  identityAttachments = false, typedGuestWords = false;
        bool                                  joined = false;
    };

    std::optional<RecordedRenderPrefix> recordedRenderPrefix;

    struct RetiredDeleter
    {
        struct Retired
        {
            std::optional<NativeRenderFrame>    frame;
            std::optional<RecordedRenderPrefix> prefix;
            std::uint64_t                       charge   = 0;
            bool                                terminal = false;
        };

        static_assert(std::is_nothrow_move_assignable_v<Retired>, "Trim moves an entry out of the queue without throwing");

        Impl*                   renderer = nullptr;
        std::mutex              mutex;
        std::condition_variable ready;
        std::deque<Retired>     retired;
        bool                    stopping   = false;
        bool                    paused     = false;
        std::size_t             terminals  = 0;
        std::size_t             peak       = 0;
        std::uint64_t           overflowed = 0;
        std::thread             thread;

        ~RetiredDeleter()
        {
            Drain();
        }

        // Terminal frames waiting are bounded by the terminals a stream holds plus its two frame contexts; past it the
        // pusher destroys the oldest itself.
        static constexpr std::size_t kBacklog = 4 + 2;

        void Push(Retired value)
        {
            {
                std::lock_guard lock(mutex);
                if (!thread.joinable())
                    thread = std::thread([this]
                                         {
                                             Run();
                                         });
                retired.push_back(std::move(value));
                terminals += retired.back().terminal ? 1 : 0;
                peak = std::max(peak, retired.size());
            }
            ready.notify_one();
            // The queue owns the charge from here and nothing below throws, so the caller never releases a charge the queue still owns.
            Trim();
        }

        void Trim() noexcept
        {
            for (;;)
            {
                Retired oldest;
                {
                    std::lock_guard lock(mutex);
                    if (terminals <= kBacklog)
                        return;
                    oldest = std::move(retired.front());
                    retired.pop_front();
                    if (oldest.terminal)
                    {
                        --terminals;
                        ++overflowed;
                    }
                }
                const auto charge = oldest.charge;
                oldest.frame.reset();
                oldest.prefix.reset();
                if (charge)
                    renderer->releaseDirect(charge);
            }
        }

        void Pause(bool value)
        {
            {
                std::lock_guard lock(mutex);
                paused = value;
            }
            ready.notify_one();
        }

        void Drain()
        {
            {
                std::lock_guard lock(mutex);
                if (!thread.joinable())
                    return;
                stopping = true;
            }
            ready.notify_one();
            thread.join();
            std::lock_guard lock(mutex);
            stopping = false;
        }

        void Run()
        {
            std::unique_lock lock(mutex);
            for (;;)
            {
                ready.wait(lock, [&]
                           {
                               return stopping || (!retired.empty() && !paused);
                           });
                if (retired.empty())
                    return;
                auto batch = std::move(retired);
                retired.clear();
                terminals = 0;
                lock.unlock();
                std::uint64_t charge = 0;
                for (const auto& value : batch)
                    charge += value.charge;
                batch.clear();
                if (charge)
                    renderer->releaseDirect(charge);
                lock.lock();
            }
        }
    };

    RetiredDeleter                                retiredDeleter{ this };
    std::map<std::uint64_t, RetainedFrameTexture> retainedFrameTextures;

    // Replaced or released owners retire after the recorded queue fence. surfaceMutex is a leaf lock: admission imports under stateMutex.
    struct StoredSurface
    {
        NativeRenderFrameTexture                  descriptor;
        std::shared_ptr<NativeFrameResourceOwner> owner;
    };

    mutable std::mutex                                                              surfaceMutex;
    std::map<std::uint64_t, StoredSurface>                                          surfaceStore;
    std::deque<std::pair<std::uint64_t, std::shared_ptr<NativeFrameResourceOwner>>> surfaceRetires;
    std::atomic<bool>                                                               surfacesRetiring{ false };
    std::atomic<bool>                                                               surfacesUsed{ false };
    void                                                                            storeFrameSurfaces(const NativeRenderFrame& frame);
    void                                                                            retireSurfaces();
    std::map<std::uint64_t, std::shared_ptr<NativeFrameResourceOwner>>              frameTextureOwners;
    std::map<std::uint32_t, ComPtr<ID3D12Resource>>                                 frameColorSnapshots;
    std::vector<ReplayHelperPipelineCacheEntry>                                     replayHelperPipelineCache;
    std::vector<IndexedGuestPipelineEntry>                                          replayGuestPipelineCache;
    std::vector<IndexedGuestPipelineEntry>                                          frameGuestPipelineCache;
    GuestPipelineHints                                                              replayGuestPipelineHints;
    GuestPipelineHints                                                              frameGuestPipelineHints;
    std::uint64_t                                                                   guestPipelineSerial = 0;
    std::vector<std::uint8_t>                                                       guestPipelineStateScratch;
    std::uint64_t                                                                   frameRecordings = 0;
    UploadPool                                                                      uploadPool{ [this](std::uint64_t bytes)
                                                                                                {
                               auto buffer = CreateNativeUploadBuffer(device.Get(), bytes, nullptr);
                               if (buffer && bufferTap && bufferTap->bufferCreated)
                                   pendingUploadReports.push_back(bytes);
                               return buffer;
                           } };
    std::vector<std::uint64_t> pendingUploadReports;

    void reportPooledUploads()
    {
        for (const auto bytes : pendingUploadReports)
            ReportD3D12BufferCreated(bufferTap, MakeD3D12BufferRequest({ bytes, kNativeUploadBufferUsage, NativeBufferMemory::Upload }));
        pendingUploadReports.clear();
    }

    TexturePool                texturePool;
    TexturePool                attachmentPool;
    std::atomic<std::uint64_t> attachmentRetainedPeak{ 0 };
#if REREVVED_DEVELOPER
    PoolMissLog<PooledTextureKey>                                                                   attachmentMisses;
    std::atomic<std::uint64_t>                                                                      attachmentMissFrames{ 0 };
    std::array<std::atomic<std::uint64_t>, NativeDrawReplayCacheStats::kAttachmentTakeSites.size()> attachmentSiteMisses{};
    std::atomic<std::uint64_t>                                                                      attachmentCreations{ 0 }, attachmentCreateNanoseconds{ 0 };

    void countAttachmentCreate(DevClockPoint started) noexcept
    {
        attachmentCreations.fetch_add(1, std::memory_order_relaxed);
        attachmentCreateNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()),
                                              std::memory_order_relaxed);
    }
#else
    void countAttachmentCreate(DevClockPoint) noexcept
    {
    }
#endif

    TexturePool                     resolvePool;
    std::shared_ptr<TextureReturns> resolveReturns = std::make_shared<TextureReturns>();

    void drainResolveReturns() noexcept
    {
        resolveReturns->Drain(resolvePool, nextFenceValue, [](ComPtr<ID3D12Resource>& resource) noexcept
                              {
                                  resource->AddRef();
                                  return resource->Release() == 1;
                              });
    }

    ComPtr<ID3D12Resource> takeResolvePooled(const NativeTextureDesc& desc, std::uint64_t& bytes) noexcept
    {
        drainResolveReturns();
        const auto completed = fence ? fence->GetCompletedValue() : 0;
        auto       taken     = resolvePool.Take(pooledTextureKey(desc), completed == UINT64_MAX ? 0 : completed);
        bytes                = taken.bytes;
        return std::move(taken.resource);
    }

    TexturePool                           surfacePool;
    std::shared_ptr<TextureReturns>       surfaceReturns = std::make_shared<TextureReturns>();
    std::shared_ptr<SurfaceTextureCounts> surfaceCounts  = std::make_shared<SurfaceTextureCounts>();
    std::atomic<std::uint64_t>            surfaceCreations{ 0 };
    bool                                  surfacePooling = false;
    std::atomic<bool>                     surfacePoison{ false };
    std::array<ComPtr<ID3D12Resource>, 2> surfaceFill;

    void drainSurfaceReturns() noexcept
    {
        surfaceReturns->Drain(surfacePool, nextFenceValue, [this](ComPtr<ID3D12Resource>& resource) noexcept
                              {
                                  resource->AddRef();
                                  if (resource->Release() == 1)
                                      return true;
                                  surfaceCounts->destroyed.fetch_add(1, std::memory_order_relaxed);
                                  return false;
                              });
    }

    ComPtr<ID3D12Resource> takeSurfacePooled(const NativeTextureDesc& desc, std::uint64_t& bytes) noexcept
    {
        drainSurfaceReturns();
        const auto completed = fence ? fence->GetCompletedValue() : 0;
        auto       taken     = surfacePool.Take(pooledTextureKey(desc), completed == UINT64_MAX ? 0 : completed);
        bytes                = taken.bytes;
        return std::move(taken.resource);
    }

    bool ensureSurfaceFill(bool poison, const FrameCommandBatch& owner, std::string& error);
    void recordSurfaceFill(ID3D12GraphicsCommandList* commandList, ID3D12Resource* texture, NativeTextureFormat format, bool poison);

    // A buffer drained now is reused only after the GPU passed every copy into it.
    ReadbackPool                     readbackPool;
    std::shared_ptr<ReadbackReturns> readbackReturns = std::make_shared<ReadbackReturns>();
    bool                             readbackPooling = false;
    std::atomic<std::uint64_t>       readbackCreations{ 0 };

    void drainReadbackReturns() noexcept
    {
        readbackReturns->Drain(readbackPool, nextFenceValue, [](ComPtr<ID3D12Resource>&) noexcept
                               {
                                   return true;
                               });
    }

    ComPtr<ID3D12Resource> takePooledReadback(UINT64 bytes) noexcept
    {
        if (!readbackPooling)
            return {};
        drainReadbackReturns();
        const auto completed = fence ? fence->GetCompletedValue() : 0;
        return std::move(readbackPool.Take(bytes, completed == UINT64_MAX ? 0 : completed).resource);
    }

    bool createReadbackBuffer(UINT64 bytes, ComPtr<ID3D12Resource>& buffer, const detail::NativeCommandListHook* tap)
    {
        if (FAILED(CreateD3D12Buffer(device.Get(), { bytes, kNativeBufferCopyDest, NativeBufferMemory::Readback }, buffer, tap)))
            return false;
        readbackCreations.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void returnReadbackBuffer(ComPtr<ID3D12Resource>& buffer, UINT64 bytes) noexcept
    {
        if (readbackPooling && buffer)
            (void)readbackPool.Return(bytes, std::move(buffer), std::max<UINT64>(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT), 0);
    }

    struct VersionTexture
    {
        std::weak_ptr<const NativeDrawReplayTextureVersion> version;
        ComPtr<ID3D12Resource>                              resource;
        std::uint64_t                                       bytes = 0, lastUseFence = 0, lastUse = 0, recording = 0;
        bool                                                staged = false, open = false;
        std::uint64_t                                       serial = 0;
    };

    struct VersionTextureRelease
    {
        std::uint64_t          fence = 0;
        ComPtr<ID3D12Resource> resource;
        std::uint64_t          bytes = 0;
    };

    using VersionTextures = std::map<const NativeDrawReplayTextureVersion*, VersionTexture>;
    VersionTextures                                    versionTextures;
    std::vector<const NativeDrawReplayTextureVersion*> versionTexturesOpen;
    std::vector<VersionTextureRelease>                 versionTextureReleases;
    std::uint64_t                                      versionTextureBytes = 0, versionTextureClock = 0;
    std::size_t                                        versionTextureEntryLimit = 0;
    std::uint64_t                                      textureStoreGeneration   = 0;
#if REREVVED_DEVELOPER
    std::mutex                                           textureTableTraceMutex;
    std::atomic<bool>                                    textureTableTraceOn{ false };
    std::vector<NativeTextureTableTraceEntry>            textureTableTrace;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> textureUploadTrace;
#endif
    bool                       versionTextureStore = true;
    std::atomic<std::uint64_t> versionTextureHits{ 0 }, versionTextureUploads{ 0 }, versionTextureEvictions{ 0 }, versionTextureHeldBytes{ 0 };
    std::atomic<std::uint64_t> poolFrameTicks{ 0 };

    static const std::shared_ptr<const NativeDrawReplayTextureVersion>* storedVersion(const NativeDrawReplayTexture& texture, const NativeDrawReplayTextureBinding* binding) noexcept
    {
        const auto& version = binding ? binding->textureVersion : texture.textureVersion;
        if (!version || !version->MatchesOwner(version) || texture.textureVersion.get() != version.get() || texture.textureVersion.owner_before(version) ||
            version.owner_before(texture.textureVersion))
            return nullptr;
        const auto  layout  = binding ? binding->ResourceLayout() : NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
        const auto  payload = texture.payloadBytes();
        const auto& kept    = *version->Payload();
        if (!(version->Layout() == layout) || payload.data() != kept.data() || payload.size() != kept.size())
            return nullptr;
        return &version;
    }

    void noteVersionTextureBytes() noexcept
    {
        versionTextureHeldBytes.store(versionTextureBytes, std::memory_order_relaxed);
    }

    void evictVersionTexture(VersionTextures::iterator found) noexcept
    {
        ++textureStoreGeneration;
        auto& entry = found->second;
        versionTextureBytes -= entry.bytes;
        if (entry.resource && !texturePool.Return(pooledTextureKey(entry.resource->GetDesc()), std::move(entry.resource), entry.bytes, entry.lastUseFence))
        {
            // Reserved first, so a failed allocation leaves the resource here
            // until its fence completes, or leaked when that wait fails.
            try
            {
                versionTextureReleases.reserve(versionTextureReleases.size() + 1);
                versionTextureReleases.push_back({ entry.lastUseFence, std::move(entry.resource), entry.bytes });
            }
            catch (const std::bad_alloc&)
            {
                if (!waitForFence(entry.lastUseFence))
                    (void)entry.resource.Detach();
            }
        }
        versionTextures.erase(found);
        versionTextureEvictions.fetch_add(1, std::memory_order_relaxed);
        noteVersionTextureBytes();
    }

    VersionTexture* findVersionTexture(const std::shared_ptr<const NativeDrawReplayTextureVersion>& version) noexcept
    {
        const auto found = versionTextures.find(version.get());
        if (found == versionTextures.end())
            return nullptr;
        auto& entry = found->second;
        if (!entry.version.expired() && !entry.version.owner_before(version) && !version.owner_before(entry.version))
            return &entry;
        if (!entry.open)
            evictVersionTexture(found);
        return nullptr;
    }

    void useVersionTexture(const NativeDrawReplayTextureVersion* key, VersionTexture& entry)
    {
        entry.lastUse = ++versionTextureClock;
        if (!entry.open)
        {
            versionTexturesOpen.push_back(key);
            entry.open = true;
        }
    }

    void publishVersionTextures(std::uint64_t fenceValue) noexcept
    {
        for (const auto* key : versionTexturesOpen)
            if (const auto found = versionTextures.find(key); found != versionTextures.end())
            {
                found->second.open = found->second.staged = false;
                found->second.lastUseFence                = fenceValue;
            }
        versionTexturesOpen.clear();
    }

    void discardVersionTextures() noexcept
    {
        ++textureStoreGeneration;
        for (const auto* key : versionTexturesOpen)
            if (const auto found = versionTextures.find(key); found != versionTextures.end())
            {
                if (found->second.staged)
                {
                    versionTextureBytes -= found->second.bytes;
                    versionTextures.erase(found);
                }
                else
                    found->second.open = false;
            }
        versionTexturesOpen.clear();
        noteVersionTextureBytes();
    }

    void trimVersionTextures() noexcept
    {
        while (versionTextureEntryLimit && versionTextures.size() > versionTextureEntryLimit)
        {
            auto oldest = versionTextures.end();
            for (auto entry = versionTextures.begin(); entry != versionTextures.end(); ++entry)
                if (!entry->second.open && (oldest == versionTextures.end() || entry->second.lastUse < oldest->second.lastUse))
                    oldest = entry;
            if (oldest == versionTextures.end())
                return;
            evictVersionTexture(oldest);
        }
    }

    void releaseVersionTextures() noexcept
    {
        const auto completed = fence ? fence->GetCompletedValue() : 0;
        if (completed != UINT64_MAX)
            std::erase_if(versionTextureReleases, [&](const VersionTextureRelease& release)
                          {
                              return release.fence <= completed;
                          });
    }

    void sweepVersionTextures() noexcept
    {
        releaseVersionTextures();
        for (auto entry = versionTextures.begin(); entry != versionTextures.end();)
            if (!entry->second.open && entry->second.version.expired())
                evictVersionTexture(entry++);
            else
                ++entry;
        trimVersionTextures();
    }

    std::uint64_t pooledReturnFence() const noexcept
    {
        return replaySubmissionInFlight ? nextFenceValue : 0;
    }

    bool holdPooled(TexturePool& pool, ComPtr<ID3D12Resource>& resource, std::uint64_t bytes = 0) noexcept
    {
        if (!resource)
            return true;
        const auto desc = resource->GetDesc();
        if (!bytes)
            bytes = D3D12ResourceAllocationBytes(device.Get(), desc);
        const auto key = pooledTextureKey(desc);
#if REREVVED_DEVELOPER
        if (&pool == &attachmentPool)
            attachmentMisses.Returned(key, attachmentMissFrames.load(std::memory_order_relaxed));
#endif
        return pool.Return(key, std::move(resource), bytes, pooledReturnFence());
    }

    void returnPooled(TexturePool& pool, ComPtr<ID3D12Resource>& resource, std::uint64_t bytes = 0) noexcept
    {
        if (!holdPooled(pool, resource, bytes))
            resource.Reset();
    }

    ComPtr<ID3D12Resource> takePooled(TexturePool& pool, const NativeTextureDesc& desc, std::uint64_t* bytes = nullptr, bool clearPass = false) noexcept
    {
        const auto completed = fence ? fence->GetCompletedValue() : 0;
        const auto key       = pooledTextureKey(desc);
        auto       taken     = pool.Take(key, completed == UINT64_MAX ? 0 : completed);
        if (bytes)
            *bytes = taken.bytes;
#if REREVVED_DEVELOPER
        if (!taken.resource && &pool == &attachmentPool)
        {
            attachmentMisses.Missed(key, attachmentMissFrames.load(std::memory_order_relaxed));
            const std::size_t site = (clearPass ? 0 : 2) + ((desc.usage & kNativeTextureDepthTarget) ? 1 : 0);
            attachmentSiteMisses[site].fetch_add(1, std::memory_order_relaxed);
            // A log failure drops the report; it must not leave this noexcept take.
            if (pool.ReportDue())
                try
                {
                    REXLOG_INFO("Native attachment pool: {}", pool.Report());
                }
                catch (...)
                {
                }
        }
#else
        static_cast<void>(clearPass);
#endif
        return std::move(taken.resource);
    }

    std::array<ReplayDrawResources, kReplayBatchDraws>     replayDrawSlots;
    std::vector<ReplayDrawResources>                       frameDrawSlots;
    const std::size_t                                      frameCommandOwners     = frameCommandOwnersDefault();
    const std::size_t                                      frameBatchDraws        = kFrameCommandDraws * frameCommandOwners;
    const std::size_t                                      frameSamplerEntries    = frameSamplerEntriesFor(frameCommandOwners);
    const std::size_t                                      frameSamplerTableBytes = frameSamplerTableBytesFor(frameSamplerEntries);
    std::array<FrameCommandBatch, kMaxFrameCommandBatches> frameCommandBatches;
    UploadLease                                            frameUploadArena;
    std::vector<ComPtr<ID3D12Resource>>                    frameRetiredUploads;
    std::vector<std::shared_ptr<const D3D12RawReadback>>   frameRetiredReadbacks;
    std::vector<UploadLease>                               frameRetiredUploadLeases;
    std::uint8_t*                                          frameUploadMapped             = nullptr;
    std::size_t                                            frameUploadCursor             = 0;
    bool                                                   frameUploadPrepared           = false;
    std::uint64_t                                          frameCpuTextureFootprintBytes = 0;
    using FrameCpuTextureLayout                                                          = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, NativeDrawReplayTextureFormat, NativeDrawReplayTextureDimension>;
    using FrameCpuTextureKey                                                             = std::pair<FrameCpuTextureLayout, std::uintptr_t>;

    static FrameCpuTextureKey frameCpuTextureKey(const NativeDrawReplayTexture& texture, const NativeDrawReplayTextureBinding* binding = nullptr)
    {
        const auto* identity = texture.sharedBytes ? texture.sharedBytes.get() : &texture.bytes;
        const auto  layout   = binding ? binding->ResourceLayout() : NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
        return { { layout.width, layout.height, layout.mipLevels, layout.format, layout.dimension },
                 reinterpret_cast<std::uintptr_t>(identity) };
    }

    struct FrameCpuTexture
    {
        ComPtr<ID3D12Resource>                                resource;
        UploadLease                                           upload;
        std::uint64_t                                         resourceStorageBytes = 0;
        std::uint64_t                                         resourceSerial       = 0;
        std::shared_ptr<const ReplayTexturePreparation>       preparation;
        std::shared_ptr<const NativeDrawReplayTextureVersion> uploadedVersion;
        std::shared_ptr<const NativeDrawReplayTextureVersion> reservedRecordingVersion;
        bool                                                  reservationConflict = false;
        bool                                                  recorded = false, recordedShared = false;
        bool                                                  priorKey = false;
        std::unique_ptr<std::uint8_t[]>                       uploadedBytes;
        std::size_t                                           uploadedSize = 0;

        std::uint64_t RetainedPayloadBytes() const noexcept
        {
            return uploadedSize + (uploadedVersion ? uploadedVersion->MetadataBytes() + uploadedVersion->Payload()->size() : 0);
        }

        std::uint64_t RetainedOwnedBytes() const noexcept
        {
            return RetainedPayloadBytes() + (uploadedVersion ? sizeof(std::vector<std::uint8_t>) : 0) + (preparation ? preparation->StorageBytes() : 0);
        }
    };

    template <class Context>
    void uncountCpuTextures(const Context& context, bool retiredOnly) noexcept
    {
        const auto uncount = [&](const FrameCpuTexture& texture)
        {
            frameCpuTexturePayloadBytes.fetch_sub(texture.RetainedPayloadBytes(), std::memory_order_relaxed);
            frameCpuTextureOwnedBytes.fetch_sub(texture.RetainedOwnedBytes(), std::memory_order_relaxed);
        };
        if (!retiredOnly)
            for (const auto& [key, texture] : context.frameCpuTextures)
                uncount(texture);
        for (const auto& texture : context.frameRetiredCpuTextures)
            uncount(texture);
    }

    std::map<FrameCpuTextureKey, FrameCpuTexture> frameCpuTextures;
    std::vector<FrameCpuTexture>                  frameRetiredCpuTextures;
    ComPtr<ID3D12Resource>                        replayGammaConstants;

    static bool retainsPayload(const FrameCpuTexture& texture, std::span<const std::uint8_t> payload)
    {
        if (texture.uploadedVersion)
        {
            const auto& kept = *texture.uploadedVersion->Payload();
            return kept.size() == payload.size() && (kept.data() == payload.data() || std::equal(payload.begin(), payload.end(), kept.begin()));
        }
        return texture.uploadedBytes && texture.uploadedSize == payload.size() && std::equal(payload.begin(), payload.end(), texture.uploadedBytes.get());
    }

    ComPtr<ID3D12Resource>                replayGammaTarget;
    ComPtr<ID3D12Resource>                replayInitialSample0;
    ComPtr<ID3D12Resource>                replayInitialSample1;
    ComPtr<ID3D12Resource>                replayInitialSample0Upload;
    ComPtr<ID3D12Resource>                replayInitialSample1Upload;
    std::array<ComPtr<ID3D12Resource>, 4> replayColorTargets;
    ComPtr<ID3D12Resource>                replayResolvedTarget;
    ComPtr<ID3D12Resource>                replayReadback;
    ComPtr<ID3D12Resource>                replayDepthTarget;
    bool                                  replayDepthInitialized = false;
    bool                                  frameAttachmentCaching = false;
    std::vector<ReplayColorAttachments>   frameColorAttachmentCache;
    std::vector<ReplayDepthAttachment>    frameDepthAttachmentCache;
    bool                                  activeColorPresented = false, activeDepthPresented = false;
    ComPtr<ID3D12DescriptorHeap>          replayDsvHeap;
    ID3D12Resource*                       replayDsvResource = nullptr;
    std::array<ComPtr<ID3D12Resource>, 2> replayInitialDepth;
    std::array<ComPtr<ID3D12Resource>, 2> replayInitialDepthUpload;
    ComPtr<ID3D12DescriptorHeap>          replayRtvHeap;
    ReplayColorRtvCache                   replayRtvCache;
    bool                                  rtvWriteCache   = false;
    bool                                  srvTableReuse   = false;
    bool                                  textureSetMemo  = false;
    bool                                  skipNullCubeSrv = false;
    ComPtr<ID3D12Resource>                replayCopyConstants;
    ComPtr<ID3D12Resource>                replayResolveConstants;
    ComPtr<ID3D12Resource>                replayResolveConstantsSample3;
    ReplayOutputBundleKey                 replayOutputBundleKey;
    bool                                  skipDeadDrawSetup        = false;
    bool                                  replayOutputBundleValid  = false;
    std::uint64_t                         replayFenceValue         = 0;
    bool                                  replaySubmissionInFlight = false;

    // Names each texture resource a draw slot's views may hold: frame CPU
    // textures, stored versions and frame texture owners draw from it, so a
    // serial stays unique across both frame contexts and all three kinds.
    std::uint64_t textureResourceSerial = 0;

    struct FrameContext
    {
        FrameContext()                                                                               = default;
        FrameContext(FrameContext&&)                                                                 = default;
        FrameContext&                                                      operator=(FrameContext&&) = default;
        std::map<std::uint64_t, ComPtr<ID3D12Resource>>                    frameTextures;
        std::map<std::uint64_t, std::shared_ptr<NativeFrameResourceOwner>> frameTextureOwners;
        std::optional<RecordedRenderPrefix>                                recordedRenderPrefix;
        std::map<std::uint32_t, ComPtr<ID3D12Resource>>                    frameColorSnapshots;
        UploadLease                                                        frameUploadArena;
        std::vector<ComPtr<ID3D12Resource>>                                frameRetiredUploads;
        std::vector<std::shared_ptr<const D3D12RawReadback>>               frameRetiredReadbacks;
        std::vector<UploadLease>                                           frameRetiredUploadLeases;
        std::uint8_t*                                                      frameUploadMapped             = nullptr;
        std::size_t                                                        frameUploadCursor             = 0;
        bool                                                               frameUploadPrepared           = false;
        std::uint64_t                                                      frameCpuTextureFootprintBytes = 0;
        std::map<FrameCpuTextureKey, FrameCpuTexture>                      frameCpuTextures;
        std::vector<FrameCpuTexture>                                       frameRetiredCpuTextures;
        ComPtr<ID3D12Resource>                                             replayGammaConstants, replayGammaTarget;
        ComPtr<ID3D12Resource>                                             replayInitialSample0, replayInitialSample1, replayInitialSample0Upload, replayInitialSample1Upload;
        std::array<ComPtr<ID3D12Resource>, 4>                              replayColorTargets;
        ComPtr<ID3D12Resource>                                             replayResolvedTarget, replayReadback, replayDepthTarget;
        bool                                                               replayDepthInitialized = false, frameAttachmentCaching = false;
        std::vector<ReplayColorAttachments>                                frameColorAttachmentCache;
        std::vector<ReplayDepthAttachment>                                 frameDepthAttachmentCache;
        bool                                                               activeColorPresented = false, activeDepthPresented = false;
        ComPtr<ID3D12DescriptorHeap>                                       replayDsvHeap, replayRtvHeap;
        ReplayColorRtvCache                                                replayRtvCache;
        ID3D12Resource*                                                    replayDsvResource = nullptr;
        std::array<ComPtr<ID3D12Resource>, 2>                              replayInitialDepth, replayInitialDepthUpload;
        ComPtr<ID3D12Resource>                                             replayCopyConstants, replayResolveConstants, replayResolveConstantsSample3;
        ReplayOutputBundleKey                                              replayOutputBundleKey;
        bool                                                               replayOutputBundleValid = false, replaySubmissionInFlight = false;
        std::uint64_t                                                      replayFenceValue = 0;
    };

    std::array<FrameContext, 2> frameContexts;
    std::size_t                 activeFrameContext = 0, nextCommandOwner = 0;
    std::shared_ptr<const void> rendererGeneration = std::make_shared<int>(0);

    struct SubmittedFrame
    {
        std::size_t                           context    = 0;
        std::uint64_t                         fenceValue = 0;
        std::vector<NativeRenderFrameTexture> textures;
        std::shared_ptr<TerminalRequest>      request;
        NativeDrawReplayResult                result;
        FrameGpuOutputSlot*                   output = nullptr;
        ComPtr<ID3D12Resource>                rawReadback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT    rawFootprint{};
        UINT64                                rawBytes = 0;
    };

    std::deque<SubmittedFrame>         submittedFrames;
    bool                               deferFrameCompletion   = false;
    bool                               detachingFrameContexts = false;
    std::vector<ID3D12Resource*>       detachedRetiredUploads;
    FrameGpuOutputSlot*                submittedGpuOutput = nullptr;
    ComPtr<ID3D12Resource>             submittedRawReadback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT submittedRawFootprint{};
    UINT64                             submittedRawBytes = 0;

    void        switchFrameContext(std::size_t index);
    bool        retireSubmittedFrames(bool wait, std::string& error, bool cancelable = false);
    static bool mapRawReadback(ID3D12Resource* readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, UINT64 bytes, NativeDrawReplayResult& result);
    void        pruneFramePipelines();
    bool        acquireFrameContext(std::string& error);

    void settlePoolReturns() noexcept
    {
        drainResolveReturns();
        drainSurfaceReturns();
        if (readbackPooling)
            drainReadbackReturns();
        if (const auto done = fence ? fence->GetCompletedValue() : 0; done != UINT64_MAX)
        {
            uploadPool.Reclaim(done);
            texturePool.Reclaim(done);
            attachmentPool.Reclaim(done);
            resolvePool.Reclaim(done);
            surfacePool.Reclaim(done);
            readbackPool.Reclaim(done);
        }
    }

    void endPoolFrame() noexcept
    {
        poolFrameTicks.fetch_add(1, std::memory_order_relaxed);
        uploadPool.NextFrame();
        texturePool.NextFrame();
        attachmentPool.NextFrame();
        resolvePool.NextFrame();
        surfacePool.NextFrame();
        readbackPool.NextFrame();
    }
    enum class StorageDomain
    {
        Upload,
        Texture,
        Attachment,
        Owned
    };
    const NativeRenderFrame*                recordingFrameLease       = nullptr;
    std::uint64_t                           ownedRecordingReservation = 0;
    std::uint64_t                           ownedRawOwnerOccurrences  = 0;
    void                                    visitOwnedBytes(detail::OwnedVisitor visitor, bool stateLocked = false);
    std::pair<std::uint64_t, std::uint64_t> censusOwnedBytes(bool stateLocked = false);
    void                                    ensureOwnerHeap(std::uint64_t work, bool stateLocked = false, bool retainGrowth = true);
    void                                    cancelRecordingCpuReservation();
    void                                    reserveRecordingCpuTextures(const NativeRenderFrame& frame);
    std::uint64_t                           retainedStorageBytes(StorageDomain domain, detail::OwnerSet* uniqueOwners = nullptr, bool stateLocked = false);
    void                                    noteAttachmentStorage();
    void                                    refreshOwnedAdmission();
    void                                    serviceOwnedRefresh();
    bool                                    awaitOwnedSnapshot(std::unique_lock<std::mutex>& lock, std::string& error, bool onWorker);
    bool                                    admitTerminalInputs(const NativeRenderFrame& frame, std::unique_lock<std::mutex>& lock, std::string& error, bool onWorker);
    bool                                    awaitOwnedAdmission(const NativeRenderFrame& frame, FrameImports& imports, std::unique_lock<std::mutex>& lock, std::string& error, bool terminalTicket = false, bool onWorker = false, bool refusePrefix = false);

    struct FrameOwnerForecast
    {
        std::uint64_t occurrences = 0, cpuKeys = 0, metadata = 0, prefixGrowth = 0, prefixPeak = 0;
        std::size_t   legacyKeyCapacity                           = 0;
        bool          operator==(const FrameOwnerForecast&) const = default;
    };

    bool forecastAtAdmission = false, forecastVerify = false;
#if REREVVED_DEVELOPER
    mutable std::atomic<std::uint64_t> replayForecastVerified{ 0 }, replayForecastMismatches{ 0 };
#endif
    FrameOwnerForecast                        frameMetadataReservation(const NativeRenderFrame& frame, bool requestOnly = false) const;
    FrameOwnerForecast                        walkFrameMetadataReservation(const NativeRenderFrame& frame, bool requestOnly, bool fromAdmission) const;
    bool                                      importFrameTexture(const NativeRenderFrameTexture& texture, std::string& error);
    std::shared_ptr<NativeFrameResourceOwner> resolveImportOwner(const NativeRenderFrameTexture& texture, std::string& error);
    bool                                      pinFrameImports(const NativeRenderFrame& frame, FrameImports& imports, std::string& error);
    bool                                      admitDirect(const NativeRenderFrame& frame, FrameImports& imports, std::unique_lock<std::mutex>& lock, std::string& error, bool charge, bool refusePrefix);
    std::uint64_t                             directFrameBytes(const NativeRenderFrame& frame);
    std::uint64_t                             directDrawBytes(const std::vector<NativeDrawReplayRecipe>& draws);
    bool                                      awaitDirectFit(std::uint64_t bytes, std::unique_lock<std::mutex>& lock, std::string& error);
    void                                      chargeDirectAdmission(std::uint64_t bytes);
    void                                      refreshDirectStructure();
    void                                      exportFrameTextures(const NativeRenderFrame& frame, const std::shared_ptr<TerminalRequest>& request);

    bool waitForFence(std::uint64_t value, bool cancelable = false)
    {
        const auto completedValue = fence->GetCompletedValue();
        if (completedValue == std::numeric_limits<std::uint64_t>::max())
        {
            return logDeviceRemoval("fence status", DXGI_ERROR_DEVICE_REMOVED);
        }
        if (value == 0 || completedValue >= value)
        {
            return true;
        }
        const HRESULT result = fence->SetEventOnCompletion(value, fenceEvent);
        if (FAILED(result))
        {
            return logDeviceRemoval("fence event", result);
        }
        STREAM_STAGE(*this, StageWait);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFenceWaitTimeoutMs);
        for (;;)
        {
            if (cancelable)
            {
                std::lock_guard lock(stateMutex);
                if (stopRequested)
                {
                    frameRecordingCancelled = true;
                    return false;
                }
            }
            // A canceled older registration can signal this shared event.
            // Only the requested actual fence value proves this owner's drain.
            const auto actual = fence->GetCompletedValue();
            if (actual == std::numeric_limits<std::uint64_t>::max())
                return logDeviceRemoval("fence completion", DXGI_ERROR_DEVICE_REMOVED);
            if (actual >= value)
                return true;
            const auto  remaining  = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            HANDLE      events[]   = { fenceEvent, requestEvent };
            const DWORD waitResult = remaining <= 0 ? WAIT_TIMEOUT : cancelable && requestEvent ? WaitForMultipleObjects(2, events, FALSE, static_cast<DWORD>(remaining))
                                                                                                : WaitForSingleObject(fenceEvent, static_cast<DWORD>(remaining));
            if (waitResult == WAIT_TIMEOUT)
            {
                REXLOG_ERROR("Native D3D12 fence wait timed out after {} ms", kFenceWaitTimeoutMs);
                const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
                if (FAILED(reason))
                    REXLOG_ERROR("Native D3D12 device removed after fence timeout: HRESULT 0x{:08X}", static_cast<std::uint32_t>(reason));
                return false;
            }
            if (waitResult != WAIT_OBJECT_0 && !(cancelable && requestEvent && waitResult == WAIT_OBJECT_0 + 1))
            {
                REXLOG_ERROR("Native D3D12 fence wait failed: Win32 error {}", GetLastError());
                return false;
            }
        }
    }

    bool waitForGpu()
    {
        const std::uint64_t value  = nextFenceValue++;
        const HRESULT       result = queue->Signal(fence.Get(), value);
        if (FAILED(result))
        {
            return logDeviceRemoval("queue signal", result);
        }
        return waitForFence(value);
    }

    void releaseBackBuffers()
    {
        for (auto& buffer : backBuffers)
        {
            buffer.Reset();
        }
    }

    bool createBackBuffers()
    {
        const D3D12_CPU_DESCRIPTOR_HANDLE heapStart =
            rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (std::uint32_t index = 0; index < kFrameCount; ++index)
        {
            const HRESULT result =
                swapChain->GetBuffer(index, IID_PPV_ARGS(&backBuffers[index]));
            if (FAILED(result))
            {
                return logFailure("swap-chain buffer", result);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE handle = heapStart;
            handle.ptr += static_cast<SIZE_T>(index) * rtvStride;
            device->CreateRenderTargetView(backBuffers[index].Get(), nullptr, handle);
        }
        return true;
    }

    bool logDeviceRemoval(const char* operation, HRESULT result)
    {
        REXLOG_ERROR("Native D3D12 {} failed: HRESULT 0x{:08X}", operation, static_cast<std::uint32_t>(result));
        const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
        if (FAILED(reason))
        {
            REXLOG_ERROR("Native D3D12 device removed: HRESULT 0x{:08X}",
                         static_cast<std::uint32_t>(reason));
        }
        return false;
    }

    void drainReplayInfoQueue(const char* operation)
    {
        if (!replayInfoQueue)
        {
            return;
        }

        constexpr UINT64 kMaxReportedMessages = 64;
        constexpr SIZE_T kMaxMessageBytes     = 64U * 1024U;
        const UINT64     messageCount         = replayInfoQueue->GetNumStoredMessages();
        const UINT64     reportCount          = std::min(messageCount, kMaxReportedMessages);
        for (UINT64 index = 0; index < reportCount; ++index)
        {
            SIZE_T  messageBytes = 0;
            HRESULT result       = replayInfoQueue->GetMessage(index, nullptr, &messageBytes);
            if (FAILED(result) || messageBytes < sizeof(D3D12_MESSAGE) ||
                messageBytes > kMaxMessageBytes)
            {
                REXLOG_ERROR("Native D3D12 replay InfoQueue [{}] message {} could not be sized: "
                             "HRESULT 0x{:08X}, bytes {}",
                             operation,
                             index,
                             static_cast<std::uint32_t>(result),
                             messageBytes);
                continue;
            }

            std::vector<std::uint8_t> storage(messageBytes);
            auto*                     message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            result                            = replayInfoQueue->GetMessage(index, message, &messageBytes);
            if (FAILED(result))
            {
                REXLOG_ERROR("Native D3D12 replay InfoQueue [{}] message {} could not be read: "
                             "HRESULT 0x{:08X}",
                             operation,
                             index,
                             static_cast<std::uint32_t>(result));
                continue;
            }
            REXLOG_ERROR("Native D3D12 replay InfoQueue [{}] severity={} id={} {}",
                         operation,
                         static_cast<std::uint32_t>(message->Severity),
                         static_cast<std::uint32_t>(message->ID),
                         message->pDescription ? message->pDescription : "<no description>");
        }
        if (messageCount > reportCount)
        {
            REXLOG_ERROR("Native D3D12 replay InfoQueue [{}] omitted {} additional messages",
                         operation,
                         messageCount - reportCount);
        }
        replayInfoQueue->ClearStoredMessages();
    }

    bool                            compileCachedReplayShader(const char*       source,
                                                              const char*       entryPoint,
                                                              const char*       profile,
                                                              ComPtr<ID3DBlob>& bytecode);
    bool                            ensureReplayDescriptorHeaps(ReplayDrawResources& draw);
    bool                            writeColorRtv(std::uint32_t slot, ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle);
    bool                            clearRenderFramePass(const NativeRenderFramePass& pass, FrameCommandBatch& owner, std::string& error);
    bool                            copyFrameColorBits(std::uint32_t sourcePass, bool restore, FrameCommandBatch& owner, std::string& error);
    ReplayHelperPipelineCacheEntry* getReplayHelperPipelines(
        std::uint32_t                        sampleCount,
        DXGI_FORMAT                          colorFormat,
        const detail::NativeCommandListHook* listTap,
        std::string&                         error);
    bool                      ensureReplayDrawRootSignature(std::uint32_t textureCount,
                                                            std::string&  error);
    std::vector<std::uint8_t> makeReplayGuestPipelineKey(const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount) const;
    void                      clearReplayOutputBundle();
    void                      detachReplayOutputBundle();
    void                      clearReplayCache();
    void                      detachReplayCache();

    bool                   initializeOnRendererThread(std::uintptr_t nativeWindow,
                                                      std::uint32_t  initialWidth,
                                                      std::uint32_t  initialHeight);
    bool                   initializeDeviceAndCommandObjects(bool replayDiagnostics);
    bool                   initializeHeadlessOnRendererThread(std::uint32_t initialWidth,
                                                              std::uint32_t initialHeight);
    bool                   resizeOnRendererThread(std::uint32_t width, std::uint32_t height);
    bool                   presentOnRendererThread();
    NativeDrawReplayResult executeOffscreenReplayOnRendererThread(
        const NativeDrawReplayRecipe& recipe, bool preserveTargets = false, bool readback = true, const std::array<std::uint32_t, 256>* gamma = nullptr, std::vector<std::uint8_t>* outputBytes = nullptr, std::size_t batchSlot = 0, bool finishBatch = true, ReplayDrawResources* frameDraw = nullptr, FrameCommandBatch* frameBatch = nullptr, const NativeDrawReplayAdmission* admission = nullptr, bool recordingRecipeCharged = false);
    bool prepareFrameCommandBatch(FrameCommandBatch& batch, std::string& error);
#if REREVVED_DEVELOPER
    void beginGpuTime(FrameCommandBatch& batch);
    void endGpuTime(FrameCommandBatch& batch);
    void markGpuTimeFrame();
    void harvestGpuTimes();
#endif
    bool submitFrameCommandBatch(FrameCommandBatch& batch, std::string& error);
    bool completeFrameCommands(std::string& error);
    bool prepareFrameUploads(const NativeRenderFrame& frame, std::string& error, bool terminal = true, std::size_t firstPass = 0);
    bool readReplayOutput(const NativeDrawReplayRecipe& recipe, bool gamma, std::vector<std::uint8_t>& output, std::string& error);
    void detachReplayGpuObjects();
    bool ensureFrameGuestWordPipeline(std::uint32_t sampleCount, bool depth, const detail::NativeCommandListHook* listTap, std::string& error);
    bool resolveFrameTexture(const NativeRenderFrameResolve& resolve,
                             const NativeRenderFrameTexture& destination,
                             ReplayDrawResources&            resources,
                             FrameCommandBatch&              owner,
                             std::string&                    error);
    bool prepareFrameCpuTextures(const NativeRenderFrame& frame, std::string& error, bool keepUnused = false, bool preserveRecorded = false);
    bool prepareFrameAttachmentCache(const NativeRenderFrame& frame, std::string& error, bool keepUnused = false);
    void activateFrameColorAttachments(const ReplayAttachmentKey& key);

    void initializeVertexResidency();
    void releaseVertexResidency();
    void initializeIndexResidency();
    void releaseIndexResidency();
    void clearVertexResidency(ResidencySeam seam);
#if REREVVED_DEVELOPER
    void publishVertexResidency();
#else
    void publishVertexResidency() noexcept
    {
    }
#endif
    void          beginResidencyPacket();
    void          endResidencyPacket(bool success);
    std::uint64_t residencyCompleted() const;

    bool                 frameBatchFull(const FrameCommandBatch& owner, std::size_t ownerSlots, std::size_t ownerCommands, std::size_t commands, bool descriptors);
    ReplayDrawResources& frameDrawSlot(FrameCommandBatch& owner, std::size_t ownerIndex, std::size_t slot);

    void                                                                           activateFrameDepthAttachment(const ReplayAttachmentKey& key, bool restoreInitialized = false);
    bool                                                                           recordRawReadback(std::uint64_t textureId, FrameCommandBatch& owner, std::string& error);
    bool                                                                           recordSurfaceAssembly(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, FrameCommandBatch& owner, std::string& error);
    bool                                                                           ensureFrameGuestWordRootSignature(std::string& error);
    bool                                                                           recordSurfaceConversion(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, ReplayDrawResources& resources, FrameCommandBatch& owner, std::string& error);
    bool                                                                           frameIdentityAttachments = false;
    bool                                                                           framePassPresented       = false;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<const D3D12RawReadback>>> recordingRawReadbacks;
    mutable std::mutex                                                             rawReadbackMutex;
    std::vector<std::weak_ptr<const D3D12RawReadback>>                             liveRawReadbacks;

    ReplayAttachmentKey frameKey(ReplayAttachmentKey key) const
    {
        key.presented = framePassPresented;
        return key;
    }

    ReplayAttachmentKey currentColorKey() const
    {
        auto key      = replayColorKey(replayColorTargets);
        key.presented = activeColorPresented;
        return key;
    }

    ReplayAttachmentKey currentDepthKey() const
    {
        auto key      = replayAttachmentKey(replayDepthTarget.Get());
        key.presented = activeDepthPresented;
        return key;
    }

    NativeDrawReplayResult recordRenderFramePrefix(const NativeRenderFrame& prefix);
    void                   holdRecordedPrefixPasses(NativeRenderFrame& packet, NativeDrawReplayResult& result);
    bool                   joinRecordedPrefix(NativeRenderFrame& tail, std::unique_lock<std::mutex>& lock, std::string& error);
    bool                   matchesRenderFramePrefix(const NativeRenderFrame& frame, std::string& error);
    bool                   refusesRenderFrame(const NativeRenderFrame& frame, std::string& error);
    bool                   recordRenderFramePasses(const NativeRenderFrame& frame, std::size_t firstPass, FrameCommandBatch*& owner, std::size_t& ownerIndex, std::size_t& ownerSlots, std::size_t& ownerCommands, std::string& error);
    NativeDrawReplayResult executeRenderFrame(const NativeRenderFrame& frame);
    bool                   awaitGpuOutput(bool requireCopy, std::string& error, std::uint64_t* value = nullptr);
    bool                   awaitFrameGpuOutputs(std::string& error);
    void                   shutdownOnRendererThread();
#endif
};

NativeRendererD3D12::NativeRendererD3D12()
: impl(std::make_unique<Impl>())
{
}

NativeRendererD3D12::~NativeRendererD3D12()
{
    Shutdown();
}

#if defined(_WIN32)

bool NativeRendererD3D12::Impl::compileCachedReplayShader(const char*       source,
                                                          const char*       entryPoint,
                                                          const char*       profile,
                                                          ComPtr<ID3DBlob>& bytecode)
{
    if (bytecode)
    {
        return true;
    }
    ++replayHelperShaderCompilations;
    return compileReplayShader(source, entryPoint, profile, bytecode);
}

bool NativeRendererD3D12::Impl::writeColorRtv(std::uint32_t slot, ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    if (rtvWriteCache && resource && replayRtvCache.written[slot].Get() == resource)
        return false;
    device->CreateRenderTargetView(resource, nullptr, handle);
    if (rtvWriteCache)
        replayRtvCache.written[slot] = resource;
    return true;
}

bool NativeRendererD3D12::Impl::ensureReplayDescriptorHeaps(ReplayDrawResources& draw)
{
    if (!replayRtvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        desc.NumDescriptors = 6;
        HRESULT result      = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&replayRtvHeap));
        if (FAILED(result))
        {
            return false;
        }
        ++replayDescriptorHeapCreations;
    }
    return bindings().EnsureDrawHeaps(draw);
}

ReplayHelperPipelineCacheEntry* NativeRendererD3D12::Impl::getReplayHelperPipelines(
    std::uint32_t                        sampleCount,
    DXGI_FORMAT                          colorFormat,
    const detail::NativeCommandListHook* listTap,
    std::string&                         error)
{
    for (auto& entry : replayHelperPipelineCache)
    {
        if (entry.sampleCount == sampleCount && entry.colorFormat == colorFormat)
        {
            return &entry;
        }
    }

    if (replayHelperPipelineCache.size() >= kMaxReplayHelperPipelineEntries)
    {
        replayHelperPipelineCache.erase(replayHelperPipelineCache.begin());
    }

    if (!replayCopyRootSignature)
    {
        D3D12_DESCRIPTOR_RANGE1 copyRange{};
        copyRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        copyRange.NumDescriptors     = 1;
        copyRange.BaseShaderRegister = 0;
        copyRange.RegisterSpace      = 0;
        // Helper draws sample attachments written in this same command list.
        // Rebind before sampling; keep descriptors fixed through batch completion.
        copyRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
        D3D12_ROOT_PARAMETER1 copyParameters[2]{};
        copyParameters[0].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        copyParameters[0].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
        copyParameters[0].DescriptorTable.NumDescriptorRanges = 1;
        copyParameters[0].DescriptorTable.pDescriptorRanges   = &copyRange;
        copyParameters[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_CBV;
        copyParameters[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
        copyParameters[1].Descriptor.ShaderRegister           = 0;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.Version                = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rootDesc.Desc_1_1.NumParameters = 2;
        rootDesc.Desc_1_1.pParameters   = copyParameters;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> errors;
        HRESULT          result = D3D12SerializeVersionedRootSignature(&rootDesc, &serialized, &errors);
        if (FAILED(result))
        {
            error = "could not serialize replay copy root signature";
            return nullptr;
        }
        result = device->CreateRootSignature(0,
                                             serialized->GetBufferPointer(),
                                             serialized->GetBufferSize(),
                                             IID_PPV_ARGS(&replayCopyRootSignature));
        if (FAILED(result))
        {
            error = "could not create replay copy root signature";
            return nullptr;
        }
        ++replayRootSignatureCreations;
    }

    if (!compileCachedReplayShader(kReplayCopyShaderSource,
                                   "copy_vs",
                                   "vs_5_1",
                                   replayCopyVertexShader) ||
        !compileCachedReplayShader(kReplayCopyShaderSource,
                                   "copy_ps",
                                   "ps_5_1",
                                   replayCopyPixelShader) ||
        !compileCachedReplayShader(kReplayResolveShaderSource,
                                   "copy_ps",
                                   "ps_5_1",
                                   replayResolvePixelShader) ||
        !compileCachedReplayShader(kFrameGammaShaderSource,
                                   "gamma_ps",
                                   "ps_5_1",
                                   replayGammaShader) ||
        !compileCachedReplayShader(kReplayDepthReadShaderSource,
                                   "read_depth",
                                   "ps_5_1",
                                   replayDepthReadShader) ||
        !compileCachedReplayShader(kReplayDepthCopyShaderSource,
                                   "copy_depth",
                                   "ps_5_1",
                                   replayDepthCopyShader))
    {
        error = "could not compile replay helper shaders";
        return nullptr;
    }

    ReplayHelperPipelineCacheEntry newEntry;
    auto*                          resolveShader   = replayResolvePixelShader.Get();
    auto*                          gammaShader     = replayGammaShader.Get();
    auto*                          depthReadShader = replayDepthReadShader.Get();
    if (sampleCount == 1)
    {
        const auto gammaSource = std::string("#define SINGLE_SAMPLE\n") + kFrameGammaShaderSource;
        const auto depthSource = std::string("#define SINGLE_SAMPLE\n") + kReplayDepthReadShaderSource;
        if (!compileCachedReplayShader(gammaSource.c_str(), "gamma_ps", "ps_5_1", replaySingleSampleGammaShader) ||
            !compileCachedReplayShader(depthSource.c_str(), "read_depth", "ps_5_1", replaySingleSampleDepthReadShader))
        {
            error = "could not compile single-sample replay helper shaders";
            return nullptr;
        }
        resolveShader   = replayCopyPixelShader.Get();
        gammaShader     = replaySingleSampleGammaShader.Get();
        depthReadShader = replaySingleSampleDepthReadShader.Get();
    }
    newEntry.sampleCount = sampleCount;
    newEntry.colorFormat = colorFormat;
    D3D12_BLEND_DESC blend{};
    for (auto& targetBlend : blend.RenderTarget)
    {
        targetBlend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    D3D12_RASTERIZER_DESC rasterizer{};
    rasterizer.FillMode          = D3D12_FILL_MODE_SOLID;
    rasterizer.CullMode          = D3D12_CULL_MODE_NONE;
    rasterizer.DepthClipEnable   = TRUE;
    rasterizer.MultisampleEnable = TRUE;
    D3D12_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable   = FALSE;
    depth.StencilEnable = FALSE;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC copyPso{};
    copyPso.pRootSignature        = replayCopyRootSignature.Get();
    copyPso.VS                    = { replayCopyVertexShader->GetBufferPointer(), replayCopyVertexShader->GetBufferSize() };
    copyPso.PS                    = { replayCopyPixelShader->GetBufferPointer(), replayCopyPixelShader->GetBufferSize() };
    copyPso.BlendState            = blend;
    copyPso.RasterizerState       = rasterizer;
    copyPso.DepthStencilState     = depth;
    copyPso.SampleMask            = 1;
    copyPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    copyPso.NumRenderTargets      = 4;
    copyPso.SampleDesc            = { sampleCount, 0 };
    for (std::size_t index = 0; index < 4; ++index)
    {
        copyPso.RTVFormats[index] = colorFormat;
    }
    const auto createPipeline = [this, listTap](const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                                ComPtr<ID3D12PipelineState>&              pipeline)
    {
        const HRESULT result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
        if (SUCCEEDED(result))
        {
            detail::ReportNativePipelineCreated(listTap, desc, detail::kNativeHelperPipeline);
            ++replayPipelineCreations;
            return true;
        }
        return false;
    };
    if (!createPipeline(copyPso, newEntry.copy))
    {
        error = "could not create replay initial-sample pipeline";
        return nullptr;
    }
    copyPso.SampleMask = sampleCount == 1 ? 1 : 1U << 3;
    if (!createPipeline(copyPso, newEntry.copySample3))
    {
        error = "could not create replay sample-3 pipeline";
        return nullptr;
    }
    copyPso.PS               = { resolveShader->GetBufferPointer(), resolveShader->GetBufferSize() };
    copyPso.SampleMask       = D3D12_DEFAULT_SAMPLE_MASK;
    copyPso.NumRenderTargets = 1;
    copyPso.SampleDesc       = { 1, 0 };
    copyPso.RTVFormats[0]    = colorFormat;
    for (std::size_t index = 1; index < std::size(copyPso.RTVFormats); ++index)
    {
        copyPso.RTVFormats[index] = DXGI_FORMAT_UNKNOWN;
    }
    if (!createPipeline(copyPso, newEntry.resolve))
    {
        error = "could not create replay resolve pipeline";
        return nullptr;
    }
    auto depthReadPso = copyPso;
    depthReadPso.PS   = { depthReadShader->GetBufferPointer(), depthReadShader->GetBufferSize() };
    if (!createPipeline(depthReadPso, newEntry.depthRead))
    {
        error = "could not create replay depth readback pipeline";
        return nullptr;
    }
    auto depthCopyPso             = copyPso;
    depthCopyPso.PS               = { replayDepthCopyShader->GetBufferPointer(), replayDepthCopyShader->GetBufferSize() };
    depthCopyPso.NumRenderTargets = 0;
    std::fill(std::begin(depthCopyPso.RTVFormats), std::end(depthCopyPso.RTVFormats), DXGI_FORMAT_UNKNOWN);
    depthCopyPso.SampleDesc                       = { sampleCount, 0 };
    depthCopyPso.DSVFormat                        = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthCopyPso.DepthStencilState.DepthEnable    = TRUE;
    depthCopyPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    depthCopyPso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_ALWAYS;
    depthCopyPso.SampleMask                       = 1;
    if (!createPipeline(depthCopyPso, newEntry.depthCopy[0]))
    {
        error = "could not create replay depth initialization pipeline";
        return nullptr;
    }
    depthCopyPso.SampleMask = sampleCount == 1 ? 1 : 1U << 3;
    if (!createPipeline(depthCopyPso, newEntry.depthCopy[1]))
    {
        error = "could not create replay depth initialization pipeline";
        return nullptr;
    }
    auto gammaPso          = copyPso;
    gammaPso.PS            = { gammaShader->GetBufferPointer(), gammaShader->GetBufferSize() };
    gammaPso.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
    if (!createPipeline(gammaPso, newEntry.gamma))
    {
        error = "could not create native frame gamma pipeline";
        return nullptr;
    }

    replayHelperPipelineCache.push_back(std::move(newEntry));
    return &replayHelperPipelineCache.back();
}

bool NativeRendererD3D12::Impl::ensureReplayDrawRootSignature(std::uint32_t textureCount,
                                                              std::string&  error)
{
    if (textureCount >= replayDrawRootSignatures.size())
    {
        error = "replay texture count is outside the root signature cache";
        return false;
    }
    if (replayDrawRootSignatures[textureCount])
    {
        return true;
    }
    if (!CreateNativeReplayDrawRootSignature(device.Get(), textureCount, replayDrawRootSignatures[textureCount], error))
        return false;
    ++replayRootSignatureCreations;
    return true;
}

std::vector<std::uint8_t> NativeRendererD3D12::Impl::makeReplayGuestPipelineKey(const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount) const
{
    std::vector<std::uint8_t> key;
    key.reserve(NativeDrawReplayLegacyKeyCapacity(recipe));
    appendReplayCacheKeyBytes(key, recipe.vertexShaderBytes());
    appendReplayCacheKeyBytes(key, recipe.pixelShaderBytes());
    AppendNativeGuestPipelineStateKey(key, recipe, textureCount);
    return key;
}

void NativeRendererD3D12::Impl::clearReplayOutputBundle()
{
    replayGammaConstants.Reset();
    replayGammaTarget.Reset();
    replayResolvedTarget.Reset();
    replayReadback.Reset();
    replayOutputBundleKey   = {};
    replayOutputBundleValid = false;
}

void NativeRendererD3D12::Impl::detachReplayOutputBundle()
{
    (void)replayGammaConstants.Detach();
    (void)replayGammaTarget.Detach();
    (void)replayResolvedTarget.Detach();
    (void)replayReadback.Detach();
    replayOutputBundleKey   = {};
    replayOutputBundleValid = false;
}

void NativeRendererD3D12::Impl::clearReplayCache()
{
    replayCopyRootSignature.Reset();
    for (auto& root : replayDrawRootSignatures)
    {
        root.Reset();
    }
    replayCopyVertexShader.Reset();
    replayCopyPixelShader.Reset();
    replayResolvePixelShader.Reset();
    replayGammaShader.Reset();
    replaySingleSampleGammaShader.Reset();
    replayDepthReadShader.Reset();
    replaySingleSampleDepthReadShader.Reset();
    replayDepthCopyShader.Reset();
    replayHelperPipelineCache.clear();
    replayGuestPipelineCache.clear();
    frameGuestPipelineCache.clear();
    replayGuestPipelineHints.Clear();
    frameGuestPipelineHints.Clear();
    pipelineCacheBytes.store(0, std::memory_order_relaxed);
    replayRtvHeap.Reset();
    replayRtvCache.Reset();
    replayDsvHeap.Reset();
    replayDsvResource = nullptr;
    replayCopyConstants.Reset();
    clearReplayOutputBundle();
    replayResolveConstants.Reset();
    replayResolveConstantsSample3.Reset();
}

void NativeRendererD3D12::Impl::detachReplayCache()
{
    (void)replayCopyRootSignature.Detach();
    for (auto& root : replayDrawRootSignatures)
    {
        (void)root.Detach();
    }
    (void)replayCopyVertexShader.Detach();
    (void)replayCopyPixelShader.Detach();
    (void)replayResolvePixelShader.Detach();
    (void)replayGammaShader.Detach();
    (void)replaySingleSampleGammaShader.Detach();
    (void)replayDepthReadShader.Detach();
    (void)replaySingleSampleDepthReadShader.Detach();
    (void)replayDepthCopyShader.Detach();
    for (auto& entry : replayHelperPipelineCache)
    {
        entry.detach();
    }
    for (auto& entry : replayGuestPipelineCache)
    {
        (void)entry.pipeline.Detach();
    }
    for (auto& entry : frameGuestPipelineCache)
    {
        (void)entry.pipeline.Detach();
    }
    (void)replayRtvHeap.Detach();
    replayRtvCache.Detach();
    (void)replayCopyConstants.Detach();
    detachReplayOutputBundle();
    (void)replayResolveConstants.Detach();
    (void)replayResolveConstantsSample3.Detach();
}

std::uint64_t NativeRendererD3D12::Impl::residencyCompleted() const
{
    const auto completed = fence ? fence->GetCompletedValue() : 0;
    return completed == UINT64_MAX ? 0 : completed;
}

#if REREVVED_DEVELOPER
void NativeRendererD3D12::Impl::publishVertexResidency()
{
    std::lock_guard timingLock(replayTimingMutex);
    {
        auto indexCounters = indexRetiredTotals;
        if (indexResidency)
        {
            indexCounters.evictions += indexResidency->counters().evictions;
            indexCounters.expiries += indexResidency->counters().expiries;
            indexCounters.clears += indexResidency->counters().clears;
        }
        residentIndexFootprint.store(indexResidency ? indexResidency->FootprintBytes() : 0, std::memory_order_relaxed);
        residentIndexEntries.store(indexResidency ? indexResidency->Entries() : 0, std::memory_order_relaxed);
        residentIndexPayloadBytes.store(indexResidency ? indexResidency->PayloadBytes() : 0, std::memory_order_relaxed);
        residentIndexRetiredBytes.store(indexResidency ? indexResidency->RetiredBytes() : 0, std::memory_order_relaxed);
        residentIndexEvictions.store(indexCounters.evictions, std::memory_order_relaxed);
        residentIndexExpiries.store(indexCounters.expiries, std::memory_order_relaxed);
        residentIndexClears.store(indexCounters.clears, std::memory_order_relaxed);
    }
    auto counters = residencyRetiredTotals;
    if (!vertexResidency)
    {
        for (auto* gauge : { &residentFootprint, &residentEntries, &residentPayloadBytes, &residentRetiredBytes })
            gauge->store(0, std::memory_order_relaxed);
        residentEvictions.store(counters.evictions, std::memory_order_relaxed);
        residentExpiries.store(counters.expiries, std::memory_order_relaxed);
        residentClears.store(counters.clears, std::memory_order_relaxed);
        return;
    }
    counters.evictions += vertexResidency->counters().evictions;
    counters.expiries += vertexResidency->counters().expiries;
    counters.clears += vertexResidency->counters().clears;
    residentFootprint.store(vertexResidency->FootprintBytes(), std::memory_order_relaxed);
    residentEntries.store(vertexResidency->Entries(), std::memory_order_relaxed);
    residentPayloadBytes.store(vertexResidency->PayloadBytes(), std::memory_order_relaxed);
    residentRetiredBytes.store(vertexResidency->RetiredBytes(), std::memory_order_relaxed);
    residentEvictions.store(counters.evictions, std::memory_order_relaxed);
    residentExpiries.store(counters.expiries, std::memory_order_relaxed);
    residentClears.store(counters.clears, std::memory_order_relaxed);
}
#endif

void NativeRendererD3D12::Impl::releaseVertexResidency()
{
#if REREVVED_DEVELOPER
    if (vertexResidency)
    {
        residencyRetiredTotals.evictions += vertexResidency->counters().evictions;
        residencyRetiredTotals.expiries += vertexResidency->counters().expiries;
        residencyRetiredTotals.clears += vertexResidency->counters().clears;
    }
#endif
    vertexResidency.reset();
    for (auto& chunk : residencyChunks)
        chunk.Reset();
    residencyChunkAddresses.fill(0);
    publishVertexResidency();
}

void NativeRendererD3D12::Impl::clearVertexResidency(ResidencySeam seam)
{
    if (indexResidency)
        indexResidency->ClearLive();
    if (vertexResidency)
        vertexResidency->ClearLive();
    residencySeamEntries[seam].store(vertexResidency ? vertexResidency->Entries() : 0, std::memory_order_relaxed);
    publishVertexResidency();
}

void NativeRendererD3D12::Impl::beginResidencyPacket()
{
    if (indexResidency)
    {
        if (residencyClearFault.load(std::memory_order_relaxed))
            indexResidency->ClearLive();
        indexResidency->BeginPacket(residencyCompleted());
    }
    if (vertexResidency)
    {
        if (residencyClearFault.exchange(0, std::memory_order_relaxed))
            vertexResidency->ClearLive();
        vertexResidency->BeginPacket(residencyCompleted());
    }
}

void NativeRendererD3D12::Impl::endResidencyPacket(bool success)
{
    if (indexResidency)
    {
        if (success)
            indexResidency->EndPacket(residencyCompleted());
        else
            indexResidency->FailPacket();
    }
    if (!vertexResidency)
    {
        publishVertexResidency();
        return;
    }
    if (success)
        vertexResidency->EndPacket(residencyCompleted());
    else
    {
        vertexResidency->FailPacket();
        residencySeamEntries[SeamFailure].store(vertexResidency->Entries(), std::memory_order_relaxed);
    }
    publishVertexResidency();
}

void NativeRendererD3D12::Impl::initializeVertexResidency()
{
    clearVertexResidency(SeamInit);
    releaseVertexResidency();
    if (!REXCVAR_GET(native_vertex_residency))
        return;
    const auto fault = residencyInitFault.exchange(0, std::memory_order_relaxed);
    const auto fail  = [&](const char* what)
    {
        releaseVertexResidency();
#if REREVVED_DEVELOPER
        residentInitFailures.fetch_add(1, std::memory_order_relaxed);
#endif
        REXLOG_WARN("Native vertex residency is off: {}", what);
    };
    try
    {
        if (fault == 1)
            throw std::bad_alloc{};
        vertex_residency::Limits limits;
        limits.batches  = static_cast<std::uint32_t>(frameCommandOwners);
        vertexResidency = std::make_unique<vertex_residency::VertexResidency>(REXCVAR_GET(native_vertex_residency_exact) ? vertex_residency::Mode::Exact : vertex_residency::Mode::Owner, limits);
        vertexResidency->SetGeneration(++residencyGeneration);
    }
    catch (const std::bad_alloc&)
    {
        return fail("metadata allocation failed");
    }
    const NativeBufferDesc chunk{ vertexResidency->limits().chunkBytes, kNativeBufferVertex | kNativeBufferIndex | kNativeBufferCopyDest, NativeBufferMemory::DeviceLocal };
    for (std::uint32_t index = 0; index < vertexResidency->chunkCount(); ++index)
    {
        if (fault == 2 || FAILED(CreateD3D12Buffer(device.Get(), chunk, residencyChunks[index], bufferTap)))
            return fail("chunk creation failed");
        residencyChunks[index]->SetName(L"ReRevved native resident vertex chunk");
        residencyChunkAddresses[index] = residencyChunks[index]->GetGPUVirtualAddress();
    }
    publishVertexResidency();
}

void NativeRendererD3D12::Impl::releaseIndexResidency()
{
#if REREVVED_DEVELOPER
    if (indexResidency)
    {
        indexRetiredTotals.evictions += indexResidency->counters().evictions;
        indexRetiredTotals.expiries += indexResidency->counters().expiries;
        indexRetiredTotals.clears += indexResidency->counters().clears;
    }
#endif
    indexResidency.reset();
    for (auto& chunk : indexChunks)
        chunk.Reset();
    indexChunkAddresses.fill(0);
    publishVertexResidency();
}

void NativeRendererD3D12::Impl::initializeIndexResidency()
{
    if (indexResidency)
        indexResidency->ClearLive();
    releaseIndexResidency();
    indexInitFailed = false;
    if (!REXCVAR_GET(native_index_residency))
        return;
    const auto fail = [&](const char* what)
    {
        releaseIndexResidency();
        indexInitFailed = true;
#if REREVVED_DEVELOPER
        residentIndexInitFailures.fetch_add(1, std::memory_order_relaxed);
#endif
        REXLOG_WARN("Native index residency is off: {}", what);
    };
    try
    {
        indexResidency = std::make_unique<vertex_residency::IndexResidency>(vertex_residency::Mode::Owner, vertex_residency::IndexLimits(static_cast<std::uint32_t>(frameCommandOwners)));
        indexResidency->SetGeneration(++indexResidencyGeneration);
    }
    catch (const std::bad_alloc&)
    {
        return fail("metadata allocation failed");
    }
    const NativeBufferDesc chunk{ indexResidency->limits().chunkBytes, kNativeBufferIndex | kNativeBufferCopyDest, NativeBufferMemory::DeviceLocal };
    for (std::uint32_t index = 0; index < indexResidency->chunkCount(); ++index)
    {
        if (FAILED(CreateD3D12Buffer(device.Get(), chunk, indexChunks[index], bufferTap)))
            return fail("chunk creation failed");
        indexChunks[index]->SetName(L"ReRevved native resident index chunk");
        indexChunkAddresses[index] = indexChunks[index]->GetGPUVirtualAddress();
    }
    publishVertexResidency();
}

bool NativeRendererD3D12::Impl::initializeDeviceAndCommandObjects(bool replayDiagnostics)
{
    clearReplayCache();
    clearDescriptorIncrements();
    rtvWriteCache       = REXCVAR_GET(native_rtv_write_cache);
    srvTableReuse       = REXCVAR_GET(native_srv_table_reuse);
    textureSetMemo      = REXCVAR_GET(native_texture_set_memo);
    skipNullCubeSrv     = REXCVAR_GET(native_skip_null_cube_srv);
    readbackPooling     = REXCVAR_GET(native_readback_pool);
    bufferTap           = detail::NativeCommandListHookForTesting();
    surfacePooling      = REXCVAR_GET(native_surface_texture_pool);
    forecastAtAdmission = REXCVAR_GET(native_forecast_at_admission);
    forecastVerify      = REXCVAR_GET(native_forecast_verify);
    skipDeadDrawSetup   = REXCVAR_GET(native_skip_dead_draw_setup);
    HRESULT result      = S_OK;
    if (sharedStreamDevice)
    {
        device = sharedStreamDevice;
        if (FAILED(device->GetDeviceRemovedReason()))
            return logFailure("borrowed device health", device->GetDeviceRemovedReason());
    }
    else
    {
        if (!replayDiagnostics)
        {
            enableDred();
        }
        result = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (FAILED(result))
        {
            return logFailure("factory creation", result);
        }

        for (std::uint32_t index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> candidate;
            result = factory->EnumAdapterByGpuPreference(
                index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate));
            if (result == DXGI_ERROR_NOT_FOUND)
            {
                break;
            }
            if (FAILED(result))
            {
                return logFailure("adapter enumeration", result);
            }

            DXGI_ADAPTER_DESC1 description{};
            if (FAILED(candidate->GetDesc1(&description)) ||
                (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
            {
                continue;
            }

            ComPtr<ID3D12Device> candidateDevice;
            result = D3D12CreateDevice(candidate.Get(),
                                       D3D_FEATURE_LEVEL_11_0,
                                       IID_PPV_ARGS(&candidateDevice));
            if (SUCCEEDED(result))
            {
                adapter = std::move(candidate);
                device  = std::move(candidateDevice);
                device->SetName(L"ReRevved native renderer device");
                REXLOG_INFO("Native D3D12 adapter selected: vendor={:04X} device={:04X}",
                            description.VendorId,
                            description.DeviceId);
                break;
            }
            logFailure("adapter device creation", result);
        }
        if (!device)
        {
            REXLOG_ERROR("Native D3D12 found no compatible hardware adapter");
            return false;
        }
    }

    // Castable creation takes an initial layout, so it also needs enhanced
    // barriers; the textures interoperate with legacy barriers from COMMON.
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
    castingDevice.Reset();
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))) &&
        options12.EnhancedBarriersSupported && options12.RelaxedFormatCastingSupported)
        (void)device.As(&castingDevice);
    castableGuestWords.store(castingDevice != nullptr, std::memory_order_relaxed);

    replayInfoQueue.Reset();
    if (replayDiagnostics)
    {
        result = device.As(&replayInfoQueue);
        if (FAILED(result))
        {
            REXLOG_WARN("Native D3D12 replay InfoQueue unavailable: HRESULT 0x{:08X}",
                        static_cast<std::uint32_t>(result));
        }
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    result         = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue));
    if (FAILED(result))
    {
        return logFailure("command queue creation", result);
    }
    queue->SetName(L"ReRevved native renderer direct queue");

    for (std::uint32_t index = 0; index < kFrameCount; ++index)
    {
        auto& allocator = allocators[index];
        result          = device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (FAILED(result))
        {
            return logFailure("command allocator creation", result);
        }
        allocator->SetName(index == 0 ? L"ReRevved native frame allocator 0"
                                      : L"ReRevved native frame allocator 1");
    }
    result = device->CreateCommandList(0,
                                       D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       allocators[0].Get(),
                                       nullptr,
                                       IID_PPV_ARGS(&commandList));
    if (FAILED(result))
    {
        return logFailure("command list creation", result);
    }
    commandList->SetName(L"ReRevved native frame command list");
    result = commandList->Close();
    if (FAILED(result))
    {
        return logFailure("initial command list close", result);
    }
    tapCommandList(commandList, tap);
    result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(result))
    {
        return logFailure("fence creation", result);
    }
    fence->SetName(L"ReRevved native frame fence");
    {
        ComPtr<ID3D12Fence> held = fence;
        publishTimeline          = std::make_shared<D3D12GpuTimeline>(held.Get());
        held.Detach();
    }
    fenceEvent    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    terminalEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gpuWakeEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        std::lock_guard eventLock(requestEventMutex);
        requestEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (!fenceEvent || !terminalEvent || !requestEvent)
    {
        REXLOG_ERROR("Native D3D12 fence event creation failed: Win32 error {}",
                     GetLastError());
        return false;
    }
    initializeVertexResidency();
    initializeIndexResidency();
    return true;
}

bool NativeRendererD3D12::Impl::initializeOnRendererThread(
    std::uintptr_t nativeWindow,
    std::uint32_t  initialWidth,
    std::uint32_t  initialHeight)
{
    const HWND hwnd = reinterpret_cast<HWND>(nativeWindow);
    if (!hwnd || initialWidth == 0 || initialHeight == 0)
    {
        REXLOG_ERROR("Native D3D12 surface has no drawable HWND extent");
        return false;
    }
    width  = initialWidth;
    height = initialHeight;

    const auto failInitialization = [this]()
    {
        shutdownOnRendererThread();
        return false;
    };

    if (!initializeDeviceAndCommandObjects(false))
    {
        return failInitialization();
    }

    HRESULT result = S_OK;

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
    swapChainDesc.Width       = width;
    swapChainDesc.Height      = height;
    swapChainDesc.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainDesc.SampleDesc  = { 1, 0 };
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = kFrameCount;
    swapChainDesc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> newSwapChain;
    result = factory->CreateSwapChainForHwnd(
        queue.Get(), hwnd, &swapChainDesc, nullptr, nullptr, &newSwapChain);
    if (FAILED(result))
    {
        logFailure("swap chain creation", result);
        return failInitialization();
    }
    result = newSwapChain.As(&swapChain);
    if (FAILED(result))
    {
        logFailure("swap chain interface", result);
        return failInitialization();
    }
    result = factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(result))
    {
        logFailure("window association", result);
        return failInitialization();
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = kFrameCount;
    result                 = device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap));
    if (FAILED(result))
    {
        logFailure("RTV heap creation", result);
        return failInitialization();
    }
    rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!createBackBuffers())
    {
        return failInitialization();
    }

    initialized.store(true, std::memory_order_release);
    REXLOG_INFO("Native D3D12 initialized: {}x{} frames={}", width, height, kFrameCount);
    if (!presentOnRendererThread())
    {
        shutdownOnRendererThread();
        return false;
    }
    REXLOG_INFO("Native D3D12 diagnostic frame presented");
    return true;
}

bool NativeRendererD3D12::Impl::initializeHeadlessOnRendererThread(
    std::uint32_t initialWidth,
    std::uint32_t initialHeight)
{
    if (initialWidth == 0 || initialHeight == 0)
    {
        REXLOG_ERROR("Native D3D12 headless replay has no target extent");
        return false;
    }
    width  = initialWidth;
    height = initialHeight;
    if (!initializeDeviceAndCommandObjects(true))
    {
        shutdownOnRendererThread();
        return false;
    }
    initialized.store(true, std::memory_order_release);
    REXLOG_INFO("Native D3D12 headless replay initialized: {}x{}", width, height);
    return true;
}

bool NativeRendererD3D12::Impl::resizeOnRendererThread(std::uint32_t newWidth,
                                                       std::uint32_t newHeight)
{
    if (newWidth == 0 || newHeight == 0 || !initialized.load(std::memory_order_acquire))
    {
        return newWidth == 0 || newHeight == 0;
    }
    if (newWidth == width && newHeight == height)
    {
        return true;
    }
    if (!waitForGpu())
    {
        return false;
    }

    releaseBackBuffers();
    fenceValues.fill(0);
    const HRESULT result = swapChain->ResizeBuffers(
        kFrameCount, newWidth, newHeight, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(result))
    {
        logDeviceRemoval("swap chain resize", result);
        return false;
    }
    width  = newWidth;
    height = newHeight;
    if (!createBackBuffers())
    {
        return false;
    }
    REXLOG_INFO("Native D3D12 resized: {}x{}", newWidth, newHeight);
    return presentOnRendererThread();
}

bool NativeRendererD3D12::Impl::presentOnRendererThread()
{
    if (!initialized.load(std::memory_order_acquire))
    {
        return false;
    }

    const std::uint32_t frameIndex = swapChain->GetCurrentBackBufferIndex();
    if (!waitForFence(fenceValues[frameIndex]))
    {
        return false;
    }

    HRESULT result = allocators[frameIndex]->Reset();
    if (FAILED(result))
    {
        logFailure("command allocator reset", result);
        return false;
    }
    result = commandList->Reset(allocators[frameIndex].Get(), nullptr);
    if (FAILED(result))
    {
        logFailure("command list reset", result);
        return false;
    }

    NativeD3D12CopyRecorder copies(commandList.Get());
    const NativeTextureRef  backBuffer{ backBuffers[frameIndex].Get() };
    copies.TransitionTexture(backBuffer, NativeTextureUse::Present, NativeTextureUse::ColorTarget);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(frameIndex) * rtvStride;
    constexpr float clearColor[4] = { 0.015F, 0.02F, 0.04F, 1.0F };
    commandList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);

    copies.TransitionTexture(backBuffer, NativeTextureUse::ColorTarget, NativeTextureUse::Present);

    result = commandList->Close();
    if (FAILED(result))
    {
        logFailure("command list close", result);
        return false;
    }
    executeTappedList(queue.Get(), commandList.Get(), tap);

    const std::uint64_t fenceValue = nextFenceValue++;
    result                         = signalTapped(queue.Get(), fence.Get(), fenceValue, tap);
    if (FAILED(result))
    {
        logDeviceRemoval("frame signal", result);
        return false;
    }
    fenceValues[frameIndex] = fenceValue;

    result = swapChain->Present(1, 0);
    if (FAILED(result))
    {
        logDeviceRemoval("present", result);
        return false;
    }
    return true;
}

NativeDrawReplayResult NativeRendererD3D12::Impl::executeOffscreenReplayOnRendererThread(
    const NativeDrawReplayRecipe& recipe, bool preserveTargets, bool readback, const std::array<std::uint32_t, 256>* gamma, std::vector<std::uint8_t>* outputBytes, std::size_t batchSlot, bool finishBatch, ReplayDrawResources* frameDraw, FrameCommandBatch* frameBatch, const NativeDrawReplayAdmission* admission, bool recordingRecipeCharged)
{
    NativeDrawReplayResult result;
    result.outputPath = recipe.outputPath;
    const auto fail   = [&result](std::string message)
    {
        result.error = std::move(message);
        return result;
    };
    if (!initialized.load(std::memory_order_acquire) || !device || !queue || !fence)
    {
        return fail("headless D3D12 device is not initialized");
    }
    if (!frameDraw && !directStream)
    {
        const auto [physical, current] = censusOwnedBytes();
        const auto incoming            = std::max(ownedRawOwnerOccurrences, detail::OwnedAdd(6, detail::OwnedMultiply(3, recipe.textures.size())));
        const auto future              = detail::OwnedAdd(current, detail::OwnedAdd(incoming, 6));
        const auto storage             = detail::ForecastOwnerSet(future);
        const auto snapshot            = ownedAdmissionOwners ? detail::OwnerSetBytes(ownedAdmissionOwners->size(), ownedAdmissionOwners->bucket_count()) : 0;
        ensureOwnerHeap(detail::OwnedAdd(storage.peak, storage.bytes > snapshot ? storage.bytes - snapshot : 0));
        std::lock_guard lock(stateMutex);
        ownedScanCeiling = std::max(ownedScanCeiling, future);
    }
    auto&                       commandList = frameBatch ? frameBatch->commandList : this->commandList;
    auto&                       allocator   = frameBatch ? frameBatch->allocator : allocators[0];
    NativeD3D12ListState* const listState   = frameBatch ? &frameBatch->listState : nullptr;
    const auto                  forgetList  = [listState]
    {
        if (listState)
            listState->Reset();
    };

    if (!frameAttachmentCaching)
    {
        frameColorAttachmentCache.clear();
        frameDepthAttachmentCache.clear();
        frameAttachmentByteBound.store(0, std::memory_order_relaxed);
    }
    auto& draw = frameDraw ? *frameDraw : replayDrawSlots[batchSlot];
#if REREVVED_DEVELOPER
    const bool phaseTiming    = replayPipelineTiming.load(std::memory_order_relaxed);
    auto       recordingStart = phaseTiming ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
    recordingTimed            = phaseTiming;
    bool clockTiming          = false;
    if (phaseTiming)
    {
        if (const auto epoch = stageEpoch.load(std::memory_order_relaxed); recordingSampleEpoch != epoch)
        {
            recordingSampleEpoch = epoch;
            recordingSampleSeen  = 0;
            recordingSampleState = static_cast<std::uint64_t>(epoch) * 0x9E3779B97F4A7C15ULL;
        }
        constexpr auto every = NativeDrawReplayTimingStats::kRecordingSampleEvery;
        if (recordingSampleSeen % every == 0)
        {
            recordingSampleState = recordingSampleState * 6364136223846793005ULL + 1442695040888963407ULL;
            recordingSamplePick  = static_cast<std::uint32_t>((recordingSampleState >> 33) % every);
        }
        clockTiming = recordingSampleSeen++ % every == recordingSamplePick;
        if (clockTiming)
            recordingStart = std::chrono::steady_clock::now();
    }
    const bool                                                                      readClock     = clockTiming || !phaseTiming;
    constexpr std::uint64_t                                                         kSampleWeight = NativeDrawReplayTimingStats::kRecordingSampleEvery;
    auto                                                                            phaseStart    = recordingStart;
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kRecordingPhases.size()> phaseNanoseconds{};
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kDrawUploadKinds.size()> drawUploadBytes{};
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kConstantStages.size()>  repeatPreviousBytes{}, repeatChunkBytes{};
    std::array<std::uint64_t, 2>                                                    residentBytes{};
    std::uint64_t                                                                   textureViewReuses = 0, textureSrvWrites = 0, drawRtvWrites = 0, srvTableReuses = 0, textureSetMemoHits = 0;
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kBindKinds.size()>       bindCounts{}, bindRepeats{};
    NativeBindSkips                                                                 bindSkips{};
    std::uint64_t                                                                   pipelineLookupSteps = 0;
    const auto                                                                      phaseEnd            = [&](std::size_t phase, std::chrono::steady_clock::time_point now = {})
    {
        if (!clockTiming)
            return;
        if (now == std::chrono::steady_clock::time_point{})
            now = std::chrono::steady_clock::now();
        phaseNanoseconds[phase] += kSampleWeight * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - phaseStart).count());
        phaseStart = now;
    };
    const auto phaseExact = [&](std::size_t phase, std::uint64_t nanoseconds, std::chrono::steady_clock::time_point end)
    {
        if (!phaseTiming)
            return;
        phaseNanoseconds[phase] += nanoseconds;
        phaseStart = end;
    };
#else
    constexpr bool phaseTiming = false;
    const auto     phaseEnd    = [](std::size_t, DevClockPoint = {})
    {
    };
#endif
    replayInitialSample0.Reset();
    replayInitialSample1.Reset();
    replayInitialSample0Upload.Reset();
    replayInitialSample1Upload.Reset();
    if (!preserveTargets)
    {
        if (frameAttachmentCaching)
            activateFrameDepthAttachment(frameKey({ recipe.width, recipe.height, recipe.sampleCount, DXGI_FORMAT_R24G8_TYPELESS }));
        replayDepthInitialized = false;
    }
    for (auto& object : replayInitialDepth)
    {
        object.Reset();
    }
    for (auto& object : replayInitialDepthUpload)
    {
        object.Reset();
    }
    HRESULT hr = S_OK;
    if (!ensureReplayDescriptorHeaps(draw))
    {
        return fail("could not create replay descriptor heaps");
    }
    const std::uint32_t replayRtvStride = descriptorIncrement(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    const UINT          textureCount                = std::popcount(recipe.textureMask);
    const UINT          depthSrvBase                = 3 + 2 * textureCount;
    const std::uint32_t replaySrvStride             = descriptorIncrement(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::uint64_t       replayTextureFootprintBytes = 0;
    std::string         helperError;
    auto*               helper = getReplayHelperPipelines(recipe.sampleCount,
                                                          NativeTargetFormatD3D12(recipe.targetFormat),
                                                          frameBatch ? frameBatch->tap : tap,
                                                          helperError);
    if (!helper)
    {
        return fail(std::move(helperError));
    }

    if (frameBatch && std::none_of(frameBatch->helpers.begin(), frameBatch->helpers.end(), [&](const auto& entry)
                                   {
                                       return entry.sampleCount == helper->sampleCount && entry.colorFormat == helper->colorFormat;
                                   }))
        frameBatch->helpers.push_back(*helper);

    const DXGI_FORMAT colorFormat     = NativeTargetFormatD3D12(recipe.targetFormat);
    const auto        drawTarget      = NativeRenderFrameDrawTarget(recipe);
    const auto        colorTexture    = NativeTextureFormatOf(recipe.targetFormat);
    const auto        describeTexture = [&](std::uint8_t usage, std::uint32_t sampleCount, NativeTextureFormat format = NativeTextureFormat::Unknown)
    {
        NativeTextureDesc desc;
        desc.width       = recipe.width;
        desc.height      = recipe.height;
        desc.format      = format == NativeTextureFormat::Unknown ? colorTexture : format;
        desc.sampleCount = sampleCount;
        desc.usage       = usage;
        desc.initialUse  = NativeTextureInitialUse::ColorTarget;
        return desc;
    };
    const auto createTexture = [&](const NativeTextureDesc& desc, ComPtr<ID3D12Resource>& resource, bool attachment = false)
    {
        const auto request = MakeD3D12TextureRequest(desc);
        noteAttachmentStorage();
        const auto    started = DevNow();
        const HRESULT created = CreateD3D12Texture(device.Get(), castingDevice.Get(), request, resource, nullptr);
        if (attachment)
            countAttachmentCreate(started);
        if (SUCCEEDED(created))
            ReportD3D12TextureCreated(frameBatch ? frameBatch->tap : tap, request);
        return created;
    };
    D3D12_CLEAR_VALUE clearValue{};
    for (std::size_t component = 0; component < 4; ++component)
    {
        clearValue.Color[component] = recipe.clearColor[component] / 255.0F;
    }
    if (frameAttachmentCaching && !preserveTargets)
        activateFrameColorAttachments(frameKey(replayColorKey(drawTarget)));
    for (std::uint32_t slot = 0; slot < replayColorTargets.size(); ++slot)
    {
        auto&      target     = replayColorTargets[slot];
        const auto slotTarget = NativeRenderFrameSlotFormat(drawTarget, slot);
        const auto slotFormat = NativeTargetFormatD3D12(slotTarget);
        if (preserveTargets)
        {
            continue;
        }
        if (target)
        {
            const auto desc = target->GetDesc();
            if (desc.Width == recipe.width && desc.Height == recipe.height &&
                desc.Format == slotFormat && desc.SampleDesc.Count == recipe.sampleCount)
            {
                ++replayColorTargetReuses;
                continue;
            }
            replayRtvCache.Invalidate(slot);
            returnPooled(attachmentPool, target);
        }
        const auto slotDesc = describeTexture(kNativeTextureColorTarget, recipe.sampleCount, NativeTextureFormatOf(slotTarget));
        if ((target = takePooled(attachmentPool, slotDesc)))
        {
            ++replayColorTargetReuses;
            continue;
        }
        // Clear colors vary per frame and do not constrain allocation reuse.
        hr = createTexture(slotDesc, target, true);
        if (FAILED(hr))
        {
            return fail("could not create replay multisample render target");
        }
        ++replayColorTargetCreations;
    }
    const std::uint64_t outputPlaneBytes =
        static_cast<std::uint64_t>(recipe.width) * recipe.height * 4ULL;
    const std::uint32_t outputRowPitch = (recipe.width * 4U + 255U) & ~255U;
    const std::uint64_t outputPlaneStride =
        (static_cast<std::uint64_t>(outputRowPitch) * recipe.height + 511ULL) & ~511ULL;
    const std::uint32_t outputPlaneCount   = (recipe.depth.enabled ? 4U : 2U) + (gamma ? 1U : 0U);
    const std::uint64_t readbackBytes      = outputPlaneStride * outputPlaneCount;
    bool                reusedOutputBundle = false;
    if (readback || gamma)
    {
        const ReplayOutputBundleKey outputKey{ recipe.width,
                                               recipe.height,
                                               colorFormat,
                                               recipe.sampleCount,
                                               outputPlaneCount,
                                               readbackBytes,
                                               gamma != nullptr };
        reusedOutputBundle = replayOutputBundleValid && replayOutputBundleKey == outputKey;
        if (reusedOutputBundle)
        {
            ++replayOutputBundleReuses;
        }
        else
        {
            clearReplayOutputBundle();
            auto resolvedDesc          = describeTexture(kNativeTextureColorTarget, 1);
            resolvedDesc.hasClearColor = true;
            std::copy(std::begin(clearValue.Color), std::end(clearValue.Color), resolvedDesc.clearColor.begin());
            hr = createTexture(resolvedDesc, replayResolvedTarget);
            if (FAILED(hr))
            {
                return fail("could not create replay resolved target");
            }

            noteAttachmentStorage();
            hr = CreateD3D12Buffer(device.Get(), { readbackBytes, kNativeBufferCopyDest, NativeBufferMemory::Readback }, replayReadback, frameBatch ? frameBatch->tap : tap);
            if (FAILED(hr))
            {
                return fail("could not create replay readback buffer");
            }

            if (gamma)
            {
                if (!createReplayUploadBuffer(device.Get(),
                                              gamma->data(),
                                              sizeof(*gamma),
                                              replayGammaConstants,
                                              frameBatch ? frameBatch->tap : tap))
                {
                    return fail("could not prepare native frame gamma pass");
                }
            }
            replayOutputBundleKey   = outputKey;
            replayOutputBundleValid = true;
            ++replayOutputBundleCreations;
        }
        if (gamma && reusedOutputBundle)
        {
            void* mapped = nullptr;
            hr           = replayGammaConstants->Map(0, nullptr, &mapped);
            if (FAILED(hr))
            {
                return fail("could not update native frame gamma pass");
            }
            std::memcpy(mapped, gamma->data(), sizeof(*gamma));
            replayGammaConstants->Unmap(0, nullptr);
        }
        if (gamma)
        {
            if (recordingGpuOutput)
                replayGammaTarget = recordingGpuOutput->resource;
            if (!replayGammaTarget)
            {
                auto gammaDesc          = *NativeTextureDescOf(replayResolvedTarget->GetDesc());
                gammaDesc.format        = NativeTextureFormat::Rgb10a2;
                gammaDesc.initialUse    = NativeTextureInitialUse::ColorTarget;
                const auto gammaRequest = MakeD3D12TextureRequest(gammaDesc);
                noteAttachmentStorage();
                hr = CreateD3D12Texture(device.Get(), castingDevice.Get(), gammaRequest, replayGammaTarget, frameBatch ? frameBatch->tap : tap);
                if (FAILED(hr))
                {
                    return fail("could not create native frame gamma target");
                }
                if (recordingGpuOutput)
                    recordingGpuOutput->resource = replayGammaTarget;
            }
        }
    }

    if (!frameBatch && batchSlot == 0)
    {
        hr = allocator->Reset();
        if (FAILED(hr))
        {
            return fail("could not reset replay command allocator");
        }
        hr = commandList->Reset(allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            return fail("could not reset replay command list");
        }
    }

    const auto makeRowUpload = [&](const std::vector<std::uint8_t>& source,
                                   ComPtr<ID3D12Resource>&          texture,
                                   ComPtr<ID3D12Resource>&          upload)
    {
        const UINT                rowPitch = (recipe.width * 4U + 255U) & ~255U;
        std::vector<std::uint8_t> rows(static_cast<std::size_t>(rowPitch) * recipe.height, 0);
        for (std::uint32_t row = 0; row < recipe.height; ++row)
        {
            std::memcpy(rows.data() + static_cast<std::size_t>(row) * rowPitch,
                        source.data() + static_cast<std::size_t>(row) * recipe.width * 4U,
                        static_cast<std::size_t>(recipe.width) * 4U);
        }
        if (!createReplayUploadBuffer(device.Get(), rows.data(), rows.size(), upload, frameBatch ? frameBatch->tap : tap))
        {
            return false;
        }
        auto uploadDesc       = describeTexture(kNativeTextureSampled | kNativeTextureCopyDest, 1);
        uploadDesc.initialUse = NativeTextureInitialUse::CopyDestination;
        hr                    = createTexture(uploadDesc, texture);
        if (FAILED(hr))
        {
            return false;
        }
        NativeBufferTextureCopy copy;
        copy.texture = { texture.Get() };
        copy.buffer  = { upload.Get() };
        copy.layout  = { 0, recipe.width, recipe.height, 1, rowPitch, NativeTextureFormatOf(recipe.targetFormat) };
        forgetList();
        NativeD3D12CopyRecorder(commandList.Get()).CopyBufferToTexture(copy);
        return true;
    };

    const bool initializeFromSamples = !preserveTargets && !recipe.initialSample0.empty();
    if (initializeFromSamples && (!makeRowUpload(recipe.initialSample0,
                                                 replayInitialSample0,
                                                 replayInitialSample0Upload) ||
                                  !makeRowUpload(recipe.initialSample1,
                                                 replayInitialSample1,
                                                 replayInitialSample1Upload)))
    {
        return fail("could not create replay initial sample textures");
    }

    phaseEnd(PhaseSetup);
#if REREVVED_DEVELOPER
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kTextureOutcomes.size()> outcomeCounts{}, outcomeBytes{};
    const auto                                                                      countTexture = [&](TextureOutcome outcome, std::uint64_t bytes, std::uint64_t slots = 1)
    {
        if (!phaseTiming)
            return;
        outcomeCounts[outcome] += slots;
        outcomeBytes[outcome] += bytes;
    };
#else
    const auto countTexture = [](TextureOutcome, std::uint64_t, std::uint64_t = 1)
    {
    };
#endif
    if (draw.textureDescriptorCount != textureCount)
    {
        draw.textureDescriptors.fill({});
        draw.textureDescriptorCount = textureCount;
    }

    std::array<D3D12TextureView, kNativeDrawReplayTextureSlots>    pendingViews;
    const bool                                                     tableRecorded = srvTableReuse && frameDraw && frameBatch && textureCount;
    std::array<FrameTextureSlotKey, kNativeDrawReplayTextureSlots> slotKeys;
    bool                                                           keysComplete = tableRecorded && textureSetMemo, memoHit = false, slotUploaded = false;
    std::array<void*, kNativeDrawReplayTextureSlots>               storedEntries{};
    std::uint32_t                                                  storedSlots = 0;
    if (keysComplete)
    {
        for (UINT slot = 0; keysComplete && slot < textureCount; ++slot)
        {
            const auto& texture = recipe.textures[slot];
            const auto* binding = admission ? &admission->TextureBindings()[slot] : nullptr;
            if (binding ? binding->frameTextureId : texture.frameTextureId)
            {
                keysComplete = false;
                break;
            }
            const auto  payload = texture.payloadBytes();
            const auto& layout  = binding ? binding->ResourceLayout() : NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
            const auto& swizzle = binding ? binding->swizzle : texture.swizzle;
            slotKeys[slot]      = { binding ? binding->textureVersion.get() : texture.textureVersion.get(),
                                    texture.textureVersion.get(),
                                    payload.data(),
                                    texture.sharedBytes ? static_cast<const void*>(texture.sharedBytes.get()) : static_cast<const void*>(&texture.bytes),
                                    payload.size(),
                                    layout.width,
                                    layout.height,
                                    layout.mipLevels,
                                    layout.format,
                                    layout.dimension,
                                    swizzle };
        }
        if (keysComplete)
        {
            const auto& previous = frameBatch->textureTable;
            memoHit              = previous.keysValid && previous.generation == textureStoreGeneration && previous.recording == frameRecordings && previous.count == textureCount && std::equal(slotKeys.begin(), slotKeys.begin() + textureCount, previous.keys.begin());
        }
    }
    if (memoHit)
    {
        const auto& previous = frameBatch->textureTable;
        replayTextureReuses.fetch_add(textureCount, std::memory_order_relaxed);
        if (previous.storedSlots)
            versionTextureHits.fetch_add(previous.storedSlots, std::memory_order_relaxed);
        for (std::uint32_t index = 0; index < previous.storedSlots; ++index)
            static_cast<VersionTexture*>(previous.storedEntries[index])->lastUse = ++versionTextureClock;
        countTexture(TextureRepeat, 0, textureCount);
    }
    for (UINT slot = 0; !memoHit && slot < textureCount; ++slot)
    {
        const auto&      texture        = recipe.textures[slot];
        const auto*      binding        = admission ? &admission->TextureBindings()[slot] : nullptr;
        const auto       frameTextureId = binding ? binding->frameTextureId : texture.frameTextureId;
        const auto&      version        = binding ? binding->textureVersion : texture.textureVersion;
        const auto*      storeVersion   = frameDraw && !frameTextureId && versionTextureStore ? storedVersion(texture, binding) : nullptr;
        FrameCpuTexture* cached         = nullptr;
        if (frameDraw && !frameTextureId && !storeVersion)
        {
            cached = &frameCpuTextures.at(frameCpuTextureKey(texture, binding));
        }
        ComPtr<ID3D12Resource> storeTexture;
        UploadLease            storeUpload;
        std::uint64_t          storeBytes          = 0;
        auto&                  replayTexture       = storeVersion ? storeTexture : cached ? cached->resource
                                                                                          : draw.textures[slot];
        auto&                  replayTextureUpload = storeVersion ? storeUpload : cached ? cached->upload
                                                                                         : draw.textureUploads[slot];
        const auto             payload             = texture.payloadBytes();
        const auto             desc                = cached ? cached->preparation->description : binding ? replayTextureDescription(binding->ResourceLayout())
                                                                                                         : replayTextureDescription(texture);
        const auto             retainPayload       = [&]()
        {
            if (!cached)
                return;
            phaseEnd(PhaseTextures);
            frameCpuTexturePayloadBytes.fetch_sub(cached->RetainedPayloadBytes(), std::memory_order_relaxed);
            frameCpuTextureOwnedBytes.fetch_sub(cached->RetainedOwnedBytes(), std::memory_order_relaxed);
            struct Recount
            {
                Impl&                  renderer;
                const FrameCpuTexture& texture;

                ~Recount()
                {
                    renderer.frameCpuTexturePayloadBytes.fetch_add(texture.RetainedPayloadBytes(), std::memory_order_relaxed);
                    renderer.frameCpuTextureOwnedBytes.fetch_add(texture.RetainedOwnedBytes(), std::memory_order_relaxed);
                }
            } recount{ *this, *cached };
            auto       reusableBytes = std::move(cached->uploadedBytes);
            const auto reusableSize  = cached->uploadedSize;
            cached->uploadedSize     = 0;
            cached->uploadedVersion.reset();
            if (version)
            {
                reusableBytes.reset();
                cached->uploadedVersion = version;
            }
            else
            {
                if (reusableBytes && reusableSize == payload.size())
                    cached->uploadedBytes = std::move(reusableBytes);
                else
                {
                    reusableBytes.reset();
                    cached->uploadedBytes = std::make_unique_for_overwrite<std::uint8_t[]>(payload.size());
                }
                cached->uploadedSize = payload.size();
                std::memcpy(cached->uploadedBytes.get(), payload.data(), payload.size());
            }
            phaseEnd(PhaseTextureRetain);
        };
        ID3D12Resource* textureResource = nullptr;
        std::uint64_t   viewSerial      = 0;
        if (frameTextureId)
        {
            const auto found = frameTextures.find(frameTextureId);
            if (found == frameTextures.end())
                return fail("draw references a frame texture with no native producer");
            const auto produced = found->second->GetDesc();
            const auto owner    = frameTextureOwners.find(frameTextureId);
            const bool typed    = produced.Format == DXGI_FORMAT_R32_UINT &&
                                  (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM || desc.Format == DXGI_FORMAT_R16G16_FLOAT) &&
                                  owner != frameTextureOwners.end() && owner->second && owner->second->castable;
            if (produced.Width != desc.Width || produced.Height != desc.Height || (produced.Format != desc.Format && !typed) ||
                produced.MipLevels != 1 || produced.DepthOrArraySize != 1 || produced.SampleDesc.Count != 1)
                return fail("draw frame texture reference has incompatible storage");
            textureResource = found->second.Get();
            if (owner != frameTextureOwners.end() && owner->second && owner->second->resource.Get() == textureResource)
                viewSerial = owner->second->serial;
            countTexture(TextureFrame, 0);
        }
        else if (auto* stored = storeVersion ? findVersionTexture(*storeVersion) : nullptr)
        {
            useVersionTexture(storeVersion->get(), *stored);
            textureResource = stored->resource.Get();
            viewSerial      = stored->serial;
            if (keysComplete)
                storedEntries[storedSlots] = stored;
            ++storedSlots;
            versionTextureHits.fetch_add(1, std::memory_order_relaxed);
            replayTextureReuses.fetch_add(1, std::memory_order_relaxed);
            if (std::exchange(stored->recording, frameRecordings) == frameRecordings)
                countTexture(TextureRepeat, 0);
            else
            {
                replayTextureVersionReuses.fetch_add(1, std::memory_order_relaxed);
                countTexture(TextureMatch, 0);
            }
        }
        else if (cached && cached->recorded)
        {
            textureResource = cached->resource.Get();
            replayTextureReuses.fetch_add(1, std::memory_order_relaxed);
            countTexture(TextureRepeat, 0);
        }
        else if (cached && cached->resource && version && cached->uploadedVersion == version)
        {
            countTexture(TextureMatch, 0);
            textureResource        = cached->resource.Get();
            cached->recorded       = true;
            cached->recordedShared = true;
            replayTextureReuses.fetch_add(1, std::memory_order_relaxed);
            replayTextureVersionReuses.fetch_add(1, std::memory_order_relaxed);
        }
        else if (cached && cached->resource && [&]
                 {
                     phaseEnd(PhaseTextures);
                     const bool equal = (cached->uploadedVersion && cached->uploadedVersion->Payload()->size() == payload.size() &&
                                         std::equal(payload.begin(), payload.end(), cached->uploadedVersion->Payload()->begin())) ||
                                        (cached->uploadedBytes && cached->uploadedSize == payload.size() &&
                                         std::equal(payload.begin(), payload.end(), cached->uploadedBytes.get()));
                     phaseEnd(PhaseTextureCompare);
                     return equal;
                 }())
        {
            countTexture(TextureMatch, 0);
            textureResource        = cached->resource.Get();
            cached->recorded       = true;
            cached->recordedShared = bool(texture.sharedBytes);
            replayTextureReuses.fetch_add(1, std::memory_order_relaxed);
            replayTexturePayloadReuses.fetch_add(1, std::memory_order_relaxed);
            if (version)
                retainPayload();
        }
        else
        {
            countTexture(storeVersion                                                             ? TextureNew
                         : !cached                                                                ? TextureUncached
                         : cached->resource && !cached->uploadedVersion && !cached->uploadedBytes ? TextureUnretained
                         : cached->priorKey                                                       ? TextureChanged
                                                                                                  : TextureNew,
                         payload.size());
            NativeDrawReplayTexture described;
            if (storeVersion)
            {
                const auto layout   = (*storeVersion)->Layout();
                described.width     = layout.width;
                described.height    = layout.height;
                described.format    = layout.format;
                described.mipLevels = layout.mipLevels;
                described.dimension = layout.dimension;
            }
            const auto preparation = cached ? cached->preparation : prepareReplayTexture(device.Get(), storeVersion ? described : texture);
            if (!cached)
                replayTexturePreparationCreations.fetch_add(1, std::memory_order_relaxed);
            const auto& footprints       = preparation->footprints;
            const auto& rows             = preparation->rows;
            const auto& rowBytes         = preparation->rowBytes;
            const auto  subresourceCount = static_cast<UINT>(footprints.size());
            const auto  totalBytes       = preparation->totalBytes;
            if (preparation->packedBytes != payload.size() || totalBytes > 128ULL * 1024 * 1024 ||
                replayTextureFootprintBytes > kMaxReplayTextureFootprintBytes - totalBytes)
            {
                return fail("texture upload footprint does not match the decoded payload");
            }
            if (version)
            {
                const auto sourceLayout = version->Subresources();
                if (sourceLayout.size() != footprints.size())
                    return fail("texture version has incompatible native subresources");
                std::size_t sourceOffset = 0;
                for (UINT subresource = 0; subresource < subresourceCount; ++subresource)
                {
                    const auto& source = sourceLayout[subresource];
                    if (source.arraySlice != subresource / desc.MipLevels || source.mipLevel != subresource % desc.MipLevels ||
                        source.sourceOffset != sourceOffset || source.rowBytes != rowBytes[subresource] || source.rowCount != rows[subresource])
                        return fail("texture version source layout does not match native footprints");
                    sourceOffset += source.rowBytes * source.rowCount;
                }
            }
            replayTextureFootprintBytes += totalBytes;
            if (cached || storeVersion)
            {
                if (totalBytes > kMaxReplayTextureFootprintBytes - frameCpuTextureFootprintBytes)
                    return fail("frame CPU texture uploads exceed the footprint bound");
                frameCpuTextureFootprintBytes += totalBytes;
            }
            const auto previous             = replayTexture ? replayTexture->GetDesc() : D3D12_RESOURCE_DESC{};
            const bool reusedTexture        = replayTexture && previous.Width == desc.Width &&
                                              previous.Dimension == desc.Dimension &&
                                              previous.Height == desc.Height &&
                                              previous.MipLevels == desc.MipLevels &&
                                              previous.DepthOrArraySize == desc.DepthOrArraySize &&
                                              previous.Format == desc.Format;
            const auto replayTextureRequest = [&]()
            {
                auto request  = *NativeTextureDescOf(desc);
                request.usage = kNativeTextureSampled | kNativeTextureCopyDest;
                return request;
            };
            bool pooledTexture = false;
            if (!reusedTexture)
            {
                if (cached || storeVersion)
                {
                    if (cached)
                    {
                        returnPooled(texturePool, replayTexture, cached->resourceStorageBytes);
                        cached->resourceStorageBytes = 0;
                    }
                    std::uint64_t pooledBytes = 0;
                    replayTexture             = takePooled(texturePool, replayTextureRequest(), &pooledBytes);
                    pooledTexture             = bool(replayTexture);
                    storeBytes                = pooledBytes;
                    if (pooledTexture && cached)
                    {
                        cached->resourceStorageBytes = pooledBytes;
                        cached->resourceSerial       = ++textureResourceSerial;
                    }
                }
                else
                    replayTexture.Reset();
            }
            if (!reusedTexture && !pooledTexture)
            {
                const auto request = MakeD3D12TextureRequest(replayTextureRequest());
                hr                 = CreateD3D12Texture(device.Get(), castingDevice.Get(), request, replayTexture, frameBatch ? frameBatch->tap : tap);
                if (FAILED(hr))
                {
                    return fail("could not create replay texture");
                }
                if (cached)
                {
                    cached->resourceStorageBytes = resourceStorageBytes(device.Get(), replayTexture.Get());
                    cached->resourceSerial       = ++textureResourceSerial;
                }
                if (storeVersion)
                    storeBytes = resourceStorageBytes(device.Get(), replayTexture.Get());
                replayTextureCreations.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                replayTextureReuses.fetch_add(1, std::memory_order_relaxed);
            }
            const auto uploadStart = DevNow();
            phaseEnd(PhaseTextures, uploadStart);
            const bool reusedUpload = replayTextureUpload && replayTextureUpload.bytes() >= totalBytes;
            bool       pooledUpload = false;
            if (!reusedUpload)
            {
                replayTextureUpload.reset();
                replayTextureUpload = uploadPool.Acquire(totalBytes, 0);
                if (!replayTextureUpload)
                    return fail("could not create replay texture upload");
                pooledUpload = replayTextureUpload.reused();
            }
            auto* uploadBytes = replayTextureUpload.buffer().mapped;
            std::memset(uploadBytes, 0, static_cast<std::size_t>(totalBytes));
            std::size_t sourceOffset = 0;
            for (UINT subresource = 0; subresource < subresourceCount; ++subresource)
            {
                for (UINT row = 0; row < rows[subresource]; ++row)
                {
                    const auto rowStart = static_cast<std::size_t>(footprints[subresource].Offset) +
                                          static_cast<std::size_t>(row) * footprints[subresource].Footprint.RowPitch;
                    std::memcpy(uploadBytes + rowStart,
                                payload.data() + sourceOffset,
                                static_cast<std::size_t>(rowBytes[subresource]));
                    sourceOffset += static_cast<std::size_t>(rowBytes[subresource]);
                }
            }
#if REREVVED_DEVELOPER
            if (textureTableTraceOn.load(std::memory_order_relaxed))
            {
                std::uint64_t hash = 14695981039346656037ULL;
                for (std::size_t at = 0; at < static_cast<std::size_t>(totalBytes); ++at)
                    hash = (hash ^ uploadBytes[at]) * 1099511628211ULL;
                std::lock_guard lock(textureTableTraceMutex);
                textureUploadTrace.emplace_back(totalBytes, hash);
            }
#endif
            (reusedUpload || pooledUpload ? replayTextureUploadReuses : replayTextureUploadCreations).fetch_add(1, std::memory_order_relaxed);
            const auto uploadEnd = DevNow();
#if REREVVED_DEVELOPER
            const auto uploadSpan = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(uploadEnd - uploadStart).count());
            replayTextureUploadNanoseconds.fetch_add(uploadSpan, std::memory_order_relaxed);
            phaseExact(PhaseTextureUpload, uploadSpan, uploadEnd);
#endif
            slotUploaded = true;
            reportPooledUploads();
            forgetList();
            NativeD3D12CopyRecorder copies(commandList.Get());
            const NativeTextureRef  uploadTarget{ replayTexture.Get() };
            if (reusedTexture || pooledTexture)
                copies.TransitionTexture(uploadTarget, NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
            NativeBufferTextureCopy copy;
            copy.texture          = uploadTarget;
            copy.buffer           = { replayTextureUpload.buffer().resource.Get() };
            copy.mipLevels        = preparation->description.MipLevels;
            const auto copyFormat = NativeResourceFormatFromD3D12(preparation->description.Format);
            for (UINT subresource = 0; subresource < subresourceCount; ++subresource)
            {
                copy.layout      = NativeCopyLayoutOf(footprints[subresource], copyFormat);
                copy.subresource = subresource;
                copies.CopyBufferToTexture(copy);
            }
            copies.TransitionTexture(uploadTarget, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
            textureResource = replayTexture.Get();
            if (cached)
            {
                cached->recorded       = true;
                cached->recordedShared = bool(texture.sharedBytes);
                retainPayload();
            }
            else if (storeVersion)
            {
                frameRetiredUploadLeases.push_back(std::move(storeUpload));
                const auto* key = storeVersion->get();
                versionTexturesOpen.push_back(key);
                VersionTextures::iterator entry;
                bool                      inserted = false;
                try
                {
                    std::tie(entry, inserted) = versionTextures.try_emplace(key);
                }
                catch (...)
                {
                    versionTexturesOpen.pop_back();
                    throw;
                }
                if (!inserted)
                {
                    versionTexturesOpen.pop_back();
                    frameRetiredUploads.push_back(std::move(storeTexture));
                }
                else
                {
                    entry->second = VersionTexture{ *storeVersion, std::move(storeTexture), storeBytes, 0, ++versionTextureClock, frameRecordings, true, true, ++textureResourceSerial };
                    viewSerial    = entry->second.serial;
                    versionTextureBytes += storeBytes;
                }
                versionTextureUploads.fetch_add(1, std::memory_order_relaxed);
                trimVersionTextures();
                noteVersionTextureBytes();
            }
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srv;
        std::memset(&srv, 0, sizeof(srv));
        srv.Format                        = desc.Format;
        srv.Texture2D.MipLevels           = desc.MipLevels;
        srv.Texture2D.ResourceMinLODClamp = 0.0F;
        const auto& swizzle               = binding ? binding->swizzle : texture.swizzle;
        srv.Shader4ComponentMapping       = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
        if (desc.DepthOrArraySize == 6)
        {
            srv.ViewDimension                      = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv.Texture2DArray.MostDetailedMip     = 0;
            srv.Texture2DArray.MipLevels           = desc.MipLevels;
            srv.Texture2DArray.FirstArraySlice     = 0;
            srv.Texture2DArray.ArraySize           = 6;
            srv.Texture2DArray.PlaneSlice          = 0;
            srv.Texture2DArray.ResourceMinLODClamp = 0.0F;
        }
        else
        {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        }
        const auto serial  = cached ? cached->resourceSerial : viewSerial;
        pendingViews[slot] = { textureResource, srv, serial, desc.MipLevels, desc.DepthOrArraySize == 6 };
    }
    D3D12BindingCounters counters = atomicBindingCounters();
#if REREVVED_DEVELOPER
    counters.textureViewReuses  = &textureViewReuses;
    counters.textureSrvWrites   = &textureSrvWrites;
    counters.srvTableReuses     = &srvTableReuses;
    counters.textureSetMemoHits = &textureSetMemoHits;
#endif
    const auto                        descriptors  = bindings(counters, frameBatch ? frameBatch->tap : tap);
    const D3D12_GPU_DESCRIPTOR_HANDLE textureTable = descriptors.BindTextureTable(draw, tableRecorded ? &frameBatch->textureTable : nullptr, pendingViews.data(), textureCount, memoHit);
    if (tableRecorded && textureSetMemo)
    {
        auto& previous     = frameBatch->textureTable;
        previous.keysValid = keysComplete && !slotUploaded && previous.count == textureCount;
        if (previous.keysValid && !memoHit)
        {
            std::copy(slotKeys.begin(), slotKeys.begin() + textureCount, previous.keys.begin());
            previous.storedSlots   = storedSlots;
            previous.storedEntries = storedEntries;
            previous.generation    = textureStoreGeneration;
            previous.recording     = frameRecordings;
        }
    }
    phaseEnd(PhaseTextures);
    std::array<D3D12_SAMPLER_DESC, kNativeDrawReplayTextureSlots> samplers;
    for (UINT slot = 0; slot < textureCount; ++slot)
    {
        const auto& state   = admission ? admission->TextureBindings()[slot].sampler : recipe.samplers.empty() ? recipe.sampler
                                                                                                               : recipe.samplers[slot];
        auto&       sampler = samplers[slot];
        std::memset(&sampler, 0, sizeof(sampler));
        if (state.anisotropy != 0)
        {
            sampler.Filter        = D3D12_FILTER_ANISOTROPIC;
            sampler.MaxAnisotropy = 1U << (state.anisotropy - 1);
        }
        else
        {
            sampler.Filter = D3D12_ENCODE_BASIC_FILTER(
                state.minLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                state.magLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                state.mipLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                D3D12_FILTER_REDUCTION_TYPE_STANDARD);
            sampler.MaxAnisotropy = 1;
        }
        sampler.AddressU       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(state.address[0]);
        sampler.AddressV       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(state.address[1]);
        sampler.AddressW       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(state.address[2]);
        sampler.MipLODBias     = state.mipBias;
        sampler.MinLOD         = state.minLod;
        sampler.MaxLOD         = state.maxLod;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        std::copy(state.border.begin(), state.border.end(), sampler.BorderColor);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE samplerTable{};
    if (frameBatch && textureCount && !descriptors.BindFrameSamplerTable(frameBatch->samplers, frameBatch->samplerHeap.Get(), frameSamplerEntries, samplers.data(), textureCount, samplerTable))
        return fail("native frame sampler tables exceed their owner heap");
    if (!frameBatch && textureCount)
        samplerTable = descriptors.BindDrawSamplerTable(draw, samplers.data(), textureCount);

    // Upload extents stay aligned through last use; arena or slot rewrites wait
    // for their fence.
#if REREVVED_DEVELOPER
    const auto countDrawUpload = [&](std::size_t inputSlot, std::size_t bytes)
    {
        drawUploadBytes[inputSlot < 3 ? 0 : inputSlot - 2] += bytes;
    };
#else
    const auto countDrawUpload = [](std::size_t, std::size_t)
    {
    };
#endif
    const auto updateDrawUpload = [&](std::size_t size, const auto& write, ComPtr<ID3D12Resource>& resource, std::size_t inputSlot)
    {
        if (frameDraw)
        {
            const auto capacity = (size + 255U) & ~std::size_t(255U);
            const auto limit    = frameUploadArena ? frameUploadArena.bytes() : 0;
            if (!frameUploadMapped || size > capacity || frameUploadCursor > limit ||
                capacity > limit - frameUploadCursor)
                return false;
            auto* mapped = frameUploadMapped + frameUploadCursor;
            write(mapped);
            if (inputSlot < 3)
                std::memset(mapped + size, 0, capacity - size);
            countDrawUpload(inputSlot, inputSlot < 3 ? capacity : size);
            draw.uploadAddresses[inputSlot] = frameUploadArena.buffer().gpu + frameUploadCursor;
            frameUploadCursor += capacity;
            return true;
        }
        const bool reused = resource && resource->GetDesc().Width >= size;
        if (!reused)
        {
            resource.Reset();
            if (!createReplayUploadBuffer(device.Get(), size, resource, frameBatch ? frameBatch->tap : tap))
                return false;
        }
        const auto        capacity = static_cast<std::size_t>(resource->GetDesc().Width);
        const D3D12_RANGE noRead{ 0, 0 };
        void*             mapped = nullptr;
        if (FAILED(resource->Map(0, &noRead, &mapped)))
            return false;
        write(static_cast<std::uint8_t*>(mapped));
        // Root CBVs have no view size. Clear retained tail bytes when shrinking
        // so a smaller recipe cannot observe a previous draw's constants.
        if (inputSlot < 3)
            std::memset(static_cast<std::uint8_t*>(mapped) + size, 0, capacity - size);
        countDrawUpload(inputSlot, inputSlot < 3 ? capacity : size);
        const D3D12_RANGE written{ 0, capacity };
        resource->Unmap(0, &written);
        draw.uploadAddresses[inputSlot] = resource->GetGPUVirtualAddress();
        (reused ? replayDrawUploadReuses : replayDrawUploadCreations).fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    phaseEnd(PhaseSamplers);

    enum UploadSplit : std::size_t
    {
        SplitConstants,
        SplitDiagnostics,
        SplitResidency,
        SplitVertex,
        SplitIndex,
    };
#if REREVVED_DEVELOPER
    const auto                                                                   drawUploadStart = readClock ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::array<std::uint64_t, NativeDrawReplayTimingStats::kUploadSplits.size()> uploadSplit{};
    auto                                                                         splitClock = drawUploadStart;
    const auto                                                                   splitMark  = [&](std::size_t kind)
    {
        if (!clockTiming)
            return;
        const auto now = std::chrono::steady_clock::now();
        uploadSplit[kind] += kSampleWeight * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - splitClock).count());
        splitClock = now;
    };
#else
    const auto splitMark = [](std::size_t)
    {
    };
#endif
#if REREVVED_DEVELOPER
    std::array<const std::vector<std::uint8_t>*, 3> equalPreviousBlocks{};
#endif
    const auto makeConstantBuffer = [&](const std::vector<std::uint8_t>& bytes,
                                        ComPtr<ID3D12Resource>&          resource,
                                        std::size_t                      inputSlot)
    {
        const std::uint32_t size     = alignConstantBytes(bytes.size());
        auto&               uploaded = uploadedConstants[inputSlot];
        if (frameDraw && uploaded.source && uploaded.epoch == frameUploadEpoch && uploaded.source->size() == bytes.size() &&
            (bytes.empty() || std::memcmp(uploaded.source->data(), bytes.data(), bytes.size()) == 0))
        {
            draw.uploadAddresses[inputSlot] = uploaded.address;
#if REREVVED_DEVELOPER
            equalPreviousBlocks[inputSlot] = uploaded.source;
#endif
            uploaded.source = &bytes;
            return true;
        }
        if (!updateDrawUpload(size, [&](std::uint8_t* mapped)
                              {
                                  std::memcpy(mapped, bytes.data(), bytes.size());
                                  std::memset(mapped + bytes.size(), 0, size - bytes.size());
                              },
                              resource,
                              inputSlot))
            return false;
        if (frameDraw)
            uploaded = { &bytes, draw.uploadAddresses[inputSlot], frameUploadEpoch };
        return true;
    };
#if REREVVED_DEVELOPER
    bool residentGeometry = false;
    if (phaseTiming && frameDraw && recipe.sharedVertexData)
    {
        const auto& owner = recipe.sharedVertexData;
        if (owner.get() == lastVertexData && !lastVertexOwner.owner_before(owner) && !owner.owner_before(lastVertexOwner))
            residentGeometry = true;
        else
        {
            if (uploadedVertexOwners.size() >= kUploadedVertexOwners && !uploadedVertexOwners.contains(owner.get()))
            {
                std::erase_if(uploadedVertexOwners, [](const auto& seen)
                              {
                                  return seen.second.expired();
                              });
                for (auto seen = uploadedVertexOwners.begin(); uploadedVertexOwners.size() > kUploadedVertexOwners * 3 / 4;)
                    seen = uploadedVertexOwners.erase(seen);
            }
            auto [entry, inserted] = uploadedVertexOwners.try_emplace(owner.get(), owner);
            const bool sameOwner   = !inserted && !entry->second.owner_before(owner) && !owner.owner_before(entry->second);
            residentGeometry       = sameOwner;
            if (!inserted && !sameOwner)
                entry->second = owner;
            lastVertexOwner = owner;
            lastVertexData  = owner.get();
        }
    }
#endif
    splitMark(SplitDiagnostics);
    if (!makeConstantBuffer(recipe.vertexConstants, draw.vertexConstants, 0) ||
        !makeConstantBuffer(recipe.pixelConstants, draw.pixelConstants, 1) ||
        !makeConstantBuffer(recipe.sharedConstants, draw.sharedConstants, 2))
    {
        return fail("could not update replay stage constant buffers");
    }
    splitMark(SplitConstants);
#if REREVVED_DEVELOPER
    if (phaseTiming && frameDraw && frameBatch)
    {
        const std::array<const std::vector<std::uint8_t>*, 3> blocks{ &recipe.vertexConstants, &recipe.pixelConstants, &recipe.sharedConstants };
        for (std::size_t stage = 0; stage < blocks.size(); ++stage)
        {
            const auto& bytes = *blocks[stage];
            const auto  hash  = equalPreviousBlocks[stage] && equalPreviousBlocks[stage] == chunkPreviousBlocks[stage] && chunkPreviousConstants[stage]
                                    ? chunkPreviousConstants[stage]
                                    : (XXH3_64bits(bytes.data(), bytes.size()) ^ ((stage + 1) * 0x9E3779B97F4A7C15ULL)) | 1;
            const auto  size  = alignConstantBytes(bytes.size());
            if (chunkPreviousConstants[stage] == hash)
                repeatPreviousBytes[stage] += size;
            if (noteChunkConstant(hash))
                repeatChunkBytes[stage] += size;
            chunkPreviousConstants[stage] = hash;
            chunkPreviousBlocks[stage]    = &bytes;
        }
    }
    splitMark(SplitDiagnostics);
#endif

    // The draw's residency outcome publishes with its recording, but the
    // table's own events are real even when the draw fails afterwards.
    struct ResidencyDraw
    {
        Impl&         renderer;
        bool          hit = false, miss = false, copied = false, published = false;
        std::uint64_t bytes    = 0;
        int           fallback = -1;
        bool          indexHit = false, indexMiss = false, indexCopied = false;
        std::uint64_t indexBytes    = 0;
        int           indexFallback = -1;

        ~ResidencyDraw()
        {
#if REREVVED_DEVELOPER
            if (copied && !published)
                renderer.residentUploadFailures.fetch_add(1, std::memory_order_relaxed);
            if (indexCopied && !published)
                renderer.residentIndexUploadFailures.fetch_add(1, std::memory_order_relaxed);
#endif
            if (renderer.vertexResidency || renderer.indexResidency)
                renderer.publishVertexResidency();
        }
    } residency{ *this };

    vertex_residency::Decision residencyPlan;
    const auto                 vertexBatch = frameBatch ? static_cast<std::uint32_t>(frameBatch - frameCommandBatches.data()) : 0;
    if (vertexResidency)
    {
        vertex_residency::Request request;
        request.owner      = recipe.sharedVertexData ? &recipe.sharedVertexData : nullptr;
        request.length     = recipe.vertexBytes().size();
        request.generation = residencyGeneration;
        request.batch      = vertexBatch;
        request.frameDraw  = frameDraw != nullptr;
        request.frameBatch = frameBatch != nullptr;
        residencyPlan      = vertexResidency->Plan(request, [this]
                                                   {
                                                  return residencyCompleted();
                                                   });
        if (residencyPlan.kind != vertex_residency::Decision::Kind::Fallback && residencySchedulingFault.exchange(0, std::memory_order_relaxed))
        {
            vertexResidency->Abandon(residencyPlan);
            residencyPlan        = {};
            residencyPlan.kind   = vertex_residency::Decision::Kind::Fallback;
            residencyPlan.reason = vertex_residency::Reason::Scheduling;
        }
        if (residencyPlan.kind == vertex_residency::Decision::Kind::Hit)
        {
            draw.uploadAddresses[3] = residencyChunkAddresses[residencyPlan.where.chunk] + residencyPlan.where.offset;
            residency.hit           = true;
            residency.bytes         = residencyPlan.length;
            if (residencyThrowFault.exchange(0, std::memory_order_relaxed))
                throw std::runtime_error("native vertex residency test fault");
        }
        else if (residencyPlan.kind == vertex_residency::Decision::Kind::Fallback)
            residency.fallback = static_cast<int>(residencyPlan.reason);
    }
    splitMark(SplitResidency);
    if (!residency.hit)
    {
        const auto stagingOffset   = frameUploadCursor;
        auto*      stagingResource = frameUploadArena ? frameUploadArena.buffer().resource.Get() : nullptr;
        const bool staged          = !(residencyPlan.kind == vertex_residency::Decision::Kind::Miss && residencyStagingFault.exchange(0, std::memory_order_relaxed)) &&
                                     updateDrawUpload(recipe.vertexBytes().size(), [&](std::uint8_t* mapped)
                                                      {
                                                 std::memcpy(mapped, recipe.vertexBytes().data(), recipe.vertexBytes().size());
                                                      },
                                                      draw.vertexBuffer,
                                                      3);
        splitMark(SplitVertex);
        if (!staged)
        {
            if (residencyPlan.kind == vertex_residency::Decision::Kind::Miss)
            {
                vertexResidency->Abandon(residencyPlan);
#if REREVVED_DEVELOPER
                residentUploadFailures.fetch_add(1, std::memory_order_relaxed);
#endif
            }
            return fail("could not update replay vertex buffer");
        }
        if (residencyPlan.kind == vertex_residency::Decision::Kind::Miss)
        {
            const NativeBufferRef chunk{ residencyChunks[residencyPlan.where.chunk].Get() };
            forgetList();
            NativeD3D12CopyRecorder copies(commandList.Get());
            const auto              transition = [&](NativeBufferUse before, NativeBufferUse after, bool postCopy = false)
            {
                copies.TransitionBuffer(chunk, before, after);
                if (postCopy)
                    residencyBarriers.fetch_add(1, std::memory_order_relaxed);
            };
            // COMMON promotes to a copy destination; a chunk this list already
            // read or wrote must transition first.
            if (vertexResidency->NeedsPreCopyBarrier(vertexBatch, residencyPlan.where.chunk))
            {
                transition(NativeBufferUse::VertexConstant, NativeBufferUse::CopyDestination);
                residencyPreBarriers.fetch_add(1, std::memory_order_relaxed);
            }
            copies.CopyBuffer({ chunk, { stagingResource }, residencyPlan.where.offset, stagingOffset, residencyPlan.length });
            transition(NativeBufferUse::CopyDestination, NativeBufferUse::VertexConstant, true);
            residency.copied = true;
            if (vertexResidency->Commit(residencyPlan, vertexBatch))
            {
                residencyAdmissions.fetch_add(1, std::memory_order_relaxed);
                draw.uploadAddresses[3] = residencyChunkAddresses[residencyPlan.where.chunk] + residencyPlan.where.offset;
                residency.miss          = true;
                residency.bytes         = residencyPlan.length;
            }
        }
    }
    splitMark(SplitResidency);
    const auto                 indexByteCount = recipe.indexSpan().size() * sizeof(std::uint32_t);
    vertex_residency::Decision indexPlan;
    if (indexResidency)
    {
        vertex_residency::IndexRequest request;
        request.owner      = recipe.sharedIndices ? &recipe.sharedIndices : nullptr;
        request.length     = indexByteCount;
        request.generation = indexResidencyGeneration;
        request.variant    = vertex_residency::kIndexVariantR32Little;
        request.batch      = vertexBatch;
        request.frameDraw  = frameDraw != nullptr;
        request.frameBatch = frameBatch != nullptr;
        indexPlan          = indexResidency->Plan(request, [this]
                                                  {
                                             return residencyCompleted();
                                                  });
        if (indexPlan.kind == vertex_residency::Decision::Kind::Hit)
        {
            draw.uploadAddresses[4] = indexChunkAddresses[indexPlan.where.chunk] + indexPlan.where.offset;
            residency.indexHit      = true;
            residency.indexBytes    = indexPlan.length;
        }
        else if (indexPlan.kind == vertex_residency::Decision::Kind::Fallback)
            residency.indexFallback = static_cast<int>(indexPlan.reason);
    }
    else if (indexInitFailed)
        residency.indexFallback = static_cast<int>(vertex_residency::Reason::DisabledAfterInitFailure);
    if (!residency.indexHit)
    {
        const auto stagingOffset   = frameUploadCursor;
        auto*      stagingResource = frameUploadArena ? frameUploadArena.buffer().resource.Get() : nullptr;
        if (!updateDrawUpload(indexByteCount, [&](std::uint8_t* mapped)
                              {
                                  if constexpr (std::endian::native == std::endian::little)
                                      std::memcpy(mapped, recipe.indexSpan().data(), indexByteCount);
                                  else
                                      for (std::size_t index = 0; index < recipe.indexSpan().size(); ++index)
                                      {
                                          const std::uint32_t value = recipe.indexSpan()[index];
                                          mapped[index * 4 + 0]     = static_cast<std::uint8_t>(value);
                                          mapped[index * 4 + 1]     = static_cast<std::uint8_t>(value >> 8);
                                          mapped[index * 4 + 2]     = static_cast<std::uint8_t>(value >> 16);
                                          mapped[index * 4 + 3]     = static_cast<std::uint8_t>(value >> 24);
                                      }
                              },
                              draw.indexBuffer,
                              4))
        {
            if (indexPlan.kind == vertex_residency::Decision::Kind::Miss)
            {
                indexResidency->Abandon(indexPlan);
#if REREVVED_DEVELOPER
                residentIndexUploadFailures.fetch_add(1, std::memory_order_relaxed);
#endif
            }
            return fail("could not update replay index buffer");
        }
        if (indexPlan.kind == vertex_residency::Decision::Kind::Miss)
        {
            const NativeBufferRef chunk{ indexChunks[indexPlan.where.chunk].Get() };
            forgetList();
            NativeD3D12CopyRecorder copies(commandList.Get());
            if (indexResidency->NeedsPreCopyBarrier(vertexBatch, indexPlan.where.chunk))
                copies.TransitionBuffer(chunk, NativeBufferUse::Index, NativeBufferUse::CopyDestination);
            copies.CopyBuffer({ chunk, { stagingResource }, indexPlan.where.offset, stagingOffset, indexPlan.length });
            copies.TransitionBuffer(chunk, NativeBufferUse::CopyDestination, NativeBufferUse::Index);
            residency.indexCopied = true;
            if (indexResidency->Commit(indexPlan, vertexBatch))
            {
                draw.uploadAddresses[4] = indexChunkAddresses[indexPlan.where.chunk] + indexPlan.where.offset;
                residency.indexMiss     = true;
                residency.indexBytes    = indexPlan.length;
            }
        }
    }
    splitMark(SplitIndex);

#if REREVVED_DEVELOPER
    if (residentGeometry)
        residentBytes = { recipe.vertexBytes().size(), indexByteCount };
    if (readClock)
        replayDrawUploadNanoseconds.fetch_add((phaseTiming ? kSampleWeight : 1) * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - drawUploadStart).count()), std::memory_order_relaxed);
#endif
    phaseEnd(PhaseDrawUpload);

    struct CopyConstants
    {
        std::uint32_t sampleA;
        std::uint32_t sampleB;
        std::uint32_t sampleCount;
        std::uint32_t padding;
    };

    const CopyConstants           initConstants{ 0, 0, 0, 0 };
    const CopyConstants           resolveConstants{ 0, 0, 0, 0 };
    const CopyConstants           resolveSample3Constants{ 3, 3, 0, 0 };
    std::array<std::uint8_t, 256> initConstantBytes{};
    std::array<std::uint8_t, 256> resolveConstantBytes{};
    std::array<std::uint8_t, 256> resolveSample3ConstantBytes{};
    std::memcpy(initConstantBytes.data(), &initConstants, sizeof(initConstants));
    std::memcpy(resolveConstantBytes.data(), &resolveConstants, sizeof(resolveConstants));
    std::memcpy(resolveSample3ConstantBytes.data(),
                &resolveSample3Constants,
                sizeof(resolveSample3Constants));
    if (!replayCopyConstants)
    {
        if (!createReplayUploadBuffer(device.Get(),
                                      initConstantBytes.data(),
                                      initConstantBytes.size(),
                                      replayCopyConstants,
                                      frameBatch ? frameBatch->tap : tap))
        {
            return fail("could not create replay copy constants");
        }
        ++replayImmutableConstantCreations;
    }
    if (readback && !replayResolveConstants)
    {
        if (!createReplayUploadBuffer(device.Get(),
                                      resolveConstantBytes.data(),
                                      resolveConstantBytes.size(),
                                      replayResolveConstants,
                                      frameBatch ? frameBatch->tap : tap))
        {
            return fail("could not create replay resolve constants");
        }
        ++replayImmutableConstantCreations;
    }
    if (readback && !replayResolveConstantsSample3)
    {
        if (!createReplayUploadBuffer(device.Get(),
                                      resolveSample3ConstantBytes.data(),
                                      resolveSample3ConstantBytes.size(),
                                      replayResolveConstantsSample3,
                                      frameBatch ? frameBatch->tap : tap))
        {
            return fail("could not create replay sample-3 constants");
        }
        ++replayImmutableConstantCreations;
    }

    const D3D12_CPU_DESCRIPTOR_HANDLE rtvStart =
        replayRtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (std::size_t index = 0; index < replayColorTargets.size(); ++index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtvStart;
        handle.ptr += static_cast<SIZE_T>(index) * replayRtvStride;
        [[maybe_unused]] const bool written = writeColorRtv(static_cast<std::uint32_t>(index), replayColorTargets[index].Get(), handle);
#if REREVVED_DEVELOPER
        drawRtvWrites += written ? 1 : 0;
#endif
    }
    D3D12_CPU_DESCRIPTOR_HANDLE resolvedRtv = rtvStart;
    resolvedRtv.ptr += static_cast<SIZE_T>(4) * replayRtvStride;
    if (readback)
    {
        device->CreateRenderTargetView(replayResolvedTarget.Get(), nullptr, resolvedRtv);
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC initialSrv{};
    initialSrv.Format                  = colorFormat;
    initialSrv.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    initialSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    initialSrv.Texture2D.MipLevels     = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE srvStart =
        draw.viewCpu;
    if (initializeFromSamples)
    {
        descriptors.ObserveHelperView(draw, srvStart, replayInitialSample0.Get(), &initialSrv);
        device->CreateShaderResourceView(replayInitialSample0.Get(), &initialSrv, srvStart);
        D3D12_CPU_DESCRIPTOR_HANDLE sample1Srv = srvStart;
        sample1Srv.ptr += static_cast<SIZE_T>(replaySrvStride);
        descriptors.ObserveHelperView(draw, sample1Srv, replayInitialSample1.Get(), &initialSrv);
        device->CreateShaderResourceView(replayInitialSample1.Get(), &initialSrv, sample1Srv);
    }
    if (readback || gamma)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC msaaSrv{};
        msaaSrv.Format        = colorFormat;
        msaaSrv.ViewDimension = recipe.sampleCount == 1 ? D3D12_SRV_DIMENSION_TEXTURE2D : D3D12_SRV_DIMENSION_TEXTURE2DMS;
        if (recipe.sampleCount == 1)
            msaaSrv.Texture2D.MipLevels = 1;
        msaaSrv.Shader4ComponentMapping       = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        D3D12_CPU_DESCRIPTOR_HANDLE targetSrv = srvStart;
        targetSrv.ptr += static_cast<SIZE_T>(2) * replaySrvStride;
        descriptors.ObserveHelperView(draw, targetSrv, replayColorTargets[0].Get(), &msaaSrv);
        device->CreateShaderResourceView(replayColorTargets[0].Get(), &msaaSrv, targetSrv);
    }

    NativeD3D12CopyRecorder copies(commandList.Get());
    const auto              transitionTexture = [&](ID3D12Resource*  resource,
                                                    NativeTextureUse before,
                                                    NativeTextureUse after)
    {
        copies.TransitionTexture({ resource }, before, after);
    };
    if (initializeFromSamples)
    {
        transitionTexture(replayInitialSample0.Get(),
                          NativeTextureUse::CopyDestination,
                          NativeTextureUse::PixelShaderRead);
        transitionTexture(replayInitialSample1.Get(),
                          NativeTextureUse::CopyDestination,
                          NativeTextureUse::PixelShaderRead);
    }

    D3D12_VIEWPORT fullTargetViewport{ 0.0F,
                                       0.0F,
                                       static_cast<float>(recipe.width),
                                       static_cast<float>(recipe.height),
                                       0.0F,
                                       1.0F };
    D3D12_RECT     fullTargetScissor{ 0,
                                      0,
                                      static_cast<LONG>(recipe.width),
                                      static_cast<LONG>(recipe.height) };
    D3D12_VIEWPORT replayViewport{ recipe.viewport.x,
                                   recipe.viewport.y,
                                   recipe.viewport.width,
                                   recipe.viewport.height,
                                   recipe.viewport.minDepth,
                                   recipe.viewport.maxDepth };
    D3D12_RECT     replayScissor{ recipe.scissor.left,
                                  recipe.scissor.top,
                                  recipe.scissor.right,
                                  recipe.scissor.bottom };
    const bool     helperPass = initializeFromSamples || ((recipe.depth.enabled || recipe.stencil.enabled) && !replayDepthInitialized && !recipe.depth.initialSamples.empty());
    if (helperPass || readback || gamma != nullptr)
        draw.nullCubeViews.fill({});
    if (!skipDeadDrawSetup || helperPass)
    {
        forgetList();
        commandList->RSSetViewports(1, &fullTargetViewport);
        commandList->RSSetScissorRects(1, &fullTargetScissor);
        commandList->SetGraphicsRootSignature(replayCopyRootSignature.Get());
    }
    if (!skipDeadDrawSetup || helperPass || draw.srvHeap)
    {
        if (draw.srvHeap && listState)
            listState->InvalidateRootArguments();
        bindDrawHeaps(commandList.Get(), draw);
    }
    if (!preserveTargets)
        forgetList();
    D3D12_CPU_DESCRIPTOR_HANDLE targetRtvs[4];
    for (std::size_t index = 0; index < 4; ++index)
    {
        targetRtvs[index] = rtvStart;
        targetRtvs[index].ptr += static_cast<SIZE_T>(index) * replayRtvStride;
        if (!preserveTargets)
            commandList->ClearRenderTargetView(targetRtvs[index], clearValue.Color, 0, nullptr);
    }
    if (initializeFromSamples)
    {
        commandList->SetPipelineState(helper->copy.Get());
        commandList->SetGraphicsRootDescriptorTable(0, draw.viewGpu);
        commandList->SetGraphicsRootConstantBufferView(1, replayCopyConstants->GetGPUVirtualAddress());
        commandList->OMSetRenderTargets(4, targetRtvs, FALSE, nullptr);
        commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commandList->DrawInstanced(3, 1, 0, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE sample1Gpu = draw.viewGpu;
        sample1Gpu.ptr += static_cast<UINT64>(replaySrvStride);
        commandList->SetPipelineState(helper->copySample3.Get());
        commandList->SetGraphicsRootDescriptorTable(0, sample1Gpu);
        commandList->DrawInstanced(3, 1, 0, 0);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE depthDsv{};
    if (recipe.depth.enabled || recipe.stencil.enabled)
    {
        const bool initializeDepth = !replayDepthInitialized;
        if (initializeDepth)
        {
            if (!replayDsvHeap)
            {
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
                heapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
                heapDesc.NumDescriptors = 1;
                hr                      = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&replayDsvHeap));
                if (FAILED(hr))
                    return fail("could not create replay DSV heap");
                ++replayDescriptorHeapCreations;
            }
            auto desc              = *NativeTextureDescOf(replayColorTargets[0]->GetDesc());
            desc.format            = NativeTextureFormat::Depth24Stencil8;
            desc.usage             = kNativeTextureDepthTarget;
            desc.initialUse        = NativeTextureInitialUse::DepthTarget;
            const auto depthFormat = NativeResourceFormatD3D12(desc.format);
            if (frameAttachmentCaching)
                activateFrameDepthAttachment(frameKey({ recipe.width, recipe.height, recipe.sampleCount, depthFormat }));
            if (replayDepthTarget)
            {
                const auto previous = replayDepthTarget->GetDesc();
                if (previous.Width != desc.width || previous.Height != desc.height ||
                    previous.Format != depthFormat || previous.SampleDesc.Count != desc.sampleCount)
                {
                    returnPooled(attachmentPool, replayDepthTarget);
                }
            }
            if (!replayDepthTarget)
                replayDepthTarget = takePooled(attachmentPool, desc);
            if (replayDepthTarget)
            {
                ++replayDepthTargetReuses;
            }
            else
            {
                const auto request = MakeD3D12TextureRequest(desc);
                noteAttachmentStorage();
                const auto started = DevNow();
                hr                 = CreateD3D12Texture(device.Get(), castingDevice.Get(), request, replayDepthTarget, nullptr);
                countAttachmentCreate(started);
                if (SUCCEEDED(hr))
                    ReportD3D12TextureCreated(frameBatch ? frameBatch->tap : tap, request);
                if (FAILED(hr))
                {
                    return fail("could not create replay D24 depth target");
                }
                ++replayDepthTargetCreations;
            }
            D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
            dsv.ViewDimension = recipe.sampleCount == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
            depthDsv          = replayDsvHeap->GetCPUDescriptorHandleForHeapStart();
            device->CreateDepthStencilView(replayDepthTarget.Get(), &dsv, depthDsv);
            replayDsvResource = replayDepthTarget.Get();
            forgetList();
            commandList->ClearDepthStencilView(depthDsv,
                                               D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                               recipe.depth.initialClear,
                                               0,
                                               0,
                                               nullptr);
            replayDepthInitialized = true;
        }
        else if (replayDsvResource != replayDepthTarget.Get())
        {
            // A resume activates a preserved attachment without initializing
            // it, so the shared view must name the active depth again.
            if (!replayDsvHeap || !replayDepthTarget)
                return fail("replay depth is initialized without a depth target");
            D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
            dsv.ViewDimension = recipe.sampleCount == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
            device->CreateDepthStencilView(replayDepthTarget.Get(), &dsv, replayDsvHeap->GetCPUDescriptorHandleForHeapStart());
            replayDsvResource = replayDepthTarget.Get();
        }
        depthDsv = replayDsvHeap->GetCPUDescriptorHandleForHeapStart();
        if (readback && recipe.depth.enabled)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv{};
            depthSrv.Format        = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            depthSrv.ViewDimension = recipe.sampleCount == 1 ? D3D12_SRV_DIMENSION_TEXTURE2D : D3D12_SRV_DIMENSION_TEXTURE2DMS;
            if (recipe.sampleCount == 1)
                depthSrv.Texture2D.MipLevels = 1;
            depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            auto handle                      = srvStart;
            handle.ptr += static_cast<SIZE_T>(depthSrvBase + 2) * replaySrvStride;
            descriptors.ObserveHelperView(draw, handle, replayDepthTarget.Get(), &depthSrv);
            device->CreateShaderResourceView(replayDepthTarget.Get(), &depthSrv, handle);
        }

        if (initializeDepth && !recipe.depth.initialSamples.empty())
        {
            if (!helper->depthCopy[0] || !helper->depthCopy[1])
                return fail("could not create replay depth initialization pipeline");
            forgetList();
            commandList->OMSetRenderTargets(0, nullptr, FALSE, &depthDsv);
            for (std::size_t plane = 0; plane < 2; ++plane)
            {
                const auto                      first = recipe.depth.initialSamples.begin() + plane * outputPlaneBytes;
                const std::vector<std::uint8_t> bytes(first, first + outputPlaneBytes);
                if (!makeRowUpload(bytes, replayInitialDepth[plane], replayInitialDepthUpload[plane]))
                    return fail("could not upload replay initial depth samples");
                transitionTexture(replayInitialDepth[plane].Get(), NativeTextureUse::CopyDestination, NativeTextureUse::PixelShaderRead);
                auto handle = srvStart;
                handle.ptr += (depthSrvBase + plane) * replaySrvStride;
                descriptors.ObserveHelperView(draw, handle, replayInitialDepth[plane].Get(), &initialSrv);
                device->CreateShaderResourceView(replayInitialDepth[plane].Get(), &initialSrv, handle);
                auto gpuHandle = draw.viewGpu;
                gpuHandle.ptr += (depthSrvBase + plane) * replaySrvStride;
                commandList->SetGraphicsRootDescriptorTable(0, gpuHandle);
                commandList->SetPipelineState(helper->depthCopy[plane].Get());
                commandList->DrawInstanced(3, 1, 0, 0);
            }
        }
    }

    phaseEnd(PhaseViews);
    if (!ensureReplayDrawRootSignature(textureCount, helperError))
    {
        return fail(std::move(helperError));
    }

    const auto*               preparedState = admission && recipe.shaderVersion ? &admission->PipelineStateKey() : nullptr;
    std::vector<std::uint8_t> guestPipelineKey;
    auto&                     guestPipelineState = guestPipelineStateScratch;
    guestPipelineState.clear();
    if (!preparedState)
        AppendNativeGuestPipelineStateKey(guestPipelineState, recipe, textureCount);
    ID3D12PipelineState*                 guestPipeline  = nullptr;
    auto&                                guestPipelines = frameDraw ? frameGuestPipelineCache : replayGuestPipelineCache;
    auto&                                guestHints     = frameDraw ? frameGuestPipelineHints : replayGuestPipelineHints;
    std::optional<GuestPipelineIdentity> identity;
    if (!preparedState && recipe.sharedVertexShaderDxil && (recipe.sharedPixelShaderDxil || recipe.pixelShaderDxil.empty()))
        identity = GuestPipelineIdentity{ GuestPipelineHints::Tag(recipe.sharedVertexShaderDxil.get(), recipe.sharedPixelShaderDxil.get(), XXH3_64bits(guestPipelineState.data(), guestPipelineState.size())), &recipe.sharedVertexShaderDxil, &recipe.sharedPixelShaderDxil };
    const auto hinted = [&](const IndexedGuestPipelineEntry& entry)
    {
        return !entry.shaderVersion && entry.key.size() == 2 * sizeof(std::uint64_t) + recipe.vertexShaderBytes().size() + recipe.pixelShaderBytes().size() + guestPipelineState.size() &&
               std::equal(guestPipelineState.begin(), guestPipelineState.end(), entry.key.end() - guestPipelineState.size());
    };
    const auto matches = [&](const IndexedGuestPipelineEntry& entry)
    {
        if (!preparedState)
            return !entry.shaderVersion && replayGuestPipelineKeyMatches(entry.key, recipe.vertexShaderBytes(), recipe.pixelShaderBytes(), guestPipelineState);
        if (!entry.shaderVersion || !(entry.state == *preparedState))
            return false;
        const auto& vertex       = recipe.shaderVersion->VertexBytecode();
        const auto& pixel        = recipe.shaderVersion->PixelBytecode();
        const auto& cachedVertex = entry.shaderVersion->VertexBytecode();
        const auto& cachedPixel  = entry.shaderVersion->PixelBytecode();
        return (vertex == cachedVertex && pixel == cachedPixel) || (*vertex == *cachedVertex && *pixel == *cachedPixel);
    };
    std::uint64_t lookupSteps = 0;
    const auto    found       = FindGuestPipelineEntry(guestPipelines, guestHints, identity ? &*identity : nullptr, hinted, matches, lookupSteps);
#if REREVVED_DEVELOPER
    pipelineLookupSteps += lookupSteps;
#endif
    if (found != kNoGuestPipelineEntry)
    {
        auto& entry         = guestPipelines[found];
        guestPipeline       = entry.pipeline.Get();
        entry.lastUsed      = frameRecordings;
        entry.lastUsedFence = nextFenceValue;
    }
    if (!guestPipeline)
    {
        if (!preparedState)
            guestPipelineKey = makeReplayGuestPipelineKey(recipe, textureCount);
        if (guestPipelines.size() == guestPipelines.capacity())
            guestPipelines.reserve(guestPipelines.size() + 1);
        std::array<NativeDrawReplayTargetFormat, 4> slotFormats;
        for (std::uint32_t index = 0; index < slotFormats.size(); ++index)
            slotFormats[index] = NativeRenderFrameSlotFormat(drawTarget, index);
        const auto                  pipelineState = MakeNativeGuestPipelineDesc(recipe, textureCount, slotFormats);
        NativeD3D12GraphicsPipeline pipelineDescription;
        BuildNativeGraphicsPipelineD3D12(replayDrawRootSignatures[textureCount].Get(), pipelineState, pipelineDescription);
        if (replayInfoQueue)
        {
            replayInfoQueue->ClearStoredMessages();
        }
        ComPtr<ID3D12PipelineState> pipeline;
#if REREVVED_DEVELOPER
        {
            const auto pipelineStart = std::chrono::steady_clock::now();
            hr                       = CreateNativeGraphicsPipelineD3D12(device.Get(), pipelineDescription, pipeline);
            const auto elapsed       = std::chrono::steady_clock::now() - pipelineStart;
            if (replayPipelineTiming.load(std::memory_order_relaxed))
                replayPipelineNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()), std::memory_order_relaxed);
            if (elapsed > std::chrono::milliseconds(20))
            {
                const auto hash = [](std::span<const std::uint8_t> bytes)
                {
                    std::uint64_t value = 1469598103934665603ULL;
                    for (const auto byte : bytes)
                        value = (value ^ byte) * 1099511628211ULL;
                    return value;
                };
                REXLOG_INFO("Native pipeline creation {:.1f} ms: vs={:016x} ({} B) ps={:016x} ({} B) textures={}",
                            std::chrono::duration<double, std::milli>(elapsed).count(),
                            hash(recipe.vertexShaderBytes()),
                            recipe.vertexShaderBytes().size(),
                            recipe.depthOnly ? 0 : hash(recipe.pixelShaderBytes()),
                            recipe.depthOnly ? 0 : recipe.pixelShaderBytes().size(),
                            textureCount);
            }
        }
#else
        hr = CreateNativeGraphicsPipelineD3D12(device.Get(), pipelineDescription, pipeline);
#endif
        if (FAILED(hr))
        {
            REXLOG_ERROR("Native D3D12 replay guest-DXIL pipeline creation failed: "
                         "HRESULT 0x{:08X}",
                         static_cast<std::uint32_t>(hr));
            drainReplayInfoQueue("guest-DXIL PSO");
            return fail("could not create replay guest-DXIL pipeline");
        }
        detail::ReportNativePipelineCreated(frameBatch ? frameBatch->tap : tap, pipelineDescription.pso, textureCount);
        ++replayPipelineCreations;
        if (!frameDraw && guestPipelines.size() >= kMaxReplayGuestPipelineEntries)
        {
            pipelineCacheBytes.fetch_sub(guestPipelines.front().OwnedBytes(), std::memory_order_relaxed);
            guestPipelines.erase(guestPipelines.begin());
        }
        guestPipelines.push_back({ { std::move(guestPipelineKey),
                                     preparedState ? *preparedState : NativeDrawReplayPipelineStateKey{},
                                     preparedState ? recipe.shaderVersion : nullptr,
                                     std::move(pipeline),
                                     frameRecordings,
                                     nextFenceValue },
                                   ++guestPipelineSerial });
        pipelineCacheBytes.fetch_add(guestPipelines.back().OwnedBytes(), std::memory_order_relaxed);
        guestPipeline = guestPipelines.back().pipeline.Get();
        if (identity)
            guestHints.Store(identity->tag, *identity->vertex, *identity->pixel, guestPipelines.back().serial, static_cast<std::uint32_t>(guestPipelines.size() - 1));
    }
    phaseEnd(PhasePipeline);
#if REREVVED_DEVELOPER
    if (phaseTiming && frameDraw && frameBatch)
    {
        BindTrack now;
        now.valid         = true;
        now.owner         = frameBatch;
        now.viewport      = replayViewport;
        now.scissor       = replayScissor;
        now.rootSignature = replayDrawRootSignatures[textureCount].Get();
        now.pipeline      = guestPipeline;
        for (std::size_t index = 0; index < now.targets.size(); ++index)
            now.targets[index] = targetRtvs[index].ptr;
        now.depth         = recipe.depth.enabled || recipe.stencil.enabled;
        now.stencilRef    = recipe.stencil.reference;
        now.vertexAddress = draw.uploadAddresses[3];
        now.vertexBytes   = static_cast<UINT>(recipe.vertexBytes().size());
        now.vertexStride  = recipe.vertexStrideBytes;
        now.indexAddress  = draw.uploadAddresses[4];
        now.indexBytes    = static_cast<UINT>(indexByteCount);
        for (std::size_t index = 0; index < now.constants.size(); ++index)
            now.constants[index] = draw.uploadAddresses[index];
        now.textureTable                                                            = recipe.textureMask ? textureTable.ptr : 0;
        now.samplerTable                                                            = recipe.textureMask ? samplerTable.ptr : 0;
        const auto&                                                            last = bindTrack;
        const bool                                                             same = last.valid && last.owner == now.owner;
        const std::array<bool, NativeDrawReplayTimingStats::kBindKinds.size()> equal{
            same && std::memcmp(&last.viewport, &now.viewport, sizeof(now.viewport)) == 0,
            same && std::memcmp(&last.scissor, &now.scissor, sizeof(now.scissor)) == 0,
            same && last.rootSignature == now.rootSignature,
            same && last.pipeline == now.pipeline,
            same && last.targets == now.targets && last.depth == now.depth,
            same && last.stencilRef == now.stencilRef,
            same,
            same && last.vertexAddress == now.vertexAddress && last.vertexBytes == now.vertexBytes && last.vertexStride == now.vertexStride,
            same && last.indexAddress == now.indexAddress && last.indexBytes == now.indexBytes,
            same && last.constants[0] == now.constants[0],
            same && last.constants[1] == now.constants[1],
            same && last.constants[2] == now.constants[2],
            same && last.textureTable == now.textureTable,
            same && last.samplerTable == now.samplerTable,
        };
        for (std::size_t kind = 0; kind < equal.size(); ++kind)
        {
            ++bindCounts[kind];
            bindRepeats[kind] += equal[kind];
        }
        bindTrack = now;
    }
    else
        bindTrack.valid = false;
#endif
    draw.pipeline            = guestPipeline;
    const bool     drawDepth = recipe.depth.enabled || recipe.stencil.enabled;
    NativeDrawPlan drawPlan;
    drawPlan.viewport     = { replayViewport.TopLeftX, replayViewport.TopLeftY, replayViewport.Width, replayViewport.Height, replayViewport.MinDepth, replayViewport.MaxDepth };
    drawPlan.scissor      = { replayScissor.left, replayScissor.top, replayScissor.right, replayScissor.bottom };
    drawPlan.stencilRef   = recipe.stencil.reference;
    drawPlan.vertexStride = recipe.vertexStrideBytes;
    drawPlan.indexCount   = recipe.indexCount;
    drawPlan.vertex       = { draw.uploadAddresses[3], recipe.vertexBytes().size() };
    drawPlan.index        = { draw.uploadAddresses[4], indexByteCount };
    for (std::size_t slot = 0; slot < drawPlan.cbv.size(); ++slot)
        drawPlan.cbv[slot] = { draw.uploadAddresses[slot], 0 };
    NativeD3D12DrawRecorder::Objects recorderObjects;
    recorderObjects.list          = commandList.Get();
    recorderObjects.rootSignature = replayDrawRootSignatures[textureCount].Get();
    recorderObjects.pipeline      = draw.pipeline.Get();
    recorderObjects.renderTargets = targetRtvs;
    recorderObjects.targetCount   = 4;
    recorderObjects.depthStencil  = &depthDsv;
    recorderObjects.textureTable  = textureTable;
    recorderObjects.samplerTable  = samplerTable;
    recorderObjects.state         = listState;
#if REREVVED_DEVELOPER
    recorderObjects.skipped = phaseTiming ? &bindSkips : nullptr;
#endif
    NativeD3D12DrawRecorder recorder(recorderObjects);
    recorder.SetViewport(drawPlan.viewport);
    recorder.SetScissor(drawPlan.scissor);
    recorder.SetLayout(textureCount);
    recorder.SetPipeline(drawPlan);
    recorder.BindTarget(0, drawDepth);
    recorder.SetStencil(drawPlan.stencilRef);
    recorder.SetTopology();
    recorder.SetVertex(drawPlan);
    recorder.SetIndex(drawPlan);
    for (std::uint32_t slot = 0; slot < 3; ++slot)
        recorder.SetConstants(slot, drawPlan.cbv[slot]);
    if (recipe.textureMask)
    {
        if (draw.srvHeap && listState)
            listState->InvalidateRootArguments();
        bindDrawHeaps(commandList.Get(), draw);
#if REREVVED_DEVELOPER
        if (frameDraw && textureTableTraceOn.load(std::memory_order_relaxed))
        {
            NativeTextureTableTraceEntry entry;
            entry.table          = reinterpret_cast<const void*>(textureTable.ptr);
            entry.samplers       = reinterpret_cast<const void*>(samplerTable.ptr);
            entry.count          = textureCount;
            const auto& previous = frameBatch->textureTable;
            for (UINT slot = 0; slot < textureCount; ++slot)
            {
                const auto& serial = memoHit ? previous.serials[slot] : pendingViews[slot].serial;
                const auto& view   = memoHit ? previous.views[slot] : pendingViews[slot].srv;
                if (slot < entry.serials.size())
                    entry.serials[slot] = serial;
                entry.viewHash    = (entry.viewHash ^ serial) * 1099511628211ULL;
                const auto* bytes = reinterpret_cast<const unsigned char*>(&view);
                for (std::size_t at = 0; at < sizeof(view); ++at)
                    entry.viewHash = (entry.viewHash ^ bytes[at]) * 1099511628211ULL;
            }
            std::lock_guard lock(textureTableTraceMutex);
            textureTableTrace.push_back(entry);
        }
#endif
        recorder.SetTables(drawPlan);
    }
    recorder.Draw(drawPlan);
    phaseEnd(PhaseDraw);

    if (readback || gamma)
    {
        for (auto& target : replayColorTargets)
        {
            transitionTexture(target.Get(),
                              NativeTextureUse::ColorTarget,
                              NativeTextureUse::PixelShaderRead);
        }
        // The final gamma pass leaves the resolved target in render-target state;
        // without gamma, the final sample copy leaves it in copy-source state.
        if (reusedOutputBundle && !gamma)
        {
            transitionTexture(replayResolvedTarget.Get(),
                              NativeTextureUse::CopySource,
                              NativeTextureUse::ColorTarget);
        }
        forgetList();
        commandList->RSSetViewports(1, &fullTargetViewport);
        commandList->RSSetScissorRects(1, &fullTargetScissor);
        commandList->SetGraphicsRootSignature(replayCopyRootSignature.Get());
        commandList->SetPipelineState(helper->resolve.Get());
        D3D12_GPU_DESCRIPTOR_HANDLE targetSrvGpu =
            draw.viewGpu;
        targetSrvGpu.ptr += static_cast<UINT64>(2) * replaySrvStride;
        commandList->SetGraphicsRootDescriptorTable(0, targetSrvGpu);
        if (readback)
            commandList->OMSetRenderTargets(1, &resolvedRtv, FALSE, nullptr);
        NativeBufferTextureCopy readbackCopy;
        readbackCopy.texture            = { replayResolvedTarget.Get() };
        readbackCopy.buffer             = { replayReadback.Get() };
        readbackCopy.layout             = { 0, recipe.width, recipe.height, 1, outputRowPitch, NativeTextureFormatOf(recipe.targetFormat) };
        const auto recordSampleReadback = [&](ID3D12Resource* constants,
                                              std::uint64_t   outputOffset)
        {
            commandList->SetGraphicsRootConstantBufferView(1, constants->GetGPUVirtualAddress());
            commandList->DrawInstanced(3, 1, 0, 0);
            transitionTexture(replayResolvedTarget.Get(),
                              NativeTextureUse::ColorTarget,
                              NativeTextureUse::CopySource);
            readbackCopy.layout.offset = outputOffset;
            copies.CopyTextureToBuffer(readbackCopy);
            if (outputOffset + outputPlaneStride < readbackBytes)
            {
                transitionTexture(replayResolvedTarget.Get(),
                                  NativeTextureUse::CopySource,
                                  NativeTextureUse::ColorTarget);
            }
        };
        if (readback)
        {
            recordSampleReadback(replayResolveConstants.Get(), 0);
            recordSampleReadback(replayResolveConstantsSample3.Get(), outputPlaneStride);
            if (recipe.depth.enabled)
            {
                transitionTexture(replayDepthTarget.Get(), NativeTextureUse::DepthWrite, NativeTextureUse::PixelShaderRead);
                commandList->SetPipelineState(helper->depthRead.Get());
                auto depthGpu = draw.viewGpu;
                depthGpu.ptr += static_cast<UINT64>(depthSrvBase + 2) * replaySrvStride;
                commandList->SetGraphicsRootDescriptorTable(0, depthGpu);
                recordSampleReadback(replayResolveConstants.Get(), outputPlaneStride * 2);
                recordSampleReadback(replayResolveConstantsSample3.Get(), outputPlaneStride * 3);
            }
        }
        if (gamma)
        {
            if (recordingGpuOutput ? recordingGpuOutput->initialized : reusedOutputBundle)
            {
                transitionTexture(replayGammaTarget.Get(),
                                  NativeTextureUse::CopySource,
                                  NativeTextureUse::ColorTarget);
            }
            auto gammaRtv = rtvStart;
            gammaRtv.ptr += static_cast<SIZE_T>(5) * replayRtvStride;
            device->CreateRenderTargetView(replayGammaTarget.Get(), nullptr, gammaRtv);
            commandList->SetPipelineState(helper->gamma.Get());
            commandList->SetGraphicsRootDescriptorTable(0, targetSrvGpu);
            commandList->SetGraphicsRootConstantBufferView(1, replayGammaConstants->GetGPUVirtualAddress());
            commandList->OMSetRenderTargets(1, &gammaRtv, FALSE, nullptr);
            commandList->DrawInstanced(3, 1, 0, 0);
            transitionTexture(replayGammaTarget.Get(), NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
            if (recordingGpuOutput)
                recordingGpuOutput->initialized = true;
            if (readback)
            {
                readbackCopy.layout.offset = (outputPlaneCount - 1) * outputPlaneStride;
                readbackCopy.layout.format = NativeTextureFormat::Rgb10a2;
                readbackCopy.texture       = { replayGammaTarget.Get() };
                copies.CopyTextureToBuffer(readbackCopy);
            }
        }
        for (auto& target : replayColorTargets)
        {
            transitionTexture(target.Get(), NativeTextureUse::PixelShaderRead, NativeTextureUse::ColorTarget);
        }
        if (readback && recipe.depth.enabled)
        {
            transitionTexture(replayDepthTarget.Get(), NativeTextureUse::PixelShaderRead, NativeTextureUse::DepthWrite);
        }
    }
#if REREVVED_DEVELOPER
    const auto recordingEnd = readClock ? DevNow() : DevClockPoint{};
#else
    const auto recordingEnd = DevNow();
#endif
    phaseEnd(PhaseTail, recordingEnd);
    const auto publishRecording = [&]
    {
#if REREVVED_DEVELOPER
        residency.published = true;
        const auto total    = phaseTiming ? std::accumulate(phaseNanoseconds.begin(), phaseNanoseconds.end(), std::uint64_t{ 0 })
                                          : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(recordingEnd - recordingStart).count());
        replayRecordingNanoseconds.fetch_add(total, std::memory_order_relaxed);
#endif
        ++replayRecordedDraws;
    };
#if REREVVED_DEVELOPER
    if (phaseTiming)
    {
        const auto add = [](std::atomic<std::uint64_t>& counter, std::uint64_t value)
        {
            if (value)
                counter.fetch_add(value, std::memory_order_relaxed);
        };
        std::lock_guard timingLock(replayTimingMutex);
        for (std::size_t phase = 0; phase < phaseNanoseconds.size(); ++phase)
            add(replayRecordingPhaseNanoseconds[phase], phaseNanoseconds[phase]);
        for (std::size_t kind = 0; kind < drawUploadBytes.size(); ++kind)
            add(replayDrawUploadBytes[kind], drawUploadBytes[kind]);
        for (std::size_t outcome = 0; outcome < outcomeCounts.size(); ++outcome)
        {
            add(replayTextureOutcomes[outcome], outcomeCounts[outcome]);
            add(replayTextureOutcomeBytes[outcome], outcomeBytes[outcome]);
        }
        for (std::size_t stage = 0; stage < repeatPreviousBytes.size(); ++stage)
        {
            add(replayConstantRepeatPreviousBytes[stage], repeatPreviousBytes[stage]);
            add(replayConstantRepeatChunkBytes[stage], repeatChunkBytes[stage]);
        }
        for (std::size_t kind = 0; kind < residentBytes.size(); ++kind)
            add(replayResidentGeometryBytes[kind], residentBytes[kind]);
        if (vertexResidency)
        {
            add(residentHits, residency.hit);
            add(residentBytesAvoided, residency.hit ? residency.bytes : 0);
            add(residentMisses, residency.miss);
            add(residentCopyBytes, residency.miss ? residency.bytes : 0);
            if (residency.fallback >= 0)
            {
                add(residentFallbacks, 1);
                add(residentFallbackReasons[residency.fallback], 1);
            }
        }
        if (indexResidency || indexInitFailed)
        {
            add(residentIndexHits, residency.indexHit);
            add(residentIndexBytesAvoided, residency.indexHit ? residency.indexBytes : 0);
            add(residentIndexMisses, residency.indexMiss);
            add(residentIndexCopyBytes, residency.indexMiss ? residency.indexBytes : 0);
            if (residency.indexFallback >= 0)
            {
                add(residentIndexFallbacks, 1);
                add(residentIndexFallbackReasons[residency.indexFallback], 1);
            }
        }
        add(replayTextureDescriptorReuses, textureViewReuses);
        add(replayTextureSrvWrites, textureSrvWrites);
        add(replayRtvWrites, drawRtvWrites);
        add(replaySrvTableReuses, srvTableReuses);
        add(replayTextureSetMemoHits, textureSetMemoHits);
        for (std::size_t kind = 0; kind < uploadSplit.size(); ++kind)
            add(replayUploadSplitNanoseconds[kind], uploadSplit[kind]);
        for (std::size_t kind = 0; kind < bindCounts.size(); ++kind)
        {
            add(replayBindCounts[kind], bindCounts[kind]);
            add(replayBindRepeats[kind], bindRepeats[kind]);
            add(replayBindSkips[kind], bindSkips[kind]);
        }
        if (frameDraw)
        {
            add(replayPipelineLookups, 1);
            add(replayPipelineLookupSteps, pipelineLookupSteps);
        }
        publishRecording();
    }
    else
#endif
        publishRecording();
    if (!finishBatch)
    {
        result.success = true;
        return result;
    }
    hr = commandList->Close();
    if (FAILED(hr))
    {
        return fail("could not close replay command list");
    }
    executeTappedList(queue.Get(), commandList.Get(), frameBatch ? frameBatch->tap : tap);
    replayFenceValue = nextFenceValue++;
    ++replayQueueSubmissions;
    hr                       = signalTapped(queue.Get(), fence.Get(), replayFenceValue, frameBatch ? frameBatch->tap : tap);
    replaySubmissionInFlight = SUCCEEDED(hr);
    if (FAILED(hr))
    {
        logDeviceRemoval("replay signal", hr);
        return fail("replay queue signal failed");
    }
#if REREVVED_DEVELOPER
    const auto waitStart = std::chrono::steady_clock::now();
#endif
    const bool completed = waitForFence(replayFenceValue);
#if REREVVED_DEVELOPER
    replayFenceWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count()), std::memory_order_relaxed);
#endif
    if (!completed)
    {
        return fail("replay fence did not complete");
    }
    replaySubmissionInFlight = false;

    if (!readback)
    {
        result.success = true;
        return result;
    }
    std::vector<std::uint8_t> output;
    if (!readReplayOutput(recipe, gamma != nullptr, output, result.error))
        return result;

    if (outputBytes)
    {
        *outputBytes   = std::move(output);
        result.success = true;
        return result;
    }
    std::ofstream outputFile(recipe.outputPath, std::ios::binary | std::ios::trunc);
    if (!outputFile)
    {
        return fail("could not open replay output file");
    }
    outputFile.write(reinterpret_cast<const char*>(output.data()),
                     static_cast<std::streamsize>(output.size()));
    outputFile.flush();
    outputFile.close();
    if (!outputFile)
    {
        return fail("could not flush or close replay output file");
    }
    result.success = true;
    return result;
}

bool NativeRendererD3D12::Impl::readReplayOutput(const NativeDrawReplayRecipe& recipe, bool gamma, std::vector<std::uint8_t>& output, std::string& error)
{
    const std::uint64_t outputPlaneBytes  = static_cast<std::uint64_t>(recipe.width) * recipe.height * 4;
    const std::uint32_t outputRowPitch    = (recipe.width * 4U + 255U) & ~255U;
    const std::uint64_t outputPlaneStride = (static_cast<std::uint64_t>(outputRowPitch) * recipe.height + 511ULL) & ~511ULL;
    const std::uint32_t outputPlaneCount  = (recipe.depth.enabled ? 4U : 2U) + (gamma ? 1U : 0U);
    const auto          readbackBytes     = outputPlaneStride * outputPlaneCount;
    output.resize(static_cast<std::size_t>(outputPlaneBytes * outputPlaneCount));
    const D3D12ReadbackMap mapped(replayReadback.Get(), { 0, readbackBytes });
    if (!mapped)
    {
        error = "could not map replay readback";
        return false;
    }
    for (std::size_t plane = 0; plane < outputPlaneCount; ++plane)
    {
        for (std::uint32_t row = 0; row < recipe.height; ++row)
        {
            std::memcpy(output.data() + plane * static_cast<std::size_t>(outputPlaneBytes) +
                            static_cast<std::size_t>(row) * recipe.width * 4U,
                        mapped.data() + plane * outputPlaneStride +
                            static_cast<std::size_t>(row) * outputRowPitch,
                        static_cast<std::size_t>(recipe.width) * 4U);
        }
    }

    return true;
}

void NativeRendererD3D12::Impl::switchFrameContext(std::size_t index)
{
    if (index == activeFrameContext)
        return;
    cancelRecordingCpuReservation();
    ++frameUploadEpoch;
    const auto exchange = [&](FrameContext& context)
    {
#define FRAME_FIELD(name) std::swap(name, context.name)
        FRAME_FIELD(frameTextures);
        FRAME_FIELD(frameTextureOwners);
        FRAME_FIELD(recordedRenderPrefix);
        FRAME_FIELD(frameColorSnapshots);
        FRAME_FIELD(frameUploadArena);
        FRAME_FIELD(frameRetiredUploads);
        FRAME_FIELD(frameRetiredReadbacks);
        FRAME_FIELD(frameRetiredUploadLeases);
        FRAME_FIELD(frameUploadMapped);
        FRAME_FIELD(frameUploadCursor);
        FRAME_FIELD(frameUploadPrepared);
        FRAME_FIELD(frameCpuTextureFootprintBytes);
        FRAME_FIELD(frameCpuTextures);
        FRAME_FIELD(frameRetiredCpuTextures);
        FRAME_FIELD(replayGammaConstants);
        FRAME_FIELD(replayGammaTarget);
        FRAME_FIELD(replayInitialSample0);
        FRAME_FIELD(replayInitialSample1);
        FRAME_FIELD(replayInitialSample0Upload);
        FRAME_FIELD(replayInitialSample1Upload);
        FRAME_FIELD(replayColorTargets);
        FRAME_FIELD(replayResolvedTarget);
        FRAME_FIELD(replayReadback);
        FRAME_FIELD(replayDepthTarget);
        FRAME_FIELD(replayDepthInitialized);
        FRAME_FIELD(frameAttachmentCaching);
        FRAME_FIELD(frameColorAttachmentCache);
        FRAME_FIELD(frameDepthAttachmentCache);
        FRAME_FIELD(activeColorPresented);
        FRAME_FIELD(activeDepthPresented);
        FRAME_FIELD(replayDsvHeap);
        FRAME_FIELD(replayDsvResource);
        FRAME_FIELD(replayRtvHeap);
        FRAME_FIELD(replayRtvCache);
        FRAME_FIELD(replayInitialDepth);
        FRAME_FIELD(replayInitialDepthUpload);
        FRAME_FIELD(replayCopyConstants);
        FRAME_FIELD(replayResolveConstants);
        FRAME_FIELD(replayResolveConstantsSample3);
        FRAME_FIELD(replayOutputBundleKey);
        FRAME_FIELD(replayOutputBundleValid);
        FRAME_FIELD(replaySubmissionInFlight);
        FRAME_FIELD(replayFenceValue);
#undef FRAME_FIELD
    };
    exchange(frameContexts[activeFrameContext]);
    exchange(frameContexts[index]);
    activeFrameContext         = index;
    std::uint64_t payloadBytes = 0, ownedBytes = 0;
    const auto    countPayloads = [&](const auto& context)
    {
        for (const auto& [key, texture] : context.frameCpuTextures)
        {
            payloadBytes += texture.RetainedPayloadBytes();
            ownedBytes += texture.RetainedOwnedBytes();
        }
        for (const auto& texture : context.frameRetiredCpuTextures)
        {
            payloadBytes += texture.RetainedPayloadBytes();
            ownedBytes += texture.RetainedOwnedBytes();
        }
    };
    countPayloads(*this);
    for (const auto& context : frameContexts)
        countPayloads(context);
    frameCpuTexturePayloadBytes.store(payloadBytes, std::memory_order_relaxed);
    frameCpuTextureOwnedBytes.store(ownedBytes, std::memory_order_relaxed);
}

void NativeRendererD3D12::Impl::visitOwnedBytes(detail::OwnedVisitor visitor, bool stateLocked)
{
    ownedStateWalks.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t owned  = ownedRecordingReservation;
    const auto    scalar = [&](std::uint64_t count, std::uint64_t width = 1)
    {
        owned = detail::OwnedAdd(owned, detail::OwnedMultiply(count, width));
    };
    scalar(frameDrawSlots.capacity(), sizeof(ReplayDrawResources));
    scalar(uploadPool.BookkeepingBytes());
    scalar(texturePool.BookkeepingBytes());
    scalar(attachmentPool.BookkeepingBytes());
    scalar(resolvePool.BookkeepingBytes());
    scalar(resolveReturns->BookkeepingBytes());
    scalar(surfacePool.BookkeepingBytes());
    scalar(surfaceReturns->BookkeepingBytes());
    scalar(readbackPool.BookkeepingBytes());
    scalar(readbackReturns->BookkeepingBytes());
    scalar(versionTextures.size(), sizeof(VersionTextures::value_type) + 4 * sizeof(void*));
    scalar(versionTexturesOpen.capacity(), sizeof(void*));
    scalar(versionTextureReleases.capacity(), sizeof(VersionTextureRelease));
    scalar(uploadedVertexOwners.bucket_count(), kUploadedVertexOwnerBucket);
    scalar(uploadedVertexOwners.size(), kUploadedVertexOwnerBytes);
    if (vertexResidency)
    {
        scalar(vertexResidency->MetadataBytes());
        scalar(vertexResidency->SnapshotCeilingBytes());
    }
    if (indexResidency)
        scalar(indexResidency->MetadataBytes());
    scalar(replayHelperPipelineCache.capacity(), sizeof(ReplayHelperPipelineCacheEntry));
    for (const auto& batch : frameCommandBatches)
    {
        scalar(batch.helpers.capacity(), sizeof(ReplayHelperPipelineCacheEntry));
        if (batch.samplerHeap)
            scalar(frameSamplerTableBytes);
    }
    const auto proof = [&](const auto& version)
    {
        if (version)
            visitor.Add(version.get(), sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl));
    };
    const auto request = [&](const std::shared_ptr<TerminalRequest>& terminal)
    {
        if (!terminal)
            return;
        visitor.Add(terminal.get(), sizeof(TerminalRequest) + 2 * (sizeof(NativeDrawReplayResult) + 4 * sizeof(void*)));
        if (terminal->ticket)
        {
            std::lock_guard lock(terminal->ticket->exportMutex);
            visitor.Add(terminal->ticket.get(), detail::OwnedAdd(sizeof(NativeRenderFrameTicket), detail::OwnedMultiply(terminal->ticket->exports.size(), sizeof(decltype(terminal->ticket->exports)::value_type) + 4 * sizeof(void*))));
            for (const auto& [key, version] : terminal->ticket->exports)
            {
                proof(version);
            }
        }
    };
    const auto context = [&](const auto& frame)
    {
        scalar(frame.frameCpuTextures.size(), sizeof(typename decltype(frame.frameCpuTextures)::value_type) + 4 * sizeof(void*));
        scalar(frame.frameTextures.size(), sizeof(typename decltype(frame.frameTextures)::value_type) + 4 * sizeof(void*));
        scalar(frame.frameTextureOwners.size(), sizeof(typename decltype(frame.frameTextureOwners)::value_type) + 4 * sizeof(void*));
        scalar(frame.frameColorSnapshots.size(), sizeof(typename decltype(frame.frameColorSnapshots)::value_type) + 4 * sizeof(void*));
        scalar(frame.frameRetiredCpuTextures.capacity(), sizeof(FrameCpuTexture));
        scalar(frame.frameRetiredUploads.capacity(), sizeof(ComPtr<ID3D12Resource>));
        scalar(frame.frameRetiredReadbacks.capacity(), sizeof(std::shared_ptr<const D3D12RawReadback>));
        scalar(frame.frameRetiredUploadLeases.capacity(), sizeof(UploadLease));
        scalar(frame.frameColorAttachmentCache.capacity(), sizeof(ReplayColorAttachments));
        scalar(frame.frameDepthAttachmentCache.capacity(), sizeof(ReplayDepthAttachment));
        for (const auto& [id, owner] : frame.frameTextureOwners)
            if (owner)
                visitor.Add(owner.get(), sizeof(NativeFrameResourceOwner));
        if (frame.recordedRenderPrefix)
        {
            frame.recordedRenderPrefix->validation.VisitOwnedBytes(visitor);
            scalar(frame.recordedRenderPrefix->textures.capacity(), sizeof(NativeRenderFrameTexture));
            detail::VisitNativeRenderFramePassesOwnedBytes(frame.recordedRenderPrefix->passes, visitor);
            for (const auto& texture : frame.recordedRenderPrefix->textures)
                proof(texture.producerVersion);
        }
        const auto cpu = [&](const FrameCpuTexture& texture)
        {
            scalar(texture.uploadedSize);
            if (texture.preparation)
                visitor.Add(texture.preparation.get(), texture.preparation->StorageBytes());
            for (const auto& version : { texture.uploadedVersion, texture.reservedRecordingVersion })
                if (version)
                {
                    visitor.Add(version.get(), version->MetadataBytes() - (version->Payload()->capacity() - version->Payload()->size()));
                    visitor.Add(version->Payload().get(), detail::OwnedAdd(sizeof(std::vector<std::uint8_t>), version->Payload()->capacity()));
                }
        };
        for (const auto& [key, texture] : frame.frameCpuTextures)
            cpu(texture);
        for (const auto& texture : frame.frameRetiredCpuTextures)
            cpu(texture);
    };
    context(*this);
    for (const auto& frame : frameContexts)
        context(frame);
    const auto imports = [&](const FrameImports& values)
    {
        scalar(values.size(), sizeof(FrameImports::value_type) + 4 * sizeof(void*));
        for (const auto& [id, imported] : values)
        {
            proof(imported.descriptor.producerVersion);
            if (imported.owner)
                visitor.Add(imported.owner.get(), sizeof(NativeFrameResourceOwner));
        }
    };
    imports(recordingImports);
    if (recordingFrameLease)
    {
        detail::VisitNativeRenderFrameOwnedBytes(*recordingFrameLease, visitor);
        for (const auto& texture : recordingFrameLease->textures)
            proof(texture.producerVersion);
    }
    {
        std::unique_lock lock(stateMutex, std::defer_lock);
        if (!stateLocked)
            lock.lock();
        request(drawStreamTerminal);
        request(activeTerminalRequest);
        imports(drawStreamImports);
        if (admissionImports)
            imports(*admissionImports);
        if (drawStreamRenderFrame)
        {
            detail::VisitNativeRenderFrameOwnedBytes(*drawStreamRenderFrame, visitor);
            for (const auto& texture : drawStreamRenderFrame->textures)
                proof(texture.producerVersion);
        }
    }
    for (const auto& submitted : submittedFrames)
    {
        scalar(sizeof(SubmittedFrame));
        scalar(submitted.textures.capacity(), sizeof(NativeRenderFrameTexture));
        request(submitted.request);
        for (const auto& texture : submitted.textures)
            proof(texture.producerVersion);
    }
    for (const auto& [key, retained] : retainedFrameTextures)
    {
        scalar(sizeof(RetainedFrameTexture) + 4 * sizeof(void*));
        if (retained.owner)
            visitor.Add(retained.owner.get(), sizeof(NativeFrameResourceOwner));
        proof(retained.version);
    }
    if (surfacesUsed.load(std::memory_order_acquire))
    {
        std::lock_guard lock(surfaceMutex);
        for (const auto& [key, stored] : surfaceStore)
        {
            scalar(sizeof(StoredSurface) + 4 * sizeof(void*));
            if (stored.owner)
                visitor.Add(stored.owner.get(), sizeof(NativeFrameResourceOwner));
        }
        for (const auto& [value, owner] : surfaceRetires)
        {
            scalar(sizeof(value) + sizeof(owner));
            if (owner)
                visitor.Add(owner.get(), sizeof(NativeFrameResourceOwner));
        }
    }
    for (const auto& cache : { &replayGuestPipelineCache, &frameGuestPipelineCache })
    {
        scalar(cache->capacity(), sizeof(ReplayGuestPipelineCacheEntry));
        for (const auto& entry : *cache)
        {
            scalar(entry.key.capacity());
            if (entry.shaderVersion)
                visitor.Add(entry.shaderVersion.get(), sizeof(NativeDrawReplayShaderVersion));
            if (entry.shaderVersion)
                for (const auto& bytecode : { entry.shaderVersion->VertexBytecode(), entry.shaderVersion->PixelBytecode() })
                    visitor.Add(bytecode.get(), detail::OwnedAdd(sizeof(*bytecode), bytecode->capacity()));
        }
    }
    visitor.Add(nullptr, detail::OwnedAdd(owned, ownedSeamBytes.load(std::memory_order_relaxed)));
}

std::pair<std::uint64_t, std::uint64_t> NativeRendererD3D12::Impl::censusOwnedBytes(bool stateLocked)
{
    if (directStream)
        return { directOwnedBytes(), 0 };
    return detail::CensusOwnedBytes([&](detail::OwnedVisitor visitor)
                                    {
                                        visitOwnedBytes(visitor, stateLocked);
                                    });
}

void NativeRendererD3D12::Impl::ensureOwnerHeap(std::uint64_t work, bool stateLocked, bool retainGrowth)
{
    const auto live = ownedHeap.live.load(std::memory_order_relaxed);
    if (directStream)
        return;
    if (live <= ownedHeap.limit && work <= ownedHeap.limit - live && (!retainGrowth || work <= ownedMaintenanceWork))
        return;
    std::uint64_t physical, count;
    const auto    fundedScan = detail::ForecastOwnerSet(ownedScanCeiling).peak;
    if (live <= ownedHeap.limit && fundedScan <= ownedHeap.limit - live)
    {
        detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
        detail::OwnedCollector collector{ owners, nullptr, ownedScanCeiling };
        visitOwnedBytes(collector.Visitor(), stateLocked);
        physical = collector.bytes;
        count    = owners.size();
    }
    else
        std::tie(physical, count) = censusOwnedBytes(stateLocked);
    const auto extension = retainGrowth && work > ownedMaintenanceWork ? work - ownedMaintenanceWork : 0;
    const auto next      = std::max(detail::OwnedAdd(live, work), detail::OwnedAdd(ownedHeap.limit, extension));
    static_cast<void>(physical);
    std::unique_lock lock(stateMutex, std::defer_lock);
    if (!stateLocked)
        lock.lock();
    const auto prior = ownedHeap.limit;
    ownedHeap.limit  = std::max(prior, next);
    if (retainGrowth)
        ownedMaintenanceWork = std::max(ownedMaintenanceWork, work);
    if (ownedAdmissionSnapshotValid)
        ownedAdmissionBytes = detail::OwnedAdd(ownedAdmissionBytes, ownedHeap.limit - prior);
    ownedScanCeiling = std::max(ownedScanCeiling, count);
    publishOwnedCharge();
}

std::uint64_t NativeRendererD3D12::Impl::retainedStorageBytes(StorageDomain domain, detail::OwnerSet* uniqueOwners, bool stateLocked)
{
    if (domain == StorageDomain::Owned)
    {
        if (directStream)
            return directOwnedBytes();
        std::string error;
        if (!ownedScanCeiling)
        {
            const auto [physical, count] = censusOwnedBytes(stateLocked);
            std::unique_lock lock(stateMutex, std::defer_lock);
            if (!stateLocked)
                lock.lock();
            ownedScanCeiling = count;
        }
        const auto peak             = detail::ForecastOwnerSet(ownedScanCeiling).peak;
        const auto alreadyAllocated = uniqueOwners ? detail::OwnerSetBytes(uniqueOwners->size(), uniqueOwners->bucket_count()) : 0;
        ensureOwnerHeap(peak > alreadyAllocated ? peak - alreadyAllocated : 0, stateLocked);
        std::optional<detail::OwnerSet> local;
        if (!uniqueOwners)
        {
            local.emplace(detail::OwnedAllocator<const void*>{ &ownedHeap });
            uniqueOwners = &*local;
        }
        detail::OwnedCollector collector{ *uniqueOwners, nullptr, ownedScanCeiling };
        visitOwnedBytes(collector.Visitor(), stateLocked);
        ownedLastScanFullCount = uniqueOwners->size();
        if (!local)
        {
            const auto omitRequestIdentity = [&](const std::shared_ptr<TerminalRequest>& terminal)
            {
                if (terminal)
                {
                    uniqueOwners->erase(terminal.get());
                    uniqueOwners->erase(terminal->ticket.get());
                }
            };
            // Request objects can retire at readiness. They are charged above,
            // but cannot grant credit to future payload allocations by address.
            {
                std::unique_lock lock(stateMutex, std::defer_lock);
                if (!stateLocked)
                    lock.lock();
                omitRequestIdentity(drawStreamTerminal);
                omitRequestIdentity(activeTerminalRequest);
            }
            for (const auto& submitted : submittedFrames)
                omitRequestIdentity(submitted.request);
        }
        return detail::OwnedAdd(collector.bytes, ownedHeap.limit);
    }
    std::uint64_t resourceOccurrences = 0;
    const auto    countContext        = [&](const auto& context)
    {
        const auto entries  = detail::OwnedAdd(context.frameCpuTextures.size(), context.frameRetiredCpuTextures.size());
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, entries);
        if (domain == StorageDomain::Upload)
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(9, detail::OwnedAdd(context.frameRetiredUploads.size(), detail::OwnedAdd(context.frameRetiredReadbacks.size(), context.frameRetiredUploadLeases.size()))));
        if (domain == StorageDomain::Texture)
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(context.frameTextures.size(), context.frameColorSnapshots.size()));
        if (domain == StorageDomain::Attachment)
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(12, detail::OwnedAdd(detail::OwnedMultiply(4, context.frameColorAttachmentCache.size()), context.frameDepthAttachmentCache.size())));
    };
    countContext(*this);
    for (const auto& context : frameContexts)
        countContext(context);
    if (domain == StorageDomain::Upload)
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(uploadPool.HeldCount(), surfaceFill.size()));
    if (domain == StorageDomain::Texture)
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(texturePool.HeldCount(), detail::OwnedAdd(resolvePool.HeldCount(), detail::OwnedAdd(resolveReturns->QueuedCount(), detail::OwnedAdd(surfacePool.HeldCount(), surfaceReturns->QueuedCount())))));
    if (domain == StorageDomain::Texture)
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(versionTextures.size(), versionTextureReleases.size()));
    if (domain == StorageDomain::Attachment)
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, attachmentPool.HeldCount());
    if (domain == StorageDomain::Texture)
    {
        std::unique_lock lock(stateMutex, std::defer_lock);
        if (!stateLocked)
            lock.lock();
        for (const auto count : { retainedFrameTextures.size(), recordingImports.size(), drawStreamImports.size(), admissionImports ? admissionImports->size() : std::size_t{ 0 } })
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, count);
        if (surfacesUsed.load(std::memory_order_acquire))
        {
            std::lock_guard surfaces(surfaceMutex);
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(surfaceStore.size(), surfaceRetires.size()));
        }
    }
    if (domain == StorageDomain::Attachment)
    {
        std::lock_guard lock(rawReadbackMutex);
        resourceOccurrences = detail::OwnedAdd(resourceOccurrences, detail::OwnedAdd(frameGpuOutputs.size(), detail::OwnedAdd(submittedFrames.size(), detail::OwnedAdd(liveRawReadbacks.size(), 1))));
    }
    if (domain == StorageDomain::Upload || domain == StorageDomain::Texture)
    {
        const auto countDraw = [&](const auto& draw)
        {
            resourceOccurrences = detail::OwnedAdd(resourceOccurrences, domain == StorageDomain::Upload ? detail::OwnedAdd(5, draw.textureUploads.size()) : draw.textures.size());
        };
        for (const auto& draw : frameDrawSlots)
            countDraw(draw);
        for (const auto& draw : replayDrawSlots)
            countDraw(draw);
    }
    ensureOwnerHeap(detail::ForecastOwnerSet(resourceOccurrences).peak, stateLocked);
    detail::OwnedSet<ID3D12Resource*> resources(detail::OwnedAllocator<ID3D12Resource*>{ &ownedHeap });
    std::uint64_t                     bytes = 0;
    const auto                        add   = [&](const auto& resource, std::uint64_t knownBytes = 0)
    {
        if (!resource)
            return;
        if (resources.size() >= resourceOccurrences && !resources.contains(resource.Get()))
            throw std::bad_alloc{};
        if (!resources.insert(resource.Get()).second)
            return;
        bytes = detail::OwnedAdd(bytes, knownBytes ? knownBytes : resourceStorageBytes(device.Get(), resource.Get()));
    };
    const auto lease = [&](const UploadLease& held)
    {
        if (held)
            add(held.buffer().resource, held.bytes());
    };
    const auto cpu = [&](const FrameCpuTexture& texture)
    {
        if (domain == StorageDomain::Upload)
            lease(texture.upload);
        if (domain == StorageDomain::Texture)
            add(texture.resource, texture.resourceStorageBytes);
    };
    const auto context = [&](const auto& frame)
    {
        for (const auto& [key, texture] : frame.frameCpuTextures)
            cpu(texture);
        for (const auto& texture : frame.frameRetiredCpuTextures)
            cpu(texture);
        if (domain == StorageDomain::Upload)
        {
            lease(frame.frameUploadArena);
            for (const auto& resource : frame.frameRetiredUploads)
                add(resource);
            for (const auto& readback : frame.frameRetiredReadbacks)
                add(readback->buffer);
            for (const auto& retired : frame.frameRetiredUploadLeases)
                lease(retired);
            for (const auto& resource : frame.replayInitialDepthUpload)
                add(resource);
            for (const auto* resource : { std::addressof(frame.replayGammaConstants), std::addressof(frame.replayInitialSample0Upload), std::addressof(frame.replayInitialSample1Upload), std::addressof(frame.replayCopyConstants), std::addressof(frame.replayResolveConstants), std::addressof(frame.replayResolveConstantsSample3) })
                add(*resource);
        }
        if (domain == StorageDomain::Texture)
        {
            for (const auto& [id, resource] : frame.frameTextures)
            {
                const auto owner = frame.frameTextureOwners.find(id);
                add(resource, owner != frame.frameTextureOwners.end() && owner->second && owner->second->resource.Get() == resource.Get() ? owner->second->resourceStorageBytes : 0);
            }
            for (const auto& [id, resource] : frame.frameColorSnapshots)
                add(resource);
        }
        if (domain == StorageDomain::Attachment)
        {
            for (const auto& resource : frame.replayColorTargets)
                add(resource);
            for (const auto& entry : frame.frameColorAttachmentCache)
                for (const auto& resource : entry.resources)
                    add(resource);
            for (const auto& entry : frame.frameDepthAttachmentCache)
                add(entry.resource);
            for (const auto* resource : { std::addressof(frame.replayDepthTarget), std::addressof(frame.replayResolvedTarget), std::addressof(frame.replayGammaTarget), std::addressof(frame.replayReadback), std::addressof(frame.replayInitialSample0), std::addressof(frame.replayInitialSample1) })
                add(*resource);
            for (const auto& resource : frame.replayInitialDepth)
                add(resource);
        }
    };
    context(*this);
    for (const auto& frame : frameContexts)
        context(frame);
    if (domain == StorageDomain::Upload)
    {
        uploadPool.ForEachHeld([&](const NativeUploadBuffer& buffer, std::uint64_t held)
                               {
                                   add(buffer.resource, held);
                               });
        for (const auto& fill : surfaceFill)
            add(fill);
    }
    if (domain == StorageDomain::Texture || domain == StorageDomain::Attachment)
        (domain == StorageDomain::Texture ? texturePool : attachmentPool).ForEachHeld([&](const ComPtr<ID3D12Resource>& resource, std::uint64_t held)
                                                                                      {
                                                                                          add(resource, held);
                                                                                      });
    if (domain == StorageDomain::Texture)
    {
        const auto pooled = [&](const ComPtr<ID3D12Resource>& resource, std::uint64_t held)
        {
            add(resource, held);
        };
        resolvePool.ForEachHeld(pooled);
        resolveReturns->ForEachQueued(pooled);
        surfacePool.ForEachHeld(pooled);
        surfaceReturns->ForEachQueued(pooled);
        for (const auto& [key, entry] : versionTextures)
            add(entry.resource, entry.bytes);
        for (const auto& release : versionTextureReleases)
            add(release.resource, release.bytes);
    }
    if (domain == StorageDomain::Texture)
    {
        for (const auto& [key, texture] : retainedFrameTextures)
            add(texture.resource, texture.owner && texture.owner->resource.Get() == texture.resource.Get() ? texture.owner->resourceStorageBytes : 0);
        for (const auto& [id, imported] : recordingImports)
            add(imported.owner->resource, imported.owner->resourceStorageBytes);
        if (surfacesUsed.load(std::memory_order_acquire))
        {
            std::lock_guard surfaces(surfaceMutex);
            for (const auto& [key, stored] : surfaceStore)
                if (stored.owner)
                    add(stored.owner->resource, stored.owner->resourceStorageBytes);
            for (const auto& [value, owner] : surfaceRetires)
                if (owner)
                    add(owner->resource, owner->resourceStorageBytes);
        }
        std::unique_lock lock(stateMutex, std::defer_lock);
        if (!stateLocked)
            lock.lock();
        for (const auto& [id, imported] : drawStreamImports)
            add(imported.owner->resource, imported.owner->resourceStorageBytes);
        if (admissionImports)
            for (const auto& [id, imported] : *admissionImports)
                add(imported.owner->resource, imported.owner->resourceStorageBytes);
    }
    if (domain == StorageDomain::Attachment)
    {
        for (const auto& slot : frameGpuOutputs)
            add(slot.resource);
        for (const auto& submitted : submittedFrames)
            add(submitted.rawReadback);
        add(submittedRawReadback);
        {
            std::lock_guard lock(rawReadbackMutex);
            for (const auto& weak : liveRawReadbacks)
                if (const auto readback = weak.lock())
                    add(readback->buffer);
        }
        const auto pooled = readbackPool.Stats();
        bytes             = detail::OwnedAdd(bytes, detail::OwnedAdd(detail::OwnedAdd(pooled.idleBytes, pooled.pendingBytes), readbackReturns->QueuedBytes()));
    }
    const auto draw = [&](const ReplayDrawResources& owner)
    {
        if (domain == StorageDomain::Upload)
        {
            for (const auto* resource : { std::addressof(owner.vertexBuffer), std::addressof(owner.indexBuffer), std::addressof(owner.vertexConstants), std::addressof(owner.pixelConstants), std::addressof(owner.sharedConstants) })
                add(*resource);
            for (const auto& upload : owner.textureUploads)
                lease(upload);
        }
        if (domain == StorageDomain::Texture)
            for (const auto& resource : owner.textures)
                add(resource);
    };
    for (const auto& owner : frameDrawSlots)
        draw(owner);
    for (const auto& owner : replayDrawSlots)
        draw(owner);
    if (domain == StorageDomain::Texture && vertexResidency)
        bytes = detail::OwnedAdd(bytes, vertexResidency->FootprintBytes());
    if (domain == StorageDomain::Texture && indexResidency)
        bytes = detail::OwnedAdd(bytes, indexResidency->FootprintBytes());
    return bytes;
}

void NativeRendererD3D12::Impl::refreshDirectStructure()
{
    std::uint64_t bytes = 0;
    const auto    add   = [&](std::uint64_t count, std::uint64_t width = 1)
    {
        bytes = detail::OwnedAdd(bytes, detail::OwnedMultiply(count, width));
    };
    constexpr std::uint64_t proof = sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl);
    add(std::max<std::size_t>(frameDrawSlots.capacity(), frameBatchDraws), sizeof(ReplayDrawResources));
    add(frameCommandOwners, frameSamplerTableBytes);
    add(uploadPool.BookkeepingBytes());
    add(texturePool.BookkeepingBytes());
    add(uploadedVertexOwners.bucket_count(), kUploadedVertexOwnerBucket);
    add(kUploadedVertexOwners, kUploadedVertexOwnerBytes);
    if (vertexResidency)
    {
        add(vertexResidency->MetadataBytes());
        add(vertexResidency->SnapshotCeilingBytes());
    }
    if (indexResidency)
        add(indexResidency->MetadataBytes());
    add(attachmentPool.BookkeepingBytes());
    add(resolvePool.BookkeepingBytes());
    add(resolveReturns->BookkeepingBytes());
    add(surfacePool.BookkeepingBytes());
    add(surfaceReturns->BookkeepingBytes());
    add(readbackPool.BookkeepingBytes());
    add(readbackReturns->BookkeepingBytes());
    add(versionTextures.size(), sizeof(VersionTextures::value_type) + 4 * sizeof(void*));
    add(versionTexturesOpen.capacity(), sizeof(void*));
    add(versionTextureReleases.capacity(), sizeof(VersionTextureRelease));
    add(replayHelperPipelineCache.capacity(), sizeof(ReplayHelperPipelineCacheEntry));
    for (const auto& batch : frameCommandBatches)
        add(batch.helpers.capacity(), sizeof(ReplayHelperPipelineCacheEntry));
    const auto context = [&](const auto& frame)
    {
        add(frame.frameCpuTextures.size(), sizeof(typename decltype(frame.frameCpuTextures)::value_type) + 4 * sizeof(void*));
        add(frame.frameTextures.size(), sizeof(typename decltype(frame.frameTextures)::value_type) + 4 * sizeof(void*));
        add(frame.frameTextureOwners.size(), sizeof(typename decltype(frame.frameTextureOwners)::value_type) + 4 * sizeof(void*) + sizeof(NativeFrameResourceOwner));
        add(frame.frameColorSnapshots.size(), sizeof(typename decltype(frame.frameColorSnapshots)::value_type) + 4 * sizeof(void*));
        add(frame.frameRetiredCpuTextures.capacity(), sizeof(FrameCpuTexture));
        add(frame.frameRetiredUploads.capacity(), sizeof(ComPtr<ID3D12Resource>));
        add(frame.frameRetiredReadbacks.capacity(), sizeof(std::shared_ptr<const D3D12RawReadback>));
        add(frame.frameRetiredUploadLeases.capacity(), sizeof(UploadLease));
        add(frame.frameColorAttachmentCache.capacity(), sizeof(ReplayColorAttachments));
        add(frame.frameDepthAttachmentCache.capacity(), sizeof(ReplayDepthAttachment));
    };
    context(*this);
    for (const auto& frame : frameContexts)
        context(frame);
    for (const auto& submitted : submittedFrames)
    {
        add(sizeof(SubmittedFrame));
        add(submitted.textures.capacity(), sizeof(NativeRenderFrameTexture) + proof);
        if (const auto& request = submitted.request)
        {
            add(sizeof(TerminalRequest) + 2 * (sizeof(NativeDrawReplayResult) + 4 * sizeof(void*)));
            if (request->ticket)
            {
                std::lock_guard lock(request->ticket->exportMutex);
                add(sizeof(NativeRenderFrameTicket));
                add(request->ticket->exports.size(), sizeof(decltype(request->ticket->exports)::value_type) + 4 * sizeof(void*) + proof);
            }
        }
    }
    add(retainedFrameTextures.size(), sizeof(RetainedFrameTexture) + 4 * sizeof(void*) + sizeof(NativeFrameResourceOwner) + proof);
    if (surfacesUsed.load(std::memory_order_acquire))
    {
        std::lock_guard lock(surfaceMutex);
        add(surfaceStore.size(), sizeof(StoredSurface) + 4 * sizeof(void*) + sizeof(NativeFrameResourceOwner));
        add(surfaceRetires.size(), sizeof(decltype(surfaceRetires)::value_type) + sizeof(NativeFrameResourceOwner));
    }
    for (const auto& cache : { &replayGuestPipelineCache, &frameGuestPipelineCache })
        add(cache->capacity(), sizeof(ReplayGuestPipelineCacheEntry));
    directStructureBytes.store(bytes, std::memory_order_relaxed);
}

void NativeRendererD3D12::Impl::refreshOwnedAdmission()
{
    if (directStream)
    {
        refreshDirectStructure();
        {
            std::lock_guard lock(stateMutex);
            ownedAdmissionSnapshotValid = true;
            ownedRefreshRequested       = false;
            publishDirectCharge();
            ++ownedAdmissionRevision;
        }
        stateCv.notify_all();
        return;
    }
    {
        std::lock_guard lock(stateMutex);
        // Admission may release staged pins on cancellation. Scan and publish
        // their identity credits under the same lock as that release.
        try
        {
            if (!ownedScanCeiling)
                ownedScanCeiling = censusOwnedBytes(true).second;
            ensureOwnerHeap(detail::ForecastOwnerSet(ownedScanCeiling).peak, true);
            std::optional<detail::OwnerSet> replacement;
            detail::OwnerSet*               output;
            if (ownedAdmissionOwners)
            {
                replacement.emplace(detail::OwnedAllocator<const void*>{ &ownedHeap });
                output = &*replacement;
            }
            else
            {
                ownedAdmissionOwners.emplace(detail::OwnedAllocator<const void*>{ &ownedHeap });
                output = &*ownedAdmissionOwners;
            }
            const auto bytes        = retainedStorageBytes(StorageDomain::Owned, output, true);
            ownedAdmissionFullCount = ownedLastScanFullCount;
            if (replacement)
                ownedAdmissionOwners->swap(*replacement);
            replacement.reset();
            ownedAdmissionBytes           = bytes;
            ownedAdmissionSnapshotImports = admissionImports;
            ownedAdmissionSnapshotValid   = true;
            ownedRefreshRequested         = false;
            publishOwnedCharge();
            if (submittedFrames.empty() && !drawStreamHasPrefix && !drawStreamPending && !drawStreamInFlight && !admissionImports)
            {
                const auto live = ownedHeap.live.load(std::memory_order_relaxed);
                ownedAdmissionBytes -= ownedHeap.limit - live;
                ownedHeap.limit      = live;
                ownedMaintenanceWork = 0;
            }
            publishOwnedCharge();
        }
        catch (const std::exception&)
        {
            ownedAdmissionSnapshotValid = false;
            ownedRefreshRequested       = false;
            ownedCapacityError          = "native renderer owner metadata refresh exceeds the byte bound";
        }
        ++ownedAdmissionRevision;
    }
    stateCv.notify_all();
}

void NativeRendererD3D12::Impl::serviceOwnedRefresh()
{
    {
        std::lock_guard lock(stateMutex);
        ownedCapacityError.clear();
    }
    refreshOwnedAdmission();
}

bool NativeRendererD3D12::Impl::awaitOwnedSnapshot(std::unique_lock<std::mutex>& lock, std::string& error, bool onWorker)
{
    if (directStream)
        return true;
    while (!ownedAdmissionSnapshotValid)
    {
        ownedCapacityError.clear();
        if (onWorker)
        {
            lock.unlock();
            serviceOwnedRefresh();
            lock.lock();
        }
        else
        {
            const auto revision   = ownedAdmissionRevision;
            ownedRefreshRequested = true;
            notifyStream();
            stateCv.wait(lock, [&]
                         {
                             return ownedAdmissionRevision != revision || stopRequested || runtimeFailed;
                         });
        }
        if (stopRequested || runtimeFailed)
        {
            error = "native D3D12 draw stream is unavailable";
            return false;
        }
        if (!ownedCapacityError.empty())
        {
            error = ownedCapacityError;
            return false;
        }
    }
    return true;
}

bool NativeRendererD3D12::Impl::admitTerminalInputs(const NativeRenderFrame& frame, std::unique_lock<std::mutex>& lock, std::string& error, bool onWorker)
try
{
    constexpr std::uint64_t bound = 512ULL * 1024 * 1024;
    if (directStream)
        return true;
    if (!onWorker)
    {
        waitCounted(lock, [&]
                    {
                        return (!drawStreamPending && !drawStreamInFlight && !ownedAdmissionBusy && !admissionImports) ||
                               !drawStreamStarted || stopRequested || runtimeFailed;
                    });
        if (!drawStreamStarted || !initializationDone || !initializationSucceeded ||
            !initialized.load(std::memory_order_acquire) || stopRequested || runtimeFailed)
        {
            error = "native D3D12 draw stream is unavailable";
            return false;
        }
    }
    if (!awaitOwnedSnapshot(lock, error, onWorker))
        return false;
    const auto forecast = frameMetadataReservation(frame);
    const auto peak     = detail::ForecastOwnerSet(forecast.occurrences).peak;
    const auto live     = ownedHeap.live.load(std::memory_order_relaxed);
    const auto limit    = std::max(ownedHeap.limit, detail::OwnedAdd(live, peak));
    ownedAdmissionBytes += limit - ownedHeap.limit;
    ownedHeap.limit = limit;
    publishOwnedCharge();
    detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
    detail::OwnedCollector collector{ owners, nullptr, forecast.occurrences };
    detail::VisitNativeRenderFrameOwnedBytes(frame, collector.Visitor());
    const std::uint64_t inputBytes = collector.bytes;
    if (inputBytes > bound)
    {
        error = "native render frame retained input capacities exceed the owned byte bound";
        return false;
    }
    return true;
}
catch (const std::bad_alloc&)
{
    error = "native render frame retained input capacities exceed the owned byte bound";
    return false;
}

std::uint64_t NativeRendererD3D12::Impl::directFrameBytes(const NativeRenderFrame& frame)
try
{
    const auto             forecast = frameMetadataReservation(frame, true);
    detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
    detail::OwnedCollector collector{ owners, nullptr, detail::OwnedAdd(forecast.occurrences, detail::OwnedAdd(detail::OwnedMultiply(3, frame.textures.size()), 6)) };
    detail::VisitNativeRenderFrameOwnedBytes(frame, collector.Visitor());
    for (const auto& texture : frame.textures)
        if (texture.producerVersion)
            collector(texture.producerVersion.get(), sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl));
    return detail::OwnedAdd(detail::OwnedAdd(collector.bytes, forecast.metadata),
                            detail::OwnedMultiply(frame.textures.size(), sizeof(FrameImports::value_type) + 4 * sizeof(void*)));
}
catch (const std::bad_alloc&)
{
    return kOwnedByteBound + 1;
}

bool NativeRendererD3D12::Impl::admitDirect(const NativeRenderFrame& frame, FrameImports& imports, std::unique_lock<std::mutex>& lock, std::string& error, bool charge, bool refusePrefix)
{
    const auto bytes = charge ? directFrameBytes(frame) : 0;
    if (charge && !awaitDirectFit(bytes, lock, error))
        return false;
    if (refusePrefix && drawStreamHasPrefix)
    {
        error = "native D3D12 draw stream is unavailable or owns an unfinished prefix";
        return false;
    }
    if (!pinFrameImports(frame, imports, error))
        return false;
    if (charge)
        chargeDirectAdmission(bytes);
    return true;
}

std::uint64_t NativeRendererD3D12::Impl::directDrawBytes(const std::vector<NativeDrawReplayRecipe>& draws)
try
{
    detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
    detail::OwnedCollector collector{ owners };
    collector(nullptr, detail::OwnedMultiply(draws.capacity(), sizeof(NativeDrawReplayRecipe)));
    for (const auto& draw : draws)
        detail::VisitNativeDrawOwnedBytes(draw, collector.Visitor());
    return collector.bytes;
}
catch (const std::bad_alloc&)
{
    return kOwnedByteBound + 1;
}

bool NativeRendererD3D12::Impl::awaitDirectFit(std::uint64_t bytes, std::unique_lock<std::mutex>& lock, std::string& error)
{
    waitCounted(lock, [&]
                {
                    return (directSyncIdle() && (directFits(bytes) || !directReleasePending())) || stopRequested || runtimeFailed || !drawStreamStarted;
                });
    if (stopRequested || runtimeFailed || !drawStreamStarted)
    {
        error = "native D3D12 draw stream is unavailable";
        return false;
    }
    if (!directFits(bytes))
    {
        error = "native direct stream frame bytes exceed the owned byte bound";
        return false;
    }
    return true;
}

void NativeRendererD3D12::Impl::chargeDirectAdmission(std::uint64_t bytes)
{
    directChargeBytes.fetch_add(bytes, std::memory_order_relaxed);
    directAdmittedBytes += bytes;
    publishDirectCharge();
}

bool NativeRendererD3D12::Impl::awaitOwnedAdmission(const NativeRenderFrame& frame, FrameImports& imports, std::unique_lock<std::mutex>& lock, std::string& error, bool terminalTicket, bool onWorker, bool refusePrefix)
try
{
    if (!onWorker)
        stateCv.wait(lock, [&]
                     {
                         return (!drawStreamPending && !drawStreamInFlight && !ownedAdmissionBusy && !admissionImports) || stopRequested || runtimeFailed || !drawStreamStarted;
                     });
    if (stopRequested || runtimeFailed || !drawStreamStarted)
    {
        error = "native D3D12 draw stream is unavailable";
        return false;
    }

    struct GuestAdmission
    {
        Impl* renderer;

        ~GuestAdmission()
        {
            if (renderer && !--renderer->guestAdmissions)
                renderer->stateCv.notify_all();
        }
    } guestAdmission{ onWorker ? nullptr : this };

    if (!onWorker)
        ++guestAdmissions;
    if (frame.typedGuestWords && !castableGuestWords.load(std::memory_order_relaxed))
    {
        error = "render frame typed guest-word views need castable storage the device lacks";
        return false;
    }
    if (directStream)
        return admitDirect(frame, imports, lock, error, !onWorker, refusePrefix);
    if (!awaitOwnedSnapshot(lock, error, onWorker))
        return false;
    const auto forecast          = frameMetadataReservation(frame);
    const auto projectionCeiling = detail::OwnedAdd(forecast.occurrences, detail::OwnedAdd(detail::OwnedMultiply(3, frame.textures.size()), 6));
    const auto projectionPeak    = detail::ForecastOwnerSet(projectionCeiling).peak;
    const auto pinBytes          = detail::OwnedMultiply(frame.textures.size(), sizeof(FrameImports::value_type) + 4 * sizeof(void*));
    const auto stageCeiling      = detail::OwnedAdd(ownedAdmissionFullCount, detail::OwnedMultiply(3, frame.textures.size()));
    const auto stage             = detail::ForecastOwnerSet(stageCeiling);
    const auto priorLimit        = ownedHeap.limit;
    const auto priorWork         = ownedMaintenanceWork;
    const auto persistent        = ownedHeap.live.load(std::memory_order_relaxed);
    const auto snapshotBytes     = ownedAdmissionOwners ? detail::OwnerSetBytes(ownedAdmissionOwners->size(), ownedAdmissionOwners->bucket_count()) : 0;
    const auto stageGrowth       = stage.bytes > snapshotBytes ? stage.bytes - snapshotBytes : 0;
    const auto preflight         = std::max(detail::OwnedAdd(projectionPeak, pinBytes), detail::OwnedAdd(stage.peak, stageGrowth));
    const auto initialLimit      = std::max(priorLimit, detail::OwnedAdd(persistent, preflight));
    const auto priorScan         = ownedScanCeiling;
    ownedAdmissionBytes += initialLimit - priorLimit;
    ownedHeap.limit      = initialLimit;
    ownedMaintenanceWork = std::max(priorWork, stage.peak);
    ownedScanCeiling     = std::max(ownedScanCeiling, stageCeiling);
    publishOwnedCharge();
    if (!terminalTicket)
    {
        bool over = false;
        try
        {
            detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
            detail::OwnedCollector collector{ owners, nullptr, projectionCeiling };
            detail::VisitNativeRenderFrameOwnedBytes(frame, collector.Visitor());
            over = collector.bytes > kOwnedByteBound;
        }
        catch (const std::bad_alloc&)
        {
            over = true;
        }
        if (over)
        {
            ownedAdmissionBytes -= initialLimit - priorLimit;
            ownedHeap.limit      = priorLimit;
            ownedMaintenanceWork = priorWork;
            ownedScanCeiling     = priorScan;
            publishOwnedCharge();
            error = "native render frame retained input capacities exceed the owned byte bound";
            return false;
        }
    }
    if (!pinFrameImports(frame, imports, error))
        return false;
    admissionImports = &imports;

    struct ReleaseAdmission
    {
        Impl& renderer;

        ~ReleaseAdmission()
        {
            renderer.admissionImports              = nullptr;
            renderer.ownedAdmissionSnapshotImports = nullptr;
            renderer.ownedAdmissionSnapshotValid   = false;
            if (renderer.ownedAdmissionOwners)
                renderer.ownedAdmissionOwners->clear();
            renderer.notifyStream();
        }
    } release{ *this };

    {
        if (!onWorker)
            stateCv.wait(lock, [&]
                         {
                             return (!drawStreamPending && !drawStreamInFlight && !ownedAdmissionBusy) || stopRequested || runtimeFailed || !drawStreamStarted;
                         });
        if (stopRequested || runtimeFailed || !drawStreamStarted)
        {
            error = "native D3D12 draw stream is unavailable";
            return false;
        }
        if (!ownedAdmissionSnapshotValid)
        {
            error = ownedCapacityError.empty() ? "native renderer owner metadata refresh exceeds the byte bound" : ownedCapacityError;
            return false;
        }
        {
            ensureOwnerHeap(projectionPeak, true, false);
            detail::OwnerSet       owners(detail::OwnedAllocator<const void*>{ &ownedHeap });
            detail::OwnedCollector collector{ owners, &*ownedAdmissionOwners, projectionCeiling };
            if (ownedAdmissionSnapshotImports != &imports)
            {
                collector(nullptr, detail::OwnedMultiply(imports.size(), sizeof(FrameImports::value_type) + 4 * sizeof(void*)));
                for (const auto& [id, imported] : imports)
                {
                    if (imported.owner)
                        collector(imported.owner.get(), sizeof(NativeFrameResourceOwner));
                    if (imported.descriptor.producerVersion)
                        collector(imported.descriptor.producerVersion.get(), sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl));
                }
            }
            detail::VisitNativeRenderFrameOwnedBytes(frame, collector.Visitor());
            for (const auto& texture : frame.textures)
            {
                if (texture.producerVersion)
                    collector(texture.producerVersion.get(), sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl));
            }
            const auto count           = detail::OwnedAdd(ownedAdmissionFullCount, detail::OwnedAdd(owners.size(), detail::OwnedAdd(detail::OwnedMultiply(2, forecast.cpuKeys), detail::OwnedAdd(detail::OwnedMultiply(2, frame.textures.size()), 6))));
            const auto future          = detail::ForecastOwnerSet(count);
            const auto currentSnapshot = detail::OwnerSetBytes(ownedAdmissionOwners->size(), ownedAdmissionOwners->bucket_count());
            const auto growth          = detail::OwnedAdd(future.bytes > currentSnapshot ? future.bytes - currentSnapshot : 0, forecast.prefixGrowth);
            const auto work            = std::max(future.peak, forecast.prefixPeak);
            const auto persistentHeap  = ownedHeap.live.load(std::memory_order_relaxed) - detail::OwnerSetBytes(owners.size(), owners.bucket_count());
            const auto envelope        = std::max(projectionPeak, detail::OwnedAdd(work, growth));
            const auto nextLimit       = detail::OwnedAdd(persistentHeap, envelope);
            const auto baseline        = ownedAdmissionBytes - ownedHeap.limit;
            ownedAdmissionBytes        = detail::OwnedAdd(baseline, nextLimit);
            ownedHeap.limit            = nextLimit;
            ownedScanCeiling           = count;
            ownedMaintenanceWork       = work;
            publishOwnedCharge();
            return true;
        }
    }
}

catch (const std::bad_alloc&)
{
    error = "native renderer admission metadata peak exceeds the byte bound";
    return false;
}

NativeRendererD3D12::Impl::FrameOwnerForecast NativeRendererD3D12::Impl::frameMetadataReservation(const NativeRenderFrame& frame, bool requestOnly) const
{
#if REREVVED_DEVELOPER
    if (forecastVerify)
    {
        const auto walked = walkFrameMetadataReservation(frame, requestOnly, false);
        const auto summed = walkFrameMetadataReservation(frame, requestOnly, true);
        replayForecastVerified.fetch_add(1, std::memory_order_relaxed);
        if (!(walked == summed))
            replayForecastMismatches.fetch_add(1, std::memory_order_relaxed);
        return forecastAtAdmission ? summed : walked;
    }
#endif
    return walkFrameMetadataReservation(frame, requestOnly, forecastAtAdmission);
}

NativeRendererD3D12::Impl::FrameOwnerForecast NativeRendererD3D12::Impl::walkFrameMetadataReservation(const NativeRenderFrame& frame, bool requestOnly, bool fromAdmission) const
{
    FrameOwnerForecast      forecast;
    constexpr std::uint64_t ownerNodeBytes   = sizeof(std::shared_ptr<const void>) + 8 * sizeof(void*);
    constexpr std::uint64_t cpuKeyBytes      = sizeof(FrameCpuTextureKey) + 2 * sizeof(FrameCpuTexture) + 4 * sizeof(void*) + sizeof(ReplayTexturePreparation);
    constexpr std::uint64_t subresourceBytes = sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT) + sizeof(UINT) + sizeof(UINT64);
    std::uint64_t           admittedDraws = 0, admittedTextures = 0, admittedOwners = 0, admittedCpuKeys = 0, admittedSubresources = 0;
    const auto              textureNodes = sizeof(RetainedFrameTexture) * 2 + sizeof(NativeRenderFrameTexture) * 4 +
                                           sizeof(NativeRenderFrameTextureVersion) + sizeof(NativeRenderFrameTextureVersion::Impl) +
                                           sizeof(NativeFrameResourceOwner) + 24 * sizeof(void*);
    std::uint64_t           bytes        = sizeof(SubmittedFrame) + sizeof(TerminalRequest) + sizeof(NativeRenderFrameTicket) +
                                           2 * (sizeof(NativeDrawReplayResult) + 4 * sizeof(void*)) +
                                           (requestOnly || frameDrawSlots.capacity() ? 0 : frameBatchDraws * sizeof(ReplayDrawResources) + frameCommandOwners * frameSamplerTableBytes);
    bytes                                = detail::OwnedAdd(bytes, detail::OwnedMultiply(frame.textures.size(), textureNodes));
    bytes                                = detail::OwnedAdd(bytes, detail::OwnedMultiply(frame.passes.size(), 2 * sizeof(std::string) + 80));
    const auto attachment                = [&]()
    {
        bytes = detail::OwnedAdd(bytes, 2 * sizeof(ReplayColorAttachments) + 2 * sizeof(ReplayDepthAttachment));
    };
    if (frame.outputTextureId && !frame.retainOnly)
        attachment();
    for (const auto& pass : frame.passes)
    {
        attachment();
        bytes              = detail::OwnedAdd(bytes, detail::OwnedMultiply(pass.resolves.size(), 2 * sizeof(std::pair<std::uint32_t, std::uint32_t>)));
        const auto addDraw = [&](const NativeDrawReplayRecipe& draw, const NativeDrawReplayAdmission* admission)
        {
            forecast.occurrences = detail::OwnedAdd(forecast.occurrences, detail::OwnedAdd((admission ? 7 : 6) + (draw.sharedIndices ? 1 : 0), detail::OwnedMultiply(3, draw.textures.size())));
            if (!admission || !draw.shaderVersion)
                forecast.legacyKeyCapacity = std::max(forecast.legacyKeyCapacity, NativeDrawReplayLegacyKeyCapacity(draw));
            const auto node = [&](const void* owner)
            {
                if (owner)
                    bytes = detail::OwnedAdd(bytes, sizeof(std::shared_ptr<const void>) + 8 * sizeof(void*));
            };
            node(admission);
            node(draw.shaderVersion.get());
            for (const auto* owner : { draw.sharedVertexData.get(), draw.sharedVertexShaderDxil.get(), draw.sharedPixelShaderDxil.get() })
                node(owner);
            node(draw.sharedIndices.get());
            for (std::size_t slot = 0; slot < draw.textures.size(); ++slot)
            {
                const auto& texture = draw.textures[slot];
                node(texture.textureVersion.get());
                node(texture.sharedBytes.get());
                if (!texture.frameTextureId && (texture.width || slot < static_cast<std::size_t>(std::popcount(draw.textureMask))))
                {
                    forecast.cpuKeys = detail::OwnedAdd(forecast.cpuKeys, 1);
                    bytes            = detail::OwnedAdd(bytes, sizeof(FrameCpuTextureKey) + 2 * sizeof(FrameCpuTexture) + 4 * sizeof(void*) + sizeof(ReplayTexturePreparation));
                    bytes            = detail::OwnedAdd(bytes, detail::OwnedMultiply(detail::OwnedMultiply(texture.mipLevels, texture.dimension == NativeDrawReplayTextureDimension::TextureCube ? 6 : 1), sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT) + sizeof(UINT) + sizeof(UINT64)));
                }
            }
        };
        for (const auto& draw : pass.draws)
            addDraw(draw, nullptr);
        for (const auto& admission : pass.admittedDraws)
        {
            if (!admission)
                continue;
            if (!fromAdmission)
            {
                addDraw(admission->Recipe(), admission.get());
                continue;
            }
            const auto& counts         = admission->Forecast();
            forecast.occurrences       = detail::OwnedAdd(forecast.occurrences, counts.occurrences);
            forecast.legacyKeyCapacity = std::max(forecast.legacyKeyCapacity, counts.legacyKeyCapacity);
            forecast.cpuKeys           = detail::OwnedAdd(forecast.cpuKeys, counts.cpuKeys);
            admittedOwners             = detail::OwnedAdd(admittedOwners, counts.owners);
            admittedCpuKeys            = detail::OwnedAdd(admittedCpuKeys, counts.cpuKeys);
            admittedSubresources       = detail::OwnedAdd(admittedSubresources, counts.subresources);
            admittedDraws              = detail::OwnedAdd(admittedDraws, 1);
            admittedTextures           = detail::OwnedAdd(admittedTextures, counts.textures);
        }
    }
    bytes             = detail::OwnedAdd(bytes, detail::OwnedMultiply(admittedOwners, ownerNodeBytes));
    bytes             = detail::OwnedAdd(bytes, detail::OwnedMultiply(admittedCpuKeys, cpuKeyBytes));
    bytes             = detail::OwnedAdd(bytes, detail::OwnedMultiply(admittedSubresources, subresourceBytes));
    forecast.metadata = detail::OwnedAdd(bytes, forecast.legacyKeyCapacity);
    if (!requestOnly && recordedRenderPrefix)
    {
        if (fromAdmission)
        {
            std::uint64_t draws = admittedDraws, textures = admittedTextures;
            for (const auto& pass : frame.passes)
                for (const auto& draw : pass.draws)
                {
                    draws    = detail::OwnedAdd(draws, 1);
                    textures = detail::OwnedAdd(textures, draw.textures.size());
                }
            recordedRenderPrefix->validation.ForecastOwnedHeap(frame, forecast.prefixGrowth, forecast.prefixPeak, draws, textures);
        }
        else
            recordedRenderPrefix->validation.ForecastOwnedHeap(frame, forecast.prefixGrowth, forecast.prefixPeak);
    }
    else
    {
        forecast.metadata   = detail::OwnedAdd(forecast.metadata, NativeRenderFramePrefixState::OwnedMetadataBytes());
        std::uint64_t draws = 0, textures = 0;
        if (fromAdmission)
        {
            draws    = admittedDraws;
            textures = admittedTextures;
        }
        for (const auto& pass : frame.passes)
        {
            const auto addDraw = [&](const NativeDrawReplayRecipe& draw)
            {
                draws    = detail::OwnedAdd(draws, 1);
                textures = detail::OwnedAdd(textures, draw.textures.size());
            };
            for (const auto& draw : pass.draws)
                addDraw(draw);
            if (!fromAdmission)
                for (const auto& admission : pass.admittedDraws)
                    if (admission)
                        addDraw(admission->Recipe());
        }
        const auto fresh = [&](std::uint64_t additions, std::uint64_t node)
        {
            const auto value      = detail::ForecastOwnerSet(0, 8, additions, node);
            forecast.prefixGrowth = detail::OwnedAdd(forecast.prefixGrowth, value.bytes);
            forecast.prefixPeak   = detail::OwnedAdd(forecast.prefixPeak, value.peak);
        };
        fresh(frame.textures.size(), 24);
        fresh(detail::OwnedAdd(detail::OwnedMultiply(3, draws), textures), 32);
        fresh(draws, 32);
        fresh(draws, 32);
        fresh(draws, 32);
        fresh(textures, 32);
        fresh(frame.passes.size(), 24);
    }
    return forecast;
}

void NativeRendererD3D12::Impl::noteAttachmentStorage()
{
#if REREVVED_DEVELOPER
    if (!replayPipelineTiming.load(std::memory_order_relaxed))
        return;
    const auto retained = retainedStorageBytes(StorageDomain::Attachment);
    for (auto peak = attachmentRetainedPeak.load(std::memory_order_relaxed); retained > peak && !attachmentRetainedPeak.compare_exchange_weak(peak, retained, std::memory_order_relaxed);)
    {
    }
#endif
}

std::shared_ptr<NativeFrameResourceOwner> NativeRendererD3D12::Impl::resolveImportOwner(const NativeRenderFrameTexture& texture, std::string& error)
{
    std::shared_ptr<NativeFrameResourceOwner> owner;
    if (!texture.producerVersion && surfacesUsed.load(std::memory_order_acquire))
    {
        std::lock_guard lock(surfaceMutex);
        if (const auto found = surfaceStore.find(texture.persistentKey); found != surfaceStore.end())
        {
            const auto& stored = found->second.descriptor;
            if (stored.width != texture.width || stored.height != texture.height || stored.format != texture.format || !found->second.owner || !found->second.owner->resource ||
                (texture.importedWords != NativeGuestWordPacking::None && !found->second.owner->castable))
            {
                error = "native surface import does not match its stored texture";
                return {};
            }
            return found->second.owner;
        }
    }
    if (texture.producerVersion)
    {
        const auto& version    = texture.producerVersion->impl;
        const auto  canonical  = version ? version->canonical.lock() : nullptr;
        const auto  generation = version ? version->generation.lock() : nullptr;
        if (!version || !canonical || canonical.get() != texture.producerVersion.get() ||
            canonical.owner_before(texture.producerVersion) || texture.producerVersion.owner_before(canonical) ||
            generation != rendererGeneration || version->queue != queue.Get() || !version->fenceValue ||
            version->fenceValue >= nextFenceValue || version->descriptor.persistentKey != texture.persistentKey ||
            version->descriptor.width != texture.width || version->descriptor.height != texture.height || version->descriptor.format != texture.format ||
            !(owner = version->resource.lock()) || !owner->resource)
        {
            error = "native texture import has no exact same-queue producer proof";
            return {};
        }
    }
    else
    {
        const auto found = retainedFrameTextures.find(texture.persistentKey);
        if (found == retainedFrameTextures.end() || found->second.descriptor.width != texture.width ||
            found->second.descriptor.height != texture.height || found->second.descriptor.format != texture.format)
        {
            error = "native texture import has no matching completed producer version";
            return {};
        }
        owner = found->second.owner;
    }
    if (!owner || !owner->resource)
    {
        error = "native texture import resource expired";
        return {};
    }
    return owner;
}

bool NativeRendererD3D12::Impl::pinFrameImports(const NativeRenderFrame& frame, FrameImports& imports, std::string& error)
{
    // Prefix admission precedes declaration validation on the worker.
    if (frame.textures.size() > NativeRenderBatchCommands)
    {
        for (const auto& texture : frame.textures)
            if (texture.imported && frameUsesTexture(frame, texture.id))
            {
                auto owner = resolveImportOwner(texture, error);
                if (!owner)
                    return false;
                imports.emplace(texture.id, PinnedFrameTexture{ texture, std::move(owner) });
            }
        return true;
    }

    std::array<std::pair<std::uint64_t, bool>, NativeRenderBatchCommands> references{};
    std::size_t                                                           referenceCount = 0;
    for (const auto& texture : frame.textures)
        if (texture.imported)
            references[referenceCount++].first = texture.id;
    if (!referenceCount)
        return true;
    const auto referenceEnd = references.begin() + referenceCount;
    std::sort(references.begin(), referenceEnd, [](const auto& left, const auto& right)
              {
                  return left.first < right.first;
              });
    const auto findReference = [&](std::uint64_t id)
    {
        return std::lower_bound(references.begin(), referenceEnd, id, [](const auto& reference, std::uint64_t value)
                                {
                                    return reference.first < value;
                                });
    };
    const auto require = [&](std::uint64_t id)
    {
        const auto found = findReference(id);
        if (found != referenceEnd && found->first == id)
            found->second = true;
    };
    require(frame.outputTextureId);
    for (const auto& pass : frame.passes)
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
            for (const auto& texture : pass.Draw(index).textures)
                require(texture.frameTextureId);
    for (const auto& texture : frame.textures)
        if (texture.imported && findReference(texture.id)->second)
        {
            auto owner = resolveImportOwner(texture, error);
            if (!owner)
                return false;
            imports.emplace(texture.id, PinnedFrameTexture{ texture, std::move(owner) });
        }
    return true;
}

bool NativeRendererD3D12::Impl::importFrameTexture(const NativeRenderFrameTexture& texture, std::string& error)
{
    STREAM_STAGE(*this, StageExport);
    std::shared_ptr<NativeFrameResourceOwner> owner;
    if (const auto found = recordingImports.find(texture.id); found != recordingImports.end())
    {
        if (found->second.descriptor != texture)
        {
            error = "native texture import changed its admitted descriptor";
            return false;
        }
        owner = found->second.owner;
    }
    else
        owner = resolveImportOwner(texture, error);
    if (!owner || !owner->resource)
        return false;
    frameTextures.emplace(texture.id, owner->resource);
    frameTextureOwners.emplace(texture.id, std::move(owner));
    return true;
}

void NativeRendererD3D12::Impl::exportFrameTextures(const NativeRenderFrame& frame, const std::shared_ptr<TerminalRequest>& request)
{
    STREAM_STAGE(*this, StageExport);
    if (!request)
        return;
    std::lock_guard lock(request->ticket->exportMutex);
    for (const auto& texture : frame.textures)
    {
        if (!texture.persistentKey || !frameTextureOwners.contains(texture.id))
            continue;
        if (texture.imported && texture.producerVersion)
        {
            request->ticket->exports.emplace(texture.persistentKey, texture.producerVersion);
            continue;
        }
        auto version              = std::shared_ptr<NativeRenderFrameTextureVersion>(new NativeRenderFrameTextureVersion);
        version->impl             = std::make_shared<NativeRenderFrameTextureVersion::Impl>();
        version->impl->descriptor = texture;
        version->impl->descriptor.producerVersion.reset();
        version->impl->generation = rendererGeneration;
        version->impl->queue      = queue.Get();
        version->impl->fenceValue = replayFenceValue;
        version->impl->resource   = frameTextureOwners.at(texture.id);
        version->impl->canonical  = version;
        request->ticket->exports.emplace(texture.persistentKey, std::move(version));
    }
}

void NativeRendererD3D12::Impl::storeFrameSurfaces(const NativeRenderFrame& frame)
{
    STREAM_STAGE(*this, StageExport);
    if (frame.surfaces.empty() && frame.releasedSurfaces.empty())
        return;
    std::lock_guard lock(surfaceMutex);
    const auto      retire = [&](std::shared_ptr<NativeFrameResourceOwner> owner)
    {
        if (owner)
        {
            surfaceRetires.emplace_back(nextFenceValue, std::move(owner));
            surfacesRetiring.store(true, std::memory_order_relaxed);
        }
    };
    for (const auto& surface : frame.surfaces)
    {
        const auto owner   = frameTextureOwners.find(surface.textureId);
        const auto texture = std::find_if(frame.textures.begin(), frame.textures.end(), [&](const NativeRenderFrameTexture& declared)
                                          {
                                              return declared.id == surface.textureId;
                                          });
        if (surface.width || owner == frameTextureOwners.end() || !owner->second || texture == frame.textures.end() || texture->imported)
            continue;
        auto& stored = surfaceStore[surface.key];
        retire(std::exchange(stored.owner, owner->second));
        stored.descriptor = *texture;
        surfacesUsed.store(true, std::memory_order_release);
    }
    for (const auto key : frame.releasedSurfaces)
        if (const auto found = surfaceStore.find(key); found != surfaceStore.end())
        {
            retire(std::move(found->second.owner));
            surfaceStore.erase(found);
        }
}

bool NativeRendererD3D12::Impl::recordSurfaceAssembly(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, FrameCommandBatch& owner, std::string& error)
{
    const auto source = frameTextures.find(tile.id);
    if (source == frameTextures.end() || !source->second || tile.imported || surface.x > surface.width || tile.width > surface.width - surface.x ||
        surface.y > surface.height || tile.height > surface.height - surface.y)
    {
        error = "native surface assembly does not fit its stored texture";
        return false;
    }
    auto descriptor          = tile;
    descriptor.width         = surface.width;
    descriptor.height        = surface.height;
    descriptor.persistentKey = surface.key;
    std::shared_ptr<NativeFrameResourceOwner> stored;
    {
        std::lock_guard lock(surfaceMutex);
        if (const auto found = surfaceStore.find(surface.key); found != surfaceStore.end() && found->second.owner && found->second.owner->resource &&
                                                               found->second.descriptor.width == descriptor.width && found->second.descriptor.height == descriptor.height &&
                                                               found->second.descriptor.format == descriptor.format)
            stored = found->second.owner;
    }
    auto& commandList = owner.commandList;
    owner.listState.Reset();
    NativeD3D12CopyRecorder copies(commandList.Get());
    const auto              transition = [&](ID3D12Resource* resource, NativeTextureUse before, NativeTextureUse after)
    {
        copies.TransitionTexture({ resource }, before, after);
    };
    const bool fresh  = !stored;
    bool       reused = false;
    if (fresh)
    {
        NativeTextureDesc desc;
        desc.width               = descriptor.width;
        desc.height              = descriptor.height;
        desc.format              = NativeTextureFormatOf(descriptor.format);
        desc.usage               = kNativeTextureSampled | kNativeTextureCopyDest;
        const bool castable      = descriptor.format == NativeDrawReplayTextureFormat::R32Uint && castingDevice;
        desc.castable            = castable;
        const bool coversSurface = surface.x == 0 && surface.y == 0 && tile.width == surface.width && tile.height == surface.height;
        const bool poison        = surfacePoison.load(std::memory_order_relaxed);
        // Before the take, so a failure leaves the pool unchanged.
        if (surfacePooling && (poison || !coversSurface) && (!ensureSurfaceFill(false, owner, error) || (poison && !ensureSurfaceFill(true, owner, error))))
            return false;
        std::uint64_t          pooledBytes = 0;
        ComPtr<ID3D12Resource> pooled;
        if (surfacePooling)
            pooled = takeSurfacePooled(desc, pooledBytes);
        // Outside surfaceMutex: making room may retire stored surfaces.
        std::optional<D3D12TextureRequest> request;
        if (!pooled)
        {
            request.emplace(MakeD3D12TextureRequest(desc));
        }
        stored                = std::make_shared<NativeFrameResourceOwner>();
        stored->serial        = ++textureResourceSerial;
        stored->castable      = castable;
        stored->surfaceCounts = surfaceCounts;
        if (surfacePooling)
            stored->returns = surfaceReturns;
        if (pooled)
        {
            reused                       = true;
            stored->resource             = std::move(pooled);
            stored->resourceStorageBytes = pooledBytes;
        }
        else
        {
            if (FAILED(CreateD3D12Texture(device.Get(), castingDevice.Get(), *request, stored->resource, owner.tap)))
            {
                error = "could not create native surface assembly texture";
                return false;
            }
            surfaceCreations.fetch_add(1, std::memory_order_relaxed);
            stored->resourceStorageBytes = resourceStorageBytes(device.Get(), stored->resource.Get());
            // COMMON is the one layout legacy barriers share with enhanced ones.
            if (stored->castable)
                transition(stored->resource.Get(), NativeTextureUse::Common, NativeTextureUse::CopyDestination);
        }
        if (reused)
        {
            transition(stored->resource.Get(), NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
            if (poison)
                recordSurfaceFill(commandList.Get(), stored->resource.Get(), NativeTextureFormatOf(descriptor.format), true);
            if (!coversSurface)
                recordSurfaceFill(commandList.Get(), stored->resource.Get(), NativeTextureFormatOf(descriptor.format), false);
        }
    }
    else
        transition(stored->resource.Get(), NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
    transition(source->second.Get(), NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    copies.CopyTexture({ { stored->resource.Get() }, { source->second.Get() }, surface.x, surface.y });
    transition(source->second.Get(), NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    transition(stored->resource.Get(), NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
    if (fresh)
    {
        std::lock_guard lock(surfaceMutex);
        auto&           entry = surfaceStore[surface.key];
        if (auto replaced = std::exchange(entry.owner, std::move(stored)))
        {
            surfaceRetires.emplace_back(nextFenceValue, std::move(replaced));
            surfacesRetiring.store(true, std::memory_order_relaxed);
        }
        entry.descriptor = descriptor;
        surfacesUsed.store(true, std::memory_order_release);
    }
    return true;
}

bool NativeRendererD3D12::Impl::ensureSurfaceFill(bool poison, const FrameCommandBatch& owner, std::string& error)
{
    auto& buffer = surfaceFill[poison ? 1 : 0];
    if (buffer)
        return true;
    const std::vector<std::uint8_t> bytes(kSurfaceFillBytes, poison ? 0xCD : 0);
    if (!createReplayUploadBuffer(device.Get(), bytes.data(), bytes.size(), buffer, owner.tap))
    {
        error = "could not create native surface fill buffer";
        return false;
    }
    return true;
}

void NativeRendererD3D12::Impl::recordSurfaceFill(ID3D12GraphicsCommandList* commandList, ID3D12Resource* texture, NativeTextureFormat format, bool poison)
{
    auto                               band = texture->GetDesc();
    const auto                         full = band.Height;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT row{};
    band.Height = 1;
    device->GetCopyableFootprints(&band, 0, 1, 0, &row, nullptr, nullptr, nullptr);
    const auto                         rows = static_cast<UINT>(std::max<UINT64>(1, std::min<UINT64>(full, kSurfaceFillBytes / row.Footprint.RowPitch)));
    NativeD3D12CopyRecorder            copies(commandList);
    NativeBufferTextureCopy            copy;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
    copy.texture = { texture };
    copy.buffer  = { surfaceFill[poison ? 1 : 0].Get() };
    for (UINT y = 0; y < full; y += rows)
    {
        band.Height = std::min<UINT>(rows, full - y);
        device->GetCopyableFootprints(&band, 0, 1, 0, &placed, nullptr, nullptr, nullptr);
        copy.layout = NativeCopyLayoutOf(placed, format);
        copy.y      = y;
        copies.CopyBufferToTexture(copy);
    }
}

bool NativeRendererD3D12::Impl::recordSurfaceConversion(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, ReplayDrawResources& resources, FrameCommandBatch& owner, std::string& error)
{
#if REREVVED_DEVELOPER
    const auto started = std::chrono::steady_clock::now();
#endif
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    const auto source = frameTextures.find(tile.id);
    const bool placed = surface.width != 0;
    const auto x = placed ? surface.x : 0, y = placed ? surface.y : 0;
    const auto width = placed ? surface.width : tile.width, height = placed ? surface.height : tile.height;
    if (source == frameTextures.end() || !source->second || tile.imported || tile.format != NativeDrawReplayTextureFormat::R32Uint || x > width ||
        tile.width > width - x || y > height || tile.height > height - y)
        return fail("native surface depth conversion does not fit its stored texture");
    NativeRenderFrameTexture                  descriptor{ tile.id, width, height, NativeDrawReplayTextureFormat::R32Float, surface.depthKey };
    std::shared_ptr<NativeFrameResourceOwner> stored;
    if (placed)
    {
        std::lock_guard lock(surfaceMutex);
        if (const auto found = surfaceStore.find(surface.depthKey); found != surfaceStore.end() && found->second.owner && found->second.owner->resource &&
                                                                    found->second.descriptor.width == width && found->second.descriptor.height == height &&
                                                                    found->second.descriptor.format == descriptor.format)
            stored = found->second.owner;
    }
    if (!ensureFrameGuestWordRootSignature(error))
        return false;
    if (!surfaceDepthPipeline)
    {
        if (!compileCachedReplayShader(kReplayCopyShaderSource, "copy_vs", "vs_5_1", replayCopyVertexShader) ||
            !compileCachedReplayShader(kSurfaceDepthShaderSource, "convert_depth", "ps_5_1", surfaceDepthShader))
            return fail("could not compile native surface depth conversion shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature                                   = frameGuestWordRootSignature.Get();
        desc.VS                                               = { replayCopyVertexShader->GetBufferPointer(), replayCopyVertexShader->GetBufferSize() };
        desc.PS                                               = { surfaceDepthShader->GetBufferPointer(), surfaceDepthShader->GetBufferSize() };
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask                                       = D3D12_DEFAULT_SAMPLE_MASK;
        desc.RasterizerState.FillMode                         = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode                         = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable                  = TRUE;
        desc.PrimitiveTopologyType                            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets                                 = 1;
        desc.RTVFormats[0]                                    = DXGI_FORMAT_R32_FLOAT;
        desc.SampleDesc                                       = { 1, 0 };
        if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&surfaceDepthPipeline))))
            return fail("could not create native surface depth conversion pipeline");
        detail::ReportNativePipelineCreated(owner.tap, desc, detail::kNativeHelperPipeline);
        ++replayPipelineCreations;
    }
    auto& commandList = owner.commandList;
    owner.listState.Reset();
    NativeD3D12CopyRecorder copies(commandList.Get());
    const auto              transition = [&](ID3D12Resource* resource, NativeTextureUse before, NativeTextureUse after)
    {
        copies.TransitionTexture({ resource }, before, after);
    };
    const bool fresh         = !stored;
    bool       reused        = false;
    const bool coversSurface = x == 0 && y == 0 && tile.width == width && tile.height == height;
    const bool poison        = surfacePoison.load(std::memory_order_relaxed);
    if (fresh)
    {
        NativeTextureDesc desc;
        desc.width                         = width;
        desc.height                        = height;
        desc.format                        = NativeTextureFormat::R32Float;
        desc.usage                         = kNativeTextureColorTarget | kNativeTextureSampled;
        desc.initialUse                    = NativeTextureInitialUse::ColorTarget;
        std::uint64_t          pooledBytes = 0;
        ComPtr<ID3D12Resource> pooled;
        if (surfacePooling)
            pooled = takeSurfacePooled(desc, pooledBytes);
        std::optional<D3D12TextureRequest> request;
        if (!pooled)
        {
            request.emplace(MakeD3D12TextureRequest(desc));
        }
        stored                = std::make_shared<NativeFrameResourceOwner>();
        stored->serial        = ++textureResourceSerial;
        stored->surfaceCounts = surfaceCounts;
        if (surfacePooling)
            stored->returns = surfaceReturns;
        if (pooled)
        {
            reused                       = true;
            stored->resource             = std::move(pooled);
            stored->resourceStorageBytes = pooledBytes;
        }
        else
        {
            if (FAILED(CreateD3D12Texture(device.Get(), castingDevice.Get(), *request, stored->resource, owner.tap)))
                return fail("could not create native surface depth conversion texture");
            surfaceCreations.fetch_add(1, std::memory_order_relaxed);
            stored->resourceStorageBytes = resourceStorageBytes(device.Get(), stored->resource.Get());
        }
    }
    if (!fresh || reused)
        transition(stored->resource.Get(), NativeTextureUse::ShaderRead, NativeTextureUse::ColorTarget);

    struct Constants
    {
        std::uint32_t sampleA, sampleB, packing, padding;
        std::int32_t  offsetX, offsetY;
    };

    const Constants       constants{ 0, 0, 0, 0, static_cast<std::int32_t>(x), static_cast<std::int32_t>(y) };
    constexpr std::size_t constantBytes = 256;
    const auto            limit         = frameUploadArena ? frameUploadArena.bytes() : 0;
    if (!frameUploadMapped || frameUploadCursor > limit || constantBytes > limit - frameUploadCursor)
        return fail("native surface depth conversion constants exceed frame upload storage");
    auto* mapped = frameUploadMapped + frameUploadCursor;
    std::memset(mapped, 0, constantBytes);
    std::memcpy(mapped, &constants, sizeof(constants));
    const auto constantAddress = frameUploadArena.buffer().gpu + frameUploadCursor;
    frameUploadCursor += constantBytes;
    if (!ensureReplayDescriptorHeaps(resources))
        return fail("could not create native surface depth conversion descriptors");
    resources.pipeline = surfaceDepthPipeline;
    commandList->SetPipelineState(surfaceDepthPipeline.Get());
    const auto                      srvHandle = resources.viewCpu;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format                  = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels     = 1;
    const auto descriptors      = bindings(atomicBindingCounters(), owner.tap);
    descriptors.ObserveHelperView(resources, srvHandle, source->second.Get(), &srv);
    device->CreateShaderResourceView(source->second.Get(), &srv, srvHandle);
    auto unused = srvHandle;
    unused.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    descriptors.ObserveHelperView(resources, unused, nullptr, &srv);
    device->CreateShaderResourceView(nullptr, &srv, unused);
    const auto rtvHandle = replayRtvHeap->GetCPUDescriptorHandleForHeapStart();
    replayRtvCache.Invalidate(0);
    device->CreateRenderTargetView(stored->resource.Get(), nullptr, rtvHandle);
    if (reused)
    {
        constexpr float garbage[4]{ 0.37F, 0.51F, 0.73F, 0.91F };
        constexpr float zero[4]{};
        if (poison)
            commandList->ClearRenderTargetView(rtvHandle, garbage, 0, nullptr);
        if (!coversSurface)
            commandList->ClearRenderTargetView(rtvHandle, zero, 0, nullptr);
    }
    bindDrawHeaps(commandList.Get(), resources);
    commandList->SetGraphicsRootSignature(frameGuestWordRootSignature.Get());
    commandList->SetGraphicsRootDescriptorTable(0, resources.viewGpu);
    commandList->SetGraphicsRootConstantBufferView(1, constantAddress);
    commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{ float(x), float(y), float(tile.width), float(tile.height), 0, 1 };
    const D3D12_RECT     scissor{ LONG(x), LONG(y), LONG(x + tile.width), LONG(y + tile.height) };
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
    transition(stored->resource.Get(), NativeTextureUse::ColorTarget, NativeTextureUse::ShaderRead);
    if (fresh)
    {
        std::lock_guard lock(surfaceMutex);
        auto&           entry = surfaceStore[surface.depthKey];
        if (auto replaced = std::exchange(entry.owner, std::move(stored)))
        {
            surfaceRetires.emplace_back(nextFenceValue, std::move(replaced));
            surfacesRetiring.store(true, std::memory_order_relaxed);
        }
        entry.descriptor = descriptor;
        surfacesUsed.store(true, std::memory_order_release);
    }
#if REREVVED_DEVELOPER
    surfaceConversions.fetch_add(1, std::memory_order_relaxed);
    surfaceConversionNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
#endif
    return true;
}

void NativeRendererD3D12::Impl::retireSurfaces()
{
    if (!surfacesRetiring.load(std::memory_order_relaxed))
        return;
    std::vector<std::shared_ptr<NativeFrameResourceOwner>> retired;
    {
        std::lock_guard lock(surfaceMutex);
        const auto      completed = fence ? fence->GetCompletedValue() : 0;
        try
        {
            while (!surfaceRetires.empty() && completed != UINT64_MAX && completed >= surfaceRetires.front().first)
            {
                retired.push_back(std::move(surfaceRetires.front().second));
                surfaceRetires.pop_front();
            }
        }
        catch (const std::bad_alloc&)
        {
        }
        surfacesRetiring.store(!surfaceRetires.empty(), std::memory_order_relaxed);
    }
    retired.clear();
    drainResolveReturns();
    drainSurfaceReturns();
}

void NativeRendererD3D12::Impl::startGpuWake()
{
    if (!gpuWakeEvent || gpuWakeThread.joinable())
        return;
    gpuWakeSignal = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!gpuWakeSignal)
        return;
    {
        std::lock_guard lock(gpuWakeMutex);
        gpuWakeStop = false;
        gpuWakeValues.clear();
    }
    try
    {
        gpuWakeThread = std::thread(&Impl::gpuWakeMain, this);
    }
    catch (...)
    {
        CloseHandle(std::exchange(gpuWakeSignal, nullptr));
    }
}

// The caller's thread owns the start, the queueing and the stop. A stop
// precedes the drain that releases the fence, and leaves gpuWakeEvent open.
void NativeRendererD3D12::Impl::stopGpuWake() noexcept
{
    if (!gpuWakeThread.joinable())
        return;
    {
        std::lock_guard lock(gpuWakeMutex);
        gpuWakeStop = true;
    }
    SetEvent(gpuWakeSignal);
    gpuWakeThread.join();
    CloseHandle(std::exchange(gpuWakeSignal, nullptr));
    std::lock_guard lock(gpuWakeMutex);
    gpuWakeValues.clear();
}

void NativeRendererD3D12::Impl::queueGpuWake(std::uint64_t value) noexcept
{
    try
    {
        if (!gpuWakeThread.joinable())
            return;
        {
            std::lock_guard lock(gpuWakeMutex);
            if (gpuWakeStop || gpuWakeValues.size() >= kGpuWakeCap)
                return;
            gpuWakeValues.push_back(value);
        }
        SetEvent(gpuWakeSignal);
    }
    catch (...)
    {
    }
}

void NativeRendererD3D12::Impl::gpuWakeMain()
{
#if REREVVED_DEVELOPER
    SetThreadDescription(GetCurrentThread(), L"NativeGpuWake");
#endif
    std::uint64_t armed = 0;
    for (;;)
    {
        std::uint64_t value = 0;
        {
            std::lock_guard lock(gpuWakeMutex);
            if (gpuWakeStop)
                return;
            if (!gpuWakeValues.empty())
                value = gpuWakeValues.front();
        }
        if (!value)
        {
            WaitForSingleObject(gpuWakeSignal, INFINITE);
            continue;
        }
        if (value != armed)
        {
            if (FAILED(fence->SetEventOnCompletion(value, gpuWakeEvent)))
            {
                {
                    std::lock_guard lock(gpuWakeMutex);
                    if (!gpuWakeValues.empty() && gpuWakeValues.front() == value)
                        gpuWakeValues.pop_front();
                }
                notifyCompletion(true);
                continue;
            }
            armed = value;
        }
        if (fence->GetCompletedValue() < value)
        {
            HANDLE events[] = { gpuWakeEvent, gpuWakeSignal };
            WaitForMultipleObjects(2, events, FALSE, INFINITE);
            continue;
        }
        const auto completed = fence->GetCompletedValue();
        {
            std::lock_guard lock(gpuWakeMutex);
            while (!gpuWakeValues.empty() && gpuWakeValues.front() <= completed)
                gpuWakeValues.pop_front();
        }
        armed = 0;
        notifyCompletion(true);
    }
}

bool NativeRendererD3D12::Impl::retireSubmittedFrames(bool wait, std::string& error, bool cancelable)
{
    STREAM_STAGE(*this, StageRetire);
    retireSurfaces();
#if REREVVED_DEVELOPER
    harvestGpuTimes();
#endif
    while (!submittedFrames.empty())
    {
        auto&      submitted = submittedFrames.front();
        const auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX)
        {
            error = "native terminal fence device removal";
            return false;
        }
        if (completed < submitted.fenceValue)
        {
            if (!wait)
                return true;
            if (!waitForFence(submitted.fenceValue, cancelable))
            {
                error = "native terminal fence did not complete";
                return false;
            }
        }
        const auto previous = activeFrameContext;
        switchFrameContext(submitted.context);
        replaySubmissionInFlight = false;
        frameUploadPrepared      = false;
        auto result              = std::move(submitted.result);
#if REREVVED_DEVELOPER
        result.reachedNanoseconds = diagnostics::WaitWindows::Now();
#endif
        try
        {
            if (submitted.output && streamTitlePublisher)
            {
                auto lease = streamTitlePublisher(submitted.output->resource.Get(), NativeOutputCompletion{ publishTimeline.get(), submitted.fenceValue });
                if (!lease || !lease->Token())
                {
                    result.success = false;
                    result.error   = "title presentation rejected the completed native GPU output";
                }
                else
                {
                    result.presenterToken   = lease->Token();
                    submitted.output->lease = lease;
                    gpuOutputLease.store(std::move(lease), std::memory_order_release);
                }
            }
            else if (submitted.output)
            {
                auto ticket = streamOutputPublisher(submitted.output->resource.Get(), fence.Get(), submitted.fenceValue);
                if (!ticket || !ticket->token())
                {
                    result.success = false;
                    result.error   = "SDK rejected the completed native GPU output";
                }
                else
                {
                    result.presenterToken    = ticket->token();
                    result.gpuOutputTicket   = ticket;
                    submitted.output->ticket = ticket;
                    gpuOutputTicket.store(std::move(ticket), std::memory_order_release);
                }
            }
            if (result.success && submitted.rawReadback && mapRawReadback(submitted.rawReadback.Get(), submitted.rawFootprint, submitted.rawBytes, result))
                returnReadbackBuffer(submitted.rawReadback, submitted.rawBytes);
            if (result.success)
            {
                std::map<std::uint64_t, RetainedFrameTexture> retained;
                for (const auto& texture : submitted.textures)
                    if (texture.persistentKey && frameTextureOwners.contains(texture.id))
                        retained.emplace(texture.persistentKey, RetainedFrameTexture{ texture, frameTextures.at(texture.id), frameTextureOwners.at(texture.id), submitted.request->ticket->Export(texture.persistentKey) });
                retainedFrameTextures = std::move(retained);
            }
        }
        catch (const std::exception& exception)
        {
            result.success = false;
            result.error   = std::string("native terminal retirement exception: ") + exception.what();
        }
        catch (...)
        {
            result.success = false;
            result.error   = "native terminal retirement failed with an unknown exception";
        }
        const bool failed = !result.success;
        if (failed)
            error = result.error;
        recordedRenderPrefix.reset();
        frameTextures.clear();
        frameTextureOwners.clear();
        frameColorSnapshots.clear();
        frameRetiredUploads.clear();
        frameRetiredReadbacks.clear();
        frameRetiredUploadLeases.clear();
        uncountCpuTextures(*this, true);
        frameRetiredCpuTextures.clear();
        drainResolveReturns();
        drainSurfaceReturns();
        result.completionFenceValue = submitted.fenceValue;
#if REREVVED_DEVELOPER
        result.retiredNanoseconds = diagnostics::WaitWindows::Now();
#endif
        submitted.request->SetCompletion(std::move(result));
        submittedFrames.pop_front();
        pruneFramePipelines();
        switchFrameContext(previous);
        stateCv.notify_all();
        notifyCompletion();
        if (failed)
            return false;
        wait = false;
    }
    return true;
}

bool NativeRendererD3D12::Impl::mapRawReadback(ID3D12Resource* readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, UINT64 bytes, NativeDrawReplayResult& result)
{
    const D3D12ReadbackMap mapped(readback, { 0, bytes });
    if (!mapped)
    {
        result.success = false;
        result.error   = "raw_readback_map_failed";
        return false;
    }
    result.rawRowPitch = footprint.Footprint.Width * 4;
    result.rawOutput.clear();
    result.rawOutput.reserve(std::size_t(result.rawRowPitch) * footprint.Footprint.Height);
    for (UINT y = 0; y < footprint.Footprint.Height; ++y)
    {
        const auto* row = mapped.data() + footprint.Offset + std::size_t(y) * footprint.Footprint.RowPitch;
        result.rawOutput.insert(result.rawOutput.end(), row, row + result.rawRowPitch);
    }
    return true;
}

void NativeRendererD3D12::Impl::pruneFramePipelines()
{
    const auto completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
        return;
    std::erase_if(frameGuestPipelineCache, [&](const auto& entry)
                  {
                      const bool prune = frameRecordings - entry.lastUsed >= kFramePipelineRetention && completed >= entry.lastUsedFence;
                      if (prune)
                          pipelineCacheBytes.fetch_sub(entry.OwnedBytes(), std::memory_order_relaxed);
                      return prune;
                  });
}

bool NativeRendererD3D12::Impl::acquireFrameContext(std::string& error)
{
    if (!retireSubmittedFrames(false, error))
        return false;
    while (submittedFrames.size() == frameContexts.size())
        if (!retireSubmittedFrames(true, error, true))
            return false;
    for (std::size_t index = 0; index < frameContexts.size(); ++index)
        if (std::none_of(submittedFrames.begin(), submittedFrames.end(), [&](const auto& submitted)
                         {
                             return submitted.context == index;
                         }))
        {
            switchFrameContext(index);
            return true;
        }
    error = "native frame context capacity is unavailable";
    return false;
}

bool NativeRendererD3D12::Impl::prepareFrameCommandBatch(FrameCommandBatch& batch, std::string& error)
{
    batch.textureTable = {};
    if (batch.fenceValue)
    {
#if REREVVED_DEVELOPER
        const auto waitStart = std::chrono::steady_clock::now();
#endif
        const bool completed = waitForFence(batch.fenceValue, true);
#if REREVVED_DEVELOPER
        replayFenceWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count()), std::memory_order_relaxed);
#endif
        if (!completed)
        {
            error = "native draw owner fence did not complete";
            return false;
        }
        batch.fenceValue = 0;
    }
    if (!batch.allocator && FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&batch.allocator))))
    {
        error = "could not create native draw owner allocator";
        return false;
    }
    if (!batch.commandList)
    {
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch.allocator.Get(), nullptr, IID_PPV_ARGS(&batch.commandList))) ||
            FAILED(batch.commandList->Close()))
        {
            error = "could not create native draw owner command list";
            return false;
        }
        tapCommandList(batch.commandList, batch.tap);
    }
    const auto createHeap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, std::size_t descriptors, ComPtr<ID3D12DescriptorHeap>& heap)
    {
        if (heap)
            return true;
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type           = type;
        desc.NumDescriptors = static_cast<UINT>(descriptors);
        desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))))
            return false;
        ++replayDescriptorHeapCreations;
        return true;
    };
    if (!batch.samplerHeap)
    {
        batch.samplers.clear();
        batch.samplers.entries.reserve(frameSamplerEntries);
    }
    if (!createHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFrameCommandDraws * kDrawViewRegion, batch.viewHeap) ||
        !createHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, frameSamplerEntries, batch.samplerHeap))
    {
        error = "could not create native frame owner descriptor heaps";
        return false;
    }
    if (batch.samplers.entries.size() + kNativeDrawReplayTextureSlots > frameSamplerEntries)
        batch.samplers.clear();
    batch.helpers.clear();
    batch.listState.Reset();
    if (FAILED(batch.allocator->Reset()) || FAILED(batch.commandList->Reset(batch.allocator.Get(), nullptr)))
    {
        error = "could not reset native frame command owner";
        return false;
    }
    if (vertexResidency)
        vertexResidency->BeginBatch(static_cast<std::uint32_t>(&batch - frameCommandBatches.data()));
    if (indexResidency)
        indexResidency->BeginBatch(static_cast<std::uint32_t>(&batch - frameCommandBatches.data()));
    ID3D12DescriptorHeap* heaps[] = { batch.viewHeap.Get(), batch.samplerHeap.Get() };
    batch.commandList->SetDescriptorHeaps(2, heaps);
    resetChunkConstants();
#if REREVVED_DEVELOPER
    beginGpuTime(batch);
#endif
    return true;
}

#if REREVVED_DEVELOPER
void NativeRendererD3D12::Impl::beginGpuTime(FrameCommandBatch& batch)
{
    batch.gpuTimeSlot = -1;
    if (!replayPipelineTiming.load(std::memory_order_relaxed) || gpuTimePending.size() + frameCommandOwners > kGpuTimeSlots)
        return;
    if (!gpuTimeHeap)
    {
        D3D12_QUERY_HEAP_DESC heapDesc{};
        heapDesc.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        heapDesc.Count = kGpuTimeSlots * 2;
        ComPtr<ID3D12QueryHeap> queries;
        ComPtr<ID3D12Resource>  readback;
        if (FAILED(queue->GetTimestampFrequency(&gpuTimeFrequency)) || !gpuTimeFrequency ||
            FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&queries))) ||
            FAILED(CreateD3D12Buffer(device.Get(), { UINT64(heapDesc.Count) * sizeof(UINT64), kNativeBufferCopyDest, NativeBufferMemory::Readback }, readback, batch.tap)))
            return;
        gpuTimeHeap     = std::move(queries);
        gpuTimeReadback = std::move(readback);
    }
    batch.gpuTimeSlot = static_cast<int>(gpuTimeNext);
    gpuTimeNext       = (gpuTimeNext + 1) % kGpuTimeSlots;
    batch.commandList->EndQuery(gpuTimeHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(batch.gpuTimeSlot) * 2);
}

void NativeRendererD3D12::Impl::endGpuTime(FrameCommandBatch& batch)
{
    if (batch.gpuTimeSlot < 0)
        return;
    const UINT first = UINT(batch.gpuTimeSlot) * 2;
    batch.commandList->EndQuery(gpuTimeHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
    batch.commandList->ResolveQueryData(gpuTimeHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, 2, gpuTimeReadback.Get(), UINT64(first) * sizeof(UINT64));
}

void NativeRendererD3D12::Impl::markGpuTimeFrame()
{
    if (gpuTimeLastFence && gpuTimeLastFence == replayFenceValue)
        gpuTimeFrameEnds.push_back(gpuTimeLastFence);
}

void NativeRendererD3D12::Impl::harvestGpuTimes()
{
    if (gpuTimePending.empty() && gpuTimeFrameEnds.empty())
        return;
    const auto completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
        return;
    while (!gpuTimePending.empty() && gpuTimePending.front().fenceValue <= completed)
    {
        const auto             slot = gpuTimePending.front().slot;
        const D3D12ReadbackMap mapped(gpuTimeReadback.Get(), { SIZE_T(slot) * 2 * sizeof(UINT64), (SIZE_T(slot) * 2 + 2) * sizeof(UINT64) });
        if (mapped)
        {
            const auto* ticks = reinterpret_cast<const UINT64*>(mapped.data()) + slot * 2;
            if (ticks[1] >= ticks[0])
            {
                const auto delta = ticks[1] - ticks[0];
                replayGpuNanoseconds.fetch_add(delta / gpuTimeFrequency * 1'000'000'000ull + delta % gpuTimeFrequency * 1'000'000'000ull / gpuTimeFrequency, std::memory_order_relaxed);
                replayGpuSubmissions.fetch_add(1, std::memory_order_relaxed);
            }
        }
        gpuTimePending.pop_front();
    }
    while (!gpuTimeFrameEnds.empty() && gpuTimeFrameEnds.front() <= completed)
    {
        replayGpuFrames.fetch_add(1, std::memory_order_relaxed);
        gpuTimeFrameEnds.pop_front();
    }
}
#endif

bool NativeRendererD3D12::Impl::frameBatchFull(const FrameCommandBatch& owner, std::size_t ownerSlots, std::size_t ownerCommands, std::size_t commands, bool descriptors)
{
    const bool samplers = descriptors && owner.samplers.entries.size() + kNativeDrawReplayTextureSlots > frameSamplerEntries;
    if (!(descriptors && ownerSlots == kFrameCommandDraws) && !samplers && commands <= NativeRenderBatchCommands - ownerCommands)
        return false;
    replayChunkSubmissions.fetch_add(1, std::memory_order_relaxed);
    if (samplers)
        replaySamplerTableFlushes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

ReplayDrawResources& NativeRendererD3D12::Impl::frameDrawSlot(FrameCommandBatch& owner, std::size_t ownerIndex, std::size_t slot)
{
    // Owners interleave, so the slots in use stay a dense prefix, and growth
    // within the reserved capacity keeps earlier slots in place.
    const auto index = slot * frameCommandOwners + ownerIndex;
    if (frameDrawSlots.size() <= index)
        frameDrawSlots.resize(index + 1);
    auto& draw = frameDrawSlots[index];
    bindings().BindFrameRegion(draw, owner.viewHeap.Get(), slot);
    return draw;
}

bool NativeRendererD3D12::Impl::submitFrameCommandBatch(FrameCommandBatch& batch, std::string& error)
{
    STREAM_STAGE(*this, StageSubmit);
#if REREVVED_DEVELOPER
    endGpuTime(batch);
#endif
    if (residencyCloseFault.exchange(0, std::memory_order_relaxed) || FAILED(batch.commandList->Close()))
    {
        error = "could not close native frame command owner";
        return false;
    }
    executeTappedList(queue.Get(), batch.commandList.Get(), batch.tap);
    replaySubmissionInFlight = true;
    replayFenceValue         = nextFenceValue++;
    ++replayQueueSubmissions;
    publishVersionTextures(replayFenceValue);
    const auto batchIndex = static_cast<std::uint32_t>(&batch - frameCommandBatches.data());
    const auto hr         = residencySignalFault.exchange(0, std::memory_order_relaxed) ? E_FAIL : signalTapped(queue.Get(), fence.Get(), replayFenceValue, batch.tap);
    if (FAILED(hr))
    {
        if (vertexResidency || indexResidency)
        {
            if (vertexResidency)
                vertexResidency->QuarantineBatch(batchIndex);
            if (indexResidency)
                indexResidency->QuarantineBatch(batchIndex);
            publishVertexResidency();
        }
        logDeviceRemoval("native frame signal", hr);
        error = "native frame queue signal failed";
        return false;
    }
#if REREVVED_DEVELOPER
    if (batch.gpuTimeSlot >= 0)
    {
        gpuTimePending.push_back({ UINT(batch.gpuTimeSlot), replayFenceValue });
        gpuTimeLastFence  = replayFenceValue;
        batch.gpuTimeSlot = -1;
    }
#endif
    if (vertexResidency)
        vertexResidency->SubmitBatch(batchIndex, replayFenceValue);
    if (indexResidency)
        indexResidency->SubmitBatch(batchIndex, replayFenceValue);
    batch.fenceValue = replayFenceValue;
    nextCommandOwner = (static_cast<std::size_t>(&batch - frameCommandBatches.data()) + 1) % frameCommandOwners;
    if (recordingGpuOutput)
        recordingGpuOutput->fenceValue = replayFenceValue;
    return true;
}

bool NativeRendererD3D12::Impl::completeFrameCommands(std::string& error)
{
    if (!replaySubmissionInFlight)
        return true;
#if REREVVED_DEVELOPER
    const auto waitStart = std::chrono::steady_clock::now();
#endif
    const bool completed = waitForFence(replayFenceValue);
#if REREVVED_DEVELOPER
    replayFenceWaitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count()), std::memory_order_relaxed);
#endif
    if (!completed)
    {
        error = "native frame command fences did not complete";
        return false;
    }
    replaySubmissionInFlight = false;
#if REREVVED_DEVELOPER
    harvestGpuTimes();
#endif
    const auto completedValue = fence->GetCompletedValue();
    for (auto& batch : frameCommandBatches)
    {
        if (batch.fenceValue && batch.fenceValue <= completedValue)
        {
            batch.fenceValue = 0;
            batch.helpers.clear();
        }
    }
    return true;
}

bool NativeRendererD3D12::Impl::ensureFrameGuestWordRootSignature(std::string& error)
{
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    if (frameGuestWordRootSignature)
        return true;
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType      = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2;
    range.Flags          = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
    D3D12_ROOT_PARAMETER1 parameters[2]{};
    parameters[0].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[0].DescriptorTable.NumDescriptorRanges = 1;
    parameters[0].DescriptorTable.pDescriptorRanges   = &range;
    parameters[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.Version                = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rootDesc.Desc_1_1.NumParameters = 2;
    rootDesc.Desc_1_1.pParameters   = parameters;
    ComPtr<ID3DBlob> serialized, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rootDesc, &serialized, &errors)) ||
        FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&frameGuestWordRootSignature))))
        return fail("could not create native guest-word resolve root signature");
    ++replayRootSignatureCreations;
    return true;
}

bool NativeRendererD3D12::Impl::ensureFrameGuestWordPipeline(std::uint32_t sampleCount, bool depth, const detail::NativeCommandListHook* listTap, std::string& error)
{
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    auto& pipeline = frameGuestWordPipelines[{ sampleCount, depth }];
    if (pipeline)
        return true;
    if (!ensureFrameGuestWordRootSignature(error))
        return false;
    auto&      shader = frameGuestWordShaders[(depth ? 2 : 0) + (sampleCount == 1 ? 1 : 0)];
    const auto source = std::string(depth ? "#define DEPTH\n" : "") + (sampleCount == 1 ? "#define SINGLE_SAMPLE\n" : "") + kFrameGuestWordShaderSource;
    if (!compileCachedReplayShader(kReplayCopyShaderSource, "copy_vs", "vs_5_1", replayCopyVertexShader) ||
        !compileCachedReplayShader(source.c_str(), "resolve_guest_words", "ps_5_1", shader))
        return fail("could not compile native guest-word resolve shader");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature                                   = frameGuestWordRootSignature.Get();
    desc.VS                                               = { replayCopyVertexShader->GetBufferPointer(), replayCopyVertexShader->GetBufferSize() };
    desc.PS                                               = { shader->GetBufferPointer(), shader->GetBufferSize() };
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask                                       = D3D12_DEFAULT_SAMPLE_MASK;
    desc.RasterizerState.FillMode                         = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode                         = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable                  = TRUE;
    desc.PrimitiveTopologyType                            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets                                 = 1;
    desc.RTVFormats[0]                                    = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc                                       = { 1, 0 };
    if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))))
        return fail("could not create native guest-word resolve pipeline");
    detail::ReportNativePipelineCreated(listTap, desc, detail::kNativeHelperPipeline);
    ++replayPipelineCreations;
    return true;
}

bool NativeRendererD3D12::Impl::resolveFrameTexture(const NativeRenderFrameResolve& resolve,
                                                    const NativeRenderFrameTexture& destination,
                                                    ReplayDrawResources&            resources,
                                                    FrameCommandBatch&              owner,
                                                    std::string&                    error)
{
    STREAM_STAGE(*this, StageResolves);
#if REREVVED_DEVELOPER
    bindTrack.valid = false;
#endif
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    auto* source = resolve.depth ? replayDepthTarget.Get() : replayColorTargets[resolve.colorTarget].Get();
    if (!source)
        return fail("native resolve requires an ordered source attachment");
    auto& commandList = owner.commandList;
    owner.listState.Reset();
    const auto sourceDescription = source->GetDesc();
    const auto sampleCount       = sourceDescription.SampleDesc.Count;
    const auto format            = NativeTextureFormatD3D12(destination.format);
    const bool guestWords        = resolve.guestWords != NativeGuestWordPacking::None;
    if (guestWords && !ensureFrameGuestWordPipeline(sampleCount, resolve.depth, owner.tap, error))
        return false;
    if (!guestWords && !getReplayHelperPipelines(sampleCount, format, owner.tap, error))
        return false;
    auto&      shader     = sampleCount == 1 ? frameResolveSingleShader : frameResolveShader;
    const auto sourceText = (sampleCount == 1 ? std::string("#define SINGLE_SAMPLE\n") : std::string{}) + kFrameResolveShaderSource;
    if (!guestWords && !compileCachedReplayShader(sourceText.c_str(), "resolve_frame", "ps_5_1", shader))
        return fail("could not compile native frame resolve shader");
    auto& pipeline      = guestWords ? frameGuestWordPipelines[{ sampleCount, resolve.depth }] : frameResolvePipelines[{ sampleCount, format }];
    auto* rootSignature = guestWords ? frameGuestWordRootSignature.Get() : replayCopyRootSignature.Get();
    if (!pipeline)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature                                   = replayCopyRootSignature.Get();
        desc.VS                                               = { replayCopyVertexShader->GetBufferPointer(), replayCopyVertexShader->GetBufferSize() };
        desc.PS                                               = { shader->GetBufferPointer(), shader->GetBufferSize() };
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask                                       = D3D12_DEFAULT_SAMPLE_MASK;
        desc.RasterizerState.FillMode                         = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode                         = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable                  = TRUE;
        desc.PrimitiveTopologyType                            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets                                 = 1;
        desc.RTVFormats[0]                                    = format;
        desc.SampleDesc                                       = { 1, 0 };
        if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))))
            return fail("could not create native frame resolve pipeline");
        detail::ReportNativePipelineCreated(owner.tap, desc, detail::kNativeHelperPipeline);
        ++replayPipelineCreations;
    }
    auto&      target    = frameTextures[destination.id];
    const bool newTarget = !target;
    bool       reused    = false;
    if (newTarget)
    {
        NativeTextureDesc desc;
        desc.width                = destination.width;
        desc.height               = destination.height;
        desc.format               = NativeTextureFormatOf(destination.format);
        desc.usage                = kNativeTextureColorTarget;
        desc.initialUse           = NativeTextureInitialUse::ColorTarget;
        const bool castable       = guestWords && castingDevice;
        desc.castable             = castable;
        std::uint64_t pooledBytes = 0;
        if ((target = takeResolvePooled(desc, pooledBytes)))
            reused = true;
        else
        {
            const auto request = MakeD3D12TextureRequest(desc);
            if (FAILED(CreateD3D12Texture(device.Get(), castingDevice.Get(), request, target, owner.tap)))
                return fail("could not create native frame resolve texture");
            if (castable)
            {
                NativeD3D12CopyRecorder(commandList.Get()).TransitionTexture({ target.Get() }, NativeTextureUse::Common, NativeTextureUse::ColorTarget);
            }
        }
        auto retained                      = std::make_shared<NativeFrameResourceOwner>();
        retained->resource                 = target;
        retained->resourceStorageBytes     = reused ? pooledBytes : resourceStorageBytes(device.Get(), target.Get());
        retained->castable                 = castable;
        retained->serial                   = ++textureResourceSerial;
        retained->returns                  = resolveReturns;
        frameTextureOwners[destination.id] = std::move(retained);
    }

    struct Constants
    {
        std::uint32_t sampleA, sampleB;
        float         scale;
        std::uint32_t swap;
        std::int32_t  offsetX, offsetY;
        std::uint32_t roundUnorm8, fixed16;
    };

    struct GuestWordConstants
    {
        std::uint32_t sampleA, sampleB, packing, padding;
        std::int32_t  offsetX, offsetY;
    };

    const std::int32_t offsetX = static_cast<std::int32_t>(resolve.sourceX) - static_cast<std::int32_t>(resolve.destinationX);
    const std::int32_t offsetY = static_cast<std::int32_t>(resolve.sourceY);
    // The only scaled conversion (render frame validation): k_16_16 codes to
    // float16 halves, which the shader computes as the SDK does.
    const bool               fixed16 = sourceDescription.Format == DXGI_FORMAT_R16G16_SNORM && format == DXGI_FORMAT_R16G16_FLOAT && resolve.valueScale == 32.0F;
    const Constants          constants{ resolve.samples[0], resolve.samples[1], resolve.valueScale, resolve.swapRedBlue ? 1U : 0U, offsetX, offsetY, sourceDescription.Format == DXGI_FORMAT_R8G8B8A8_UNORM && format == DXGI_FORMAT_R8G8B8A8_UNORM && resolve.valueScale == 1.0F ? 1U : 0U, fixed16 ? 1U : 0U };
    const GuestWordConstants guestConstants{ resolve.samples[0], resolve.samples[1], static_cast<std::uint32_t>(resolve.guestWords), 0, offsetX, offsetY };
    constexpr std::size_t    constantBytes = 256;
    const auto               limit         = frameUploadArena ? frameUploadArena.bytes() : 0;
    if (!frameUploadMapped || frameUploadCursor > limit || constantBytes > limit - frameUploadCursor)
        return fail("native resolve constants exceed frame upload storage");
    auto* mapped = frameUploadMapped + frameUploadCursor;
    std::memset(mapped, 0, constantBytes);
    if (guestWords)
        std::memcpy(mapped, &guestConstants, sizeof(guestConstants));
    else
        std::memcpy(mapped, &constants, sizeof(constants));
    const auto constantAddress = frameUploadArena.buffer().gpu + frameUploadCursor;
    frameUploadCursor += constantBytes;
    resources.pipeline = pipeline;
    commandList->SetPipelineState(resources.pipeline.Get());
    const auto              sourceUse = resolve.depth ? NativeTextureUse::DepthWrite : NativeTextureUse::ColorTarget;
    NativeD3D12CopyRecorder copies(commandList.Get());
    const auto              transition = [&](ID3D12Resource* resource, NativeTextureUse before, NativeTextureUse after)
    {
        copies.TransitionTexture({ resource }, before, after);
    };
    transition(source, sourceUse, NativeTextureUse::PixelShaderRead);
    if (!newTarget || reused)
        transition(target.Get(), NativeTextureUse::ShaderRead, NativeTextureUse::ColorTarget);
    if (!ensureReplayDescriptorHeaps(resources))
        return fail("could not create native resolve descriptors");
    const auto                      srvHandle = resources.viewCpu;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format                  = resolve.depth ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : sourceDescription.Format;
    srv.ViewDimension           = sampleCount == 1 ? D3D12_SRV_DIMENSION_TEXTURE2D : D3D12_SRV_DIMENSION_TEXTURE2DMS;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (sampleCount == 1)
        srv.Texture2D.MipLevels = 1;
    const auto descriptors = bindings(atomicBindingCounters(), owner.tap);
    descriptors.ObserveHelperView(resources, srvHandle, source, &srv);
    device->CreateShaderResourceView(source, &srv, srvHandle);
    if (guestWords)
    {
        auto stencilHandle = srvHandle;
        stencilHandle.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto stencil   = srv;
        stencil.Format = resolve.depth ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R32_UINT;
        if (resolve.depth && sampleCount == 1)
            stencil.Texture2D.PlaneSlice = 1;
        descriptors.ObserveHelperView(resources, stencilHandle, resolve.depth ? source : nullptr, &stencil);
        device->CreateShaderResourceView(resolve.depth ? source : nullptr, &stencil, stencilHandle);
    }
    const auto rtvHandle = replayRtvHeap->GetCPUDescriptorHandleForHeapStart();
    replayRtvCache.Invalidate(0);
    device->CreateRenderTargetView(target.Get(), nullptr, rtvHandle);
    if (reused && (resolve.destinationX != 0 || resolve.width < destination.width || resolve.height < destination.height))
    {
        constexpr float zero[4]{};
        commandList->ClearRenderTargetView(rtvHandle, zero, 0, nullptr);
    }
    bindDrawHeaps(commandList.Get(), resources);
    commandList->SetGraphicsRootSignature(rootSignature);
    commandList->SetGraphicsRootDescriptorTable(0, resources.viewGpu);
    commandList->SetGraphicsRootConstantBufferView(1, constantAddress);
    commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{ float(resolve.destinationX), 0, float(resolve.width), float(resolve.height), 0, 1 };
    const D3D12_RECT     scissor{ LONG(resolve.destinationX), 0, LONG(resolve.destinationX + resolve.width), LONG(resolve.height) };
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
    transition(target.Get(), NativeTextureUse::ColorTarget, NativeTextureUse::ShaderRead);
    transition(source, NativeTextureUse::PixelShaderRead, sourceUse);

    return true;
}

bool NativeRendererD3D12::Impl::copyFrameColorBits(std::uint32_t sourcePass, bool restore, FrameCommandBatch& owner, std::string& error)
{
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    auto* color = replayColorTargets[0].Get();
    if (!color)
        return fail("native color alias requires an ordered attachment");
    auto& commandList = owner.commandList;
    owner.listState.Reset();
    const auto desc = color->GetDesc();
    if (desc.SampleDesc.Count != 1 ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_R16G16_SNORM))
        return fail("native color alias requires a single-sample 32-bit color format");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64                             bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    auto& buffer = frameColorSnapshots[sourcePass];
    if (restore)
    {
        if (!buffer || buffer->GetDesc().Width < bytes)
            return fail("native color alias has no complete saved bytes");
    }
    else
    {
        if (buffer || FAILED(CreateD3D12Buffer(device.Get(), { bytes, kNativeBufferCopySource | kNativeBufferCopyDest, NativeBufferMemory::DeviceLocal }, buffer, owner.tap)))
            return fail("could not allocate native color alias bytes");
    }
    NativeD3D12CopyRecorder copies(commandList.Get());
    const auto              copyUse = restore ? NativeTextureUse::CopyDestination : NativeTextureUse::CopySource;
    copies.TransitionTexture({ color }, NativeTextureUse::ColorTarget, copyUse);
    NativeBufferTextureCopy copy;
    copy.texture = { color };
    copy.buffer  = { buffer.Get() };
    copy.layout  = NativeCopyLayoutOf(footprint, NativeResourceFormatFromD3D12(desc.Format));
    if (restore)
        copies.CopyBufferToTexture(copy);
    else
        copies.CopyTextureToBuffer(copy);
    copies.TransitionTexture({ color }, copyUse, NativeTextureUse::ColorTarget);
    if (!restore)
        copies.TransitionBuffer({ buffer.Get() }, NativeBufferUse::CopyDestination, NativeBufferUse::CopySource);

    return true;
}

bool NativeRendererD3D12::Impl::clearRenderFramePass(const NativeRenderFramePass& pass,
                                                     FrameCommandBatch&           owner,
                                                     std::string&                 error)
{
    STREAM_STAGE(*this, StageClears);
#if REREVVED_DEVELOPER
    bindTrack.valid = false;
#endif
    const auto fail = [&](const char* message)
    {
        error = message;
        return false;
    };
    auto& commandList = owner.commandList;
    owner.listState.Reset();
    if (!ensureReplayDescriptorHeaps(replayDrawSlots[0]))
        return fail("could not prepare native clear descriptor heaps");
    const auto        target = GetNativeRenderFrameTarget(pass);
    NativeTextureDesc desc;
    desc.width              = target.width;
    desc.height             = target.height;
    desc.sampleCount        = target.sampleCount;
    desc.usage              = kNativeTextureColorTarget;
    desc.initialUse         = NativeTextureInitialUse::ColorTarget;
    const auto ensureTarget = [&](ComPtr<ID3D12Resource>& resource, bool preserve)
    {
        if (resource)
        {
            const auto previous = resource->GetDesc();
            if (previous.Width == desc.width && previous.Height == desc.height &&
                previous.Format == NativeResourceFormatD3D12(desc.format) && previous.SampleDesc.Count == desc.sampleCount)
                return true;
            if (preserve)
                return false;
            replayRtvCache.Reset();
            returnPooled(attachmentPool, resource);
        }
        if ((resource = takePooled(attachmentPool, desc, nullptr, true)))
            return true;
        const auto request = MakeD3D12TextureRequest(desc);
        noteAttachmentStorage();
        const auto started = DevNow();
        const bool created = SUCCEEDED(CreateD3D12Texture(device.Get(), castingDevice.Get(), request, resource, nullptr));
        countAttachmentCreate(started);
        if (created)
            ReportD3D12TextureCreated(owner.tap, request);
        return created;
    };
    const bool preserve = pass.preservePreviousAttachments || pass.resumeAttachments;
    if (frameAttachmentCaching && !preserve)
        activateFrameColorAttachments(frameKey(replayColorKey(target)));
    for (std::uint32_t slot = 0; slot < replayColorTargets.size(); ++slot)
    {
        desc.format = NativeTextureFormatOf(NativeRenderFrameSlotFormat(target, slot));
        if (!ensureTarget(replayColorTargets[slot], preserve))
            return fail("could not prepare native clear color target");
    }
    if (!preserve)
    {
        if (frameAttachmentCaching)
            activateFrameDepthAttachment(frameKey({ target.width, target.height, target.sampleCount, DXGI_FORMAT_R24G8_TYPELESS }));
        replayDepthInitialized = false;
    }
    const bool                  needsDepth      = std::any_of(pass.clears.begin(), pass.clears.end(), [](const auto& clear)
                                                              {
                                            return clear.depth || clear.stencil;
                                                              });
    const bool                  initializeDepth = needsDepth && !replayDepthInitialized;
    D3D12_CPU_DESCRIPTOR_HANDLE depthDsv{};
    if (needsDepth)
    {
        desc.format     = NativeTextureFormat::Depth24Stencil8;
        desc.usage      = kNativeTextureDepthTarget;
        desc.initialUse = NativeTextureInitialUse::DepthTarget;
        if (frameAttachmentCaching && !replayDepthInitialized)
            activateFrameDepthAttachment(frameKey({ target.width, target.height, target.sampleCount, NativeResourceFormatD3D12(desc.format) }));
        if (!ensureTarget(replayDepthTarget, replayDepthInitialized))
            return fail("could not prepare native clear depth target");
        if (!replayDsvHeap)
        {
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            heapDesc.NumDescriptors = 1;
            if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&replayDsvHeap))))
                return fail("could not create native clear depth descriptor");
        }
        depthDsv = replayDsvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv.ViewDimension = target.sampleCount == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
        device->CreateDepthStencilView(replayDepthTarget.Get(), &dsv, depthDsv);
        replayDsvResource = replayDepthTarget.Get();
    }
    const auto                                 stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 4> rtvs;
    for (std::size_t index = 0; index < rtvs.size(); ++index)
    {
        rtvs[index] = replayRtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtvs[index].ptr += index * stride;
        writeColorRtv(static_cast<std::uint32_t>(index), replayColorTargets[index].Get(), rtvs[index]);
        if (!preserve)
        {
            constexpr float zero[4]{};
            commandList->ClearRenderTargetView(rtvs[index], zero, 0, nullptr);
        }
    }
    if (initializeDepth)
        commandList->ClearDepthStencilView(depthDsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0F, 0, 0, nullptr);
    for (const auto& clear : pass.clears)
    {
        const D3D12_RECT rectangle{ clear.rectangle.left, clear.rectangle.top, clear.rectangle.right, clear.rectangle.bottom };
        if (clear.color)
            for (std::size_t index = 0; index < rtvs.size(); ++index)
                if (clear.colorTargets & (1U << index))
                    commandList->ClearRenderTargetView(rtvs[index], clear.colorValue.data(), 1, &rectangle);
        if (clear.depth || clear.stencil)
        {
            const auto flags = static_cast<D3D12_CLEAR_FLAGS>((clear.depth ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                              (clear.stencil ? D3D12_CLEAR_FLAG_STENCIL : 0));
            commandList->ClearDepthStencilView(depthDsv, flags, clear.depthValue, clear.stencilValue, 1, &rectangle);
        }
    }

    replayDepthInitialized |= needsDepth;
    return true;
}

void NativeRendererD3D12::Impl::cancelRecordingCpuReservation()
{
    const auto clear = [&](auto& context)
    {
        for (auto& [key, texture] : context.frameCpuTextures)
        {
            texture.reservedRecordingVersion.reset();
            texture.reservationConflict = false;
        }
        for (auto& texture : context.frameRetiredCpuTextures)
        {
            texture.reservedRecordingVersion.reset();
            texture.reservationConflict = false;
        }
    };
    clear(*this);
    for (auto& context : frameContexts)
        clear(context);
}

void NativeRendererD3D12::Impl::reserveRecordingCpuTextures(const NativeRenderFrame& frame)
{
    if (recordingFrameLease != &frame)
        cancelRecordingCpuReservation();
}

bool NativeRendererD3D12::Impl::prepareFrameCpuTextures(const NativeRenderFrame& frame, std::string& error, bool keepUnused, bool preserveRecorded)
{
    STREAM_STAGE(*this, StageCpuTextures);
    cancelRecordingCpuReservation();
    discardVersionTextures();
    sweepVersionTextures();
    std::map<FrameCpuTextureKey, FrameCpuTexture> current;
    if (keepUnused)
        for (const auto& [key, texture] : frameCpuTextures)
            current.try_emplace(key);
    std::map<FrameCpuTextureKey, std::pair<std::span<const std::uint8_t>, bool>> sampled;
    for (const auto& pass : frame.passes)
    {
        for (std::size_t drawIndex = 0; drawIndex < pass.DrawCount(); ++drawIndex)
        {
            const auto& draw      = pass.Draw(drawIndex);
            const auto* admission = pass.admittedDraws.empty() ? nullptr : pass.admittedDraws[drawIndex].get();
            for (std::uint32_t slot = 0; slot < static_cast<std::uint32_t>(std::popcount(draw.textureMask)); ++slot)
                if (!draw.textures[slot].frameTextureId)
                {
                    const auto& source  = draw.textures[slot];
                    const auto* binding = admission ? &admission->TextureBindings()[slot] : nullptr;
                    if (versionTextureStore && storedVersion(source, binding))
                        continue;
                    const auto key   = frameCpuTextureKey(source, binding);
                    auto&      entry = current.try_emplace(key).first->second;
                    sampled.try_emplace(key, source.payloadBytes(), bool(source.sharedBytes));
                    const auto version   = binding ? binding->textureVersion : nullptr;
                    const bool canonical = version && version->MatchesOwner(version) && version->Layout() == binding->ResourceLayout() &&
                                           source.textureVersion.get() == version.get() && !source.textureVersion.owner_before(version) && !version.owner_before(source.textureVersion);
                    if (!canonical || (entry.reservedRecordingVersion &&
                                       (entry.reservedRecordingVersion.get() != version.get() || entry.reservedRecordingVersion.owner_before(version) || version.owner_before(entry.reservedRecordingVersion))))
                    {
                        entry.reservationConflict = true;
                        entry.reservedRecordingVersion.reset();
                    }
                    else if (!entry.reservationConflict)
                        entry.reservedRecordingVersion = version;
                }
        }
    }
    std::map<FrameCpuTextureLayout, std::shared_ptr<const ReplayTexturePreparation>> preparations;
    std::set<FrameCpuTextureLayout>                                                  counted;
    std::uint64_t                                                                    footprintBytes = 0, preparationBytes = 0;
    for (auto& [key, texture] : current)
    {
        const auto [entry, inserted] = preparations.try_emplace(key.first);
        if (inserted)
        {
            const auto prior = frameCpuTextures.lower_bound({ key.first, 0 });
            if (prior != frameCpuTextures.end() && prior->first.first == key.first && prior->second.preparation)
                entry->second = prior->second.preparation;
            else
            {
                NativeDrawReplayTexture description;
                std::tie(description.width, description.height, description.mipLevels, description.format, description.dimension) = key.first;
                entry->second                                                                                                     = prepareReplayTexture(device.Get(), description);
                replayTexturePreparationCreations.fetch_add(1, std::memory_order_relaxed);
            }
        }
        texture.preparation = entry->second;
        const auto bytes    = texture.preparation->totalBytes;
        if (bytes > 128ULL * 1024ULL * 1024ULL)
        {
            if (keepUnused)
                return prepareFrameCpuTextures(frame, error, false, preserveRecorded);
            error = "frame CPU texture exceeds the 128 MiB limit";
            return false;
        }
        if (!sampled.contains(key))
            continue;
        if (counted.insert(key.first).second)
            preparationBytes += texture.preparation->StorageBytes();
        if (preparationBytes > kMaxReplayTextureFootprintBytes - footprintBytes ||
            bytes > kMaxReplayTextureFootprintBytes - footprintBytes - preparationBytes)
        {
            error = "frame CPU texture uploads exceed the footprint bound";
            return false;
        }
        footprintBytes += bytes;
    }

    const auto holds = [&](const FrameCpuTexture& texture, const FrameCpuTextureKey& key)
    {
        const auto found = sampled.find(key);
        return texture.resource && found != sampled.end() && retainsPayload(texture, found->second.first);
    };
    const auto retireCpuTexture = [&](FrameCpuTexture&& texture)
    {
        if (holdPooled(texturePool, texture.resource, texture.resourceStorageBytes))
            texture.resourceStorageBytes = 0;
        frameRetiredCpuTextures.push_back(std::move(texture));
    };
    const auto adopt = [&](FrameCpuTexture& texture, FrameCpuTexture&& source)
    {
        auto       candidate             = std::move(texture.reservedRecordingVersion);
        const auto conflict              = texture.reservationConflict;
        const auto priorKey              = texture.priorKey;
        texture                          = std::move(source);
        texture.reservedRecordingVersion = std::move(candidate);
        texture.reservationConflict      = conflict;
        texture.priorKey                 = priorKey;
    };
    for (auto& [key, texture] : current)
        if (const auto found = frameCpuTextures.find(key); found != frameCpuTextures.end())
        {
            texture.priorKey = true;
            if (holds(found->second, key))
                adopt(texture, std::move(found->second));
            else if (replaySubmissionInFlight && found->second.recorded && !(preserveRecorded && found->second.recordedShared))
                retireCpuTexture(std::move(found->second));
            else if (!(replaySubmissionInFlight && found->second.recorded) && sampled.contains(key))
                continue;
            else
                adopt(texture, std::move(found->second));
            frameCpuTextures.erase(found);
        }
    std::vector<FrameCpuTextureKey> adopted;
    for (auto& [key, texture] : current)
    {
        if (texture.resource || !sampled.contains(key))
            continue;
        const auto search = [&](auto& entries, bool kept) -> bool
        {
            for (auto other = entries.lower_bound({ key.first, 0 }); other != entries.end() && other->first.first == key.first; ++other)
                if (other->first != key && (!kept || !sampled.contains(other->first)) &&
                    other->second.resource && retainsPayload(other->second, sampled.at(key).first))
                {
                    // The donor's ownership flags describe another payload
                    // owner; recording rechecks these bytes for this one.
                    adopt(texture, std::move(other->second));
                    texture.recorded = texture.recordedShared = false;
                    if (kept)
                        adopted.push_back(other->first);
                    else
                        entries.erase(other);
                    return true;
                }
            return false;
        };
        if (search(frameCpuTextures, false) || search(current, true))
            replayTextureContentReuses.fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& key : adopted)
        current.erase(key);
    std::multimap<FrameCpuTextureLayout, FrameCpuTexture> reusable;
    for (auto& [key, texture] : frameCpuTextures)
        if (replaySubmissionInFlight && texture.recorded)
            retireCpuTexture(std::move(texture));
        else
            reusable.emplace(key.first, std::move(texture));
    for (auto& [key, texture] : current)
    {
        const auto found = reusable.find(key.first);
        if (!texture.resource && found != reusable.end())
        {
            auto       candidate             = std::move(texture.reservedRecordingVersion);
            const auto conflict              = texture.reservationConflict;
            const auto priorKey              = texture.priorKey;
            texture                          = std::move(found->second);
            texture.reservedRecordingVersion = std::move(candidate);
            texture.reservationConflict      = conflict;
            texture.priorKey                 = priorKey;
            reusable.erase(found);
            texture.recorded = false;
        }
        texture.recorded &= preserveRecorded && texture.recordedShared;
    }
    for (auto& [layout, texture] : reusable)
        if (keepUnused && texture.resource && texture.resourceSerial)
            current.try_emplace({ layout, static_cast<std::uintptr_t>(texture.resourceSerial << 1 | 1) }, std::move(texture));
        else if (replaySubmissionInFlight)
            retireCpuTexture(std::move(texture));
        else
            returnPooled(texturePool, texture.resource, texture.resourceStorageBytes);
    frameCpuTextures            = std::move(current);
    std::uint64_t payloadBytes  = 0;
    std::uint64_t ownedBytes    = 0;
    const auto    countPayloads = [&](const auto& context)
    {
        for (const auto& [key, texture] : context.frameCpuTextures)
        {
            payloadBytes += texture.RetainedPayloadBytes();
            ownedBytes += texture.RetainedOwnedBytes();
        }
        for (const auto& texture : context.frameRetiredCpuTextures)
        {
            payloadBytes += texture.RetainedPayloadBytes();
            ownedBytes += texture.RetainedOwnedBytes();
        }
    };
    countPayloads(*this);
    for (const auto& context : frameContexts)
        countPayloads(context);
    frameCpuTexturePayloadBytes.store(payloadBytes, std::memory_order_relaxed);
    frameCpuTextureOwnedBytes.store(ownedBytes, std::memory_order_relaxed);
    return true;
}

bool NativeRendererD3D12::Impl::prepareFrameAttachmentCache(const NativeRenderFrame& frame, std::string& error, bool keepUnused)
{
    STREAM_STAGE(*this, StageAttachments);
    frameAttachmentCaching = false;
    const auto completed   = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
    {
        error = "native attachment reuse requires a completed preceding frame";
        return false;
    }
    frameAttachmentByteBound.store(0, std::memory_order_relaxed);
    std::vector<ReplayAttachmentKey> colors, depths;
    const auto                       add = [](auto& keys, ReplayAttachmentKey key)
    {
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    };
    if (keepUnused)
    {
        for (const auto& entry : frameColorAttachmentCache)
            add(colors, entry.key);
        if (replayColorTargets[0])
            add(colors, currentColorKey());
    }
    for (const auto& pass : frame.passes)
    {
        auto key      = replayColorKey(GetNativeRenderFrameTarget(pass));
        key.presented = frame.identityAttachments && pass.presented;
        add(colors, key);
    }
    if (!frame.retainOnly)
        add(colors, { 1280, 720, 1, NativeTargetFormatD3D12(NativeDrawReplayTargetFormat::Rgba8) });
    for (auto key : colors)
    {
        key.format       = DXGI_FORMAT_R24G8_TYPELESS;
        key.extraFormats = {};
        add(depths, key);
    }
    std::uint64_t bytes       = attachmentSeamBytes.load(std::memory_order_relaxed);
    const bool    outputSlots = frame.returnGpuOutput || std::any_of(frameGpuOutputs.begin(), frameGpuOutputs.end(), [](const auto& slot)
                                                                     {
                                                                      return bool(slot.resource);
                                                                     });
    if (outputSlots)
    {
        NativeTextureDesc desc;
        desc.width            = 1280;
        desc.height           = 720;
        desc.format           = NativeTextureFormat::Rgb10a2;
        desc.usage            = kNativeTextureColorTarget;
        const auto allocation = D3D12TextureAllocationBytes(device.Get(), MakeD3D12TextureRequest(desc));
        if (!allocation)
        {
            error = "native output slot allocation size is unavailable";
            return false;
        }
        bytes += allocation * frameGpuOutputs.size();
    }
    const auto account = [&](const ReplayAttachmentKey& key, bool depth)
    {
        NativeTextureDesc desc;
        desc.width       = key.width;
        desc.height      = key.height;
        desc.sampleCount = key.samples;
        desc.usage       = depth ? kNativeTextureDepthTarget : kNativeTextureColorTarget;
        for (std::size_t slot = 0; slot < (depth ? 1U : 4U); ++slot)
        {
            desc.format           = NativeResourceFormatFromD3D12(slot && key.extraFormats[slot - 1] != DXGI_FORMAT_UNKNOWN ? key.extraFormats[slot - 1] : key.format);
            const auto allocation = D3D12TextureAllocationBytes(device.Get(), MakeD3D12TextureRequest(desc));
            if (!allocation)
                return false;
            bytes += allocation;
        }
        return true;
    };
    const bool bounded = colors.size() * 4 + depths.size() + (outputSlots ? frameGpuOutputs.size() : 0) <= NativeRenderBatchCommands &&
                         std::all_of(colors.begin(), colors.end(), [&](const auto& key)
                                     {
                                         return account(key, false);
                                     }) &&
                         std::all_of(depths.begin(), depths.end(), [&](const auto& key)
                                     {
                                         return account(key, true);
                                     });
    if (!bounded)
    {
        if (replaySubmissionInFlight && !completeFrameCommands(error))
            return false;
        if (keepUnused)
            return prepareFrameAttachmentCache(frame, error);
        frameColorAttachmentCache.clear();
        frameDepthAttachmentCache.clear();
        return true;
    }
    std::vector<ReplayColorAttachments> nextColors;
    for (const auto& key : colors)
    {
        const auto found = std::find_if(frameColorAttachmentCache.begin(), frameColorAttachmentCache.end(), [&](const auto& entry)
                                        {
                                            return entry.key == key;
                                        });
        nextColors.push_back(found == frameColorAttachmentCache.end() ? ReplayColorAttachments{ key, {} } : std::move(*found));
    }
    for (auto& entry : frameColorAttachmentCache)
        for (auto& resource : entry.resources)
            returnPooled(attachmentPool, resource);
    frameColorAttachmentCache = std::move(nextColors);
    std::vector<ReplayDepthAttachment> nextDepths;
    for (const auto& key : depths)
    {
        const auto found = std::find_if(frameDepthAttachmentCache.begin(), frameDepthAttachmentCache.end(), [&](const auto& entry)
                                        {
                                            return entry.key == key;
                                        });
        nextDepths.push_back(found == frameDepthAttachmentCache.end() ? ReplayDepthAttachment{ key, {} } : std::move(*found));
    }
    for (auto& entry : frameDepthAttachmentCache)
        returnPooled(attachmentPool, entry.resource);
    frameDepthAttachmentCache = std::move(nextDepths);
    if (replayColorTargets[0] && std::find(colors.begin(), colors.end(), currentColorKey()) == colors.end())
    {
        replayRtvCache.Reset();
        for (auto& resource : replayColorTargets)
            returnPooled(attachmentPool, resource);
    }
    if (replayDepthTarget && std::find(depths.begin(), depths.end(), currentDepthKey()) == depths.end())
    {
        returnPooled(attachmentPool, replayDepthTarget);
        replayDepthInitialized = false;
    }
    frameAttachmentByteBound.store(bytes, std::memory_order_relaxed);
    frameAttachmentCaching = true;
    return true;
}

void NativeRendererD3D12::Impl::activateFrameColorAttachments(const ReplayAttachmentKey& key)
{
    if (replayColorTargets[0] && currentColorKey() == key)
        return;
    replayRtvCache.Reset();
    if (replayColorTargets[0])
    {
        const auto current = currentColorKey();
        const auto found   = std::find_if(frameColorAttachmentCache.begin(), frameColorAttachmentCache.end(), [&](const auto& entry)
                                          {
                                            return entry.key == current;
                                          });
        if (found != frameColorAttachmentCache.end())
            found->resources = std::move(replayColorTargets);
    }
    for (auto& resource : replayColorTargets)
        returnPooled(attachmentPool, resource);
    const auto found = std::find_if(frameColorAttachmentCache.begin(), frameColorAttachmentCache.end(), [&](const auto& entry)
                                    {
                                        return entry.key == key;
                                    });
    if (found != frameColorAttachmentCache.end())
    {
        for (const auto& resource : found->resources)
            if (resource)
                ++frameAttachmentReuses;
        replayColorTargets = std::move(found->resources);
    }
    activeColorPresented = key.presented;
}

void NativeRendererD3D12::Impl::activateFrameDepthAttachment(const ReplayAttachmentKey& key, bool restoreInitialized)
{
    if (replayDepthTarget && currentDepthKey() == key)
        return;
    if (replayDepthTarget)
    {
        const auto current = currentDepthKey();
        const auto found   = std::find_if(frameDepthAttachmentCache.begin(), frameDepthAttachmentCache.end(), [&](const auto& entry)
                                          {
                                            return entry.key == current;
                                          });
        if (found != frameDepthAttachmentCache.end())
        {
            found->resource    = std::move(replayDepthTarget);
            found->initialized = replayDepthInitialized;
        }
    }
    returnPooled(attachmentPool, replayDepthTarget);
    const auto found = std::find_if(frameDepthAttachmentCache.begin(), frameDepthAttachmentCache.end(), [&](const auto& entry)
                                    {
                                        return entry.key == key;
                                    });
    if (found != frameDepthAttachmentCache.end())
    {
        if (found->resource)
            ++frameAttachmentReuses;
        replayDepthTarget = std::move(found->resource);
        if (restoreInitialized)
            replayDepthInitialized = replayDepthTarget && found->initialized;
    }
    else if (restoreInitialized)
        replayDepthInitialized = false;
    activeDepthPresented = key.presented;
}

bool NativeRendererD3D12::Impl::recordRawReadback(std::uint64_t textureId, FrameCommandBatch& owner, std::string& error)
{
    STREAM_STAGE(*this, StageReadbacks);
    const auto texture = frameTextures.find(textureId);
    if (texture == frameTextures.end())
    {
        error = "native resolve readback has no destination";
        return false;
    }
    auto       readback = std::make_shared<D3D12RawReadback>();
    const auto desc     = texture->second->GetDesc();
    device->GetCopyableFootprints(&desc, 0, 1, 0, &readback->footprint, nullptr, nullptr, &readback->bytes);
    readback->buffer = takePooledReadback(readback->bytes);
    if (!readback->buffer)
        noteAttachmentStorage();
    if (!readback->buffer && !createReadbackBuffer(readback->bytes, readback->buffer, owner.tap))
    {
        error = "raw_readback_allocation_failed";
        return false;
    }
    if (readbackPooling)
        readback->returns = readbackReturns;
    owner.listState.Reset();
    NativeD3D12CopyRecorder copies(owner.commandList.Get());
    const NativeTextureRef  resolved{ texture->second.Get() };
    copies.TransitionTexture(resolved, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    copies.CopyTextureToBuffer({ resolved, { readback->buffer.Get() }, NativeCopyLayoutOf(readback->footprint, NativeResourceFormatFromD3D12(desc.Format)) });
    copies.TransitionTexture(resolved, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    // A pooled readback is kept as the handle itself, so whichever of the frame and the holders lets go last returns it.
    if (readbackPooling)
        frameRetiredReadbacks.push_back(readback);
    else
        frameRetiredUploads.push_back(readback->buffer);
    recordingRawReadbacks.emplace_back(textureId, readback);
    std::lock_guard lock(rawReadbackMutex);
    std::erase_if(liveRawReadbacks, [](const auto& entry)
                  {
                      return entry.expired();
                  });
    liveRawReadbacks.push_back(readback);
    return true;
}

bool NativeRendererD3D12::Impl::prepareFrameUploads(const NativeRenderFrame& frame, std::string& error, bool terminal, std::size_t firstPass)
{
    STREAM_STAGE(*this, StageUploads);
    ++frameUploadEpoch;
    constexpr std::size_t maxBytes = 512U * 1024U * 1024U;
    std::size_t           bytes    = 0;
    const auto            account  = [&](std::size_t size)
    {
        const auto aligned = (size + 255U) & ~std::size_t(255U);
        if (aligned > maxBytes - bytes)
            return false;
        bytes += aligned;
        return true;
    };
    for (const auto& pass : std::span(frame.passes).subspan(firstPass))
    {
        for (std::size_t drawIndex = 0; drawIndex < pass.DrawCount(); ++drawIndex)
        {
            const auto& draw = pass.Draw(drawIndex);
            if (!account(draw.vertexConstants.size()) || !account(draw.pixelConstants.size()) ||
                !account(draw.sharedConstants.size()) || !account(draw.vertexBytes().size()) ||
                !account(draw.indexSpan().size() * sizeof(std::uint32_t)))
            {
                error = "native frame uploads exceed the owned byte bound";
                return false;
            }
        }
        std::size_t conversions = 0;
        for (const auto& resolve : pass.resolves)
            for (const auto& surface : frame.surfaces)
                conversions += surface.depthKey && surface.textureId == resolve.textureId;
        if (!account((pass.resolves.size() + conversions) * 256))
        {
            error = "native frame resolve uploads exceed the owned byte bound";
            return false;
        }
    }
    if (terminal && !frame.retainOnly && (!account(4096) || !account(3584) || !account(336) || !account(3 * 16) || !account(3 * sizeof(std::uint32_t))))
    {
        error = "native terminal uploads exceed the owned byte bound";
        return false;
    }
    // Clear-only packets leave a reusable arena untouched; zero-byte packets
    // preserve the preparation proof for earlier unfinished upload users.
    if (bytes && replaySubmissionInFlight && frameUploadPrepared && frameUploadArena)
    {
        frameRetiredUploadLeases.push_back(std::move(frameUploadArena));
        frameUploadMapped   = nullptr;
        frameUploadPrepared = false;
    }
    if (bytes && (!frameUploadArena || frameUploadArena.bytes() < bytes))
    {
        frameUploadMapped = nullptr;
        frameUploadArena.reset();
        frameUploadPrepared = false;
        frameUploadArena    = uploadPool.Acquire(bytes, 0);
        reportPooledUploads();
        if (!frameUploadArena)
        {
            error = "could not allocate native frame upload storage";
            return false;
        }
        frameUploadMapped = frameUploadArena.buffer().mapped;
        ++(frameUploadArena.reused() ? replayDrawUploadReuses : replayDrawUploadCreations);
    }
    else if (bytes)
        ++replayDrawUploadReuses;
    frameUploadCursor = 0;
    if (bytes)
        frameUploadPrepared = true;
    return true;
}

bool NativeRendererD3D12::Impl::recordRenderFramePasses(const NativeRenderFrame& frame, std::size_t firstPass, FrameCommandBatch*& owner, std::size_t& ownerIndex, std::size_t& ownerSlots, std::size_t& ownerCommands, std::string& error)
{
    STREAM_STAGE(*this, StagePassLoop);
    const auto flush = [&]()
    {
        if (!owner)
            return true;
        if (!submitFrameCommandBatch(*owner, error))
            return false;
        owner      = nullptr;
        ownerIndex = (ownerIndex + 1) % frameCommandOwners;
        return true;
    };
    const auto acquire = [&](std::size_t commands, bool descriptors, ReplayDrawResources*& resources)
    {
        STREAM_STAGE(*this, StageAcquire);
        {
            std::lock_guard lock(stateMutex);
            if (stopRequested)
            {
                frameRecordingCancelled = true;
                error                   = "native frame stopped between commands";
                return false;
            }
        }
        if (owner && frameBatchFull(*owner, ownerSlots, ownerCommands, commands, descriptors))
            if (!flush())
                return false;
        if (!owner)
        {
            owner = &frameCommandBatches[ownerIndex];
            if (!prepareFrameCommandBatch(*owner, error))
                return false;
            ownerSlots = ownerCommands = 0;
        }
        resources = descriptors ? &frameDrawSlot(*owner, ownerIndex, ownerSlots++) : nullptr;
        ownerCommands += commands;
        return true;
    };
    const auto prepareTarget = [&](NativeRenderFramePass::Target target)
    {
        // Uncached attachment replacement cannot release a submitted resource.
        // Cached layouts instead stay owned through the terminal frame fence.
        if (!frameAttachmentCaching && replayColorTargets[0] &&
            replayColorKey(replayColorTargets) != replayColorKey(target))
            return flush() && completeFrameCommands(error);
        return true;
    };
    ReplayDrawResources* resources = nullptr;

    struct ResetPassNamespace
    {
        bool& presented;

        ~ResetPassNamespace()
        {
            presented = false;
        }
    } resetNamespace{ framePassPresented };

    for (std::size_t passIndex = firstPass; passIndex < frame.passes.size(); ++passIndex)
    {
        const auto& pass = frame.passes[passIndex];
        if (!prepareTarget(GetNativeRenderFrameTarget(pass)))
            return false;
        framePassPresented = frameIdentityAttachments && pass.presented;
        if (pass.resumeAttachments)
        {
            // The assembler resumes only attachments this chain recorded; a
            // missing one is a refusal, never a silently fresh target.
            const auto target = GetNativeRenderFrameTarget(pass);
            if (!frameAttachmentCaching || !framePassPresented)
            {
                error = "native resume requires identity attachment caching";
                return false;
            }
            activateFrameColorAttachments(frameKey(replayColorKey(target)));
            activateFrameDepthAttachment(frameKey({ target.width, target.height, target.sampleCount, DXGI_FORMAT_R24G8_TYPELESS }), true);
            if (!replayColorTargets[0])
            {
                error = "native resume found no presented attachments";
                return false;
            }
        }
        const bool preserve       = pass.preservePreviousAttachments || pass.resumeAttachments;
        const bool explicitClears = !pass.clears.empty();
        if (pass.colorSourcePass)
        {
            NativeRenderFramePass initialize;
            initialize.target = GetNativeRenderFrameTarget(pass);
            if (!acquire(1, false, resources) || !clearRenderFramePass(initialize, *owner, error) ||
                !acquire(1, false, resources) || !copyFrameColorBits(pass.colorSourcePass, true, *owner, error))
                return false;
            if (explicitClears)
            {
                initialize.preservePreviousAttachments = true;
                initialize.clears                      = pass.clears;
                if (!acquire(pass.clears.size(), false, resources) || !clearRenderFramePass(initialize, *owner, error))
                    return false;
            }
        }
        else if (explicitClears || (!pass.DrawCount() && !preserve))
        {
            const auto commands = explicitClears ? pass.clears.size() : 1;
            if (!acquire(commands, false, resources) || !clearRenderFramePass(pass, *owner, error))
                return false;
        }
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
        {
            if (!acquire(1, true, resources))
                return false;
            STREAM_STAGE(*this, StageDraw);
            const auto drawResult = executeOffscreenReplayOnRendererThread(
                pass.Draw(index), explicitClears || pass.colorSourcePass || preserve || index != 0, false, nullptr, nullptr, 0, false, resources, owner, pass.admittedDraws.empty() ? nullptr : pass.admittedDraws[index].get(), recordingFrameLease == &frame);
            if (!drawResult.success)
            {
                error = drawResult.error;
                return false;
            }
        }
        for (const auto& resolve : pass.resolves)
        {
            const NativeRenderFrameTexture* destination     = nullptr;
            const auto                      findDestination = [&](const auto& textures)
            {
                for (const auto& texture : textures)
                    if (texture.id == resolve.textureId)
                        return &texture;
                return static_cast<const NativeRenderFrameTexture*>(nullptr);
            };
            destination = findDestination(frame.textures);
            if (!destination && recordedRenderPrefix)
                destination = findDestination(recordedRenderPrefix->textures);
            if (!destination || !acquire(1, true, resources) ||
                !resolveFrameTexture(resolve, *destination, *resources, *owner, error))
                return false;
            ReplayDrawResources* copyResources = nullptr;
            if (resolve.readback && (!acquire(1, false, copyResources) || !recordRawReadback(resolve.textureId, *owner, error)))
                return false;
            for (const auto& surface : frame.surfaces)
            {
                if (surface.width && surface.textureId == resolve.textureId &&
                    (!acquire(1, false, copyResources) || !recordSurfaceAssembly(surface, *destination, *owner, error)))
                    return false;
                ReplayDrawResources* conversionResources = nullptr;
                if (surface.depthKey && surface.textureId == resolve.textureId &&
                    (!acquire(1, true, conversionResources) || !recordSurfaceConversion(surface, *destination, *conversionResources, *owner, error)))
                    return false;
            }
        }
        const auto snapshotIndex = static_cast<std::uint32_t>(passIndex + 1);
        if (frameColorSnapshots.contains(snapshotIndex) &&
            (!acquire(1, false, resources) || !copyFrameColorBits(snapshotIndex, false, *owner, error)))
            return false;
    }

    return true;
}

bool NativeRendererD3D12::Impl::matchesRenderFramePrefix(const NativeRenderFrame& frame, std::string& error)
{
    STREAM_STAGE(*this, StagePrefix);
    const auto& prefix = *recordedRenderPrefix;
    if (!prefix.joined || frame.passes.size() < prefix.passCount)
    {
        error = "terminal native graph must continue the recorded prefix as a tail";
        return false;
    }
    if (frame.identityAttachments != prefix.identityAttachments)
    {
        error = "terminal native graph changed its attachment identity";
        return false;
    }
    for (const auto& pass : frame.passes)
        if (pass.colorSourcePass && pass.colorSourcePass <= prefix.passCount)
        {
            error = "recorded native prefix cannot be a deferred color snapshot source";
            return false;
        }
    return true;
}

NativeDrawReplayResult NativeRendererD3D12::Impl::recordRenderFramePrefix(const NativeRenderFrame& prefix)
{
    STREAM_STAGE(*this, StagePrefix);
    NativeDrawReplayResult result;
    const bool             extending = recordedRenderPrefix.has_value();
    if (!recordedRenderPrefix)
    {
        recordedRenderPrefix.emplace(&ownedHeap);
        recordedRenderPrefix->identityAttachments = prefix.identityAttachments;
    }
    if (!recordedRenderPrefix->validation.Append(prefix, result.error))
        return result;
    if (prefix.identityAttachments != recordedRenderPrefix->identityAttachments)
    {
        result.error = "native prefix changed its attachment identity";
        return result;
    }
    frameIdentityAttachments = prefix.identityAttachments;
    recordingRawReadbacks.clear();
    if (!prepareFrameAttachmentCache(prefix, result.error, true) || !prepareFrameCpuTexturesTimed(prefix, result.error, true, extending) ||
        !prepareFrameUploads(prefix, result.error, false))
        return result;
    reserveRecordingCpuTextures(prefix);
    auto& recorded = *recordedRenderPrefix;
    if (!extending)
    {
        ++frameRecordings;
        frameTextures.clear();
        frameTextureOwners.clear();
        frameColorSnapshots.clear();
    }
    frameCpuTextureFootprintBytes = 0;
    for (const auto& texture : prefix.textures)
    {
        if (texture.imported && !frameTextures.contains(texture.id))
        {
            if (!importFrameTexture(texture, result.error))
            {
                if (recordingFrameLease == &prefix ? recordingImports.contains(texture.id) : frameUsesTexture(prefix, texture.id))
                    return result;
                result.error.clear();
            }
        }
        if (std::none_of(recorded.textures.begin(), recorded.textures.end(), [&](const auto& prior)
                         {
                             return prior.id == texture.id;
                         }))
            recorded.textures.push_back(texture);
    }
    recorded.passCount += prefix.passes.size();
    frameDrawSlots.reserve(frameBatchDraws);
    FrameCommandBatch* owner      = nullptr;
    std::size_t        ownerIndex = nextCommandOwner, ownerSlots = 0, ownerCommands = 0;
    if (!recordRenderFramePasses(prefix, 0, owner, ownerIndex, ownerSlots, ownerCommands, result.error) ||
        (owner && !submitFrameCommandBatch(*owner, result.error)))
        return result;
    storeFrameSurfaces(prefix);
    for (auto& [id, readback] : recordingRawReadbacks)
        result.rawReadbacks.emplace_back(id, std::move(readback));
    recordingRawReadbacks.clear();
    result.success = true;
    // The queue signals in submission order, so the latest signal covers this
    // prefix. It is not a completion claim; callers compare the fence.
    result.completionFenceValue = replayFenceValue;
    return result;
}

void NativeRendererD3D12::Impl::holdRecordedPrefixPasses(NativeRenderFrame& packet, NativeDrawReplayResult& result)
{
    STREAM_STAGE(*this, StagePrefix);
    auto& held = recordedRenderPrefix->passes;
    try
    {
        if (held.capacity() - held.size() < packet.passes.size())
            held.reserve(std::max(held.size() + packet.passes.size(), 2 * held.capacity()));
    }
    catch (const std::bad_alloc&)
    {
        result.success = false;
        result.error   = "could not hold the recorded native prefix passes";
        return;
    }
    for (auto& pass : packet.passes)
        held.push_back(std::move(pass));
    recordedRenderPrefix->typedGuestWords |= packet.typedGuestWords;
}

bool NativeRendererD3D12::Impl::joinRecordedPrefix(NativeRenderFrame& tail, std::unique_lock<std::mutex>& lock, std::string& error)
try
{
    if (!recordedRenderPrefix || recordedRenderPrefix->joined)
    {
        error = "native terminal continues a prefix the renderer does not hold";
        return false;
    }

    struct CountWalks
    {
        Impl&         renderer;
        std::uint64_t start;

        ~CountWalks()
        {
            renderer.ownedJoinWalks.fetch_add(renderer.ownedStateWalks.load(std::memory_order_relaxed) - start, std::memory_order_relaxed);
        }
    } countWalks{ *this, ownedStateWalks.load(std::memory_order_relaxed) };

    auto& prefix = *recordedRenderPrefix;
    if (!directStream)
    {
        if (!awaitOwnedSnapshot(lock, error, true))
            return false;
        const auto forecast = frameMetadataReservation(tail);
        const auto live     = ownedHeap.live.load(std::memory_order_relaxed);
        const auto limit    = std::max(ownedHeap.limit, detail::OwnedAdd(live, detail::OwnedAdd(forecast.prefixGrowth, forecast.prefixPeak)));
        const auto baseline = ownedAdmissionBytes - ownedHeap.limit;
        ownedAdmissionBytes = detail::OwnedAdd(baseline, limit);
        ownedHeap.limit     = limit;
        if (ownedScanCeiling)
            ownedScanCeiling = detail::OwnedAdd(ownedScanCeiling, forecast.occurrences);
        publishOwnedCharge();
    }
    if (!prefix.validation.FinishTerminal(tail, error) ||
        !JoinNativeRenderFrameTail(tail, std::move(prefix.passes), prefix.textures, prefix.typedGuestWords, error))
        return false;
    prefix.joined = true;
    return true;
}
catch (const std::bad_alloc&)
{
    error = "native tail terminal metadata exceeds the byte bound";
    return false;
}

bool NativeRendererD3D12::Impl::refusesRenderFrame(const NativeRenderFrame& frame, std::string& error)
{
    if (recordedRenderPrefix && !matchesRenderFramePrefix(frame, error))
        return true;
    const auto prefixPasses = recordedRenderPrefix ? recordedRenderPrefix->passCount : 0;
    for (std::size_t index = prefixPasses; index < frame.passes.size(); ++index)
        if (std::any_of(frame.passes[index].resolves.begin(), frame.passes[index].resolves.end(), [](const auto& resolve)
                        {
                            return resolve.readback;
                        }))
        {
            error = "terminal native frame cannot return resolve readbacks";
            return true;
        }
    return false;
}

NativeDrawReplayResult NativeRendererD3D12::Impl::executeRenderFrame(const NativeRenderFrame& frame)
{
    STREAM_STAGE(*this, StageFrameSetup);
    NativeDrawReplayResult result;
    result.outputPath  = frame.outputPath;
    recordingGpuOutput = nullptr;
    submittedGpuOutput = nullptr;
    submittedRawReadback.Reset();
    if (refusesRenderFrame(frame, result.error))
        return result;
    const auto prefixPasses  = recordedRenderPrefix ? recordedRenderPrefix->passCount : 0;
    frameIdentityAttachments = frame.identityAttachments;

    struct ResetOutput
    {
        FrameGpuOutputSlot*& slot;

        ~ResetOutput()
        {
            slot = nullptr;
        }
    } resetOutput{ recordingGpuOutput };

    if (frame.returnGpuOutput)
    {
        auto& slot = frameGpuOutputs[frameGpuOutputIndex];
        while (std::any_of(submittedFrames.begin(), submittedFrames.end(), [&](const auto& submitted)
                           {
                               return submitted.output == &slot;
                           }))
            if (!retireSubmittedFrames(true, result.error, true))
                return result;
        if (!waitForFence(slot.fenceValue, true))
        {
            result.error = "native output producer did not complete before reuse";
            return result;
        }
        const auto copyDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFenceWaitTimeoutMs);
        while ((slot.ticket && !slot.ticket->AwaitRetirement(0)) || (slot.lease && !slot.lease->AwaitReuse(std::chrono::milliseconds(0))))
        {
            // A pending consumer copy must not block publication of another
            // terminal whose actual native fence has completed.
            if (!retireSubmittedFrames(false, result.error))
                return result;
            std::unique_lock lock(stateMutex);
            if (stopRequested)
            {
                frameRecordingCancelled = true;
                result.error            = "native frame stopped while waiting for SDK output capacity";
                return result;
            }
            if (std::chrono::steady_clock::now() >= copyDeadline || (slot.lease && (slot.lease->DeadlineExpired() || slot.lease->State() == OutputLeaseState::Failed)))
            {
                result.error = "native GPU output consumer copy did not retire";
                return result;
            }
            if (slot.lease)
            {
                lock.unlock();
                slot.lease->AwaitRetirement(std::chrono::milliseconds(10));
            }
            else
            {
                stateCv.wait_for(lock, std::chrono::milliseconds(10), [&]
                                 {
                                     return stopRequested;
                                 });
            }
        }
        slot.ticket.reset();
        slot.lease.reset();
        recordingGpuOutput  = &slot;
        submittedGpuOutput  = &slot;
        frameGpuOutputIndex = (frameGpuOutputIndex + 1) % frameGpuOutputs.size();
    }
    else if (!frame.retainOnly && !awaitFrameGpuOutputs(result.error))
        return result;
    if (frame.returnGpuOutput && !streamOutputPublisher && !streamTitlePublisher)
    {
        result.error = "native GPU output requires a shared-device publisher";
        return result;
    }
    if (!prepareFrameAttachmentCache(frame, result.error, recordedRenderPrefix.has_value()))
        return result;

    struct ResetCaching
    {
        bool& enabled;

        ~ResetCaching()
        {
            enabled = false;
        }
    } resetCaching{ frameAttachmentCaching };

    if (!recordedRenderPrefix)
    {
        ++frameRecordings;
        frameTextures.clear();
        frameTextureOwners.clear();
    }
    frameColorSnapshots.clear();
    if (!prepareFrameCpuTexturesTimed(frame, result.error, false, recordedRenderPrefix.has_value()))
        return result;
    reserveRecordingCpuTextures(frame);
    frameCpuTextureFootprintBytes = 0;
    for (const auto& texture : frame.textures)
        if (texture.imported)
        {
            if (!importFrameTexture(texture, result.error))
            {
                if (recordingFrameLease == &frame ? recordingImports.contains(texture.id) : frameUsesTexture(frame, texture.id))
                    return result;
                result.error.clear();
            }
        }
    const auto retainCompleted = [&]()
    {
        STREAM_STAGE(*this, StageExport);
        exportFrameTextures(frame, recordingTerminalRequest);
        std::map<std::uint64_t, RetainedFrameTexture> retained;
        for (const auto& texture : frame.textures)
            if (texture.persistentKey && frameTextureOwners.contains(texture.id))
                retained.emplace(texture.persistentKey, RetainedFrameTexture{ texture, frameTextures.at(texture.id), frameTextureOwners.at(texture.id), recordingTerminalRequest ? recordingTerminalRequest->ticket->Export(texture.persistentKey) : texture.producerVersion });
        retainedFrameTextures = std::move(retained);
        recordedRenderPrefix.reset();
        pruneFramePipelines();
        frameTextures.clear();
        frameTextureOwners.clear();
        frameColorSnapshots.clear();
        frameRetiredUploads.clear();
        frameRetiredReadbacks.clear();
        frameRetiredUploadLeases.clear();
        uncountCpuTextures(*this, true);
        frameRetiredCpuTextures.clear();
        frameUploadPrepared = false;
    };
    for (const auto& pass : frame.passes)
        if (pass.colorSourcePass)
            frameColorSnapshots.try_emplace(pass.colorSourcePass);
    if (!prepareFrameUploads(frame, result.error, true, prefixPasses))
        return result;
    frameDrawSlots.reserve(frameBatchDraws);

    FrameCommandBatch* owner      = nullptr;
    std::size_t        ownerIndex = nextCommandOwner, ownerSlots = 0, ownerCommands = 0;
    const auto         flush = [&]()
    {
        if (!owner)
            return true;
        if (!submitFrameCommandBatch(*owner, result.error))
            return false;
        owner      = nullptr;
        ownerIndex = (ownerIndex + 1) % frameCommandOwners;
        return true;
    };
    const auto acquire = [&](std::size_t commands, bool descriptors, ReplayDrawResources*& resources)
    {
        STREAM_STAGE(*this, StageAcquire);
        {
            std::lock_guard lock(stateMutex);
            if (stopRequested)
            {
                frameRecordingCancelled = true;
                result.error            = "native frame stopped before terminal commands";
                return false;
            }
        }
        if (owner && frameBatchFull(*owner, ownerSlots, ownerCommands, commands, descriptors))
            if (!flush())
                return false;
        if (!owner)
        {
            owner = &frameCommandBatches[ownerIndex];
            if (!prepareFrameCommandBatch(*owner, result.error))
                return false;
            ownerSlots = ownerCommands = 0;
        }
        resources = descriptors ? &frameDrawSlot(*owner, ownerIndex, ownerSlots++) : nullptr;
        ownerCommands += commands;
        return true;
    };
    const auto prepareTarget = [&](NativeRenderFramePass::Target target)
    {
        if (!frameAttachmentCaching && replayColorTargets[0] &&
            replayColorKey(replayColorTargets) != replayColorKey(target))
            return flush() && completeFrameCommands(result.error);
        return true;
    };
    ReplayDrawResources* resources = nullptr;
    if (!recordRenderFramePasses(frame, prefixPasses, owner, ownerIndex, ownerSlots, ownerCommands, result.error))
        return result;
    storeFrameSurfaces(frame);

    if (frame.retainOnly)
    {
        ComPtr<ID3D12Resource>             rawReadback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64                             rawBytes = 0;
        if (frame.returnRawOutput)
        {
            auto*      texture = frameTextures.at(frame.outputTextureId).Get();
            const auto desc    = texture->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &rawBytes);
            rawReadback = takePooledReadback(rawBytes);
            if (!rawReadback)
                noteAttachmentStorage();
            if (!acquire(1, false, resources) || (!rawReadback && !createReadbackBuffer(rawBytes, rawReadback, owner->tap)))
            {
                result.error = "raw_readback_allocation_failed";
                return result;
            }
            owner->listState.Reset();
            NativeD3D12CopyRecorder copies(owner->commandList.Get());
            const NativeTextureRef  resolved{ texture };
            copies.TransitionTexture(resolved, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ resolved, { rawReadback.Get() }, NativeCopyLayoutOf(footprint, NativeResourceFormatFromD3D12(desc.Format)) });
            copies.TransitionTexture(resolved, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
        }
        if (!flush() || (!deferFrameCompletion && !completeFrameCommands(result.error)))
            return result;
        if (rawReadback && deferFrameCompletion)
        {
            submittedRawReadback  = std::move(rawReadback);
            submittedRawFootprint = footprint;
            submittedRawBytes     = rawBytes;
        }
        else if (rawReadback && !mapRawReadback(rawReadback.Get(), footprint, rawBytes, result))
            return result;
        else
            returnReadbackBuffer(rawReadback, rawBytes);
        if (!deferFrameCompletion)
            retainCompleted();
        else
            exportFrameTextures(frame, recordingTerminalRequest);
        result.success              = true;
        result.completionFenceValue = replayFenceValue;
        return result;
    }

    // These are internal blit shaders, not guest shader identities.
    STREAM_STAGE(*this, StagePresent);
    NativeDrawReplayRecipe present;
    present.schemaVersion = 2;
    present.width         = 1280;
    present.height        = 720;
    present.sampleCount = present.sampleMask = 1;
    present.vertexShaderHash                 = 1;
    present.pixelShaderHash                  = 2;
    const auto copyBytecode                  = [](ID3DBlob* blob, std::vector<std::uint8_t>& bytes)
    {
        const auto* begin = static_cast<const std::uint8_t*>(blob->GetBufferPointer());
        bytes.assign(begin, begin + blob->GetBufferSize());
    };
    copyBytecode(replayCopyVertexShader.Get(), present.vertexShaderDxil);
    copyBytecode(replayCopyPixelShader.Get(), present.pixelShaderDxil);
    present.vertexAttributeCount = 1;
    present.vertexStrideBytes    = 16;
    present.vertexData.resize(3 * 16);
    present.indices    = { 0, 1, 2 };
    present.indexCount = 3;
    present.vertexConstants.resize(4096);
    present.pixelConstants.resize(3584);
    present.sharedConstants.resize(336);
    present.viewport                   = { 0, 0, 1280, 720, 0, 1 };
    present.scissor                    = { 0, 0, 1280, 720 };
    present.textureMask                = 1;
    present.textures[0].width          = 1280;
    present.textures[0].height         = 720;
    present.textures[0].frameTextureId = frame.outputTextureId;
    present.textures[0].swizzle        = frame.outputSwizzle;
    std::vector<std::uint8_t> output;
    const bool                readback = frame.returnResolvedOutput || !frame.outputPath.empty();
    if (!prepareTarget({ present.width, present.height, present.sampleCount, present.targetFormat }) || !acquire(1, true, resources))
        return result;
    const auto presented = executeOffscreenReplayOnRendererThread(present, false, readback, &frame.gammaTable, nullptr, 0, false, resources, owner);
    ++frameUploadEpoch;
    if (vertexResidency)
        vertexResidency->AdvanceSwap();
    if (indexResidency)
        indexResidency->AdvanceSwap();
    if (!presented.success)
    {
        result.error = presented.error;
        return result;
    }
    if (!flush() || (!deferFrameCompletion && !completeFrameCommands(result.error)))
        return result;
    if (readback)
    {
        if (!readReplayOutput(present, true, output, result.error))
            return result;
        constexpr std::size_t planeBytes = 1280U * 720U * 4U;
        if (output.size() != planeBytes * 3)
        {
            result.error = "native render frame returned an incomplete gamma output";
            return result;
        }
        const auto* pixels = output.data() + planeBytes * 2;
        if (!frame.outputPath.empty())
        {
            std::ofstream file(frame.outputPath, std::ios::binary | std::ios::noreplace);
            if (!file || !file.write(reinterpret_cast<const char*>(pixels), planeBytes))
            {
                result.error = "could not write native render frame output";
                return result;
            }
            file.flush();
            file.close();
            if (!file)
            {
                result.error = "could not flush native render frame output";
                return result;
            }
        }
        if (frame.returnResolvedOutput)
            result.resolvedOutput.assign(pixels, pixels + planeBytes);
    }
    if (frame.returnGpuOutput && !deferFrameCompletion && streamTitlePublisher)
    {
        auto lease = streamTitlePublisher(replayGammaTarget.Get(), NativeOutputCompletion{ publishTimeline.get(), replayFenceValue });
        if (!lease || !lease->Token())
        {
            result.error = "title presentation rejected the completed native GPU output";
            return result;
        }
        result.presenterToken          = lease->Token();
        recordingGpuOutput->lease      = lease;
        recordingGpuOutput->fenceValue = replayFenceValue;
        gpuOutputLease.store(std::move(lease), std::memory_order_release);
    }
    else if (frame.returnGpuOutput && !deferFrameCompletion)
    {
        auto ticket = streamOutputPublisher(replayGammaTarget.Get(), fence.Get(), replayFenceValue);
        if (!ticket || !ticket->token())
        {
            result.error = "SDK rejected the completed native GPU output";
            return result;
        }
        result.presenterToken          = ticket->token();
        result.gpuOutputTicket         = ticket;
        recordingGpuOutput->ticket     = ticket;
        recordingGpuOutput->fenceValue = replayFenceValue;
        gpuOutputTicket.store(std::move(ticket), std::memory_order_release);
    }
    result.success              = true;
    result.completionFenceValue = replayFenceValue;
    if (!deferFrameCompletion)
        retainCompleted();
    else
        exportFrameTextures(frame, recordingTerminalRequest);
    return result;
}

bool NativeRendererD3D12::Impl::awaitGpuOutput(bool requireCopy, std::string& error, std::uint64_t* value)
{
    if (auto lease = gpuOutputLease.load(std::memory_order_acquire))
        return awaitGpuOutputLease(lease, requireCopy, error, value);
    return awaitGpuOutputTicket(gpuOutputTicket.load(std::memory_order_acquire), requireCopy, error, value);
}

bool NativeRendererD3D12::Impl::awaitFrameGpuOutputs(std::string& error)
{
    for (const auto& slot : frameGpuOutputs)
        if (!awaitGpuOutputTicket(slot.ticket, false, error) || !awaitGpuOutputLease(slot.lease, false, error))
            return false;
    return true;
}

void NativeRendererD3D12::Impl::detachReplayGpuObjects()
{
    if (!detachingFrameContexts)
    {
        detachedRetiredUploads.clear();
        detachingFrameContexts = true;
        const auto previous    = activeFrameContext;
        for (std::size_t index = 0; index < frameContexts.size(); ++index)
            if (index != previous)
            {
                switchFrameContext(index);
                detachReplayGpuObjects();
            }
        switchFrameContext(previous);
        detachingFrameContexts = false;
    }
    for (auto& slot : frameGpuOutputs)
        (void)slot.resource.Detach();
    for (auto& submitted : submittedFrames)
        (void)submitted.rawReadback.Detach();
    (void)submittedRawReadback.Detach();
#if REREVVED_DEVELOPER
    (void)gpuTimeHeap.Detach();
    (void)gpuTimeReadback.Detach();
#endif
    for (auto& batch : frameCommandBatches)
    {
        (void)batch.commandList.Detach();
        batch.tap = nullptr;
        (void)batch.allocator.Detach();
        (void)batch.viewHeap.Detach();
        (void)batch.samplerHeap.Detach();
        batch.textureTable = {};
        for (auto& helper : batch.helpers)
            helper.detach();
    }
    for (auto& entry : frameColorAttachmentCache)
        for (auto& resource : entry.resources)
            (void)resource.Detach();
    for (auto& entry : frameDepthAttachmentCache)
        (void)entry.resource.Detach();
    detachUpload(frameUploadArena);
    frameUploadPrepared = false;
    for (auto& resource : frameRetiredUploads)
        detachedRetiredUploads.push_back(resource.Detach());
    for (auto& retired : frameRetiredUploadLeases)
        detachUpload(retired);
    frameUploadMapped = nullptr;
    for (auto& draw : frameDrawSlots)
        draw.detach();
    for (auto& [key, texture] : frameCpuTextures)
    {
        (void)texture.resource.Detach();
        detachUpload(texture.upload);
    }
    for (auto& texture : frameRetiredCpuTextures)
    {
        (void)texture.resource.Detach();
        detachUpload(texture.upload);
    }
    for (auto& [key, texture] : retainedFrameTextures)
        (void)texture.resource.Detach();
    for (auto& [id, buffer] : frameColorSnapshots)
        (void)buffer.Detach();
    for (auto& [id, texture] : frameTextures)
        (void)texture.Detach();
    for (auto& [id, owner] : frameTextureOwners)
        (void)owner->resource.Detach();
    for (auto& [key, retained] : retainedFrameTextures)
        if (retained.owner)
            (void)retained.owner->resource.Detach();
    {
        std::lock_guard lock(surfaceMutex);
        for (auto& [key, stored] : surfaceStore)
            if (stored.owner)
                (void)stored.owner->resource.Detach();
        for (auto& [value, owner] : surfaceRetires)
            if (owner)
                (void)owner->resource.Detach();
    }
    for (auto& [key, pipeline] : frameResolvePipelines)
        (void)pipeline.Detach();
    (void)frameResolveShader.Detach();
    (void)frameResolveSingleShader.Detach();
    for (auto& [key, pipeline] : frameGuestWordPipelines)
        (void)pipeline.Detach();
    for (auto& shader : frameGuestWordShaders)
        (void)shader.Detach();
    (void)surfaceDepthPipeline.Detach();
    (void)surfaceDepthShader.Detach();
    (void)frameGuestWordRootSignature.Detach();
    detachReplayCache();
    for (auto& draw : replayDrawSlots)
    {
        draw.detach();
    }
    (void)replayInitialSample0.Detach();
    (void)replayInitialSample1.Detach();
    (void)replayInitialSample0Upload.Detach();
    (void)replayInitialSample1Upload.Detach();
    for (auto& target : replayColorTargets)
    {
        (void)target.Detach();
    }
    (void)replayDepthTarget.Detach();
    replayDepthInitialized = false;
    (void)replayDsvHeap.Detach();
    replayDsvResource = nullptr;
    for (auto& object : replayInitialDepth)
    {
        (void)object.Detach();
    }
    for (auto& object : replayInitialDepthUpload)
    {
        (void)object.Detach();
    }
    if (!detachingFrameContexts && indexResidency)
    {
        // Resident chunks may still be read by in-flight lists: leak them.
        indexResidency->ClearLive();
        indexResidency->DetachAll();
        for (auto& chunk : indexChunks)
            (void)chunk.Detach();
        publishVertexResidency();
    }
    if (!detachingFrameContexts && vertexResidency)
    {
        clearVertexResidency(SeamDetach);
        vertexResidency->DetachAll();
        for (auto& chunk : residencyChunks)
            (void)chunk.Detach();
        publishVertexResidency();
    }
    if (!detachingFrameContexts)
    {
        uploadPool.DetachAll([](NativeUploadBuffer& buffer) noexcept
                             {
                                 (void)buffer.resource.Detach();
                             });
        detachPooled(texturePool);
        detachPooled(attachmentPool);
        resolveReturns->DetachAll([](ComPtr<ID3D12Resource>& resource) noexcept
                                  {
                                      (void)resource.Detach();
                                  });
        detachPooled(resolvePool);
        resolveReturns = std::make_shared<TextureReturns>();
        surfaceReturns->DetachAll([](ComPtr<ID3D12Resource>& resource) noexcept
                                  {
                                      (void)resource.Detach();
                                  });
        detachPooled(surfacePool);
        surfaceReturns = std::make_shared<TextureReturns>();
        for (auto& fill : surfaceFill)
            (void)fill.Detach();
        readbackReturns->DetachAll([](ComPtr<ID3D12Resource>& resource) noexcept
                                   {
                                       (void)resource.Detach();
                                   });
        readbackPool.DetachAll([](ComPtr<ID3D12Resource>& resource) noexcept
                               {
                                   (void)resource.Detach();
                               });
        readbackReturns = std::make_shared<ReadbackReturns>();
        for (auto& [key, entry] : versionTextures)
            (void)entry.resource.Detach();
        for (auto& release : versionTextureReleases)
            (void)release.resource.Detach();
        versionTextures.clear();
        versionTexturesOpen.clear();
        versionTextureReleases.clear();
        versionTextureBytes = 0;
        noteVersionTextureBytes();
    }
    // Prefix readbacks outlive this detach in their holders; leak exactly one
    // reference each so a late release cannot free a buffer still written.
    // An unretired one already leaked its retired-upload reference.
    if (!detachingFrameContexts)
    {
        std::lock_guard lock(rawReadbackMutex);
        for (const auto& weak : liveRawReadbacks)
            if (const auto readback = weak.lock();
                readback && readback->buffer && std::find(detachedRetiredUploads.begin(), detachedRetiredUploads.end(), readback->buffer.Get()) == detachedRetiredUploads.end())
                readback->buffer->AddRef();
        detachedRetiredUploads.clear();
    }
}

void NativeRendererD3D12::Impl::shutdownOnRendererThread()
{
    cancelRecordingCpuReservation();
    clearVertexResidency(SeamShutdown);
    ownedRawOwnerOccurrences = 0;
    {
        std::lock_guard lock(stateMutex);
        ownedAdmissionSnapshotValid   = false;
        ownedAdmissionSnapshotImports = nullptr;
        ownedRefreshRequested         = false;
        // The stable permit survives drain failure and retained GPU owners.
        // Shutdown never lowers it while persistent tables can deallocate.
    }
    for (auto& slot : frameGpuOutputs)
    {
        std::string outputError;
        const bool  ticketRetired = awaitGpuOutputTicket(slot.ticket, false, outputError);
        const bool  leaseRetired  = awaitGpuOutputLease(slot.lease, false, outputError);
        if ((!ticketRetired || !leaseRetired) && device && SUCCEEDED(device->GetDeviceRemovedReason()))
        {
            // A native queue fence cannot retire a concurrent consumer source read.
            (void)slot.resource.Detach();
            gpuObjectsAbandoned.store(true, std::memory_order_release);
            REXLOG_ERROR("Native GPU output drain failed: {}", outputError);
        }
        slot.ticket.reset();
        slot.lease.reset();
    }
    gpuOutputTicket.store({}, std::memory_order_release);
    gpuOutputLease.store({}, std::memory_order_release);
#if REREVVED_DEVELOPER
    if (initialized.load(std::memory_order_acquire) && replayRecordedDraws.load(std::memory_order_relaxed))
    {
        REXLOG_INFO("Native D3D12 replay timing: draws={}, submissions={}, recording_ns={}, fence_wait_ns={}, texture_upload_ns={}, draw_upload_ns={}",
                    replayRecordedDraws.load(std::memory_order_relaxed),
                    replayQueueSubmissions.load(std::memory_order_relaxed),
                    replayRecordingNanoseconds.load(std::memory_order_relaxed),
                    replayFenceWaitNanoseconds.load(std::memory_order_relaxed),
                    replayTextureUploadNanoseconds.load(std::memory_order_relaxed),
                    replayDrawUploadNanoseconds.load(std::memory_order_relaxed));
    }
#endif
    frameAttachmentByteBound.store(0, std::memory_order_relaxed);
    bool abandonGpuObjects = false;
    if (initialized.load(std::memory_order_acquire) && queue && fence && !waitForGpu())
    {
        const HRESULT reason = device ? device->GetDeviceRemovedReason() : E_FAIL;
        abandonGpuObjects    = !FAILED(reason);
        if (abandonGpuObjects)
        {
            // A live device with an uncompleted fence may still reference every
            // submitted object. Let process teardown reclaim them instead of
            // releasing storage that the GPU may still be using.
            REXLOG_ERROR("Native D3D12 drain failed on a live device; abandoning GPU objects until process exit");
        }
    }
    initialized.store(false, std::memory_order_release);
    if (abandonGpuObjects)
    {
        detachReplayGpuObjects();
        (void)commandList.Detach();
        for (auto& allocator : allocators)
        {
            (void)allocator.Detach();
        }
        for (auto& backBuffer : backBuffers)
        {
            (void)backBuffer.Detach();
        }
        (void)rtvHeap.Detach();
        (void)swapChain.Detach();
        (void)queue.Detach();
        (void)fence.Detach();
        (void)replayInfoQueue.Detach();
        (void)device.Detach();
        clearDescriptorIncrements();
        (void)adapter.Detach();
        (void)factory.Detach();
        fenceEvent   = nullptr;
        gpuWakeEvent = nullptr;
        gpuObjectsAbandoned.store(true, std::memory_order_release);
        return;
    }
    for (auto& slot : frameGpuOutputs)
        slot = {};
    frameGpuOutputIndex = 0;
    recordingGpuOutput  = nullptr;
    recordedRenderPrefix.reset();
    frameTextures.clear();
    frameTextureOwners.clear();
    frameRetiredUploads.clear();
    frameRetiredReadbacks.clear();
    frameRetiredUploadLeases.clear();
    frameRetiredCpuTextures.clear();
    submittedFrames.clear();
    for (auto& context : frameContexts)
        context = FrameContext{};
    activeFrameContext = nextCommandOwner = 0;
    rendererGeneration                    = std::make_shared<int>(0);
    frameColorSnapshots.clear();
    frameResolvePipelines.clear();
    retainedFrameTextures.clear();
    {
        std::lock_guard lock(surfaceMutex);
        surfaceStore.clear();
        surfaceRetires.clear();
    }
    frameDrawSlots.clear();
    for (auto& batch : frameCommandBatches)
        batch = {};
    frameCpuTextures.clear();
    frameCpuTexturePayloadBytes.store(0, std::memory_order_relaxed);
    frameCpuTextureOwnedBytes.store(0, std::memory_order_relaxed);
    frameColorAttachmentCache.clear();
    frameDepthAttachmentCache.clear();
    frameAttachmentCaching = false;
    releaseVertexResidency();
    releaseIndexResidency();
    frameUploadMapped = nullptr;
    frameUploadArena.reset();
    frameUploadPrepared = false;
    frameResolveShader.Reset();
    frameResolveSingleShader.Reset();
    commandList.Reset();
    tap = nullptr;
    for (auto& allocator : allocators)
    {
        allocator.Reset();
    }
    releaseBackBuffers();
    for (auto& draw : replayDrawSlots)
    {
        draw.reset();
    }
    replayInitialSample0.Reset();
    replayInitialSample1.Reset();
    replayInitialSample0Upload.Reset();
    replayInitialSample1Upload.Reset();
    replayRtvCache.Reset();
    for (auto& target : replayColorTargets)
    {
        target.Reset();
    }
    replayDepthTarget.Reset();
    replayDepthInitialized = false;
    replayDsvHeap.Reset();
    for (auto& object : replayInitialDepth)
    {
        object.Reset();
    }
    for (auto& object : replayInitialDepthUpload)
    {
        object.Reset();
    }
    clearReplayCache();
    uploadPool.ReleaseIdle();
    versionTextures.clear();
    versionTexturesOpen.clear();
    versionTextureReleases.clear();
    versionTextureBytes = 0;
    noteVersionTextureBytes();
    texturePool.ReleaseAll();
    attachmentPool.ReleaseAll();
    resolveReturns->Close();
    resolvePool.ReleaseAll();
    resolveReturns = std::make_shared<TextureReturns>();
    surfaceReturns->Close();
    surfacePool.ReleaseAll();
    surfaceReturns = std::make_shared<TextureReturns>();
    for (auto& fill : surfaceFill)
        fill.Reset();
    readbackReturns->Close();
    readbackPool.ReleaseAll();
    readbackReturns          = std::make_shared<ReadbackReturns>();
    replayFenceValue         = 0;
    replaySubmissionInFlight = false;
    rtvHeap.Reset();
    swapChain.Reset();
    queue.Reset();
    publishTimeline.reset();
    fence.Reset();
    replayInfoQueue.Reset();
    castingDevice.Reset();
    castableGuestWords.store(false, std::memory_order_relaxed);
    device.Reset();
    clearDescriptorIncrements();
    sharedStreamDevice.Reset();
    streamOutputPublisher = {};
    streamTitlePublisher  = {};
    adapter.Reset();
    factory.Reset();
    if (fenceEvent)
    {
        CloseHandle(fenceEvent);
        fenceEvent = nullptr;
    }
    if (terminalEvent)
        CloseHandle(std::exchange(terminalEvent, nullptr));
    if (gpuWakeEvent)
        CloseHandle(std::exchange(gpuWakeEvent, nullptr));
    {
        std::lock_guard eventLock(requestEventMutex);
        if (requestEvent)
            CloseHandle(std::exchange(requestEvent, nullptr));
    }
    fenceValues.fill(0);
    nextFenceValue = 1;
    width          = 0;
    height         = 0;
}

#endif

void NativeRendererD3D12::rendererThreadMain(std::uintptr_t nativeWindow,
                                             std::uint32_t  width,
                                             std::uint32_t  height)
{
#if defined(_WIN32)
    const bool initializationSucceeded =
        impl->initializeOnRendererThread(nativeWindow, width, height);
    {
        std::lock_guard lock(impl->stateMutex);
        impl->initializationSucceeded = initializationSucceeded;
        impl->initializationDone      = true;
    }
    impl->notifyStream();
    if (!initializationSucceeded)
    {
        return;
    }

    for (;;)
    {
        bool          resize          = false;
        std::uint32_t requestedWidth  = 0;
        std::uint32_t requestedHeight = 0;
        {
            std::unique_lock lock(impl->stateMutex);
            impl->stateCv.wait(lock, [this]()
                               {
                                   return impl->stopRequested || impl->resizePending;
                               });
            if (impl->stopRequested)
            {
                break;
            }
            resize              = impl->resizePending;
            requestedWidth      = impl->requestedWidth;
            requestedHeight     = impl->requestedHeight;
            impl->resizePending = false;
        }

        bool requestSucceeded = true;
        if (resize)
        {
            requestSucceeded = impl->resizeOnRendererThread(
                requestedWidth, requestedHeight);
        }
        if (!requestSucceeded)
        {
            handleRendererFailure();
            break;
        }
    }
    impl->shutdownOnRendererThread();
#else
    (void)nativeWindow;
    (void)width;
    (void)height;
    {
        std::lock_guard lock(impl->stateMutex);
        impl->initializationSucceeded = false;
        impl->initializationDone      = true;
    }
    impl->notifyStream();
#endif
    impl->initialized.store(false, std::memory_order_release);
}

void NativeRendererD3D12::headlessReplayThreadMain(
    NativeDrawReplayRecipe               recipe,
    std::promise<NativeDrawReplayResult> resultPromise)
{
#if defined(_WIN32)
    NativeDrawReplayResult result;
    try
    {
        if (!impl->initializeHeadlessOnRendererThread(recipe.width, recipe.height))
        {
            result.outputPath = recipe.outputPath;
            result.error      = "headless D3D12 initialization failed";
        }
        else
        {
            result = impl->executeOffscreenReplayOnRendererThread(recipe);
        }
    }
    catch (const std::exception& exception)
    {
        result.outputPath = recipe.outputPath;
        result.error      = std::string("native replay exception: ") + exception.what();
    }
    catch (...)
    {
        result.outputPath = recipe.outputPath;
        result.error      = "native replay failed with an unknown exception";
    }
    impl->shutdownOnRendererThread();
    resultPromise.set_value(std::move(result));
#else
    (void)recipe;
    NativeDrawReplayResult result;
    result.error = "native D3D12 replay requires Windows";
    resultPromise.set_value(std::move(result));
#endif
}

void NativeRendererD3D12::drawStreamThreadMain()
{
#if defined(_WIN32)
    bool        initializationSucceeded = false;
    std::string initializationError;
    try
    {
        initializationSucceeded = impl->initializeHeadlessOnRendererThread(1280, 720);
        if (!initializationSucceeded)
            initializationError = "headless D3D12 draw stream initialization failed";
    }
    catch (const std::exception& exception)
    {
        initializationError = std::string("headless D3D12 draw stream initialization exception: ") + exception.what();
    }
    catch (...)
    {
        initializationError = "headless D3D12 draw stream initialization failed with an unknown exception";
    }
    if (!initializationSucceeded)
    {
        try
        {
            impl->shutdownOnRendererThread();
        }
        catch (...)
        {
        }
    }
    else
    {
        impl->refreshOwnedAdmission();
        {
            std::lock_guard lock(impl->stateMutex);
            if (!impl->ownedAdmissionSnapshotValid)
            {
                initializationSucceeded = false;
                initializationError     = impl->ownedCapacityError;
            }
        }
        if (!initializationSucceeded)
        {
            try
            {
                impl->shutdownOnRendererThread();
            }
            catch (...)
            {
            }
        }
    }
    {
        std::lock_guard lock(impl->stateMutex);
        impl->initializationSucceeded = initializationSucceeded;
        impl->initializationDone      = true;
        impl->initializationError     = std::move(initializationError);
        impl->ownedAdmissionBusy      = false;
        if (!initializationSucceeded)
            impl->runtimeFailed = true;
    }
    impl->notifyStream();
    if (!initializationSucceeded)
        return;

    impl->startGpuWake();
#if REREVVED_DEVELOPER
    impl->streamThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    SetThreadDescription(GetCurrentThread(), L"NativeRecorder");
    auto       busySince   = std::chrono::steady_clock::now();
    const auto publishBusy = [&]
    {
        const auto now = std::chrono::steady_clock::now();
        impl->streamBusyNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - busySince).count()), std::memory_order_relaxed);
        busySince = now;
    };
#else
    const auto publishBusy = []
    {
    };
#endif
    for (;;)
    {
        publishBusy();
        std::function<void()> beforeRequest;
        {
            std::lock_guard lock(impl->stateMutex);
            beforeRequest = impl->beforeRequestTestHook;
        }
        if (beforeRequest)
            beforeRequest();
        std::vector<NativeDrawReplayRecipe>                 draws;
        std::filesystem::path                               sampleOutputPath;
        std::optional<NativeDrawStreamOutput>               outputRequest;
        std::optional<NativeRenderFrame>                    renderFrame;
        std::optional<std::promise<NativeDrawReplayResult>> promise;
        std::shared_ptr<Impl::TerminalRequest>              terminal;
        bool                                                deferred = false;
        bool                                                cancel = false, prefixRequest = false;
        bool                                                queuedIntake = false, allowAppend = false, refused = false, refusalBreaksChain = false;
        std::string                                         refusalError;
        std::string                                         retirementError;
        std::uint64_t                                       requestBytes              = 0;
        const auto                                          submittedBeforeRetirement = impl->submittedFrames.size();
        if (submittedBeforeRetirement)
        {
            std::lock_guard lock(impl->stateMutex);
            impl->ownedAdmissionBusy = true;
        }
        if (!impl->retireSubmittedFrames(false, retirementError))
        {
            std::lock_guard lock(impl->stateMutex);
            impl->runtimeFailed = true;
            impl->stopRequested = true;
        }
        if (submittedBeforeRetirement)
        {
            bool refresh = impl->submittedFrames.size() != submittedBeforeRetirement;
            {
                std::lock_guard lock(impl->stateMutex);
                refresh |= !impl->ownedAdmissionSnapshotValid;
                if (!refresh)
                    impl->ownedAdmissionBusy = false;
            }
            if (refresh)
            {
                impl->refreshOwnedAdmission();
                std::lock_guard lock(impl->stateMutex);
                impl->ownedAdmissionBusy = false;
            }
            impl->stateCv.notify_all();
        }
        {
            std::unique_lock lock(impl->stateMutex);
            if (!impl->stopRequested && !impl->drawStreamPending && impl->ownedRefreshRequested)
            {
                impl->ownedAdmissionBusy = true;
                lock.unlock();
                impl->serviceOwnedRefresh();
                {
                    std::lock_guard capacityLock(impl->stateMutex);
                    impl->ownedAdmissionBusy = false;
                }
                impl->stateCv.notify_all();
                continue;
            }
            if (!impl->stopRequested && !impl->drawStreamPending)
            {
                lock.unlock();
                const bool gpuPending = !impl->submittedFrames.empty();
                if (gpuPending)
                {
                    const auto value = impl->submittedFrames.front().fenceValue;
                    if (FAILED(impl->fence->SetEventOnCompletion(value, impl->terminalEvent)))
                    {
                        std::lock_guard failureLock(impl->stateMutex);
                        impl->runtimeFailed = true;
                        impl->stopRequested = true;
                        continue;
                    }
                    if (impl->fence->GetCompletedValue() >= value)
                        continue;
                }
                HANDLE events[] = { impl->requestEvent, impl->terminalEvent };
                publishBusy();
                if (gpuPending)
                {
                    STREAM_STAGE(*impl, StageIdleGpu);
                    WaitForMultipleObjects(2, events, FALSE, INFINITE);
                    if (impl->fence->GetCompletedValue() >= impl->submittedFrames.front().fenceValue)
                        impl->notifyCompletion();
                }
                else
                {
                    STREAM_STAGE(*impl, StageIdle);
                    WaitForMultipleObjects(2, events, FALSE, INFINITE);
                }
#if REREVVED_DEVELOPER
                busySince = std::chrono::steady_clock::now();
#endif
                continue;
            }
            if (impl->stopRequested && !impl->drawStreamPending)
                break;
            if (impl->drawStreamSlotFilled())
            {
                draws                  = std::move(impl->drawStreamDraws);
                sampleOutputPath       = std::move(impl->drawStreamSampleOutputPath);
                outputRequest          = std::move(impl->drawStreamOutput);
                renderFrame            = std::exchange(impl->drawStreamRenderFrame, std::nullopt);
                prefixRequest          = std::exchange(impl->drawStreamPrefixRequest, false);
                promise                = std::exchange(impl->drawStreamPromise, std::nullopt);
                terminal               = std::exchange(impl->drawStreamTerminal, {});
                impl->recordingImports = std::exchange(impl->drawStreamImports, {});
                requestBytes           = std::exchange(impl->directAdmittedBytes, 0);
            }
            else
            {
                auto& queued = impl->drawStreamQueue.front();
                requestBytes = queued.directBytes;
                renderFrame.emplace(std::move(queued.frame));
                prefixRequest = queued.prefix;
                allowAppend   = queued.allowAppend;
                promise       = std::move(queued.promise);
                terminal      = std::move(queued.terminal);
                impl->drawStreamQueue.pop_front();
                queuedIntake = true;
            }
            impl->drawStreamPending = !impl->drawStreamQueue.empty();
            if (impl->stopRequested)
                cancel = true;
            else
            {
                impl->drawStreamInFlight      = true;
                impl->frameRecordingCancelled = false;
                if (queuedIntake)
                {
                    STREAM_STAGE(*impl, StageAdmission);
                    Impl::FrameImports imports;
                    bool               admitted = false;
                    if (prefixRequest && !allowAppend && impl->drawStreamHasPrefix)
                        refusalError = "native D3D12 draw stream is unavailable or owns an unfinished prefix";
                    else if (!prefixRequest && renderFrame->continuedPrefixPasses && !impl->joinRecordedPrefix(*renderFrame, lock, refusalError))
                        refusalBreaksChain = true;
                    else
                    {
                        if (!prefixRequest && renderFrame->continuedPrefixPasses)
                            requestBytes += std::exchange(impl->directChainBytes, 0);
                        const auto chainBytes = prefixRequest ? detail::OwnedAdd(impl->directChainBytes, requestBytes) : requestBytes;
                        if (impl->directStream && chainBytes > Impl::kOwnedByteBound)
                            refusalError = "native render frame retained input capacities exceed the owned byte bound";
                        else
                            admitted = (!terminal || impl->admitTerminalInputs(*renderFrame, lock, refusalError, true)) &&
                                       impl->awaitOwnedAdmission(*renderFrame, imports, lock, refusalError, terminal != nullptr, true);
                        refusalBreaksChain = !admitted && (prefixRequest || impl->drawStreamHasPrefix);
                    }
                    if (impl->stopRequested)
                        cancel = true;
                    else if (!admitted)
                    {
                        refused = true;
                        impl->rebuildQueuedPrefixOpen();
                    }
                    else
                    {
                        impl->recordingImports = std::move(imports);
                        if (prefixRequest)
                            impl->drawStreamHasPrefix = true;
                    }
                }
                else if (impl->directStream && renderFrame)
                {
                    const auto chainBytes = prefixRequest ? detail::OwnedAdd(impl->directChainBytes, requestBytes)
                                                          : detail::OwnedAdd(requestBytes, renderFrame->continuedPrefixPasses ? impl->directChainBytes : 0);
                    if (chainBytes > Impl::kOwnedByteBound)
                    {
                        refused            = true;
                        refusalError       = "native render frame retained input capacities exceed the owned byte bound";
                        refusalBreaksChain = true;
                    }
                }
                if (!cancel && !refused)
                    impl->activeTerminalRequest = terminal;
            }
            impl->directInFlightTerminal = !prefixRequest;
        }
        impl->notifyStream();

        NativeDrawReplayResult result;
        result.outputPath = sampleOutputPath.empty() && outputRequest
                                ? outputRequest->outputPath
                                : sampleOutputPath;
        if (cancel)
        {
            result.error = "native draw stream stopped before frame submission";
        }
        else if (refused)
        {
            result.error = std::move(refusalError);
        }
        else if (renderFrame || impl->awaitFrameGpuOutputs(result.error))
        {
            try
            {
                impl->recordingFrameLease = renderFrame ? &*renderFrame : nullptr;
                if (renderFrame)
                {
                    STREAM_STAGE(*impl, StageFrameSetup);
                    const bool tickPools = !prefixRequest && !renderFrame->retainOnly;
                    if (tickPools)
                        impl->settlePoolReturns();
                    const auto forecast = [&]
                    {
                        STREAM_STAGE(*impl, StageForecast);
                        return impl->frameMetadataReservation(*renderFrame);
                    }();
                    bool available                  = true;
                    impl->ownedRecordingReservation = forecast.metadata;
                    const bool deferrable           = terminal && !renderFrame->returnResolvedOutput && renderFrame->outputPath.empty();
                    if (!deferrable && !prefixRequest)
                        while (available && !impl->submittedFrames.empty())
                            available = impl->retireSubmittedFrames(true, result.error);
                    const bool activeSubmitted = std::any_of(impl->submittedFrames.begin(), impl->submittedFrames.end(), [&](const auto& submitted)
                                                             {
                                                                 return submitted.context == impl->activeFrameContext;
                                                             });
                    if (available && (activeSubmitted || !impl->recordedRenderPrefix))
                        available = impl->acquireFrameContext(result.error);
                    if (available)
                    {
                        impl->recordingTerminalRequest = terminal;
                        impl->deferFrameCompletion     = deferrable;

                        struct PacketScope
                        {
                            Impl* renderer;
                            bool  open = true;

                            void end(bool success)
                            {
                                if (open)
                                {
                                    open = false;
                                    renderer->endResidencyPacket(success);
                                }
                            }

                            ~PacketScope()
                            {
                                end(false);
                            }
                        } packetScope{ impl.get() };

                        impl->beginResidencyPacket();
                        result = prefixRequest ? impl->recordRenderFramePrefix(*renderFrame) : impl->executeRenderFrame(*renderFrame);
                        packetScope.end(result.success);
                        if (tickPools && result.success)
                            impl->endPoolFrame();
#if REREVVED_DEVELOPER
                        result.recordedNanoseconds = diagnostics::WaitWindows::Now();
                        if (!prefixRequest && result.success)
                            impl->markGpuTimeFrame();
#endif
                        if (terminal && result.success && impl->deferFrameCompletion)
                        {
                            terminal->submitted.store(true);
                            impl->submittedFrames.push_back({ impl->activeFrameContext, impl->replayFenceValue, renderFrame->textures, terminal, result, impl->submittedGpuOutput, std::move(impl->submittedRawReadback), impl->submittedRawFootprint, impl->submittedRawBytes });
                            deferred = true;
                        }
                        impl->deferFrameCompletion = false;
                        impl->recordingTerminalRequest.reset();
                    }
                }
                else
                {
                    while (!impl->submittedFrames.empty())
                        if (!impl->retireSubmittedFrames(true, result.error))
                            break;
                    impl->ownedRawOwnerOccurrences = 0;
                    for (const auto& draw : draws)
                        impl->ownedRawOwnerOccurrences = detail::OwnedAdd(impl->ownedRawOwnerOccurrences, detail::OwnedAdd(6, detail::OwnedMultiply(3, draw.textures.size())));
                    const bool                readback = !sampleOutputPath.empty() || outputRequest.has_value();
                    std::vector<std::uint8_t> output;
                    for (std::size_t index = 0; index < draws.size(); ++index)
                    {
                        const bool last   = index + 1 == draws.size();
                        const auto replay = impl->executeOffscreenReplayOnRendererThread(
                            draws[index],
                            index != 0,
                            last && readback,
                            outputRequest && last ? &outputRequest->gammaTable : nullptr,
                            readback && last ? &output : nullptr,
                            index % kReplayBatchDraws,
                            last || (index + 1) % kReplayBatchDraws == 0);
                        if (!replay.success)
                        {
                            result.error = "native draw stream draw " + std::to_string(index) + ": " + replay.error;
                            break;
                        }
                        if (!last)
                            continue;

                        if (readback)
                        {
                            const auto planeBytes     = static_cast<std::size_t>(draws[index].width) *
                                                        draws[index].height * 4U;
                            const auto colorBytes     = planeBytes * 2U;
                            const auto expectedPlanes = (draws[index].depth.enabled ? 4U : 2U) +
                                                        (outputRequest ? 1U : 0U);
                            if (output.size() != planeBytes * expectedPlanes)
                            {
                                result.error = "native draw stream readback has an incomplete sample layout";
                                break;
                            }
                            if (!sampleOutputPath.empty())
                            {
                                std::ofstream file(sampleOutputPath, std::ios::binary | std::ios::noreplace);
                                if (!file)
                                {
                                    result.error = "could not open native draw stream sample output";
                                    break;
                                }
                                file.write(reinterpret_cast<const char*>(output.data()),
                                           static_cast<std::streamsize>(colorBytes));
                                file.flush();
                                file.close();
                                if (!file)
                                {
                                    result.error = "could not write native draw stream sample output";
                                    break;
                                }
                            }
                            if (outputRequest && !outputRequest->outputPath.empty())
                            {
                                const auto    gammaOffset = planeBytes * (expectedPlanes - 1U);
                                std::ofstream file(outputRequest->outputPath,
                                                   std::ios::binary | std::ios::noreplace);
                                if (!file)
                                {
                                    result.error = "could not open native draw stream output";
                                    break;
                                }
                                file.write(reinterpret_cast<const char*>(output.data() + gammaOffset),
                                           static_cast<std::streamsize>(planeBytes));
                                file.flush();
                                file.close();
                                if (!file)
                                {
                                    result.error = "could not write native draw stream output";
                                    break;
                                }
                            }
                            if (outputRequest && outputRequest->returnResolvedOutput)
                            {
                                const auto gammaOffset = planeBytes * (expectedPlanes - 1U);
                                result.resolvedOutput.assign(output.begin() + gammaOffset, output.end());
                            }
                        }
                        result.success              = true;
                        result.completionFenceValue = impl->replayFenceValue;
                    }
                }
            }
            catch (const std::exception& exception)
            {
                result.error = std::string("native draw stream exception: ") + exception.what();
            }
            catch (...)
            {
                result.error = "native draw stream failed with an unknown exception";
            }
        }
        // An observed owner stop cancels recording without poisoning restart.
        // Other failures remain terminal even when Shutdown races with them.
        STREAM_STAGE(*impl, StagePost);
        impl->cancelRecordingCpuReservation();
        draws.clear();
        impl->recordingFrameLease = nullptr;
        if (renderFrame && prefixRequest && result.success)
            impl->holdRecordedPrefixPasses(*renderFrame, result);
        if (prefixRequest && result.success && result.completionFenceValue)
            impl->queueGpuWake(result.completionFenceValue);
        const bool failed            = !cancel && (!refused || refusalBreaksChain) && !impl->frameRecordingCancelled && !result.success;
        const bool terminalCompleted = renderFrame && !prefixRequest && result.success;
        if (impl->directStream)
        {
            Impl::RetiredDeleter::Retired retired;
            {
                std::lock_guard lock(impl->stateMutex);
                if (prefixRequest && result.success)
                    impl->directChainBytes += requestBytes;
                else
                    retired.charge = requestBytes;
                if (terminalCompleted || failed)
                    retired.charge += std::exchange(impl->directChainBytes, 0);
                impl->directDeleterBytes.fetch_add(retired.charge, std::memory_order_relaxed);
            }
            impl->refreshDirectStructure();
            const auto charge = retired.charge;
            retired.frame     = std::move(renderFrame);
            retired.terminal  = !prefixRequest;
            if (terminalCompleted)
                retired.prefix = std::move(impl->recordedRenderPrefix);
            try
            {
                impl->retiredDeleter.Push(std::move(retired));
            }
            catch (...)
            {
                impl->releaseDirect(charge);
            }
        }
        renderFrame.reset();
        if (terminalCompleted)
        {
            impl->recordedRenderPrefix.reset();
#if REREVVED_DEVELOPER
            impl->attachmentMissFrames.fetch_add(1, std::memory_order_relaxed);
#endif
        }
        impl->recordingImports.clear();
        impl->ownedRecordingReservation = 0;
        impl->ownedRawOwnerOccurrences  = 0;
        impl->refreshOwnedAdmission();
        {
            std::lock_guard lock(impl->stateMutex);
            if (terminalCompleted)
                impl->drawStreamHasPrefix = false;
            if (failed)
            {
                impl->runtimeFailed = true;
                impl->stopRequested = true;
            }
            if (impl->directStream)
            {
                impl->directInFlightTerminal = false;
                impl->publishDirectCharge();
            }
            if (!result.success)
                result.submittedFenceValue = refused ? 0 : impl->replayFenceValue;
            if (promise)
                promise->set_value(std::move(result));
            if (terminal)
            {
                auto recordingResult                 = result;
                recordingResult.completionFenceValue = 0;
                recordingResult.presenterToken       = 0;
                recordingResult.gpuOutputTicket.reset();
                recordingResult.resolvedOutput.clear();
                terminal->SetRecording(std::move(recordingResult));
                if (!deferred)
                    terminal->SetCompletion(std::move(result));
            }
            impl->activeTerminalRequest.reset();
            if (failed)
                impl->cancelQueuedRequests();
            if (!impl->directStream && impl->submittedFrames.empty() && !impl->drawStreamHasPrefix && !impl->drawStreamPending && !impl->admissionImports && !impl->ownedRefreshRequested && impl->ownedAdmissionSnapshotValid)
            {
                const auto live = impl->ownedHeap.live.load(std::memory_order_relaxed);
                impl->ownedAdmissionBytes -= impl->ownedHeap.limit - live;
                impl->ownedHeap.limit      = live;
                impl->ownedMaintenanceWork = 0;
                impl->publishOwnedCharge();
            }
            impl->drawStreamInFlight = false;
        }
        impl->notifyStream();
        impl->notifyCompletion();
        if (failed)
            break;
    }
    publishBusy();
    impl->stopGpuWake();
    impl->retiredDeleter.Drain();
    std::string terminalError;
    while (!impl->submittedFrames.empty())
        if (!impl->retireSubmittedFrames(true, terminalError))
            break;
    for (auto& submitted : impl->submittedFrames)
    {
        NativeDrawReplayResult failed;
        failed.error               = terminalError.empty() ? "native terminal completion was not proved" : terminalError;
        failed.submittedFenceValue = submitted.fenceValue;
        submitted.request->SetCompletion(std::move(failed));
    }
    impl->shutdownOnRendererThread();
#else
    {
        std::lock_guard lock(impl->stateMutex);
        impl->initializationSucceeded = false;
        impl->initializationDone      = true;
        impl->runtimeFailed           = true;
    }
    impl->notifyStream();
#endif
    impl->initialized.store(false, std::memory_order_release);
}

void NativeRendererD3D12::frameReplayThreadMain(
    NativeFrameReplayRecipe              recipe,
    std::promise<NativeDrawReplayResult> resultPromise)
{
    NativeDrawReplayResult result;
    result.outputPath = recipe.outputPath;
#if defined(_WIN32)
    try
    {
        const auto execute = [&]() -> bool
        {
            if (!impl->initializeHeadlessOnRendererThread(640, 720))
            {
                result.error = "headless frame D3D12 initialization failed";
                return false;
            }
            impl->ownedRawOwnerOccurrences = 0;
            for (const auto& half : recipe.halves)
                for (const auto& draw : half)
                    impl->ownedRawOwnerOccurrences = detail::OwnedAdd(impl->ownedRawOwnerOccurrences, detail::OwnedAdd(6, detail::OwnedMultiply(3, draw.textures.size())));
            constexpr std::size_t     planeBytes = 640U * 720U * 4U;
            std::vector<std::uint8_t> finalImage(planeBytes * 2);
            std::vector<std::uint8_t> samples;
            if (!recipe.sampleOutputPath.empty())
                samples.resize(planeBytes * 4);
            for (std::size_t half = 0; half < recipe.halves.size(); ++half)
            {
                const auto& draws = recipe.halves[half];
                for (std::size_t index = 0; index < draws.size(); ++index)
                {
                    const bool                last = index + 1 == draws.size();
                    std::vector<std::uint8_t> output;
                    const auto                drawResult = impl->executeOffscreenReplayOnRendererThread(
                        draws[index], index != 0, last, last ? &recipe.gammaTable : nullptr, &output, index % kReplayBatchDraws, last || (index + 1) % kReplayBatchDraws == 0);
                    if (!drawResult.success)
                    {
                        result.error = "frame half " + std::to_string(half) + " draw " +
                                       std::to_string(index) + ": " + drawResult.error;
                        return false;
                    }
                    if (!last)
                        continue;
                    const auto expectedPlanes = draws[index].depth.enabled ? 5U : 3U;
                    if (output.size() != planeBytes * expectedPlanes)
                    {
                        result.error = "native frame readback has an unexpected plane layout";
                        return false;
                    }
                    if (!samples.empty())
                        std::memcpy(samples.data() + half * planeBytes * 2, output.data(), planeBytes * 2);
                    const auto* gammaImage = output.data() + planeBytes * (expectedPlanes - 1);
                    for (std::size_t y = 0; y < 720; ++y)
                        std::memcpy(finalImage.data() + (y * 1280 + half * 640) * 4,
                                    gammaImage + y * 640 * 4,
                                    640 * 4);
                }
            }
            const auto write = [&](const std::filesystem::path&     path,
                                   const std::vector<std::uint8_t>& bytes)
            {
                std::ofstream file(path, std::ios::binary | std::ios::trunc);
                file.write(reinterpret_cast<const char*>(bytes.data()),
                           static_cast<std::streamsize>(bytes.size()));
                file.flush();
                file.close();
                return bool(file);
            };
            if ((!samples.empty() && !write(recipe.sampleOutputPath, samples)) ||
                (!recipe.outputPath.empty() && !write(recipe.outputPath, finalImage)))
            {
                result.error = "could not write native frame output";
                return false;
            }
            if (recipe.returnResolvedOutput)
                result.resolvedOutput = std::move(finalImage);
            result.completionFenceValue = impl->replayFenceValue;
            return true;
        };
        result.success = execute();
    }
    catch (const std::exception& exception)
    {
        result.error = std::string("native frame exception: ") + exception.what();
    }
    catch (...)
    {
        result.error = "native frame failed with an unknown exception";
    }
    impl->shutdownOnRendererThread();
#else
    result.error = "native D3D12 replay requires Windows";
#endif
    resultPromise.set_value(std::move(result));
}

void NativeRendererD3D12::handleRendererFailure()
{
    std::function<void()> requestQuit;
    {
        std::lock_guard lock(impl->stateMutex);
        if (impl->runtimeFailed)
        {
            return;
        }
        impl->runtimeFailed = true;
        impl->stopRequested = true;
        requestQuit         = impl->requestDeferredQuit;
    }
    REXLOG_ERROR("Native D3D12 renderer entered terminal failure; requesting deferred quit");
    impl->notifyStream();
    if (requestQuit)
    {
        requestQuit();
    }
}

bool NativeRendererD3D12::Initialize(rex::ui::Window& window)
{
#if !defined(_WIN32)
    (void)window;
    REXLOG_ERROR("The native renderer currently requires Windows D3D12");
    return false;
#else
    {
        std::lock_guard lock(impl->stateMutex);
        if (impl->drawStreamStarted)
        {
            REXLOG_ERROR("Native D3D12 cannot initialize a window while a headless draw stream is active");
            return false;
        }
    }
    if (impl->initialized.load(std::memory_order_acquire))
    {
        return true;
    }
    if (impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
    {
        REXLOG_ERROR("Native D3D12 cannot reinitialize after abandoning in-flight GPU objects");
        return false;
    }
    if (impl->rendererThread.joinable())
    {
        impl->rendererThread.join();
    }

    const HWND hwnd   = static_cast<HWND>(window.GetNativeWindowHandle());
    const auto width  = window.GetActualPhysicalWidth();
    const auto height = window.GetActualPhysicalHeight();
    if (!hwnd)
    {
        REXLOG_ERROR("Native D3D12 could not acquire the ReRevved HWND surface");
        return false;
    }
    if (width == 0 || height == 0)
    {
        REXLOG_ERROR("Native D3D12 surface has no drawable pixel extent");
        return false;
    }

    ResetGuestDevicePublication();
    ResetGuestTextureObservation();
    auto* appContext = &window.app_context();
    {
        std::lock_guard lock(impl->stateMutex);
        impl->stopRequested           = false;
        impl->initializationDone      = false;
        impl->initializationSucceeded = false;
        impl->resizePending           = false;
        impl->requestedWidth          = width;
        impl->requestedHeight         = height;
        impl->runtimeFailed           = false;
        impl->requestDeferredQuit     = [appContext]()
        {
            appContext->RequestDeferredQuit();
        };
    }

    impl->rendererThread = std::thread(
        &NativeRendererD3D12::rendererThreadMain,
        this,
        reinterpret_cast<std::uintptr_t>(hwnd),
        width,
        height);
    {
        std::unique_lock lock(impl->stateMutex);
        impl->stateCv.wait(lock, [this]()
                           {
                               return impl->initializationDone;
                           });
        if (!impl->initializationSucceeded)
        {
            lock.unlock();
            impl->rendererThread.join();
            return false;
        }
    }
    return true;
#endif
}

void NativeRendererD3D12::ConfigureReplayDiagnostics()
{
#if defined(_WIN32)
    enableReplayDebugLayer();
    enableDred();
#endif
}

NativeDrawReplayCacheStats NativeRendererD3D12::ReplayCacheStats() const noexcept
{
#if !defined(_WIN32)
    return {};
#else
    NativeDrawReplayCacheStats stats;
    stats.helperShaderCompilations       = impl->replayHelperShaderCompilations.load(std::memory_order_relaxed);
    stats.rootSignatureCreations         = impl->replayRootSignatureCreations.load(std::memory_order_relaxed);
    stats.pipelineCreations              = impl->replayPipelineCreations.load(std::memory_order_relaxed);
    stats.descriptorHeapCreations        = impl->replayDescriptorHeapCreations.load(std::memory_order_relaxed);
    stats.immutableConstantCreations     = impl->replayImmutableConstantCreations.load(std::memory_order_relaxed);
    stats.outputBundleCreations          = impl->replayOutputBundleCreations.load(std::memory_order_relaxed);
    stats.outputBundleReuses             = impl->replayOutputBundleReuses.load(std::memory_order_relaxed);
    stats.drawUploadCreations            = impl->replayDrawUploadCreations.load(std::memory_order_relaxed);
    stats.drawUploadReuses               = impl->replayDrawUploadReuses.load(std::memory_order_relaxed);
    stats.textureCreations               = impl->replayTextureCreations.load(std::memory_order_relaxed);
    stats.textureReuses                  = impl->replayTextureReuses.load(std::memory_order_relaxed);
    stats.textureUploadCreations         = impl->replayTextureUploadCreations.load(std::memory_order_relaxed);
    stats.textureUploadReuses            = impl->replayTextureUploadReuses.load(std::memory_order_relaxed);
    stats.colorTargetCreations           = impl->replayColorTargetCreations.load(std::memory_order_relaxed);
    stats.colorTargetReuses              = impl->replayColorTargetReuses.load(std::memory_order_relaxed);
    stats.depthTargetCreations           = impl->replayDepthTargetCreations.load(std::memory_order_relaxed);
    stats.depthTargetReuses              = impl->replayDepthTargetReuses.load(std::memory_order_relaxed);
    stats.frameAttachmentReuses          = impl->frameAttachmentReuses.load(std::memory_order_relaxed);
    stats.frameAttachmentByteBound       = impl->frameAttachmentByteBound.load(std::memory_order_relaxed);
    stats.texturePayloadReuses           = impl->replayTexturePayloadReuses.load(std::memory_order_relaxed);
    stats.texturePayloadBytes            = impl->frameCpuTexturePayloadBytes.load(std::memory_order_relaxed);
    stats.texturePreparationCreations    = impl->replayTexturePreparationCreations.load(std::memory_order_relaxed);
    stats.textureVersionReuses           = impl->replayTextureVersionReuses.load(std::memory_order_relaxed);
    stats.descriptorReuses               = impl->replayDescriptorReuses.load(std::memory_order_relaxed);
    stats.textureContentReuses           = impl->replayTextureContentReuses.load(std::memory_order_relaxed);
    stats.samplerTables                  = impl->replaySamplerTables.load(std::memory_order_relaxed);
    stats.samplerTableHits               = impl->replaySamplerTableHits.load(std::memory_order_relaxed);
    stats.samplerTableFlushes            = impl->replaySamplerTableFlushes.load(std::memory_order_relaxed);
    stats.ownedChargeBytes               = impl->ownedChargePublished.load(std::memory_order_relaxed);
    stats.ownedChargePeakBytes           = impl->ownedChargePeak.load(std::memory_order_relaxed);
    const auto attachmentTakes           = impl->attachmentPool.Stats();
    stats.attachmentPoolMisses           = attachmentTakes.misses;
    stats.attachmentPoolEvictedBytes     = attachmentTakes.evictedBytes;
    stats.attachmentPoolAgeEvictions     = attachmentTakes.ageEvictions;
    stats.attachmentPoolReleaseEvictions = attachmentTakes.releaseEvictions;
    stats.frameCommandOwners             = impl->frameCommandOwners;
    stats.attachmentPoolIdlePeakBytes    = impl->attachmentPool.TakeIdlePeakBytes();
    stats.attachmentRetainedPeakBytes    = impl->attachmentRetainedPeak.exchange(0, std::memory_order_relaxed);
    const auto pool                      = impl->uploadPool.Stats();
    stats.uploadPoolHits                 = pool.hits;
    stats.uploadPoolCreations            = pool.creations;
    stats.uploadPoolEvictions            = pool.evictions;
    stats.uploadPoolIdleBytes            = pool.idleBytes;
    stats.uploadPoolLiveBytes            = pool.liveBytes;
    const auto textures                  = impl->texturePool.Stats();
    stats.texturePoolHits                = textures.hits;
    stats.texturePoolEvictions           = textures.evictions;
    stats.texturePoolIdleBytes           = textures.idleBytes;
    stats.texturePoolPendingBytes        = textures.pendingBytes;
    const auto attachments               = impl->attachmentPool.Stats();
    stats.attachmentPoolHits             = attachments.hits;
    stats.attachmentPoolEvictions        = attachments.evictions;
    stats.attachmentPoolIdleBytes        = attachments.idleBytes;
    const auto resolves                  = impl->resolvePool.Stats();
    stats.resolvePoolHits                = resolves.hits;
    stats.resolvePoolEvictions           = resolves.evictions;
    stats.resolvePoolIdleBytes           = resolves.idleBytes;
    stats.resolvePoolPendingBytes        = resolves.pendingBytes;
    const auto readbacks                 = impl->readbackPool.Stats();
    stats.readbackCreations              = impl->readbackCreations.load(std::memory_order_relaxed);
    stats.readbackPoolHits               = readbacks.hits;
    stats.readbackPoolEvictions          = readbacks.evictions;
    stats.readbackPoolIdleBytes          = readbacks.idleBytes;
    stats.readbackPoolPendingBytes       = readbacks.pendingBytes;
    const auto surfaces                  = impl->surfacePool.Stats();
    stats.surfaceTextureCreations        = impl->surfaceCreations.load(std::memory_order_relaxed);
    stats.surfaceTextureDestroys         = impl->surfaceCounts->destroyed.load(std::memory_order_relaxed);
    stats.surfacePoolHits                = surfaces.hits;
    stats.surfacePoolReturns             = surfaces.returns;
    stats.surfacePoolEvictions           = surfaces.evictions;
    stats.surfacePoolIdleBytes           = surfaces.idleBytes;
    stats.surfacePoolPendingBytes        = surfaces.pendingBytes;
    stats.versionTextureHits             = impl->versionTextureHits.load(std::memory_order_relaxed);
    stats.versionTextureUploads          = impl->versionTextureUploads.load(std::memory_order_relaxed);
    stats.versionTextureEvictions        = impl->versionTextureEvictions.load(std::memory_order_relaxed);
    stats.versionTextureBytes            = impl->versionTextureHeldBytes.load(std::memory_order_relaxed);
    stats.poolFrameTicks                 = impl->poolFrameTicks.load(std::memory_order_relaxed);
#if REREVVED_DEVELOPER
    for (std::size_t site = 0; site < stats.attachmentSiteMisses.size(); ++site)
        stats.attachmentSiteMisses[site] = impl->attachmentSiteMisses[site].load(std::memory_order_relaxed);
    static_assert(NativeDrawReplayCacheStats::kAttachmentMissGaps.size() == kPoolMissGapBuckets);
    std::array<PoolMissLog<PooledTextureKey>::Entry, std::tuple_size_v<decltype(stats.attachmentMissShapes)>> missed;
    impl->attachmentMisses.Top(missed, stats.attachmentMissUntracked);
    for (std::size_t index = 0; index < missed.size(); ++index)
    {
        const auto& entry                 = missed[index];
        stats.attachmentMissShapes[index] = { static_cast<std::uint32_t>(entry.key.width), entry.key.height, entry.key.samples, entry.key.format, entry.key.flags, entry.key.castable, entry.misses, entry.gaps };
    }
    stats.attachmentMissFrames = impl->attachmentMissFrames.load(std::memory_order_relaxed);
#endif
    return stats;
#endif
}

namespace
{

std::atomic<std::size_t> defaultDrawStreamQueueDepth{ 1 };
std::atomic<bool>        defaultDirectStream{ false };
// 0 keeps the stream's own default.
std::atomic<std::size_t> defaultDirectHeldTerminals{ 0 };
// 0 keeps kDefaultFrameCommandBatches.
std::atomic<std::uint32_t> defaultFrameCommandOwners{ 0 };

std::size_t frameCommandOwnersDefault() noexcept
{
    const auto count = defaultFrameCommandOwners.load(std::memory_order_relaxed);
    return count ? count : kDefaultFrameCommandBatches;
}

} // namespace

void NativeRendererD3D12::SetDefaultDrawStreamQueueDepth(std::size_t depth) noexcept
{
    defaultDrawStreamQueueDepth.store(depth, std::memory_order_relaxed);
}

void NativeRendererD3D12::SetDefaultDirectStream(bool enabled) noexcept
{
    defaultDirectStream.store(enabled, std::memory_order_relaxed);
}

void NativeRendererD3D12::SetCompletionNotify(std::function<void()> notify)
{
    impl->completionNotify.store(notify ? std::make_shared<const std::function<void()>>(std::move(notify)) : nullptr, std::memory_order_release);
}

void NativeRendererD3D12::SetDefaultDirectHeldTerminals(std::size_t count) noexcept
{
    defaultDirectHeldTerminals.store(std::clamp<std::size_t>(count, 1, 4), std::memory_order_relaxed);
}

void NativeRendererD3D12::SetDefaultFrameCommandOwners(std::uint32_t count) noexcept
{
    defaultFrameCommandOwners.store(count ? std::clamp<std::uint32_t>(count, kDefaultFrameCommandBatches, kMaxFrameCommandBatches) : 0, std::memory_order_relaxed);
}

NativeDrawReplayCounts NativeRendererD3D12::ReplayCounts() const noexcept
{
    NativeDrawReplayCounts counts;
    counts.recordedDraws    = impl->replayRecordedDraws.load(std::memory_order_relaxed);
    counts.queueSubmissions = impl->replayQueueSubmissions.load(std::memory_order_relaxed);
    counts.chunkSubmissions = impl->replayChunkSubmissions.load(std::memory_order_relaxed);
    return counts;
}

#if REREVVED_DEVELOPER
bool NativeRendererD3D12::gpuTimeQueriesCreatedForTesting() const noexcept
{
    return impl->gpuTimeHeap != nullptr;
}

void NativeRendererD3D12::SetPipelineTiming(bool enabled) noexcept
{
    impl->replayPipelineTiming.store(enabled, std::memory_order_relaxed);
    impl->stageEpoch.fetch_add(1, std::memory_order_relaxed);
}

NativeDrawReplayTimingStats NativeRendererD3D12::ReplayTimingStats() const noexcept
{
#if !defined(_WIN32)
    return {};
#else
    NativeDrawReplayTimingStats stats;
    std::lock_guard             timingLock(impl->replayTimingMutex);
    stats.recordedDraws           = impl->replayRecordedDraws.load(std::memory_order_relaxed);
    stats.queueSubmissions        = impl->replayQueueSubmissions.load(std::memory_order_relaxed);
    stats.chunkSubmissions        = impl->replayChunkSubmissions.load(std::memory_order_relaxed);
    stats.streamBusyNanoseconds   = impl->streamBusyNanoseconds.load(std::memory_order_relaxed);
    stats.completionGpuWakes      = impl->completionGpuWakes.load(std::memory_order_relaxed);
    stats.completionOtherNotifies = impl->completionOtherNotifies.load(std::memory_order_relaxed);
    stats.streamThreadId          = impl->streamThreadId.load(std::memory_order_relaxed);
    for (std::size_t stage = 0; stage < stats.constantRepeatPreviousBytes.size(); ++stage)
    {
        stats.constantRepeatPreviousBytes[stage] = impl->replayConstantRepeatPreviousBytes[stage].load(std::memory_order_relaxed);
        stats.constantRepeatChunkBytes[stage]    = impl->replayConstantRepeatChunkBytes[stage].load(std::memory_order_relaxed);
    }
    stats.textureDescriptorReuses = impl->replayTextureDescriptorReuses.load(std::memory_order_relaxed);
    stats.textureSrvWrites        = impl->replayTextureSrvWrites.load(std::memory_order_relaxed);
    stats.rtvWrites               = impl->replayRtvWrites.load(std::memory_order_relaxed);
    stats.srvTableReuses          = impl->replaySrvTableReuses.load(std::memory_order_relaxed);
    stats.textureSetMemoHits      = impl->replayTextureSetMemoHits.load(std::memory_order_relaxed);
    stats.forecastVerified        = impl->replayForecastVerified.load(std::memory_order_relaxed);
    stats.forecastMismatches      = impl->replayForecastMismatches.load(std::memory_order_relaxed);
    for (std::size_t kind = 0; kind < stats.residentGeometryBytes.size(); ++kind)
        stats.residentGeometryBytes[kind] = impl->replayResidentGeometryBytes[kind].load(std::memory_order_relaxed);
    stats.recordingNanoseconds = impl->replayRecordingNanoseconds.load(std::memory_order_relaxed);
    for (std::size_t phase = 0; phase < stats.recordingPhaseNanoseconds.size(); ++phase)
        stats.recordingPhaseNanoseconds[phase] = impl->replayRecordingPhaseNanoseconds[phase].load(std::memory_order_relaxed);
    for (std::size_t kind = 0; kind < stats.drawUploadBytes.size(); ++kind)
        stats.drawUploadBytes[kind] = impl->replayDrawUploadBytes[kind].load(std::memory_order_relaxed);
    stats.texturePrepareNanoseconds = impl->replayTexturePrepareNanoseconds.load(std::memory_order_relaxed);
    for (std::size_t stage = 0; stage < stats.streamStageNanoseconds.size(); ++stage)
    {
        stats.streamStageNanoseconds[stage]          = impl->replayStageNanoseconds[stage].load(std::memory_order_relaxed);
        stats.streamStageSlotWaitNanoseconds[stage]  = impl->replayStageSlotWaitNanoseconds[stage].load(std::memory_order_relaxed);
        stats.streamStageFenceWaitNanoseconds[stage] = impl->replayStageFenceWaitNanoseconds[stage].load(std::memory_order_relaxed);
    }
    for (std::size_t kind = 0; kind < stats.uploadSplitNanoseconds.size(); ++kind)
        stats.uploadSplitNanoseconds[kind] = impl->replayUploadSplitNanoseconds[kind].load(std::memory_order_relaxed);
    for (std::size_t kind = 0; kind < stats.bindCounts.size(); ++kind)
    {
        stats.bindCounts[kind]  = impl->replayBindCounts[kind].load(std::memory_order_relaxed);
        stats.bindRepeats[kind] = impl->replayBindRepeats[kind].load(std::memory_order_relaxed);
        stats.bindSkips[kind]   = impl->replayBindSkips[kind].load(std::memory_order_relaxed);
    }
    stats.gpuNanoseconds      = impl->replayGpuNanoseconds.load(std::memory_order_relaxed);
    stats.gpuSubmissions      = impl->replayGpuSubmissions.load(std::memory_order_relaxed);
    stats.gpuFrames           = impl->replayGpuFrames.load(std::memory_order_relaxed);
    stats.pipelineLookups     = impl->replayPipelineLookups.load(std::memory_order_relaxed);
    stats.pipelineLookupSteps = impl->replayPipelineLookupSteps.load(std::memory_order_relaxed);
    for (std::size_t outcome = 0; outcome < stats.textureOutcomes.size(); ++outcome)
    {
        stats.textureOutcomes[outcome]     = impl->replayTextureOutcomes[outcome].load(std::memory_order_relaxed);
        stats.textureOutcomeBytes[outcome] = impl->replayTextureOutcomeBytes[outcome].load(std::memory_order_relaxed);
    }
    stats.fenceWaitNanoseconds         = impl->replayFenceWaitNanoseconds.load(std::memory_order_relaxed);
    stats.textureUploadNanoseconds     = impl->replayTextureUploadNanoseconds.load(std::memory_order_relaxed);
    stats.drawUploadNanoseconds        = impl->replayDrawUploadNanoseconds.load(std::memory_order_relaxed);
    stats.pipelineNanoseconds          = impl->replayPipelineNanoseconds.load(std::memory_order_relaxed);
    stats.surfaceConversions           = impl->surfaceConversions.load(std::memory_order_relaxed);
    stats.surfaceConversionNanoseconds = impl->surfaceConversionNanoseconds.load(std::memory_order_relaxed);
    stats.streamQueueWaits             = impl->streamQueueWaits.load(std::memory_order_relaxed);
    stats.streamQueueWaitNanoseconds   = impl->streamQueueWaitNanoseconds.load(std::memory_order_relaxed);
    for (std::size_t cause = 0; cause < stats.streamQueueCauseWaits.size(); ++cause)
    {
        stats.streamQueueCauseWaits[cause]       = impl->streamQueueCauseWaits[cause].load(std::memory_order_relaxed);
        stats.streamQueueCauseNanoseconds[cause] = impl->streamQueueCauseNanoseconds[cause].load(std::memory_order_relaxed);
    }
    for (std::size_t kind = 0; kind < stats.streamSlotHolds.size(); ++kind)
        stats.streamSlotHolds[kind] = impl->streamSlotHolds[kind].load(std::memory_order_relaxed);
    stats.streamFutureWaits           = impl->streamFutureWaits.load(std::memory_order_relaxed);
    stats.streamFutureWaitNanoseconds = impl->streamFutureWaitNanoseconds.load(std::memory_order_relaxed);
    stats.attachmentCreations         = impl->attachmentCreations.load(std::memory_order_relaxed);
    stats.attachmentCreateNanoseconds = impl->attachmentCreateNanoseconds.load(std::memory_order_relaxed);
    stats.residentHits                = impl->residentHits.load(std::memory_order_relaxed);
    stats.residentBytesAvoided        = impl->residentBytesAvoided.load(std::memory_order_relaxed);
    stats.residentMisses              = impl->residentMisses.load(std::memory_order_relaxed);
    stats.residentCopyBytes           = impl->residentCopyBytes.load(std::memory_order_relaxed);
    stats.residentFallbacks           = impl->residentFallbacks.load(std::memory_order_relaxed);
    for (std::size_t reason = 0; reason < stats.residentFallbackReasons.size(); ++reason)
        stats.residentFallbackReasons[reason] = impl->residentFallbackReasons[reason].load(std::memory_order_relaxed);
    stats.residentEvictions         = impl->residentEvictions.load(std::memory_order_relaxed);
    stats.residentExpiries          = impl->residentExpiries.load(std::memory_order_relaxed);
    stats.residentClears            = impl->residentClears.load(std::memory_order_relaxed);
    stats.residentUploadFailures    = impl->residentUploadFailures.load(std::memory_order_relaxed);
    stats.residentInitFailures      = impl->residentInitFailures.load(std::memory_order_relaxed);
    stats.residentBytes             = impl->residentFootprint.load(std::memory_order_relaxed);
    stats.residentEntries           = impl->residentEntries.load(std::memory_order_relaxed);
    stats.residentPayloadBytes      = impl->residentPayloadBytes.load(std::memory_order_relaxed);
    stats.residentRetiredBytes      = impl->residentRetiredBytes.load(std::memory_order_relaxed);
    stats.residentIndexHits         = impl->residentIndexHits.load(std::memory_order_relaxed);
    stats.residentIndexBytesAvoided = impl->residentIndexBytesAvoided.load(std::memory_order_relaxed);
    stats.residentIndexMisses       = impl->residentIndexMisses.load(std::memory_order_relaxed);
    stats.residentIndexCopyBytes    = impl->residentIndexCopyBytes.load(std::memory_order_relaxed);
    stats.residentIndexFallbacks    = impl->residentIndexFallbacks.load(std::memory_order_relaxed);
    for (std::size_t reason = 0; reason < stats.residentIndexFallbackReasons.size(); ++reason)
        stats.residentIndexFallbackReasons[reason] = impl->residentIndexFallbackReasons[reason].load(std::memory_order_relaxed);
    stats.residentIndexEvictions      = impl->residentIndexEvictions.load(std::memory_order_relaxed);
    stats.residentIndexExpiries       = impl->residentIndexExpiries.load(std::memory_order_relaxed);
    stats.residentIndexClears         = impl->residentIndexClears.load(std::memory_order_relaxed);
    stats.residentIndexUploadFailures = impl->residentIndexUploadFailures.load(std::memory_order_relaxed);
    stats.residentIndexInitFailures   = impl->residentIndexInitFailures.load(std::memory_order_relaxed);
    stats.residentIndexBytes          = impl->residentIndexFootprint.load(std::memory_order_relaxed);
    stats.residentIndexEntries        = impl->residentIndexEntries.load(std::memory_order_relaxed);
    stats.residentIndexPayloadBytes   = impl->residentIndexPayloadBytes.load(std::memory_order_relaxed);
    stats.residentIndexRetiredBytes   = impl->residentIndexRetiredBytes.load(std::memory_order_relaxed);
    return stats;
#endif
}
#endif

NativeDrawReplayResult NativeRendererD3D12::ReplayOffscreen(
    const NativeDrawReplayRecipe& recipe)
{
    NativeDrawReplayResult result;
    result.outputPath = recipe.outputPath;
#if !defined(_WIN32)
    result.error = "native D3D12 replay requires Windows";
    return result;
#else
    std::string validationError;
    if (!ValidateNativeDrawReplayRecipe(recipe, validationError))
    {
        result.error = std::move(validationError);
        return result;
    }
    if (std::any_of(recipe.textures.begin(), recipe.textures.end(), [](const auto& texture)
                    {
                        return texture.frameTextureId != 0;
                    }))
    {
        result.error = "frame texture references require an ordered render frame";
        return result;
    }
    if (recipe.outputPath.empty())
    {
        result.error = "native D3D12 replay output path must be supplied by the caller";
        return result;
    }
    if (impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
    {
        result.error = "native D3D12 cannot replay after abandoning in-flight GPU objects";
        return result;
    }
    if (impl->rendererThread.joinable())
    {
        result.error = "native D3D12 renderer thread is already running";
        return result;
    }
    std::promise<NativeDrawReplayResult> resultPromise;
    auto                                 resultFuture = resultPromise.get_future();
    impl->rendererThread                              = std::thread(
        &NativeRendererD3D12::headlessReplayThreadMain,
        this,
        recipe,
        std::move(resultPromise));
    result = resultFuture.get();
    impl->rendererThread.join();
    return result;
#endif
}

NativeDrawReplayResult NativeRendererD3D12::ReplayFrame(NativeFrameReplayRecipe recipe)
{
    NativeDrawReplayResult result;
    result.outputPath = recipe.outputPath;
    if (!ValidateNativeFrameReplayRecipe(recipe, result.error))
        return result;
    if (recipe.outputPath.empty() && !recipe.returnResolvedOutput)
    {
        result.error = "native frame requires distinct output paths";
        return result;
    }
    std::error_code pathError;
    if (!recipe.outputPath.empty() && !recipe.sampleOutputPath.empty())
    {
        const auto outputCanonical = std::filesystem::weakly_canonical(recipe.outputPath, pathError);
        if (pathError)
        {
            result.error = "native frame output path could not be resolved";
            return result;
        }
        const auto samplesCanonical = std::filesystem::weakly_canonical(recipe.sampleOutputPath, pathError);
#if defined(_WIN32)
        const bool aliases = equivalentWindowsPath(outputCanonical, samplesCanonical);
#else
        const bool aliases = outputCanonical == samplesCanonical;
#endif
        if (pathError || aliases)
        {
            result.error = "native frame requires distinct output paths";
            return result;
        }
    }
    const bool outputExists = !recipe.outputPath.empty() && std::filesystem::exists(recipe.outputPath, pathError);
    if (pathError || outputExists)
    {
        result.error = "native frame output must be a fresh writable path";
        return result;
    }
    if (!recipe.sampleOutputPath.empty())
    {
        const bool samplesExist = std::filesystem::exists(recipe.sampleOutputPath, pathError);
        if (pathError || samplesExist)
        {
            result.error = "native frame sample output must be a fresh writable path";
            return result;
        }
    }
    if (impl->gpuObjectsAbandoned.load(std::memory_order_acquire) || impl->rendererThread.joinable())
    {
        result.error = "native renderer is unavailable for frame replay";
        return result;
    }
    std::promise<NativeDrawReplayResult> promise;
    auto                                 future = promise.get_future();
    impl->rendererThread                        = std::thread(&NativeRendererD3D12::frameReplayThreadMain,
                                                              this,
                                                              std::move(recipe),
                                                              std::move(promise));
    result                                      = future.get();
    impl->rendererThread.join();
    return result;
}

bool NativeRendererD3D12::Resize(std::uint32_t width, std::uint32_t height)
{
    if (width == 0 || height == 0)
    {
        return true;
    }
    std::lock_guard lock(impl->stateMutex);
    if (impl->drawStreamStarted || !impl->initialized.load(std::memory_order_acquire) ||
        impl->stopRequested || impl->runtimeFailed)
    {
        return false;
    }

    // The UI thread only updates this mailbox; the renderer consumes the
    // latest dimensions and performs all DXGI/D3D12 work itself.
    impl->requestedWidth  = width;
    impl->requestedHeight = height;
    impl->resizePending   = true;
    impl->stateCv.notify_one();
    return true;
}

bool NativeRendererD3D12::StartDrawStream(std::string& error, ID3D12Device* sharedDevice, NativeGpuOutputPublisher publisher)
{
    return startDrawStream(error, D3D12GraphicsDevice(sharedDevice), std::move(publisher), {});
}

bool NativeRendererD3D12::StartTitleDrawStream(std::string& error, const NativeGraphicsDevice& sharedDevice, NativeTitleOutputPublisher publisher)
{
    if (!publisher)
    {
        error = "native title draw stream requires a publisher";
        return false;
    }
    return startDrawStream(error, sharedDevice, {}, std::move(publisher));
}

bool NativeRendererD3D12::startDrawStream(std::string& error, const NativeGraphicsDevice& sharedDevice, NativeGpuOutputPublisher publisher, NativeTitleOutputPublisher titlePublisher)
{
    error.clear();
#if !defined(_WIN32)
    (void)sharedDevice;
    (void)publisher;
    (void)titlePublisher;
    error = "native D3D12 draw stream requires Windows";
    return false;
#else
    std::unique_lock lock(impl->stateMutex);
    if (impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
    {
        error = "native D3D12 draw stream cannot start after abandoning GPU objects";
        return false;
    }
    if (impl->runtimeFailed)
    {
        error = "native D3D12 draw stream is in a terminal failure state";
        return false;
    }
    if (impl->rendererThread.joinable() || impl->initialized.load(std::memory_order_acquire))
    {
        error = "native D3D12 renderer has an incompatible active mode";
        return false;
    }
    if ((publisher || titlePublisher) && !sharedDevice.device)
    {
        error = "native GPU output requires an explicit host device";
        return false;
    }
    impl->sharedStreamDevice    = static_cast<ID3D12Device*>(sharedDevice.device);
    impl->streamOutputPublisher = std::move(publisher);
    impl->streamTitlePublisher  = std::move(titlePublisher);

    impl->stopRequested           = false;
    impl->initializationDone      = false;
    impl->initializationSucceeded = false;
    impl->initializationError.clear();
    impl->drawStreamStarted           = true;
    impl->drawStreamPending           = false;
    impl->drawStreamInFlight          = false;
    impl->ownedAdmissionBusy          = true;
    impl->ownedAdmissionSnapshotValid = false;
    impl->ownedScanCeiling            = 0;
    impl->ownedAdmissionFullCount     = 0;
    impl->ownedRefreshRequested       = false;
    impl->ownedCapacityError.clear();
    impl->drawStreamDraws.clear();
    impl->drawStreamSampleOutputPath.clear();
    impl->drawStreamOutput.reset();
    impl->drawStreamRenderFrame.reset();
    impl->drawStreamPrefixRequest = false;
    impl->drawStreamHasPrefix     = false;
    impl->drawStreamPromise.reset();
    impl->drawStreamQueue.clear();
    impl->drawStreamQueueDepth.store(std::max<std::size_t>(1, defaultDrawStreamQueueDepth.load(std::memory_order_relaxed)), std::memory_order_relaxed);
    const bool direct = defaultDirectStream.load(std::memory_order_relaxed);
    if (direct)
        impl->ownedHeap.limit = std::numeric_limits<std::uint64_t>::max();
    else if (impl->directStream)
        impl->ownedHeap.limit = impl->ownedHeap.live.load(std::memory_order_relaxed);
    impl->directStream = direct;
    if (const auto held = defaultDirectHeldTerminals.load(std::memory_order_relaxed))
        impl->directHeldLimit.store(held, std::memory_order_relaxed);
    else
        impl->directHeldLimit.store(Impl::kDirectHeldTerminals, std::memory_order_relaxed);
    impl->directInFlightTerminal = false;
    impl->directAdmittedBytes    = 0;
    impl->directChainBytes       = 0;
    impl->directChargeBytes.store(0, std::memory_order_relaxed);
    impl->directDeleterBytes.store(0, std::memory_order_relaxed);
    impl->directStructureBytes.store(0, std::memory_order_relaxed);
    impl->guestAdmissions  = 0;
    impl->queuedPrefixOpen = false;
    impl->rendererThread   = std::thread(&NativeRendererD3D12::drawStreamThreadMain, this);
    impl->stateCv.wait(lock, [this]()
                       {
                           return impl->initializationDone;
                       });
    if (!impl->initializationSucceeded)
    {
        error = impl->initializationError.empty() ? "headless D3D12 draw stream initialization failed"
                                                  : impl->initializationError;
        lock.unlock();
        impl->rendererThread.join();
        std::lock_guard stateLock(impl->stateMutex);
        impl->drawStreamStarted = false;
        return false;
    }
    return true;
#endif
}

bool NativeRendererD3D12::AwaitGpuOutput(std::string& error, std::uint64_t* copyFenceValue)
{
    error.clear();
#if defined(_WIN32)
    return impl->awaitGpuOutput(true, error, copyFenceValue);
#else
    (void)copyFenceValue;
    error = "native GPU output requires Windows";
    return false;
#endif
}

NativeRendererD3D12::GpuOutputStatus NativeRendererD3D12::PollGpuOutput(const std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>& ticket, std::uint64_t* copyFenceValue)
{
    if (copyFenceValue)
        *copyFenceValue = 0;
#if !defined(_WIN32)
    return GpuOutputStatus::Failed;
#else
    if (!ticket)
        return GpuOutputStatus::Failed;
    using Status = rex::ui::d3d12::GpuGuestOutputTicket::Status;
    switch (ticket->status())
    {
        case Status::kCompleted:
            if (copyFenceValue)
                *copyFenceValue = ticket->copy_fence_value();
            return GpuOutputStatus::Completed;
        case Status::kCanceled:
            return GpuOutputStatus::Canceled;
        case Status::kFailed:
            return GpuOutputStatus::Failed;
        default:
            return GpuOutputStatus::Pending;
    }
#endif
}

bool NativeRendererD3D12::AwaitGpuOutput(const std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>& ticket, std::string& error, std::uint64_t* copyFenceValue)
{
#if !defined(_WIN32)
    error = "native D3D12 GPU output requires Windows";
    return false;
#else
    return awaitGpuOutputTicket(ticket, true, error, copyFenceValue);
#endif
}

NativeRendererD3D12::GpuOutputStatus NativeRendererD3D12::PollGpuOutput(const std::shared_ptr<NativeOutputLease>& lease, std::uint64_t* copySubmissionId)
{
    if (copySubmissionId)
        *copySubmissionId = 0;
    if (!lease)
        return GpuOutputStatus::Failed;
    switch (lease->State())
    {
        case OutputLeaseState::Retired:
            if (copySubmissionId)
                *copySubmissionId = lease->CopySubmissionId();
            return GpuOutputStatus::Completed;
        case OutputLeaseState::Cancelled:
            return GpuOutputStatus::Canceled;
        case OutputLeaseState::Failed:
            return GpuOutputStatus::Failed;
        default:
            return GpuOutputStatus::Pending;
    }
}

bool NativeRendererD3D12::AwaitGpuOutput(const std::shared_ptr<NativeOutputLease>& lease, std::string& error, std::uint64_t* copySubmissionId)
{
#if !defined(_WIN32)
    error = "native D3D12 GPU output requires Windows";
    return false;
#else
    return awaitGpuOutputLease(lease, true, error, copySubmissionId);
#endif
}

NativeDrawReplayResult NativeRendererD3D12::SubmitDrawFrame(
    std::vector<NativeDrawReplayRecipe>   draws,
    const std::filesystem::path&          sampleOutputPath,
    std::optional<NativeDrawStreamOutput> output)
{
    NativeDrawReplayResult result;
    result.outputPath = sampleOutputPath.empty() && output ? output->outputPath : sampleOutputPath;
#if !defined(_WIN32)
    (void)draws;
    (void)sampleOutputPath;
    (void)output;
    result.error = "native D3D12 draw stream requires Windows";
    return result;
#else
    if (!ValidateNativeDrawFrame(draws, result.error))
        return result;
    std::promise<NativeDrawReplayResult> promise;
    auto                                 future = promise.get_future();
    {
        std::unique_lock lock(impl->stateMutex);
        impl->waitCounted(lock, [this]()
                          {
                              return (!impl->drawStreamPending && !impl->drawStreamInFlight && !impl->ownedAdmissionBusy && !impl->admissionImports) ||
                                     !impl->drawStreamStarted || impl->stopRequested ||
                                     impl->runtimeFailed ||
                                     impl->gpuObjectsAbandoned.load(std::memory_order_acquire);
                          });
        if (!impl->drawStreamStarted || !impl->initialized.load(std::memory_order_acquire) ||
            impl->stopRequested || impl->runtimeFailed ||
            impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
        {
            result.error = "native D3D12 draw stream is unavailable";
            return result;
        }
        if (impl->drawStreamHasPrefix)
        {
            result.error = "native draw stream owns an unfinished render-frame prefix";
            return result;
        }
        std::filesystem::path sampleCanonicalPath;
        std::filesystem::path outputCanonicalPath;
        std::error_code       pathError;
        if (!sampleOutputPath.empty())
        {
            sampleCanonicalPath = std::filesystem::weakly_canonical(sampleOutputPath, pathError);
            if (pathError)
            {
                result.error = "native draw stream sample output path could not be resolved";
                return result;
            }
        }
        if (output)
        {
            if (output->outputPath.empty() && !output->returnResolvedOutput)
            {
                result.error = "native draw stream output requires a fresh path or returned pixels";
                return result;
            }
        }
        if (output && !output->outputPath.empty())
        {
            pathError.clear();
            outputCanonicalPath = std::filesystem::weakly_canonical(output->outputPath, pathError);
            if (pathError)
            {
                result.error = "native draw stream output path could not be resolved";
                return result;
            }
            if (!sampleOutputPath.empty() &&
                equivalentWindowsPath(sampleCanonicalPath, outputCanonicalPath))
            {
                result.error = "native draw stream output paths must be distinct";
                return result;
            }
        }
        if (!sampleOutputPath.empty())
        {
            pathError.clear();
            if (std::filesystem::exists(sampleOutputPath, pathError) || pathError)
            {
                result.error = "native draw stream sample output must be a fresh writable path";
                return result;
            }
        }
        if (output && !output->outputPath.empty())
        {
            pathError.clear();
            if (std::filesystem::exists(output->outputPath, pathError) || pathError)
            {
                result.error = "native draw stream output must be a fresh writable path";
                return result;
            }
        }
        // The path is copied before any charge, so nothing after it throws.
        auto          slotSamplePath = sampleOutputPath;
        std::uint64_t directBytes    = 0;
        if (impl->directStream)
        {
            directBytes = impl->directDrawBytes(draws);
            if (!impl->awaitDirectFit(directBytes, lock, result.error))
                return result;
            if (impl->drawStreamHasPrefix)
            {
                result.error = "native draw stream owns an unfinished render-frame prefix";
                return result;
            }
        }
        impl->drawStreamDraws = std::move(draws);
        impl->drawStreamRenderFrame.reset();
        impl->drawStreamSampleOutputPath = std::move(slotSamplePath);
        impl->drawStreamOutput           = std::move(output);
        impl->drawStreamPromise.emplace(std::move(promise));
        if (impl->directStream)
            impl->chargeDirectAdmission(directBytes);
        impl->drawStreamPending = true;
    }
    impl->notifyStream();
    return impl->getCounted(future);
#endif
}

NativeDrawReplayResult NativeRendererD3D12::SubmitRenderFrame(NativeRenderFrame frame)
{
    NativeDrawReplayResult result;
    result.outputPath = frame.outputPath;
#if !defined(_WIN32)
    result.error = "native D3D12 render frames require Windows";
    return result;
#else
    const bool tail = frame.continuedPrefixPasses != 0;
    if (!tail && !ValidateNativeRenderFrame(frame, result.error))
        return result;
    std::promise<NativeDrawReplayResult> promise;
    auto                                 future = promise.get_future();
    if (tail)
    {
        if (frame.typedGuestWords && !impl->castableGuestWords.load(std::memory_order_relaxed))
        {
            result.error = "render frame typed guest-word views need castable storage the device lacks";
            return result;
        }
        std::error_code filesystemError;
        if (!frame.outputPath.empty() && (std::filesystem::exists(frame.outputPath, filesystemError) || filesystemError))
        {
            result.error = "native render frame output must be a fresh writable path";
            return result;
        }
        {
            std::unique_lock lock(impl->stateMutex);
            const auto       directBytes = impl->directStream ? impl->directFrameBytes(frame) : 0;
            bool             tooLarge    = false;
            if (!impl->awaitQueueRoom(lock, false, directBytes, &tooLarge))
            {
                impl->refuseDirect(tooLarge);
                lock.unlock();
                impl->notifyStream();
                result.error = tooLarge ? "native direct stream frame bytes exceed the owned byte bound" : "native D3D12 draw stream is unavailable";
                return result;
            }
            auto& entry       = impl->drawStreamQueue.emplace_back();
            entry.frame       = std::move(frame);
            entry.directBytes = directBytes;
            entry.promise.emplace(std::move(promise));
            impl->reserveDirect(directBytes);
            impl->drawStreamPending = true;
            impl->queuedPrefixOpen  = false;
        }
        impl->notifyStream();
        return impl->getCounted(future);
    }
    {
        std::unique_lock lock(impl->stateMutex);
        impl->waitCounted(lock, [this]()
                          {
                              return (!impl->drawStreamPending && !impl->drawStreamInFlight) || !impl->drawStreamStarted ||
                                     impl->stopRequested || impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire);
                          });
        if (!impl->drawStreamStarted || !impl->initialized.load(std::memory_order_acquire) ||
            impl->stopRequested || impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
        {
            result.error = "native D3D12 draw stream is unavailable";
            return result;
        }
        std::error_code error;
        if (!frame.outputPath.empty() && (std::filesystem::exists(frame.outputPath, error) || error))
        {
            result.error = "native render frame output must be a fresh writable path";
            return result;
        }
        Impl::FrameImports imports;
        if (!impl->awaitOwnedAdmission(frame, imports, lock, result.error))
            return result;
        impl->drawStreamDraws.clear();
        impl->drawStreamSampleOutputPath.clear();
        impl->drawStreamOutput.reset();
        impl->drawStreamRenderFrame.emplace(std::move(frame));
        impl->drawStreamImports = std::move(imports);
        impl->drawStreamPromise.emplace(std::move(promise));
        impl->drawStreamPending = true;
        impl->queuedPrefixOpen  = false;
    }
    impl->notifyStream();
    return impl->getCounted(future);
#endif
}

bool NativeRendererD3D12::QueueRenderFrame(NativeRenderFrame frame, std::shared_ptr<NativeRenderFrameTicket>& ticket, std::string& error)
{
    error.clear();
    ticket.reset();
#if !defined(_WIN32)
    error = "native D3D12 render frames require Windows";
    return false;
#else
    const bool tail = frame.continuedPrefixPasses != 0;
    if (!tail && !ValidateNativeRenderFrame(frame, error))
        return false;
    const bool queued = tail || impl->drawStreamQueueDepth.load(std::memory_order_relaxed) > 1;
    if (queued)
    {
        if (frame.typedGuestWords && !impl->castableGuestWords.load(std::memory_order_relaxed))
        {
            error = "render frame typed guest-word views need castable storage the device lacks";
            return false;
        }
    }
    else
    {
        std::unique_lock lock(impl->stateMutex);
        if (!impl->admitTerminalInputs(frame, lock, error, false))
            return false;
    }
    auto request                = std::make_shared<Impl::TerminalRequest>();
    request->ticket             = std::shared_ptr<NativeRenderFrameTicket>(new NativeRenderFrameTicket);
    request->ticket->recording  = request->recording.get_future().share();
    request->ticket->completion = request->completion.get_future().share();
    if (queued)
    {
        std::error_code filesystemError;
        if (!frame.outputPath.empty() && (std::filesystem::exists(frame.outputPath, filesystemError) || filesystemError))
        {
            error = "native render frame output must be a fresh writable path";
            return false;
        }
        {
            std::unique_lock lock(impl->stateMutex);
            const auto       directBytes = impl->directStream ? impl->directFrameBytes(frame) : 0;
            bool             tooLarge    = false;
            if (!impl->awaitQueueRoom(lock, false, directBytes, &tooLarge))
            {
                impl->refuseDirect(tooLarge && (tail || impl->queuedPrefixOpen));
                lock.unlock();
                impl->notifyStream();
                error = tooLarge ? "native direct stream frame bytes exceed the owned byte bound" : "native D3D12 draw stream is unavailable";
                return false;
            }
            auto& entry       = impl->drawStreamQueue.emplace_back();
            entry.frame       = std::move(frame);
            entry.directBytes = directBytes;
            entry.terminal    = request;
            impl->reserveDirect(directBytes);
            impl->drawStreamPending = true;
            impl->queuedPrefixOpen  = false;
            ticket                  = request->ticket;
        }
        impl->notifyStream();
        return true;
    }
    {
        std::unique_lock lock(impl->stateMutex);
        impl->waitCounted(lock, [this]()
                          {
                              return (!impl->drawStreamPending && !impl->drawStreamInFlight) || !impl->drawStreamStarted ||
                                     impl->stopRequested || impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire);
                          });
        if (!impl->drawStreamStarted || !impl->initialized.load(std::memory_order_acquire) || impl->stopRequested ||
            impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire))
        {
            error = "native D3D12 draw stream is unavailable";
            return false;
        }
        std::error_code filesystemError;
        if (!frame.outputPath.empty() && (std::filesystem::exists(frame.outputPath, filesystemError) || filesystemError))
        {
            error = "native render frame output must be a fresh writable path";
            return false;
        }
        Impl::FrameImports imports;
        if (!impl->awaitOwnedAdmission(frame, imports, lock, error, true))
            return false;
        impl->drawStreamDraws.clear();
        impl->drawStreamSampleOutputPath.clear();
        impl->drawStreamOutput.reset();
        impl->drawStreamRenderFrame.emplace(std::move(frame));
        impl->drawStreamImports       = std::move(imports);
        impl->drawStreamTerminal      = request;
        impl->drawStreamPrefixRequest = false;
        impl->drawStreamPending       = true;
        impl->queuedPrefixOpen        = false;
        ticket                        = request->ticket;
    }
    impl->notifyStream();
    return true;
#endif
}

void NativeRendererD3D12::RequestDrawStreamStop()
{
    {
        std::lock_guard lock(impl->stateMutex);
        impl->stopRequested = true;
        impl->resizePending = false;
        NativeDrawReplayResult canceled;
        canceled.error = "native draw stream stopped before terminal submission";
        for (const auto& request : { impl->drawStreamTerminal, impl->activeTerminalRequest })
            if (request && !request->submitted.load())
            {
                request->SetRecording(canceled);
                request->SetCompletion(canceled);
            }
        for (const auto& queued : impl->drawStreamQueue)
            if (queued.terminal)
            {
                queued.terminal->SetRecording(canceled);
                queued.terminal->SetCompletion(canceled);
            }
    }
    impl->notifyStream();
}

bool NativeRendererD3D12::RecordRenderFramePrefix(NativeRenderFrame prefix, std::string& error)
{
    if (!ValidateNativeRenderFramePrefix(prefix, error))
        return false;
    return submitRenderFramePasses(std::move(prefix), false, error);
}

bool NativeRendererD3D12::AppendRenderFramePasses(NativeRenderFrame passes, std::string& error)
{
    return submitRenderFramePasses(std::move(passes), true, error);
}

bool NativeRendererD3D12::submitRenderFramePasses(NativeRenderFrame prefix, bool allowAppend, std::string& error)
{
    std::shared_future<NativeDrawReplayResult> recording;
    if (!queueRenderFramePasses(std::move(prefix), allowAppend, recording, error))
        return false;
    const auto& result = impl->getCounted(recording);
    error              = result.error;
    return result.success;
}

bool NativeRendererD3D12::QueueRenderFramePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error)
{
    return queueRenderFramePasses(std::move(passes), true, recording, error);
}

bool NativeRendererD3D12::queueRenderFramePasses(NativeRenderFrame prefix, bool allowAppend, std::shared_future<NativeDrawReplayResult>& recording, std::string& error)
{
    error.clear();
    recording = {};
#if !defined(_WIN32)
    error = "native D3D12 render prefixes require Windows";
    return false;
#else
    std::promise<NativeDrawReplayResult> promise;
    auto                                 future = promise.get_future().share();
    if (impl->drawStreamQueueDepth.load(std::memory_order_relaxed) > 1)
    {
        if (prefix.typedGuestWords && !impl->castableGuestWords.load(std::memory_order_relaxed))
        {
            error = "render frame typed guest-word views need castable storage the device lacks";
            return false;
        }
        {
            std::unique_lock lock(impl->stateMutex);
            const auto       directBytes = impl->directStream ? impl->directFrameBytes(prefix) : 0;
            bool             tooLarge    = false;
            if (!impl->awaitQueueRoom(lock, true, directBytes, &tooLarge) || (!allowAppend && impl->queuedPrefixOpen))
            {
                impl->refuseDirect(tooLarge && impl->queuedPrefixOpen);
                lock.unlock();
                impl->notifyStream();
                error = tooLarge ? "native direct stream frame bytes exceed the owned byte bound" : "native D3D12 draw stream is unavailable or owns an unfinished prefix";
                return false;
            }
            auto& entry       = impl->drawStreamQueue.emplace_back();
            entry.frame       = std::move(prefix);
            entry.directBytes = directBytes;
            entry.promise.emplace(std::move(promise));
            entry.prefix      = true;
            entry.allowAppend = allowAppend;
            impl->reserveDirect(directBytes);
            impl->drawStreamPending = true;
            impl->queuedPrefixOpen  = true;
        }
        recording = std::move(future);
        impl->notifyStream();
        return true;
    }
    {
        std::unique_lock lock(impl->stateMutex);
        impl->waitCounted(lock, [this]()
                          {
                              return (!impl->drawStreamPending && !impl->drawStreamInFlight) || !impl->drawStreamStarted ||
                                     impl->stopRequested || impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire);
                          });
        if (!impl->drawStreamStarted || !impl->initialized.load(std::memory_order_acquire) || impl->stopRequested ||
            impl->runtimeFailed || impl->gpuObjectsAbandoned.load(std::memory_order_acquire) || (!allowAppend && impl->drawStreamHasPrefix))
        {
            error = "native D3D12 draw stream is unavailable or owns an unfinished prefix";
            return false;
        }
        Impl::FrameImports imports;
        if (!impl->awaitOwnedAdmission(prefix, imports, lock, error, false, false, !allowAppend))
            return false;
        impl->drawStreamDraws.clear();
        impl->drawStreamSampleOutputPath.clear();
        impl->drawStreamOutput.reset();
        impl->drawStreamRenderFrame.emplace(std::move(prefix));
        impl->drawStreamImports = std::move(imports);
        impl->drawStreamPromise.emplace(std::move(promise));
        impl->drawStreamPrefixRequest = true;
        impl->drawStreamHasPrefix     = true;
        impl->drawStreamPending       = true;
        impl->queuedPrefixOpen        = true;
    }
    recording = std::move(future);
    impl->notifyStream();
    return true;
#endif
}

void NativeRendererD3D12::Shutdown()
{
    if (!impl->rendererThread.joinable())
    {
        std::lock_guard lock(impl->stateMutex);
        impl->initialized.store(false, std::memory_order_release);
        impl->requestDeferredQuit = {};
        impl->drawStreamStarted   = false;
        impl->drawStreamPending   = false;
        impl->drawStreamInFlight  = false;
        impl->drawStreamOutput.reset();
        impl->drawStreamRenderFrame.reset();
        impl->drawStreamPrefixRequest = false;
        impl->drawStreamHasPrefix     = false;
        impl->drawStreamQueue.clear();
        impl->queuedPrefixOpen = false;
        impl->notifyStream();
        return;
    }
    RequestDrawStreamStop();
    if (impl->rendererThread.get_id() != std::this_thread::get_id())
    {
        impl->rendererThread.join();
    }
    std::lock_guard lock(impl->stateMutex);
    impl->requestDeferredQuit = {};
    impl->drawStreamStarted   = false;
    impl->drawStreamPending   = false;
    impl->drawStreamInFlight  = false;
    impl->drawStreamOutput.reset();
    impl->drawStreamRenderFrame.reset();
    impl->drawStreamPrefixRequest = false;
    impl->drawStreamHasPrefix     = false;
    impl->drawStreamQueue.clear();
    impl->queuedPrefixOpen = false;
}

bool NativeRendererD3D12::Initialized() const noexcept
{
    return impl->initialized.load(std::memory_order_acquire);
}

bool NativeRendererD3D12::CastableGuestWordTextures() const noexcept
{
    return impl->castableGuestWords.load(std::memory_order_relaxed);
}

std::uint64_t WaitStreamFence(ID3D12Fence* fence, std::uint64_t value, std::chrono::steady_clock::time_point deadline)
{
#if defined(_WIN32)
    auto completed = fence->GetCompletedValue();
    if (completed >= value)
        return completed;
    const auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event && SUCCEEDED(fence->SetEventOnCompletion(value, event)))
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        WaitForSingleObject(event, remaining > 0 ? static_cast<DWORD>(std::min<long long>(remaining + 1, INFINITE - 1)) : 0);
        CloseHandle(event);
        return fence->GetCompletedValue();
    }
    if (event)
        CloseHandle(event);
    for (;;)
    {
        completed = fence->GetCompletedValue();
        if (completed >= value || std::chrono::steady_clock::now() >= deadline)
            return completed;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
#else
    (void)value;
    (void)deadline;
    return fence ? std::numeric_limits<std::uint64_t>::max() : 0;
#endif
}

D3D12GpuTimeline::D3D12GpuTimeline(ID3D12Fence* fence) noexcept
: fence_(fence)
{
}

D3D12GpuTimeline::~D3D12GpuTimeline()
{
#if defined(_WIN32)
    if (fence_)
        fence_->Release();
#endif
}

std::uint64_t D3D12GpuTimeline::Completed() const
{
#if defined(_WIN32)
    return fence_->GetCompletedValue();
#else
    return kNativeGpuTimelineLost;
#endif
}

std::uint64_t D3D12GpuTimeline::Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const
{
    return WaitStreamFence(fence_, value, deadline);
}

std::shared_ptr<NativeGpuTimeline> NativeRendererD3D12::AcquireStreamTimeline() const
{
#if defined(_WIN32)
    // Own the reference until the timeline adopts it, so a throwing allocation
    // does not leak it.
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    fence.Attach(AcquireStreamFence());
    if (!fence)
        return nullptr;
    auto timeline = std::make_shared<D3D12GpuTimeline>(fence.Get());
    fence.Detach();
    return timeline;
#else
    return nullptr;
#endif
}

ID3D12Fence* NativeRendererD3D12::AcquireStreamFence() const
{
#if defined(_WIN32)
    std::lock_guard lock(impl->stateMutex);
    if (!impl->drawStreamStarted || !impl->initializationSucceeded || !impl->fence)
        return nullptr;
    impl->fence->AddRef();
    return impl->fence.Get();
#else
    return nullptr;
#endif
}

ID3D12CommandQueue* NativeRendererD3D12::commandQueueForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->queue.Get();
#else
    return nullptr;
#endif
}

void NativeRendererD3D12::beforeRequestForTesting(std::function<void()> callback)
{
    {
        std::lock_guard lock(impl->stateMutex);
        impl->beforeRequestTestHook = std::move(callback);
    }
    impl->notifyStream();
}

std::uint64_t NativeRendererD3D12::checkedResourceStorageForTesting() const
{
#if defined(_WIN32)
    // Called only by the worker before-request hook, between frame mutations.
    std::uint64_t checked = 0;
    const auto    check   = [&](const auto& resource, std::uint64_t bytes)
    {
        if (!resource)
            return;
        if (!bytes || bytes != resourceStorageBytes(impl->device.Get(), resource.Get()))
            throw std::runtime_error("retained resource storage charge differs from its actual allocation");
        ++checked;
    };
    const auto owner = [&](const auto& owner)
    {
        if (owner)
            check(owner->resource, owner->resourceStorageBytes);
    };
    const auto context = [&](const auto& frame)
    {
        for (const auto& [key, texture] : frame.frameCpuTextures)
            check(texture.resource, texture.resourceStorageBytes);
        for (const auto& texture : frame.frameRetiredCpuTextures)
            check(texture.resource, texture.resourceStorageBytes);
        for (const auto& [id, retained] : frame.frameTextureOwners)
            owner(retained);
    };
    context(*impl);
    for (const auto& frame : impl->frameContexts)
        context(frame);
    for (const auto* pool : { &impl->texturePool, &impl->attachmentPool, &impl->resolvePool, &impl->surfacePool })
        pool->ForEachHeld([&](const ComPtr<ID3D12Resource>& resource, std::uint64_t bytes)
                          {
                              check(resource, bytes);
                          });
    for (const auto& [key, entry] : impl->versionTextures)
        check(entry.resource, entry.bytes);
    for (const auto& [key, texture] : impl->retainedFrameTextures)
        owner(texture.owner);
    for (const auto& [id, imported] : impl->recordingImports)
        owner(imported.owner);
    {
        std::lock_guard surfaces(impl->surfaceMutex);
        for (const auto& [key, stored] : impl->surfaceStore)
            owner(stored.owner);
        for (const auto& [value, retired] : impl->surfaceRetires)
            owner(retired);
    }
    std::lock_guard lock(impl->stateMutex);
    for (const auto& [id, imported] : impl->drawStreamImports)
        owner(imported.owner);
    if (impl->admissionImports)
        for (const auto& [id, imported] : *impl->admissionImports)
            owner(imported.owner);
    return checked;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyEntriesForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->vertexResidency ? impl->vertexResidency->Entries() : 0;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyPendingForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->vertexResidency ? impl->vertexResidency->PendingPins() : 0;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyRetiredBytesForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->vertexResidency ? impl->vertexResidency->RetiredBytes() : 0;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyAllocatedBytesForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->vertexResidency ? impl->vertexResidency->FootprintBytes() : 0;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencySwapForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->vertexResidency ? impl->vertexResidency->Swap() : 0;
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyBarriersForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->residencyBarriers.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyPreBarriersForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->residencyPreBarriers.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencyAdmissionsForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->residencyAdmissions.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::vertexResidencySeamEntriesForTesting(int seam) const noexcept
{
#if defined(_WIN32)
    return impl->residencySeamEntries[static_cast<std::size_t>(seam)].load(std::memory_order_relaxed);
#else
    return ~std::uint64_t(0);
#endif
}

std::vector<ID3D12Resource*> NativeRendererD3D12::vertexResidencyChunksForTesting() const
{
    std::vector<ID3D12Resource*> chunks;
#if defined(_WIN32)
    for (const auto& chunk : impl->residencyChunks)
        if (chunk)
        {
            chunk->AddRef();
            chunks.push_back(chunk.Get());
        }
#endif
    return chunks;
}

#if REREVVED_DEVELOPER
std::unique_lock<std::mutex> NativeRendererD3D12::replayTimingLockForTesting()
{
#if defined(_WIN32)
    return std::unique_lock<std::mutex>(impl->replayTimingMutex);
#else
    return {};
#endif
}
#endif

std::uint64_t NativeRendererD3D12::vertexResidencyOwnedBytesForTesting() const
{
#if defined(_WIN32)
    return impl->retainedStorageBytes(Impl::StorageDomain::Owned);
#else
    return 0;
#endif
}

void NativeRendererD3D12::setVertexResidencyFaultForTesting(int fault)
{
#if defined(_WIN32)
    std::atomic<int>* const faults[] = { &impl->residencyInitFault, &impl->residencyInitFault, &impl->residencyStagingFault, &impl->residencyCloseFault, &impl->residencySignalFault, &impl->residencySchedulingFault, &impl->residencyClearFault, &impl->residencyThrowFault };
    if (fault >= 1 && fault <= 8)
        faults[fault - 1]->store(fault == 2 ? 2 : 1, std::memory_order_relaxed);
#endif
}

std::uint64_t NativeRendererD3D12::retainedUploadStorageForTesting() const
{
#if defined(_WIN32)
    return impl->retainedStorageBytes(Impl::StorageDomain::Upload);
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::retainedTextureStorageForTesting(bool attachments) const
{
#if defined(_WIN32)
    return impl->retainedStorageBytes(attachments ? Impl::StorageDomain::Attachment : Impl::StorageDomain::Texture);
#else
    return 0;
#endif
}

std::vector<ID3D12Resource*> NativeRendererD3D12::versionTexturesForTesting() const
{
    std::vector<ID3D12Resource*> resources;
#if defined(_WIN32)
    for (const auto& [key, entry] : impl->versionTextures)
    {
        entry.resource->AddRef();
        resources.push_back(entry.resource.Get());
    }
#endif
    return resources;
}

ID3D12Resource* NativeRendererD3D12::versionTextureForTesting(const NativeDrawReplayTextureVersion* version) const
{
#if defined(_WIN32)
    if (const auto found = impl->versionTextures.find(version); found != impl->versionTextures.end() && !found->second.version.expired())
    {
        found->second.resource->AddRef();
        return found->second.resource.Get();
    }
#endif
    return nullptr;
}

void NativeRendererD3D12::setVersionTextureEntryLimitForTesting(std::size_t entries)
{
#if defined(_WIN32)
    impl->versionTextureEntryLimit = entries;
#endif
}

void NativeRendererD3D12::seamAttachmentBytesForTesting(std::uint64_t bytes)
{
#if defined(_WIN32)
    impl->attachmentSeamBytes.store(bytes, std::memory_order_relaxed);
#endif
}

void NativeRendererD3D12::seamRetiredDeleterForTesting(bool paused)
{
#if defined(_WIN32)
    impl->retiredDeleter.Pause(paused);
#endif
}

std::pair<std::size_t, std::uint64_t> NativeRendererD3D12::retiredBacklogForTesting() const
{
#if defined(_WIN32)
    std::lock_guard lock(impl->retiredDeleter.mutex);
    return { impl->retiredDeleter.peak, impl->retiredDeleter.overflowed };
#else
    return {};
#endif
}

void NativeRendererD3D12::seamHeapBytesForTesting(std::uint64_t bytes)
{
#if defined(_WIN32)
    const auto prior = impl->heapSeamBytes.exchange(bytes, std::memory_order_relaxed);
    if (bytes >= prior)
        impl->ownedHeap.live.fetch_add(bytes - prior, std::memory_order_relaxed);
    else
        impl->ownedHeap.live.fetch_sub(prior - bytes, std::memory_order_relaxed);
#endif
}

void NativeRendererD3D12::seamOwnedBytesForTesting(std::uint64_t bytes)
{
#if defined(_WIN32)
    impl->ownedSeamBytes.store(bytes, std::memory_order_relaxed);
    {
        std::lock_guard lock(impl->stateMutex);
        impl->ownedRefreshRequested = true;
    }
    impl->notifyStream();
#endif
}

void NativeRendererD3D12::seamVersionTextureBytesForTesting(std::uint64_t bytes)
{
#if defined(_WIN32)
    impl->versionTextureBytes += bytes;
    impl->noteVersionTextureBytes();
#endif
}

void NativeRendererD3D12::setVersionTextureStoreForTesting(bool enabled)
{
#if defined(_WIN32)
    impl->versionTextureStore = enabled;
#endif
}

void NativeRendererD3D12::setTextureTableTraceForTesting(bool enabled)
{
#if defined(_WIN32) && REREVVED_DEVELOPER
    std::lock_guard lock(impl->textureTableTraceMutex);
    impl->textureTableTraceOn.store(enabled, std::memory_order_relaxed);
    impl->textureTableTrace.clear();
    impl->textureUploadTrace.clear();
#endif
}

std::vector<NativeTextureTableTraceEntry> NativeRendererD3D12::textureTableTraceForTesting() const
{
#if defined(_WIN32) && REREVVED_DEVELOPER
    std::lock_guard lock(impl->textureTableTraceMutex);
    return impl->textureTableTrace;
#else
    return {};
#endif
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> NativeRendererD3D12::textureUploadTraceForTesting() const
{
#if defined(_WIN32) && REREVVED_DEVELOPER
    std::lock_guard lock(impl->textureTableTraceMutex);
    return impl->textureUploadTrace;
#else
    return {};
#endif
}

std::vector<std::pair<const void*, std::uint64_t>> NativeRendererD3D12::versionTextureUseForTesting() const
{
    std::vector<std::pair<const void*, std::uint64_t>> use;
#if defined(_WIN32)
    for (const auto& [key, entry] : impl->versionTextures)
        use.emplace_back(key, entry.lastUse);
#endif
    return use;
}

std::shared_ptr<const void> NativeRendererD3D12::storedSurfaceForTesting(std::uint64_t key, ID3D12Resource*& resource) const
{
    resource = nullptr;
#if defined(_WIN32)
    std::lock_guard lock(impl->surfaceMutex);
    const auto      found = impl->surfaceStore.find(key);
    if (found == impl->surfaceStore.end() || !found->second.owner)
        return {};
    resource = found->second.owner->resource.Get();
    return found->second.owner;
#else
    return {};
#endif
}

void NativeRendererD3D12::setSurfacePoisonForTesting(bool poison)
{
#if defined(_WIN32)
    impl->surfacePoison.store(poison, std::memory_order_relaxed);
#endif
}

void NativeRendererD3D12::setCastableGuestWordsForTesting(bool castable)
{
#if defined(_WIN32)
    impl->castableGuestWords.store(castable, std::memory_order_relaxed);
#endif
}

std::vector<ID3D12Resource*> NativeRendererD3D12::pooledTexturesForTesting() const
{
    std::vector<ID3D12Resource*> resources;
#if defined(_WIN32)
    for (const auto* pool : { &impl->texturePool, &impl->attachmentPool, &impl->resolvePool, &impl->surfacePool })
        pool->ForEachHeld([&](const ComPtr<ID3D12Resource>& resource, std::uint64_t)
                          {
                              resource->AddRef();
                              resources.push_back(resource.Get());
                          });
#endif
    return resources;
}

std::vector<ID3D12Resource*> NativeRendererD3D12::uploadPoolBuffersForTesting() const
{
    std::vector<ID3D12Resource*> buffers;
#if defined(_WIN32)
    const auto add = [&](ID3D12Resource* resource)
    {
        if (resource && std::find(buffers.begin(), buffers.end(), resource) == buffers.end())
        {
            resource->AddRef();
            buffers.push_back(resource);
        }
    };
    const auto lease = [&](const UploadLease& held)
    {
        if (held)
            add(held.buffer().resource.Get());
    };
    impl->uploadPool.ForEachHeld([&](const NativeUploadBuffer& buffer, std::uint64_t)
                                 {
                                     add(buffer.resource.Get());
                                 });
    const auto context = [&](const auto& frame)
    {
        lease(frame.frameUploadArena);
        for (const auto& retired : frame.frameRetiredUploadLeases)
            lease(retired);
        for (const auto& [key, texture] : frame.frameCpuTextures)
            lease(texture.upload);
        for (const auto& texture : frame.frameRetiredCpuTextures)
            lease(texture.upload);
    };
    context(*impl);
    for (const auto& frame : impl->frameContexts)
        context(frame);
    for (const auto& draw : impl->frameDrawSlots)
        for (const auto& upload : draw.textureUploads)
            lease(upload);
    for (const auto& draw : impl->replayDrawSlots)
        for (const auto& upload : draw.textureUploads)
            lease(upload);
#endif
    return buffers;
}

std::shared_ptr<const void> NativeRendererD3D12::completedTextureForTesting(const std::shared_ptr<const NativeRenderFrameTextureVersion>& version,
                                                                            ID3D12Resource*&                                              resource) const
{
    resource = nullptr;
#if defined(_WIN32)
    // The test borrower holds this owner through its independent readback.
    // Recording alone cannot expose pixels that are still being produced.
    if (!version || !version->impl || !impl->fence)
        return {};
    const auto& proof     = version->impl;
    const auto  completed = impl->fence->GetCompletedValue();
    if (completed == UINT64_MAX || !proof->fenceValue || completed < proof->fenceValue ||
        proof->generation.lock() != impl->rendererGeneration || proof->queue != impl->queue.Get() ||
        proof->canonical.lock() != version)
        return {};
    const auto owner = proof->resource.lock();
    if (!owner || !owner->resource)
        return {};
    resource = owner->resource.Get();
    return owner;
#else
    return {};
#endif
}

std::uint64_t NativeRendererD3D12::joinOwnedWalksForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->ownedJoinWalks.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::uint64_t NativeRendererD3D12::ownedWalksForTesting() const noexcept
{
#if defined(_WIN32)
    return impl->ownedStateWalks.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::pair<std::uint64_t, std::uint64_t> NativeRendererD3D12::directChargesForTesting() const noexcept
{
#if defined(_WIN32)
    return { impl->directChargeBytes.load(std::memory_order_relaxed), impl->directPersistentBytes() };
#else
    return {};
#endif
}

std::array<std::uint64_t, 3> NativeRendererD3D12::directPersistentForTesting() const noexcept
{
#if defined(_WIN32)
    return { impl->frameCpuTextureOwnedBytes.load(std::memory_order_relaxed), impl->pipelineCacheBytes.load(std::memory_order_relaxed), impl->directStructureBytes.load(std::memory_order_relaxed) };
#else
    return {};
#endif
}

std::size_t NativeRendererD3D12::frameCommandDrawsForTesting() noexcept
{
#if defined(_WIN32)
    return kFrameCommandDraws;
#else
    return 0;
#endif
}

std::size_t NativeRendererD3D12::stagedImportCountForTesting() const
{
#if defined(_WIN32)
    std::lock_guard lock(impl->stateMutex);
    return impl->admissionImports ? impl->admissionImports->size() : 0;
#else
    return 0;
#endif
}

#if defined(_WIN32)
namespace detail
{

void SetNativeCommandListHookForTesting(const NativeCommandListHook* hook)
{
    commandListHook.store(hook, std::memory_order_release);
}

const NativeCommandListHook* NativeCommandListHookForTesting()
{
    return commandListHook.load(std::memory_order_acquire);
}

} // namespace detail
#endif

} // namespace rerevved::gpu
