// A world-shaped workload through the raw executor and the Plume executor, with
// the time each spends per stage. The frame is what the title sends in the world:
// about 2,000 draws in 25 prefix packets and a terminal, a few hundred distinct
// pipelines, immutable-version textures (432 of 256 KiB, about 3.5 sampled per draw)
// and shared vertex owners (340 of 36 KiB) that persist unchanged from frame to
// frame, a few of each replaced by new ones every frame, and a resolve at the end
// of every packet that the next packet samples. Hidden: it measures; the
// pass criteria are the pictures and the upload volume per frame, not time.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_plume_executor.h"
#include "gpu/plume/native_plume_producer.h"

#include "native_plume_debug_layer.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kWidth = 1280, kHeight = 720;
constexpr std::size_t   kPackets = 25, kDrawsPerPacket = 80, kTerminalDraws = 80;
constexpr std::size_t   kPipelines = 300, kTextures = 432, kVertexBuffers = 340;
constexpr std::uint32_t kTextureSide = 256, kVertexBufferBytes = 36 * 1024;
// Textures a draw samples when its pixel shader samples, and the textures and vertex
// owners each frame replaces with new ones (the first indices).
constexpr std::uint32_t kSampledSlots    = 4;
constexpr std::size_t   kChangedTextures = 6, kChangedVertexBuffers = 4;
constexpr std::size_t   kFrames = 120, kWarmup = 20, kVariants = 3;
constexpr std::uint32_t kSceneTexture = 100, kOutputTexture = 1, kSceneWidth = 320, kSceneHeight = 180;

using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;

Bytes Compile(const std::string& source, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "world", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return std::make_shared<const std::vector<std::uint8_t>>(bytes, bytes + code->GetBufferSize());
}

// Everything a draw shares from frame to frame: the shaders, the vertex and index
// buffers and the immutable texture versions, held by shared payloads as the title's
// draws hold them.
struct World
{
    std::array<Bytes, 3>                           vertexShaders;
    std::array<Bytes, 12>                          pixelShaders;
    std::vector<Bytes>                             vertexBuffers;
    std::shared_ptr<const NativeDrawReplayIndices> indices;
    std::vector<NativeDrawReplayTexture>           textures;
    std::vector<std::array<std::uint32_t, 3>>      pipelines;
    // The first vertices of every buffer, which the tile's indices draw.
    std::vector<float> tile;
    std::uint32_t      vertexCount      = 0;
    std::size_t        pixelShaderBytes = 0;
    // By the identity a draw carries: which texture version or vertex owner it is.
    std::unordered_map<const NativeDrawReplayTextureVersion*, std::size_t> textureIndex;
    std::unordered_map<const void*, std::size_t>                           vertexIndex;
};

// One version of a texture: its texels depend on the index and the generation, so a
// new generation is a new picture.
NativeDrawReplayTexture MakeTexture(std::size_t index, std::uint32_t generation)
{
    NativeDrawReplayTexture texture;
    texture.width  = kTextureSide;
    texture.height = kTextureSide;
    texture.format = NativeDrawReplayTextureFormat::Rgba8;
    texture.bytes.resize(std::size_t(kTextureSide) * kTextureSide * 4);
    for (std::size_t texel = 0; texel < std::size_t(kTextureSide) * kTextureSide; ++texel)
    {
        texture.bytes[texel * 4 + 0] = std::uint8_t(index * 7 + texel + generation * 31);
        texture.bytes[texel * 4 + 1] = std::uint8_t(index * 13 + texel * 3);
        texture.bytes[texel * 4 + 2] = std::uint8_t(index * 29 + generation * 5);
        texture.bytes[texel * 4 + 3] = 255;
    }
    std::string error;
    const bool  versioned = CopyNativeDrawReplayTextureVersion(texture, error);
    INFO(error);
    REQUIRE(versioned);
    return texture;
}

// One vertex owner: the tile's vertices with their depth set by the buffer, then filler
// up to the size of a title's mesh, which the draw uploads whole and never indexes.
Bytes MakeVertexBuffer(const World& world, std::size_t buffer, std::uint32_t generation)
{
    std::vector<float> vertices = world.tile;
    for (std::size_t vertex = 0; vertex < world.vertexCount; ++vertex)
        vertices[vertex * 8 + 2] = 0.2F + 0.05F * float((buffer + generation) % 8);
    std::vector<std::uint8_t> bytes(kVertexBufferBytes);
    std::memcpy(bytes.data(), vertices.data(), vertices.size() * sizeof(float));
    for (std::size_t at = vertices.size() * sizeof(float); at < bytes.size(); ++at)
        bytes[at] = std::uint8_t(buffer * 3 + at + generation);
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
}

World BuildWorld()
{
    World world;
    for (std::size_t index = 0; index < world.vertexShaders.size(); ++index)
        world.vertexShaders[index] = Compile(std::format("cbuffer Vertex : register(b0, space4) {{ float4 offset; }};\n"
                                                         "struct Out {{ float4 position : SV_Position; float2 uv : TEXCOORD0; }};\n"
                                                         "Out main(float4 position : TEXCOORD0, float4 uv : TEXCOORD1) {{ Out o; o.position = position + float4(offset.xy, 0, 0); o.uv = uv.xy * {:.4f}; return o; }}",
                                                         1.0 + 0.0001 * double(index)),
                                             "vs_5_1");
    for (std::size_t index = 0; index < world.pixelShaders.size(); ++index)
    {
        // The first is flat, the others sample four textures; each runs a different dependent
        // chain, so that the compiled bytes differ and run to several KiB, as a title shader does.
        const bool  sampled = index >= 1;
        const auto  steps   = 120 + 24 * index;
        std::string source  = "cbuffer Pixel : register(b1, space4) { float4 color; };\n";
        if (sampled)
        {
            for (std::uint32_t slot = 0; slot < kSampledSlots; ++slot)
                source += std::format("Texture2D<float4> t{} : register(t{}, space0);\n", slot, slot);
            source += "SamplerState s : register(s0, space3);\n";
        }
        source += "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n float4 c = color;\n";
        if (sampled)
            source += " c = c * 0.5 + (t0.SampleLevel(s, uv, 0) + t1.SampleLevel(s, uv, 0) + t2.SampleLevel(s, uv, 0) + t3.SampleLevel(s, uv, 0)) * 0.125;\n";
        source += std::format(" [unroll] for (int i = 0; i < {}; ++i) c = frac(c * 1.37 + c.wxyz * 0.11 + color * (0.013 * i));\n return c;\n}}", steps);
        world.pixelShaders[index] = Compile(source, "ps_5_1");
        world.pixelShaderBytes += world.pixelShaders[index]->size();
    }
    // A tile of 16 small quads: 64 vertices of two float4 (position, uv), 96 indices.
    std::vector<std::uint32_t> indices;
    for (std::uint32_t quad = 0; quad < 16; ++quad)
    {
        const float x = float(quad % 4) * 0.012F, y = float(quad / 4) * 0.012F, s = 0.010F;
        const float corners[4][2] = { { x, y }, { x, y + s }, { x + s, y + s }, { x + s, y } };
        for (const auto& corner : corners)
            world.tile.insert(world.tile.end(), { corner[0], corner[1], 0.5F, 1.0F, corner[0] * 20.0F, corner[1] * 20.0F, 0.0F, 0.0F });
        const std::uint32_t first = quad * 4;
        indices.insert(indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
    }
    world.vertexCount = 64;
    world.indices     = std::make_shared<const NativeDrawReplayIndices>(std::move(indices));
    for (std::size_t buffer = 0; buffer < kVertexBuffers; ++buffer)
    {
        world.vertexBuffers.push_back(MakeVertexBuffer(world, buffer, 0));
        world.vertexIndex.emplace(world.vertexBuffers.back().get(), buffer);
    }
    for (std::size_t index = 0; index < kTextures; ++index)
    {
        world.textures.push_back(MakeTexture(index, 0));
        world.textureIndex.emplace(world.textures.back().textureVersion.get(), index);
    }
    // 3 vertex shaders by 12 pixel shaders by 9 states is 324 combinations; 300 are used.
    for (std::uint32_t index = 0; index < kPipelines; ++index)
        world.pipelines.push_back({ index % 3, (index / 3) % 12, index / 36 });
    return world;
}

struct Lcg
{
    std::uint64_t state;

    std::uint32_t Next()
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return std::uint32_t(state >> 33);
    }
};

void SetState(NativeDrawReplayRecipe& draw, std::uint32_t state)
{
    // 0..2: no depth with blending off, alpha, additive; 3..5: depth less-equal; 6..8: depth always with write and culling.
    const std::uint32_t blend = state % 3;
    if (blend == 1)
    {
        draw.blend.enabled          = true;
        draw.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
        draw.blend.destinationColor = NativeDrawReplayBlendFactor::InverseSourceAlpha;
    }
    else if (blend == 2)
    {
        draw.blend.enabled          = true;
        draw.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
        draw.blend.destinationColor = NativeDrawReplayBlendFactor::One;
    }
    if (state >= 3)
    {
        draw.depth.enabled      = true;
        draw.depth.writeEnabled = state >= 6;
        draw.depth.compare      = state >= 6 ? 8 : 4;
    }
    if (state >= 6)
        draw.rasterizer.cull = 2;
}

NativeDrawReplayRecipe MakeDraw(const World& world, Lcg& random, std::uint32_t sceneTexture)
{
    const auto             pipeline = world.pipelines[(random.Next() % kPipelines + random.Next() % 40) % kPipelines];
    NativeDrawReplayRecipe draw;
    draw.schemaVersion          = 2;
    draw.width                  = kWidth;
    draw.height                 = kHeight;
    draw.sampleCount            = 1;
    draw.sampleMask             = 1;
    draw.vertexShaderHash       = 1 + pipeline[0];
    draw.pixelShaderHash        = 100 + pipeline[1];
    draw.sharedVertexShaderDxil = world.vertexShaders[pipeline[0]];
    draw.sharedPixelShaderDxil  = world.pixelShaders[pipeline[1]];
    draw.vertexAttributeCount   = 2;
    draw.vertexStrideBytes      = 32;
    draw.maskUnboundTargets     = true;
    draw.sharedVertexData       = world.vertexBuffers[random.Next() % kVertexBuffers];
    draw.sharedIndices          = world.indices;
    draw.indexCount             = static_cast<std::uint32_t>(world.indices->Values().size());
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    const float offset[4] = { float(random.Next() % 1800) / 1000.0F - 0.95F, float(random.Next() % 1800) / 1000.0F - 0.95F, 0, 0 };
    const float color[4]  = { float(random.Next() % 256) / 255.0F, float(random.Next() % 256) / 255.0F, float(random.Next() % 256) / 255.0F, 0.2F + float(random.Next() % 160) / 255.0F };
    std::memcpy(draw.vertexConstants.data(), offset, sizeof(offset));
    std::memcpy(draw.pixelConstants.data(), color, sizeof(color));
    draw.viewport = { 0, 0, float(kWidth), float(kHeight), 0, 1 };
    draw.scissor  = { 0, 0, std::int32_t(kWidth), std::int32_t(kHeight) };
    SetState(draw, pipeline[2]);
    if (pipeline[1] >= 1)
    {
        draw.textureMask = (1U << kSampledSlots) - 1;
        for (std::uint32_t slot = 0; slot < kSampledSlots; ++slot)
        {
            auto& texture = draw.textures[slot];
            if (slot == 0 && sceneTexture && random.Next() % 4 == 0)
            {
                texture.frameTextureId = sceneTexture;
                texture.width          = kSceneWidth;
                texture.height         = kSceneHeight;
                texture.format         = NativeDrawReplayTextureFormat::Rgba8;
            }
            else
                texture = world.textures[random.Next() % kTextures];
        }
    }
    return draw;
}

NativeRenderFramePass::Target WorldTarget()
{
    return { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
}

// The 25 packets and the terminal of one frame; variant changes the constants and which
// pipeline and texture each draw takes, not what the frame is made of.
struct WorldFrame
{
    std::vector<NativeRenderFrame> packets;
    NativeRenderFrame              terminal;
};

WorldFrame BuildFrame(const World& world, std::uint32_t variant)
{
    WorldFrame frame;
    Lcg        random{ 0x9E3779B97F4A7C15ULL * (variant + 1) };
    for (std::size_t packet = 0; packet < kPackets; ++packet)
    {
        NativeRenderFrame     passes;
        NativeRenderFramePass pass;
        pass.target                      = WorldTarget();
        pass.preservePreviousAttachments = packet != 0;
        for (std::size_t draw = 0; draw < kDrawsPerPacket; ++draw)
            pass.draws.push_back(MakeDraw(world, random, packet ? std::uint32_t(kSceneTexture + packet - 1) : 0));
        NativeRenderFrameResolve resolve;
        resolve.textureId = kSceneTexture + packet;
        resolve.width     = kSceneWidth;
        resolve.height    = kSceneHeight;
        pass.resolves.push_back(resolve);
        passes.textures.push_back({ kSceneTexture + packet, kSceneWidth, kSceneHeight, NativeDrawReplayTextureFormat::Rgba8 });
        passes.passes.push_back(std::move(pass));
        frame.packets.push_back(std::move(passes));
    }
    NativeRenderFramePass pass;
    pass.target                      = WorldTarget();
    pass.preservePreviousAttachments = true;
    for (std::size_t draw = 0; draw < kTerminalDraws; ++draw)
        pass.draws.push_back(MakeDraw(world, random, std::uint32_t(kSceneTexture + kPackets - 1)));
    NativeRenderFrameResolve resolve;
    resolve.textureId = kOutputTexture;
    resolve.width     = kWidth;
    resolve.height    = kHeight;
    pass.resolves.push_back(resolve);
    frame.terminal.textures.push_back({ kOutputTexture, kWidth, kHeight, NativeDrawReplayTextureFormat::Rgba8, 777 });
    frame.terminal.passes.push_back(std::move(pass));
    frame.terminal.outputTextureId = kOutputTexture;
    // The world retains its output and publishes it on the GPU; a timed frame reads nothing back.
    frame.terminal.retainOnly            = true;
    frame.terminal.continuedPrefixPasses = kPackets;
    return frame;
}

// The textures and vertex owners that change from frame to frame: new versions for a
// generation, put into a copy of a frame wherever the world's own appear. A frame is
// refreshed once as it is queued, so both executors see the same data.
struct Refresh
{
    const World&                         world;
    std::vector<NativeDrawReplayTexture> textures;
    std::vector<Bytes>                   vertexBuffers;

    Refresh(const World& world, std::uint32_t generation)
    : world(world)
    {
        for (std::size_t index = 0; index < kChangedTextures; ++index)
            textures.push_back(MakeTexture(index, generation));
        for (std::size_t index = 0; index < kChangedVertexBuffers; ++index)
            vertexBuffers.push_back(MakeVertexBuffer(world, index, generation));
    }

    void Apply(NativeRenderFrame& frame) const
    {
        for (auto& pass : frame.passes)
            for (auto& draw : pass.draws)
            {
                for (std::uint32_t slot = 0; slot < kSampledSlots; ++slot)
                {
                    const auto found = draw.textures[slot].textureVersion ? world.textureIndex.find(draw.textures[slot].textureVersion.get()) : world.textureIndex.end();
                    if (found != world.textureIndex.end() && found->second < kChangedTextures)
                        draw.textures[slot] = textures[found->second];
                }
                const auto found = world.vertexIndex.find(draw.sharedVertexData.get());
                if (found != world.vertexIndex.end() && found->second < kChangedVertexBuffers)
                    draw.sharedVertexData = vertexBuffers[found->second];
            }
    }
};

std::uint64_t Hash(const std::vector<std::uint8_t>& bytes)
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto byte : bytes)
        hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}

double Ms(std::uint64_t nanoseconds)
{
    return double(nanoseconds) / 1e6;
}

struct Measured
{
    std::string                                 name;
    double                                      frameMs  = 0;
    double                                      submitMs = 0;
    std::uint64_t                               draws = 0, submissions = 0;
    std::vector<std::pair<std::string, double>> perFrameMs;
    std::array<std::uint64_t, kVariants>        pictures{};
    bool                                        success = true;
    std::string                                 error;
};

void Print(const Measured& measured)
{
    std::printf("native_plume_speed %s: frame_ms=%.2f submit_thread_ms=%.2f draws=%llu submissions=%.1f success=%d%s%s\n", measured.name.c_str(), measured.frameMs, measured.submitMs, static_cast<unsigned long long>(measured.draws), double(measured.submissions) / double(kFrames - kWarmup), measured.success ? 1 : 0, measured.error.empty() ? "" : " error=", measured.error.c_str());
    for (std::size_t variant = 0; variant < measured.pictures.size(); ++variant)
        std::printf("  picture of variant %zu %016llX\n", variant, static_cast<unsigned long long>(measured.pictures[variant]));
    for (const auto& [name, value] : measured.perFrameMs)
    {
        const bool ms  = name.starts_with("stage_") || name.starts_with("rec_") || name == "fence_wait" || name == "pipeline_create";
        const bool mib = name.find("_mib") != std::string::npos;
        std::printf("  %-28s %8.3f %s/frame\n", name.c_str(), value, ms ? "ms" : mib ? "MiB"
                                                                                     : "");
    }
    std::fflush(stdout);
}

// Submits kFrames frames of the workload through the callbacks, keeping one frame
// outstanding as the game thread does, and times the frames after the warm-up. A timed
// frame reads nothing back. Afterwards one frame of each variant runs again with a
// readback, and its picture is hashed; snapshot(false) has been called by then.
template <class QueuePacket, class QueueTerminal, class Snapshot>
Measured Run(const char* name, const World& world, const std::vector<WorldFrame>& frames, QueuePacket queuePacket, QueueTerminal queueTerminal, Snapshot snapshot)
{
    Measured measured;
    measured.name = name;
    std::shared_future<NativeDrawReplayResult> previous;
    Clock::time_point                          start{};
    Clock::duration                            blocked{};
    const auto                                 queue = [&](const WorldFrame& frame, std::uint32_t generation, bool readback, std::shared_future<NativeDrawReplayResult>& completion, std::string& error)
    {
        const Refresh refresh(world, generation);
        for (const auto& packet : frame.packets)
        {
            NativeRenderFrame copy = packet;
            refresh.Apply(copy);
            if (!queuePacket(std::move(copy), error))
                return false;
        }
        NativeRenderFrame terminal = frame.terminal;
        refresh.Apply(terminal);
        terminal.returnRawOutput = readback;
        return queueTerminal(std::move(terminal), completion, error);
    };
    const auto fail = [&](const std::string& error)
    {
        measured.success = false;
        measured.error   = error;
        return measured;
    };
    for (std::size_t index = 0; index < kFrames; ++index)
    {
        if (index == kWarmup)
        {
            if (previous.valid())
                (void)previous.get();
            previous = {};
            snapshot(true);
            start   = Clock::now();
            blocked = {};
        }
        const auto                                 began = Clock::now();
        std::string                                error;
        std::shared_future<NativeDrawReplayResult> completion;
        if (!queue(frames[index % frames.size()], std::uint32_t(index + 1), false, completion, error))
            return fail(error);
        blocked += Clock::now() - began;
        if (previous.valid())
        {
            const auto result = previous.get();
            if (!result.success)
                return fail(result.error);
        }
        previous = completion;
    }
    const auto last = previous.get();
    const auto end  = Clock::now();
    if (!last.success)
        return fail(last.error);
    measured.frameMs  = std::chrono::duration<double, std::milli>(end - start).count() / double(kFrames - kWarmup);
    measured.submitMs = std::chrono::duration<double, std::milli>(blocked).count() / double(kFrames - kWarmup);
    snapshot(false);
    for (std::size_t variant = 0; variant < frames.size(); ++variant)
    {
        std::string                                error;
        std::shared_future<NativeDrawReplayResult> completion;
        if (!queue(frames[variant], std::uint32_t(1000 + variant), true, completion, error))
            return fail(error);
        const auto result = completion.get();
        if (!result.success || result.rawOutput.empty())
            return fail(result.success ? "no picture" : result.error);
        measured.pictures[variant] = Hash(result.rawOutput);
    }
    return measured;
}

std::vector<WorldFrame> BuildFrames(const World& world)
{
    std::vector<WorldFrame> frames;
    for (std::uint32_t variant = 0; variant < kVariants; ++variant)
        frames.push_back(BuildFrame(world, variant));
    return frames;
}

#if REREVVED_DEVELOPER
struct Raw
{
    Measured                    measured;
    NativeDrawReplayTimingStats before, after;
};

Raw RunRaw(const World& world, const std::vector<WorldFrame>& frames)
{
    NativeRendererD3D12::SetDefaultDrawStreamQueueDepth(2);
    NativeRendererD3D12 renderer;
    std::string         error;
    REQUIRE(renderer.StartDrawStream(error));
    renderer.SetPipelineTiming(true);
    Raw run;
    run.measured = Run(
        "raw",
        world,
        frames,
        [&](NativeRenderFrame packet, std::string& message)
        {
            std::shared_future<NativeDrawReplayResult> recording;
            return renderer.QueueRenderFramePasses(std::move(packet), recording, message);
        },
        [&](NativeRenderFrame terminal, std::shared_future<NativeDrawReplayResult>& completion, std::string& message)
        {
            std::shared_ptr<NativeRenderFrameTicket> ticket;
            if (!renderer.QueueRenderFrame(std::move(terminal), ticket, message))
                return false;
            completion = ticket->Completion();
            return true;
        },
        [&](bool starting)
        {
            (starting ? run.before : run.after) = renderer.ReplayTimingStats();
        });
    const auto frames_ = double(kFrames - kWarmup);
    auto&      result  = run.measured;
    result.draws       = run.after.recordedDraws - run.before.recordedDraws;
    result.submissions = run.after.queueSubmissions - run.before.queueSubmissions;
    for (std::size_t stage = 0; stage < run.after.streamStageNanoseconds.size(); ++stage)
        result.perFrameMs.emplace_back(std::string("stage_") + NativeDrawReplayTimingStats::kStreamStages[stage], Ms(run.after.streamStageNanoseconds[stage] - run.before.streamStageNanoseconds[stage]) / frames_);
    for (std::size_t phase = 0; phase < run.after.recordingPhaseNanoseconds.size(); ++phase)
        result.perFrameMs.emplace_back(std::string("rec_") + NativeDrawReplayTimingStats::kRecordingPhases[phase], Ms(run.after.recordingPhaseNanoseconds[phase] - run.before.recordingPhaseNanoseconds[phase]) / frames_);
    result.perFrameMs.emplace_back("fence_wait", Ms(run.after.fenceWaitNanoseconds - run.before.fenceWaitNanoseconds) / frames_);
    result.perFrameMs.emplace_back("pipeline_create", Ms(run.after.pipelineNanoseconds - run.before.pipelineNanoseconds) / frames_);
    const auto count = [&](const std::string& label, std::uint64_t after, std::uint64_t before)
    {
        result.perFrameMs.emplace_back(label, double(after - before) / frames_);
    };
    const auto mib = [&](const std::string& label, std::uint64_t after, std::uint64_t before)
    {
        result.perFrameMs.emplace_back(label, double(after - before) / frames_ / 1048576.0);
    };
    mib("upload_mib_constants", run.after.drawUploadBytes[0], run.before.drawUploadBytes[0]);
    mib("upload_mib_vertex", run.after.drawUploadBytes[1], run.before.drawUploadBytes[1]);
    mib("upload_mib_index", run.after.drawUploadBytes[2], run.before.drawUploadBytes[2]);
    mib("upload_mib_texture", run.after.textureOutcomeBytes[3], run.before.textureOutcomeBytes[3]);
    count("tex_repeat", run.after.textureOutcomes[0], run.before.textureOutcomes[0]);
    count("tex_match", run.after.textureOutcomes[1], run.before.textureOutcomes[1]);
    count("tex_new", run.after.textureOutcomes[3], run.before.textureOutcomes[3]);
    count("resident_hits", run.after.residentHits, run.before.residentHits);
    mib("resident_copy_mib", run.after.residentCopyBytes, run.before.residentCopyBytes);
    count("chunk_submissions", run.after.chunkSubmissions, run.before.chunkSubmissions);
    renderer.Shutdown();
    return run;
}

struct Plume
{
    Measured                 measured;
    NativePlumeExecutorStats before, after;
};

Plume RunPlume(const World& world, const std::vector<WorldFrame>& frames)
{
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, device.get(), [](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
                           {
                               return nullptr;
                           }));
    producer.SetTiming(true);
    const auto settle = [&](std::uint64_t retired)
    {
        // The stream publishes its counters after it retires; wait for the last one.
        const auto limit = Clock::now() + std::chrono::seconds(10);
        while (producer.Counts().framesRetired < retired && Clock::now() < limit)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    };
    Plume run;
    run.measured = Run(
        "plume",
        world,
        frames,
        [&](NativeRenderFrame packet, std::string& message)
        {
            std::shared_future<NativeDrawReplayResult> recording;
            return producer.QueuePasses(std::move(packet), recording, message);
        },
        [&](NativeRenderFrame terminal, std::shared_future<NativeDrawReplayResult>& completion, std::string& message)
        {
            return producer.QueueFrame(std::move(terminal), completion, message);
        },
        [&](bool starting)
        {
            settle(starting ? kWarmup * (kPackets + 1) : kFrames * (kPackets + 1));
            (starting ? run.before : run.after) = producer.ExecutorStats();
        });
    const auto  frames_                            = double(kFrames - kWarmup);
    auto&       result                             = run.measured;
    const auto& before                             = run.before;
    const auto& after                              = run.after;
    result.draws                                   = after.drawsRecorded - before.drawsRecorded;
    result.submissions                             = after.batchesSubmitted - before.batchesSubmitted;
    const char* stageNames[kNativePlumeStageCount] = { "other", "retire", "admission", "frame_setup", "pass_loop", "draw", "clears", "resolves", "submit", "wait", "idle", "idle_gpu" };
    for (std::size_t stage = 0; stage < kNativePlumeStageCount; ++stage)
        result.perFrameMs.emplace_back(std::string("stage_") + stageNames[stage], Ms(after.timing.stageNs[stage] - before.timing.stageNs[stage]) / frames_);
    const char* phaseNames[kPlumePhaseCount] = { "setup", "textures", "texture_compare", "texture_upload", "texture_retain", "samplers", "draw_upload", "views", "pipeline", "draw", "tail" };
    for (std::size_t phase = 0; phase < kPlumePhaseCount; ++phase)
        result.perFrameMs.emplace_back(std::string("rec_") + phaseNames[phase], Ms(after.timing.phaseNs[phase] - before.timing.phaseNs[phase]) / frames_);
    result.perFrameMs.emplace_back("fence_wait", Ms(after.timing.fenceWaitNs - before.timing.fenceWaitNs) / frames_);
    result.perFrameMs.emplace_back("pipeline_create", Ms(after.timing.pipelineNs - before.timing.pipelineNs) / frames_);
    result.perFrameMs.emplace_back("batch_splits", double(after.batchSplits - before.batchSplits) / frames_);
    result.perFrameMs.emplace_back("tables", double(after.timing.tableAdds - before.timing.tableAdds) / frames_);
    result.perFrameMs.emplace_back("table_reuses", double(after.timing.tableReuses - before.timing.tableReuses) / frames_);
    result.perFrameMs.emplace_back("texture_uploads", double(after.textureUploads - before.textureUploads) / frames_);
    result.perFrameMs.emplace_back("pipelines_built_total", double(after.timing.pipelines));
    const auto mib = [&](const std::string& label, std::uint64_t afterBytes, std::uint64_t beforeBytes)
    {
        result.perFrameMs.emplace_back(label, double(afterBytes - beforeBytes) / frames_ / 1048576.0);
    };
    mib("upload_mib_constants", after.timing.uploadBytes[0], before.timing.uploadBytes[0]);
    mib("upload_mib_vertex", after.timing.uploadBytes[1], before.timing.uploadBytes[1]);
    mib("upload_mib_index", after.timing.uploadBytes[2], before.timing.uploadBytes[2]);
    mib("upload_mib_texture", after.timing.textureUploadBytes, before.timing.textureUploadBytes);
    result.perFrameMs.emplace_back("tex_repeat", double(after.textureUploadReuses - before.textureUploadReuses) / frames_);
    result.perFrameMs.emplace_back("tex_match", double(after.textureStoreMatches - before.textureStoreMatches) / frames_);
    result.perFrameMs.emplace_back("tex_new", double(after.textureUploads - before.textureUploads) / frames_);
    result.perFrameMs.emplace_back("resident_hits", double(after.timing.residentHits - before.timing.residentHits) / frames_);
    result.perFrameMs.emplace_back("resident_misses", double(after.timing.residentMisses - before.timing.residentMisses) / frames_);
    mib("resident_copy_mib", after.timing.residentCopyBytes, before.timing.residentCopyBytes);
    result.perFrameMs.emplace_back("constant_repeat_mib", double(after.timing.constantRepeatPreviousBytes[0] + after.timing.constantRepeatPreviousBytes[1] + after.timing.constantRepeatPreviousBytes[2] - before.timing.constantRepeatPreviousBytes[0] - before.timing.constantRepeatPreviousBytes[1] - before.timing.constantRepeatPreviousBytes[2]) / frames_ / 1048576.0);
    REQUIRE(producer.Shutdown());
    return run;
}
#endif

// How long after a prefix packet is submitted a waiter that behaves like the completion thread (it
// looks at the stream timeline, then sleeps on the completion hook for at most a millisecond) sees the
// packet's list finished. The packets run one at a time so the figure is the signal path, not a queue.
struct Readable
{
    std::string name;
    std::size_t samples  = 0;
    double      meanMs   = 0;
    double      p50Ms    = 0;
    double      p95Ms    = 0;
    double      timeouts = 0;
    bool        success  = true;
    std::string error;
};

template <class SetNotify, class QueuePacket, class QueueTerminal>
Readable MeasureReadable(const char* name, const World& world, const std::vector<WorldFrame>& frames, const std::shared_ptr<NativeGpuTimeline>& timeline, SetNotify setNotify, QueuePacket queuePacket, QueueTerminal queueTerminal)
{
    Readable result;
    result.name = name;

    // The hook may still be running on another thread when the hook is cleared (raw's is read and called
    // without a wait, native_renderer_d3d12.cpp notifyCompletion), so the state it touches outlives this call.
    struct Signal
    {
        std::mutex              mutex;
        std::condition_variable changed;
        std::uint64_t           sequence = 0;
    };

    const auto signal   = std::make_shared<Signal>();
    auto&      mutex    = signal->mutex;
    auto&      changed  = signal->changed;
    auto&      sequence = signal->sequence;
    setNotify([signal]
              {
                  {
                      std::lock_guard lock(signal->mutex);
                      ++signal->sequence;
                  }
                  signal->changed.notify_all();
              });
    std::vector<double>   latencies;
    std::uint64_t         timeouts        = 0;
    constexpr std::size_t kMeasuredFrames = 40;
    for (std::size_t index = 0; index < kMeasuredFrames && result.success; ++index)
    {
        const Refresh refresh(world, std::uint32_t(index + 1));
        const auto&   frame = frames[index % frames.size()];
        for (const auto& packet : frame.packets)
        {
            NativeRenderFrame copy = packet;
            refresh.Apply(copy);
            std::uint64_t value = 0;
            std::string   error;
            if (!queuePacket(std::move(copy), value, error))
            {
                result.success = false;
                result.error   = error;
                break;
            }
            const auto submitted = Clock::now();
            const auto limit     = submitted + std::chrono::seconds(30);
            for (;;)
            {
                std::uint64_t seen;
                {
                    std::lock_guard lock(mutex);
                    seen = sequence;
                }
                if (timeline->Completed() >= value)
                    break;
                if (Clock::now() > limit)
                {
                    result.success = false;
                    result.error   = "a packet did not finish";
                    break;
                }
                std::unique_lock lock(mutex);
                if (!changed.wait_for(lock, std::chrono::milliseconds(1), [&]
                                      {
                                          return sequence != seen;
                                      }))
                    ++timeouts;
            }
            latencies.push_back(std::chrono::duration<double, std::milli>(Clock::now() - submitted).count());
            if (!result.success)
                break;
        }
        if (!result.success)
            break;
        NativeRenderFrame terminal = frame.terminal;
        refresh.Apply(terminal);
        std::shared_future<NativeDrawReplayResult> completion;
        std::string                                error;
        if (!queueTerminal(std::move(terminal), completion, error))
        {
            result.success = false;
            result.error   = error;
            break;
        }
        const auto done = completion.get();
        if (!done.success)
        {
            result.success = false;
            result.error   = done.error;
        }
    }
    setNotify({});
    if (latencies.empty())
        return result;
    std::sort(latencies.begin(), latencies.end());
    result.samples = latencies.size();
    for (const auto latency : latencies)
        result.meanMs += latency / double(latencies.size());
    result.p50Ms    = latencies[latencies.size() / 2];
    result.p95Ms    = latencies[latencies.size() * 95 / 100];
    result.timeouts = double(timeouts) / double(latencies.size());
    return result;
}

void Print(const Readable& readable)
{
    std::printf("native_plume_readable %s: samples=%zu mean_ms=%.3f p50_ms=%.3f p95_ms=%.3f hook_timeouts_per_packet=%.2f success=%d%s%s\n", readable.name.c_str(), readable.samples, readable.meanMs, readable.p50Ms, readable.p95Ms, readable.timeouts, readable.success ? 1 : 0, readable.error.empty() ? "" : " error=", readable.error.c_str());
    std::fflush(stdout);
}

Readable ReadableRaw(const World& world, const std::vector<WorldFrame>& frames)
{
    NativeRendererD3D12::SetDefaultDrawStreamQueueDepth(2);
    NativeRendererD3D12 renderer;
    std::string         error;
    REQUIRE(renderer.StartDrawStream(error));
    const auto timeline = renderer.AcquireStreamTimeline();
    REQUIRE(timeline);
    auto result = MeasureReadable(
        "raw",
        world,
        frames,
        timeline,
        [&](std::function<void()> notify)
        {
            renderer.SetCompletionNotify(std::move(notify));
        },
        [&](NativeRenderFrame packet, std::uint64_t& value, std::string& message)
        {
            std::shared_future<NativeDrawReplayResult> recording;
            if (!renderer.QueueRenderFramePasses(std::move(packet), recording, message))
                return false;
            const auto recorded = recording.get();
            value               = recorded.completionFenceValue;
            message             = recorded.error;
            return recorded.success;
        },
        [&](NativeRenderFrame terminal, std::shared_future<NativeDrawReplayResult>& completion, std::string& message)
        {
            std::shared_ptr<NativeRenderFrameTicket> ticket;
            if (!renderer.QueueRenderFrame(std::move(terminal), ticket, message))
                return false;
            completion = ticket->Completion();
            return true;
        });
    renderer.Shutdown();
    return result;
}

Readable ReadablePlume(const World& world, const std::vector<WorldFrame>& frames)
{
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, device.get(), [](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
                           {
                               return nullptr;
                           }));
    const auto timeline = producer.AcquireStreamTimeline();
    REQUIRE(timeline);
    auto result = MeasureReadable(
        "plume",
        world,
        frames,
        timeline,
        [&](std::function<void()> notify)
        {
            producer.SetCompletionNotify(std::move(notify));
        },
        [&](NativeRenderFrame packet, std::uint64_t& value, std::string& message)
        {
            std::shared_future<NativeDrawReplayResult> recording;
            if (!producer.QueuePasses(std::move(packet), recording, message))
                return false;
            const auto recorded = recording.get();
            value               = recorded.completionFenceValue;
            message             = recorded.error;
            return recorded.success;
        },
        [&](NativeRenderFrame terminal, std::shared_future<NativeDrawReplayResult>& completion, std::string& message)
        {
            return producer.QueueFrame(std::move(terminal), completion, message);
        });
    REQUIRE(producer.Shutdown());
    return result;
}

} // namespace

TEST_CASE("native_plume_prefix_readable", "[.][renderer-research][native-plume-speed][native_gpu][timeout-1800]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to run the prefix workload through the raw executor");
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    const auto world  = BuildWorld();
    const auto frames = BuildFrames(world);
    const auto raw    = ReadableRaw(world, frames);
    Print(raw);
    const auto plume = ReadablePlume(world, frames);
    Print(plume);
    REQUIRE(raw.success);
    REQUIRE(plume.success);
}

#if REREVVED_DEVELOPER
TEST_CASE("native_plume_speed_world", "[.][renderer-research][native-plume-speed][native_gpu][timeout-1800]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to run the world workload through the raw executor");
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    const auto world  = BuildWorld();
    const auto frames = BuildFrames(world);
    std::printf("native_plume_speed workload: packets=%zu draws_per_packet=%zu terminal_draws=%zu pipelines=%zu textures=%zu pixel_shader_bytes_mean=%zu frames=%zu warmup=%zu variants=%zu\n", kPackets, kDrawsPerPacket, kTerminalDraws, kPipelines, kTextures, world.pixelShaderBytes / world.pixelShaders.size(), kFrames, kWarmup, kVariants);
    std::printf("native_plume_speed timing: both executors read the draw phase clocks on one draw in %u and weight it; stages are charged on every scope; texture upload and pipeline build are timed on every one; no timed frame reads back\n",
                static_cast<unsigned>(kNativePlumeSampleEvery));
    const auto raw = RunRaw(world, frames);
    Print(raw.measured);
    const auto plume = RunPlume(world, frames);
    Print(plume.measured);
    REQUIRE(raw.measured.success);
    REQUIRE(plume.measured.success);
    for (std::size_t variant = 0; variant < kVariants; ++variant)
    {
        INFO("variant " << variant << ": raw " << std::format("{:016X}", raw.measured.pictures[variant]) << " and Plume " << std::format("{:016X}", plume.measured.pictures[variant]));
        CHECK(raw.measured.pictures[variant] != 0);
        CHECK(raw.measured.pictures[variant] == plume.measured.pictures[variant]);
    }
    // The variants differ, so the hashes also tell the frames apart.
    CHECK(raw.measured.pictures[0] != raw.measured.pictures[1]);

    // A timing field that stays zero would print as a plausible table.
    const auto& timing = plume.after.timing;
    const auto  stage  = [&](NativePlumeStage which)
    {
        return timing.stageNs[static_cast<std::size_t>(which)];
    };
    CHECK(timing.recordingNs > 0);
    CHECK(timing.fenceWaitNs + stage(NativePlumeStage::Wait) > 0);
    CHECK(timing.textureUploadNs > 0);
    CHECK(timing.drawUploadNs > 0);
    CHECK(timing.pipelineNs > 0);
    CHECK(timing.pipelines > 0);
    CHECK(timing.uploadBytes[0] > 0);
    CHECK(timing.bindCounts[0] > 0);
    CHECK(timing.frameTextureSamples > 0);
    for (const auto which : { NativePlumeStage::Admission, NativePlumeStage::Record, NativePlumeStage::Draw, NativePlumeStage::Resolves, NativePlumeStage::Submit, NativePlumeStage::FrameSetup })
        CHECK(stage(which) > 0);
    for (const auto phase : { kPlumePhaseTextures, kPlumePhaseTextureUpload, kPlumePhaseDrawUpload, kPlumePhasePipeline, kPlumePhaseDraw })
        CHECK(timing.phaseNs[phase] > 0);
    CHECK(raw.after.recordingNanoseconds > raw.before.recordingNanoseconds);

    // What the workload shares from frame to frame is kept, as the raw executor keeps it: a frame
    // uploads the textures and vertex buffers that changed, and its draws bind the rest.
    const auto timedFrames = double(kFrames - kWarmup);
    const auto perFrame    = [&](std::uint64_t afterValue, std::uint64_t beforeValue)
    {
        return double(afterValue - beforeValue) / timedFrames;
    };
    CHECK(perFrame(plume.after.textureUploads, plume.before.textureUploads) <= 2.0 * double(kChangedTextures));
    CHECK(perFrame(plume.after.timing.textureUploadBytes, plume.before.timing.textureUploadBytes) <= 2.0 * double(kChangedTextures) * kTextureSide * kTextureSide * 4);
    CHECK(perFrame(plume.after.timing.uploadBytes[1], plume.before.timing.uploadBytes[1]) <= 2.0 * double(kChangedVertexBuffers) * kVertexBufferBytes);
    CHECK(plume.after.timing.residentHits > plume.before.timing.residentHits);
    CHECK(plume.after.textureStoreMatches > plume.before.textureStoreMatches);
    CHECK(plume.measured.submissions <= 2 * raw.measured.submissions);
}
#endif
