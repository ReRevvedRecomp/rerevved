#include "allocation_harness.hpp"
#include "cvar_scope.hpp"
#include "gpu/d3d12/native_backend_formats.h"
#include "gpu/d3d12/native_d3d12_pipeline.h"
#include "gpu/d3d12/native_frame_recorder.h"
#include "gpu/d3d12/native_graphics_pipeline_desc.h"
#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/d3d12/native_sample_coverage.h"
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/native_shader_format.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_executor.h"
#include "gpu/plume/native_plume_frame_resources.h"
#include "gpu/plume/native_plume_objects.h"
#include "gpu/plume/native_plume_recorder.h"
#include "logging_scope.hpp"
#include "native_bench_format_fallbacks.h"
#include "native_parity_compare.h"
#include "native_recording_command_list.h"
#include "native_recording_draw_keys.h"
#include "native_recording_vulkan_helpers.h"
#include "stream_queue_fixture.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <plume_d3d12.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <cfloat>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <ranges>
#include <rex/crypto/sha256.h>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if REREVVED_DEVELOPER

REXCVAR_DECLARE(bool, native_vertex_residency);
REXCVAR_DECLARE(bool, native_vertex_residency_exact);
REXCVAR_DECLARE(bool, native_rtv_write_cache);
REXCVAR_DECLARE(bool, native_srv_table_reuse);
REXCVAR_DECLARE(bool, native_readback_pool);
REXCVAR_DECLARE(bool, native_surface_texture_pool);
REXCVAR_DECLARE(bool, native_forecast_at_admission);
REXCVAR_DECLARE(bool, native_forecast_verify);
REXCVAR_DECLARE(bool, native_skip_null_cube_srv);
REXCVAR_DECLARE(bool, native_skip_dead_draw_setup);

using namespace rerevved::gpu;
using namespace rerevved::tests;
using namespace rerevved::gpu::guest_d3d;

namespace
{

std::string environment(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

struct CapturedRecipe
{
    std::uint64_t          frame = 0;
    NativeDrawReplayRecipe recipe;
};

// What the replay reported beyond composition failures; the shared D3D12 cases do not look at it.
struct CollectStats
{
    std::uint64_t replayErrors = 0, mismatches = 0, draws = 0, built = 0;
};

// The recipes the capture's draws build through the pack's families, in capture order.
std::vector<CapturedRecipe> collectRecipes(const std::filesystem::path& captureDirectory, const std::filesystem::path& packDirectory, std::string& header, std::shared_ptr<NativeCorpusPack>* packOut = nullptr, CollectStats* statsOut = nullptr)
{
    auto                    pack = std::make_shared<NativeCorpusPack>();
    std::string             error;
    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    UNSCOPED_INFO("the pack loads: " + error);
    REQUIRE(LoadNativeCorpusPack(packDirectory, *pack, error, options));
    CaptureFiles files;
    UNSCOPED_INFO("the capture loads: " + error);
    REQUIRE(CaptureFiles::Load(captureDirectory, files, error));
    REQUIRE(!files.sets.empty());
    if (const auto named = files.header.find("note.shader_pack_digest"); named != files.header.end())
    {
        UNSCOPED_INFO("the pack's digest equals the one the capture names");
        REQUIRE(pack->identity().packDigest == named->second);
    }
    header = std::format("capture set 0: {} draws in {} frames", files.sets[0].draws.size(), files.sets[0].frames.size());
    if (packOut)
        *packOut = pack;

    ReplayOptions replay;
    replay.name    = "recording bench collection";
    replay.memo    = true;
    replay.fast    = true;
    replay.sets    = { files.sets[0].index };
    replay.compose = [&](const ReadMemory& read, std::string& composeError) -> NativeFrameDrawBuilder
    {
        std::vector<NativeDrawFamily> families;
        for (const auto& registration : NativeDrawFamilyRegistry())
        {
            NativeDrawFamily family;
            std::string      summary;
            if (!registration.admitPack || !registration.admitPack(pack, read, family, summary, composeError))
            {
                composeError = std::string(registration.name) + ": " + composeError;
                return {};
            }
            if (const auto* scene = family.target<SceneCorpusFamily>())
                scene->Vouch(families.size());
            families.push_back(std::move(family));
        }
        return ComposeNativeDrawFamilies(families);
    };
    std::vector<CapturedRecipe> recipes;
    replay.wrapBuild = [&](NativeFrameDrawBuilder inner) -> NativeFrameDrawBuilder
    {
        return [&recipes, inner = std::move(inner)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& recipe, std::string& detail)
        {
            const bool built = inner(submission, recipe, detail);
            if (built)
                recipes.push_back({ submission.frame, recipe });
            return built;
        };
    };
    const auto result = ReplayFrameCapture(files, replay);
    UNSCOPED_INFO("the replay composes");
    REQUIRE(result.failures.empty());
    if (statsOut)
        for (const auto& set : result.sets)
        {
            statsOut->replayErrors += set.errors.Total();
            for (const auto& frame : set.frames)
            {
                statsOut->mismatches += frame.mismatches;
                statsOut->draws += frame.draws;
                statsOut->built += frame.built;
            }
        }
    return recipes;
}

std::string targetText(const NativeRenderFramePass::Target& target)
{
    return std::format("{}x{}x{} fmt{} extras{}", target.width, target.height, target.sampleCount, int(target.format), target.extraColorTargets);
}

void census(const std::vector<CapturedRecipe>& recipes, std::ostream& out)
{
    std::map<std::uint64_t, std::vector<const NativeDrawReplayRecipe*>> frames;
    for (const auto& entry : recipes)
        frames[entry.frame].push_back(&entry.recipe);
    for (const auto& [frame, draws] : frames)
    {
        std::vector<std::pair<NativeRenderFramePass::Target, std::size_t>> runs;
        std::map<std::uint64_t, std::string>                               frameTextures;
        std::size_t                                                        vertex = 0, index = 0, constants = 0, textures = 0, frameSlots = 0, cpuSlots = 0, depthOnly = 0;
        for (const auto* draw : draws)
        {
            const auto target = NativeRenderFrameDrawTarget(*draw);
            if (runs.empty() || !(runs.back().first == target))
                runs.push_back({ target, 0 });
            ++runs.back().second;
            vertex += draw->vertexBytes().size();
            index += draw->indexSpan().size() * 4;
            constants += draw->vertexConstants.size() + draw->pixelConstants.size() + draw->sharedConstants.size();
            depthOnly += draw->depthOnly;
            for (std::uint32_t slot = 0; slot < std::popcount(draw->textureMask); ++slot)
            {
                ++textures;
                const auto& texture = draw->textures[slot];
                if (texture.frameTextureId)
                {
                    ++frameSlots;
                    frameTextures.try_emplace(texture.frameTextureId, std::format("{}x{} fmt{}", texture.width, texture.height, int(texture.format)));
                }
                else
                    ++cpuSlots;
            }
        }
        out << std::format("frame {}: {} draws ({} depth-only), {} target runs, {} texture slots ({} frame, {} cpu), {} distinct frame textures, vertex {} B, index {} B, constants {} B\n", frame, draws.size(), depthOnly, runs.size(), textures, frameSlots, cpuSlots, frameTextures.size(), vertex, index, constants);
        std::string line;
        for (const auto& [target, count] : runs)
            line += std::format(" [{} x{}]", targetText(target), count);
        out << "  runs:" << line << '\n';
        std::string textureLine;
        for (const auto& [id, text] : frameTextures)
            textureLine += std::format(" {}:{}", id, text);
        out << "  frame textures:" << textureLine << '\n';
    }
}

using Microsoft::WRL::ComPtr;

struct BenchOptions
{
    bool        residency = false, residencyExact = false, rtvCache = false, srvReuse = false, timingOff = false, digest = false, dump = false, readback = false, packets = false, control = false, readbackPool = false, surfacePool = false;
    bool        forecast = false, forecastVerify = false, skipNullCube = false, skipDeadSetup = false, debugLayer = false;
    std::size_t cycles = 6, warm = 4, windows = 3;
};

BenchOptions parseOptions()
{
    BenchOptions      options;
    std::stringstream list(environment("REREVVED_RECORD_OPTIONS"));
    for (std::string item; std::getline(list, item, ',');)
    {
        if (item == "residency")
            options.residency = true;
        else if (item == "residency_exact")
            options.residency = options.residencyExact = true;
        else if (item == "rtv_cache")
            options.rtvCache = true;
        else if (item == "srv_reuse")
            options.srvReuse = true;
        else if (item == "surface_pool")
            options.surfacePool = true;
        else if (item == "readback_pool")
            options.readbackPool = true;
        else if (item == "forecast")
            options.forecast = true;
        else if (item == "forecast_verify")
            options.forecastVerify = true;
        else if (item == "skip_null_cube")
            options.skipNullCube = true;
        else if (item == "skip_dead_setup")
            options.skipDeadSetup = true;
        else if (item == "debug_layer")
            options.debugLayer = true;
        else if (item == "timing_off")
            options.timingOff = true;
        else if (item == "control")
            options.control = true;
        else if (item == "dump")
            options.dump = true;
        else if (item == "digest")
            options.digest = true;
        else if (item == "packets")
            options.packets = true;
        else if (item == "readback")
            options.readback = true;
        else if (!item.empty())
            FAIL("unknown REREVVED_RECORD_OPTIONS item: " + item);
    }
    const auto number = [](const char* name, std::size_t& value)
    {
        if (const auto text = environment(name); !text.empty())
            value = std::stoul(text);
    };
    number("REREVVED_RECORD_PASSES", options.cycles);
    number("REREVVED_RECORD_WARM", options.warm);
    number("REREVVED_RECORD_WINDOWS", options.windows);
    return options;
}

bool presentable(const NativeRenderFramePass::Target& target)
{
    return target.width == 1280 && target.height == 720 && target.sampleCount == 4 && target.format == NativeDrawReplayTargetFormat::Rgba8 && !target.extraColorTargets;
}

NativeRenderFramePass::Clear fullClear(const NativeRenderFramePass::Target& target)
{
    NativeRenderFramePass::Clear clear;
    clear.rectangle = { 0, 0, std::int32_t(target.width), std::int32_t(target.height) };
    clear.color = clear.depth = clear.stencil = true;
    return clear;
}

struct FrameShape
{
    std::vector<NativeRenderFrame> packets;
    NativeRenderFrame              frame;
    std::size_t                    draws = 0, passes = 0, producers = 0, presentedPasses = 0;
};

// One terminal frame per capture frame: the capture's draws, in order, as
// passes by target, with a producer pass per frame texture they sample.
FrameShape buildFrame(std::vector<NativeDrawReplayRecipe>&& recipes, const BenchOptions& options)
{
    struct Local
    {
        std::uint64_t                 id;
        std::uint32_t                 width, height;
        NativeDrawReplayTextureFormat format;
    };

    std::map<std::uint64_t, Local> locals;
    std::vector<std::uint64_t>     order;
    for (auto& recipe : recipes)
        for (auto& texture : recipe.textures)
            if (texture.frameTextureId)
            {
                const auto found       = locals.try_emplace(texture.frameTextureId, Local{ 2 + locals.size(), texture.width, texture.height, texture.format });
                texture.frameTextureId = found.first->second.id;
            }
    std::vector<std::shared_ptr<const NativeDrawReplayAdmission>> admitted;
    for (auto& recipe : recipes)
    {
        std::string error;
        auto&       slot = admitted.emplace_back();
        UNSCOPED_INFO("a capture recipe admits: " + error);
        REQUIRE(TryAdmitNativeDrawReplayRecipe(recipe, slot, error));
    }

    FrameShape shape;
    auto&      frame = shape.frame;
    shape.draws      = admitted.size();
    std::set<std::uint64_t>                          produced;
    std::size_t                                      first           = 0;
    NativeRenderFramePass*                           lastPresented   = nullptr;
    bool                                             presentedBefore = false, previousPresented = false;
    std::vector<std::pair<std::size_t, std::size_t>> groups;
    while (first < admitted.size())
    {
        auto        target = NativeRenderFrameDrawTarget(admitted[first]->Recipe());
        std::size_t last   = first;
        while (last < admitted.size() && NativeRenderFrameDrawTarget(admitted[last]->Recipe()) == target)
            ++last;
        const bool presented = presentable(target);
        for (std::size_t index = first; index < last; ++index)
            for (const auto& texture : admitted[index]->Recipe().textures)
                if (texture.frameTextureId && produced.insert(texture.frameTextureId).second)
                {
                    const auto& local = std::ranges::find_if(locals, [&](const auto& entry)
                                                             {
                                                                 return entry.second.id == texture.frameTextureId;
                                                             })
                                            ->second;
                    frame.textures.push_back({ local.id, local.width, local.height, local.format });
                    NativeRenderFramePass pass;
                    pass.target = { local.width, local.height, 1, NativeDrawReplayTargetFormat::Rgba8 };
                    NativeRenderFrameResolve resolve;
                    resolve.textureId = local.id;
                    resolve.width     = local.width;
                    resolve.height    = local.height;
                    resolve.readback  = options.readback;
                    if (local.format == NativeDrawReplayTextureFormat::Rg16Float)
                    {
                        pass.target.format = NativeDrawReplayTargetFormat::Rg16Snorm;
                        resolve.valueScale = 32.0F;
                    }
                    else if (local.format == NativeDrawReplayTextureFormat::R32Float)
                        resolve.depth = true;
                    else if (local.format == NativeDrawReplayTextureFormat::Rgb10a2)
                        pass.target.format = NativeDrawReplayTargetFormat::Rgb10a2;
                    else
                    {
                        UNSCOPED_INFO(std::format("a frame texture has format {} with no producer", int(local.format)));
                        REQUIRE(local.format == NativeDrawReplayTextureFormat::Rgba8);
                    }
                    pass.clears.push_back(fullClear(pass.target));
                    pass.resolves.push_back(resolve);
                    frame.passes.push_back(std::move(pass));
                    ++shape.producers;
                    previousPresented = false;
                }
        NativeRenderFramePass pass;
        pass.target = target;
        if (presented)
            pass.target.depthEdramBase = 0;
        pass.presented = presented;
        for (std::size_t index = first; index < last; ++index)
            if (!(options.control && index % 100 == 50))
                pass.admittedDraws.push_back(admitted[index]);
        if (presented && presentedBefore)
        {
            pass.preservePreviousAttachments = previousPresented;
            pass.resumeAttachments           = !previousPresented;
        }
        else
            pass.clears.push_back(fullClear(pass.target));
        if (options.digest && !presented)
        {
            // Digest only: makes this run's output observable, which no later pass consumes.
            const auto               id = 1000 + groups.size();
            const bool               rg = target.format == NativeDrawReplayTargetFormat::Rg16Snorm;
            NativeRenderFrameResolve resolve;
            resolve.textureId = id;
            resolve.width     = target.width;
            resolve.height    = target.height;
            resolve.readback  = options.readback;
            if (target.sampleCount > 1)
                resolve.samples = { 0, 3 };
            if (rg)
                resolve.valueScale = 32.0F;
            pass.resolves.push_back(resolve);
            frame.textures.push_back({ id, target.width, target.height, rg ? NativeDrawReplayTextureFormat::Rg16Float : NativeDrawReplayTextureFormat::Rgba8 });
        }
        frame.passes.push_back(std::move(pass));
        presentedBefore   = presentedBefore || presented;
        previousPresented = presented;
        groups.push_back({ frame.passes.size(), frame.textures.size() });
        first = last;
    }
    for (const auto& pass : frame.passes)
        shape.presentedPasses += pass.presented;
    if (options.packets && groups.size() > 1)
    {
        std::size_t passBegin = 0, textureBegin = 0;
        for (std::size_t group = 0; group + 1 < groups.size(); ++group)
        {
            NativeRenderFrame packet;
            packet.identityAttachments = true;
            packet.passes.assign(std::make_move_iterator(frame.passes.begin() + passBegin), std::make_move_iterator(frame.passes.begin() + groups[group].first));
            packet.textures.assign(frame.textures.begin() + textureBegin, frame.textures.begin() + groups[group].second);
            shape.packets.push_back(std::move(packet));
            passBegin    = groups[group].first;
            textureBegin = groups[group].second;
        }
        frame.passes.erase(frame.passes.begin(), frame.passes.begin() + passBegin);
        for (auto& pass : frame.passes)
            for (auto& resolve : pass.resolves)
                resolve.readback = false;
        frame.textures.erase(frame.textures.begin(), frame.textures.begin() + textureBegin);
    }
    for (auto& pass : frame.passes)
        if (pass.presented)
            lastPresented = &pass;
    UNSCOPED_INFO("the capture frame has a presentable target");
    REQUIRE(lastPresented);
    NativeRenderFrameResolve output;
    output.textureId = 1;
    output.width     = 1280;
    output.height    = 720;
    output.samples   = { 0, 3 };
    lastPresented->resolves.push_back(output);
    frame.textures.insert(frame.textures.begin(), { 1, 1280, 720, NativeDrawReplayTextureFormat::Rgba8 });
    frame.outputTextureId      = 1;
    frame.identityAttachments  = true;
    frame.returnGpuOutput      = !options.digest;
    frame.returnResolvedOutput = options.digest;
    for (std::size_t index = 0; index < frame.gammaTable.size(); ++index)
        frame.gammaTable[index] = static_cast<std::uint32_t>(index * 4 + (index >> 6));
    std::string error;
    bool        valid = true;
    if (shape.packets.empty())
        valid = BatchNativeRenderFrame(frame, error) && ValidateNativeRenderFrame(frame, error);
    else
    {
        NativeRenderFramePrefixState chain;
        for (auto& packet : shape.packets)
        {
            valid = valid && BatchNativeRenderFrame(packet, error) && chain.Append(packet, error);
            frame.continuedPrefixPasses += packet.passes.size();
            shape.passes += packet.passes.size();
        }
        valid = valid && BatchNativeRenderFrame(frame, error) && chain.FinishTerminal(frame, error);
    }
    UNSCOPED_INFO("the capture frame validates: " + error);
    REQUIRE(valid);
    shape.passes += frame.passes.size();
    return shape;
}

std::uint64_t fnv(const std::vector<std::uint8_t>& bytes)
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto byte : bytes)
        hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}

std::uint64_t threadCpuNanoseconds(std::uint32_t threadId)
{
    if (!threadId)
        return 0;
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
    if (!thread)
        return 0;
    FILETIME   created{}, exited{}, kernel{}, user{};
    const bool ok = GetThreadTimes(thread, &created, &exited, &kernel, &user) != 0;
    CloseHandle(thread);
    const auto value = [](const FILETIME& time)
    {
        return (std::uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime) * 100;
    };
    return ok ? value(kernel) + value(user) : 0;
}

ComPtr<IDXGIAdapter1> pickAdapter(std::string& description)
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return {};
    for (UINT index = 0;; ++index)
    {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
            return {};
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        std::wstring wide(desc.Description);
        description = std::format("{} (vendor {:04x} device {:04x}, {} MB dedicated)", std::string(wide.begin(), wide.end()), desc.VendorId, desc.DeviceId, desc.DedicatedVideoMemory >> 20);
        return adapter;
    }
}

struct Window
{
    NativeDrawReplayTimingStats before, after;
    NativeDrawReplayCacheStats  cacheBefore, cacheAfter;
    std::uint64_t               cpuBefore = 0, cpuAfter = 0;
    double                      wallMs = 0;
    std::size_t                 frames = 0;
};

void report(const Window& window, std::size_t index, std::ostream& out)
{
    const auto  frames = double(window.frames);
    const auto& a      = window.after;
    const auto& b      = window.before;
    const auto  ms     = [&](std::uint64_t later, std::uint64_t earlier)
    {
        return double(later - earlier) / 1e6 / frames;
    };
    const auto mb = [&](std::uint64_t later, std::uint64_t earlier)
    {
        return double(later - earlier) / 1048576.0 / frames;
    };
    const auto per = [&](std::uint64_t later, std::uint64_t earlier)
    {
        return double(later - earlier) / frames;
    };
    const auto draws = per(a.recordedDraws, b.recordedDraws);
    out << std::format("window {}: {} frames, wall {:.2f} ms/frame, stream cpu {:.2f} ms/frame, stream busy {:.2f} ms/frame\n", index, window.frames, window.wallMs / frames, double(window.cpuAfter - window.cpuBefore) / 1e6 / frames, ms(a.streamBusyNanoseconds, b.streamBusyNanoseconds));
    out << std::format("  recorded draws {:.1f}/frame, recording {:.3f} ms/frame = {:.3f} us/draw, draw_upload {:.3f} ms/frame, fence_wait {:.3f} ms/frame, texture_prepare {:.3f} ms/frame, pipeline_create {:.3f} ms/frame\n", draws, ms(a.recordingNanoseconds, b.recordingNanoseconds), ms(a.recordingNanoseconds, b.recordingNanoseconds) * 1e3 / draws, ms(a.drawUploadNanoseconds, b.drawUploadNanoseconds), ms(a.fenceWaitNanoseconds, b.fenceWaitNanoseconds), ms(a.texturePrepareNanoseconds, b.texturePrepareNanoseconds), ms(a.pipelineNanoseconds, b.pipelineNanoseconds));
    std::string phases;
    for (std::size_t phase = 0; phase < a.recordingPhaseNanoseconds.size(); ++phase)
        phases += std::format(" {}={:.3f}", NativeDrawReplayTimingStats::kRecordingPhases[phase], ms(a.recordingPhaseNanoseconds[phase], b.recordingPhaseNanoseconds[phase]));
    out << "  phases ms/frame:" << phases << '\n';
    std::string stages;
    double      stageTotal = 0;
    for (std::size_t stage = 0; stage < a.streamStageNanoseconds.size(); ++stage)
    {
        const auto value = ms(a.streamStageNanoseconds[stage], b.streamStageNanoseconds[stage]);
        stages += std::format(" {}={:.3f}", NativeDrawReplayTimingStats::kStreamStages[stage], value);
        if (!std::string_view(NativeDrawReplayTimingStats::kStreamStages[stage]).starts_with("idle"))
            stageTotal += value;
    }
    out << std::format("  stream stages ms/frame (exclusive; sum without idle {:.3f}):{}\n", stageTotal, stages);
    std::string splits;
    for (std::size_t split = 0; split < a.uploadSplitNanoseconds.size(); ++split)
        splits += std::format(" {}={:.3f}", NativeDrawReplayTimingStats::kUploadSplits[split], ms(a.uploadSplitNanoseconds[split], b.uploadSplitNanoseconds[split]));
    out << "  draw_upload split ms/frame:" << splits << '\n';
    std::string binds;
    for (std::size_t kind = 0; kind < a.bindCounts.size(); ++kind)
    {
        const auto count  = a.bindCounts[kind] - b.bindCounts[kind];
        const auto repeat = a.bindRepeats[kind] - b.bindRepeats[kind];
        binds += std::format(" {}={:.0f}/{:.0f}%", NativeDrawReplayTimingStats::kBindKinds[kind], double(count) / frames, count ? 100.0 * double(repeat) / double(count) : 0.0);
    }
    out << "  binds per frame / % equal to the previous draw's:" << binds << '\n';
    const auto lookups = a.pipelineLookups - b.pipelineLookups;
    out << std::format("  pipeline cache lookups {:.0f}/frame, {:.1f} entries compared per lookup\n", double(lookups) / frames, lookups ? double(a.pipelineLookupSteps - b.pipelineLookupSteps) / double(lookups) : 0.0);
    out << std::format("  submissions {:.2f}/frame (chunk {:.2f}), stream queue waits {:.2f}/frame ({:.3f} ms)\n", per(a.queueSubmissions, b.queueSubmissions), per(a.chunkSubmissions, b.chunkSubmissions), per(a.streamQueueWaits, b.streamQueueWaits), ms(a.streamQueueWaitNanoseconds, b.streamQueueWaitNanoseconds));
    std::string uploads;
    for (std::size_t kind = 0; kind < a.drawUploadBytes.size(); ++kind)
        uploads += std::format(" {}={:.2f}", NativeDrawReplayTimingStats::kDrawUploadKinds[kind], mb(a.drawUploadBytes[kind], b.drawUploadBytes[kind]));
    out << "  draw upload MB/frame:" << uploads << '\n';
    std::string outcomes;
    for (std::size_t outcome = 0; outcome < a.textureOutcomes.size(); ++outcome)
        outcomes += std::format(" {}={:.1f}", NativeDrawReplayTimingStats::kTextureOutcomes[outcome], per(a.textureOutcomes[outcome], b.textureOutcomes[outcome]));
    if (a.forecastVerified != b.forecastVerified)
        out << std::format("  forecast verify: {} frames compared, {} mismatches (cumulative)\n", a.forecastVerified, a.forecastMismatches);
    out << std::format("  descriptors/frame: texture_srv_writes {:.0f}, rtv_writes {:.0f}, srv_table_reuses {:.0f}, texture_descriptor_reuses {:.0f}; texture slots/frame:{}\n", per(a.textureSrvWrites, b.textureSrvWrites), per(a.rtvWrites, b.rtvWrites), per(a.srvTableReuses, b.srvTableReuses), per(a.textureDescriptorReuses, b.textureDescriptorReuses), outcomes);
    out << std::format("  residency/frame: hits {:.1f}, avoided {:.2f} MB, misses {:.1f}, copied {:.2f} MB, fallbacks {:.1f}; gauges: footprint {} MB, entries {}, payload {} MB\n", per(a.residentHits, b.residentHits), mb(a.residentBytesAvoided, b.residentBytesAvoided), per(a.residentMisses, b.residentMisses), mb(a.residentCopyBytes, b.residentCopyBytes), per(a.residentFallbacks, b.residentFallbacks), a.residentBytes >> 20, a.residentEntries, a.residentPayloadBytes >> 20);
    const auto& cb = window.cacheBefore;
    const auto& ca = window.cacheAfter;
    out << std::format("  creations in window: pipelines {}, textures {}, texture uploads {}, color targets {}, depth targets {}, attachments {}\n", ca.pipelineCreations - cb.pipelineCreations, ca.textureCreations - cb.textureCreations, ca.textureUploadCreations - cb.textureUploadCreations, ca.colorTargetCreations - cb.colorTargetCreations, ca.depthTargetCreations - cb.depthTargetCreations, a.attachmentCreations - b.attachmentCreations);
    out << std::format("  readbacks in window: created {}, pool hits {}, pool evictions {}; pool now idle {} MB, pending {} MB\n", ca.readbackCreations - cb.readbackCreations, ca.readbackPoolHits - cb.readbackPoolHits, ca.readbackPoolEvictions - cb.readbackPoolEvictions, ca.readbackPoolIdleBytes >> 20, ca.readbackPoolPendingBytes >> 20);
    out << std::format("  surface textures in window: created {}, destroyed {}, pool hits {}, returns {}, evictions {}\n", ca.surfaceTextureCreations - cb.surfaceTextureCreations, ca.surfaceTextureDestroys - cb.surfaceTextureDestroys, ca.surfacePoolHits - cb.surfacePoolHits, ca.surfacePoolReturns - cb.surfacePoolReturns, ca.surfacePoolEvictions - cb.surfacePoolEvictions);
}

} // namespace

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

// Records one capture's frames twice, once as the D3D12 route does today (raw
// ID3D12GraphicsCommandList calls) and once through Plume's RenderCommandList,
// and compares what each path asks of the D3D12 runtime. Both paths record
// into the same Plume-created resources and never execute the lists, so the
// result is recording cost and call counts, not GPU time.
namespace cmp
{

using namespace plume;
namespace rec = rerevved::tests::recording;
using rec::Call;

constexpr std::uint32_t kNone      = ~0U;
constexpr std::size_t   kCallCount = std::size_t(Call::Count);
constexpr std::size_t   kLayouts   = kNativeDrawReplayTextureSlots + 1;

// Counts every command-list call the runtime sees and flags state sets that
// repeat the value last set since the list was reset.
struct CallStats
{
    std::array<std::uint64_t, kCallCount> calls{}, redundant{};
    std::uint64_t                         barriers = 0;

    bool                                     hasViewport = false, hasScissor = false, hasTargets = false, hasStencil = false, hasVertex = false, hasIndex = false, hasHeaps = false;
    D3D12_VIEWPORT                           viewport{};
    D3D12_RECT                               scissor{};
    ID3D12RootSignature*                     signature   = nullptr;
    ID3D12PipelineState*                     pipeline    = nullptr;
    UINT                                     targetCount = 0;
    std::array<SIZE_T, 8>                    targetPtr{};
    bool                                     hasDepth = false;
    SIZE_T                                   depthPtr = 0;
    UINT                                     stencil  = 0;
    D3D_PRIMITIVE_TOPOLOGY                   topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VERTEX_BUFFER_VIEW                 vertex{};
    D3D12_INDEX_BUFFER_VIEW                  index{};
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 8> cbv{};
    std::array<bool, 8>                      hasCbv{};
    std::array<UINT64, 8>                    table{};
    std::array<bool, 8>                      hasTable{};
    std::array<ID3D12DescriptorHeap*, 2>     heaps{};

    void ResetState()
    {
        const auto keepCalls     = calls;
        const auto keepRedundant = redundant;
        const auto keepBarriers  = barriers;
        *this                    = CallStats{};
        calls                    = keepCalls;
        redundant                = keepRedundant;
        barriers                 = keepBarriers;
    }

    void Count(Call call, bool same)
    {
        ++calls[std::size_t(call)];
        if (same)
            ++redundant[std::size_t(call)];
    }

    template <Call C, class... A>
    void Note(rec::CallTag<C>, A&&...)
    {
        ++calls[std::size_t(C)];
    }

    void Note(rec::CallTag<Call::Reset>, ID3D12CommandAllocator*, ID3D12PipelineState*)
    {
        ++calls[std::size_t(Call::Reset)];
        ResetState();
    }

    void Note(rec::CallTag<Call::ResourceBarrier>, UINT count, const D3D12_RESOURCE_BARRIER*)
    {
        ++calls[std::size_t(Call::ResourceBarrier)];
        barriers += count;
    }

    void Note(rec::CallTag<Call::RSSetViewports>, UINT count, const D3D12_VIEWPORT* values)
    {
        const bool same = count == 1 && hasViewport && std::memcmp(&viewport, values, sizeof(viewport)) == 0;
        hasViewport     = count == 1;
        if (count == 1)
            viewport = *values;
        Count(Call::RSSetViewports, same);
    }

    void Note(rec::CallTag<Call::RSSetScissorRects>, UINT count, const D3D12_RECT* values)
    {
        const bool same = count == 1 && hasScissor && std::memcmp(&scissor, values, sizeof(scissor)) == 0;
        hasScissor      = count == 1;
        if (count == 1)
            scissor = *values;
        Count(Call::RSSetScissorRects, same);
    }

    void Note(rec::CallTag<Call::SetGraphicsRootSignature>, ID3D12RootSignature* value)
    {
        const bool same = signature == value;
        if (!same)
        {
            hasCbv.fill(false);
            hasTable.fill(false);
        }
        signature = value;
        Count(Call::SetGraphicsRootSignature, same);
    }

    void Note(rec::CallTag<Call::SetPipelineState>, ID3D12PipelineState* value)
    {
        const bool same = pipeline == value;
        pipeline        = value;
        Count(Call::SetPipelineState, same);
    }

    void Note(rec::CallTag<Call::OMSetRenderTargets>, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
    {
        std::array<SIZE_T, 8> now{};
        for (UINT index = 0; index < count && index < now.size(); ++index)
            now[index] = targets ? targets[index].ptr : 0;
        const bool same = hasTargets && targetCount == count && targetPtr == now && hasDepth == (depth != nullptr) && depthPtr == (depth ? depth->ptr : 0);
        hasTargets      = true;
        targetCount     = count;
        targetPtr       = now;
        hasDepth        = depth != nullptr;
        depthPtr        = depth ? depth->ptr : 0;
        Count(Call::OMSetRenderTargets, same);
    }

    void Note(rec::CallTag<Call::OMSetStencilRef>, UINT value)
    {
        const bool same = hasStencil && stencil == value;
        hasStencil      = true;
        stencil         = value;
        Count(Call::OMSetStencilRef, same);
    }

    void Note(rec::CallTag<Call::IASetPrimitiveTopology>, D3D_PRIMITIVE_TOPOLOGY value)
    {
        const bool same = topology == value;
        topology        = value;
        Count(Call::IASetPrimitiveTopology, same);
    }

    void Note(rec::CallTag<Call::IASetVertexBuffers>, UINT slot, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views)
    {
        const bool same = slot == 0 && count == 1 && hasVertex && std::memcmp(&vertex, views, sizeof(vertex)) == 0;
        hasVertex       = slot == 0 && count == 1;
        if (hasVertex)
            vertex = *views;
        Count(Call::IASetVertexBuffers, same);
    }

    void Note(rec::CallTag<Call::IASetIndexBuffer>, const D3D12_INDEX_BUFFER_VIEW* view)
    {
        const bool same = view && hasIndex && std::memcmp(&index, view, sizeof(index)) == 0;
        hasIndex        = view != nullptr;
        if (view)
            index = *view;
        Count(Call::IASetIndexBuffer, same);
    }

    void Note(rec::CallTag<Call::SetGraphicsRootConstantBufferView>, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address)
    {
        const bool same = slot < 8 && hasCbv[slot] && cbv[slot] == address;
        if (slot < 8)
        {
            hasCbv[slot] = true;
            cbv[slot]    = address;
        }
        Count(Call::SetGraphicsRootConstantBufferView, same);
    }

    void Note(rec::CallTag<Call::SetGraphicsRootDescriptorTable>, UINT slot, D3D12_GPU_DESCRIPTOR_HANDLE handle)
    {
        const bool same = slot < 8 && hasTable[slot] && table[slot] == handle.ptr;
        if (slot < 8)
        {
            hasTable[slot] = true;
            table[slot]    = handle.ptr;
        }
        Count(Call::SetGraphicsRootDescriptorTable, same);
    }

    void Note(rec::CallTag<Call::SetDescriptorHeaps>, UINT count, ID3D12DescriptorHeap* const* values)
    {
        const bool same = hasHeaps && count == 2 && heaps[0] == values[0] && heaps[1] == values[1];
        hasHeaps        = count == 2;
        if (hasHeaps)
            heaps = { values[0], values[1] };
        Count(Call::SetDescriptorHeaps, same);
    }

    std::uint64_t Total(Call call) const
    {
        return calls[std::size_t(call)];
    }
};

using CountingList = rec::ForwardingCommandList<CallStats>;

constexpr std::array<Call, 12> kStateCalls{ Call::RSSetViewports, Call::RSSetScissorRects, Call::SetGraphicsRootSignature, Call::SetPipelineState, Call::OMSetRenderTargets, Call::OMSetStencilRef, Call::IASetPrimitiveTopology, Call::IASetVertexBuffers, Call::IASetIndexBuffer, Call::SetGraphicsRootConstantBufferView, Call::SetGraphicsRootDescriptorTable, Call::SetDescriptorHeaps };

using PCall = NativePlumeCall;
constexpr std::array<const char*, std::size_t(PCall::Count)> kPlumeCallNames{ "begin", "end", "barriers", "setViewports", "setScissors", "setGraphicsPipelineLayout", "setPipeline", "setFramebuffer", "setVertexBuffers", "setIndexBuffer", "setGraphicsRootDescriptor", "setGraphicsDescriptorSet", "drawIndexedInstanced", "drawInstanced", "clearColor", "clearDepthStencil", "setStencilReference" };

struct Created
{
    std::uint64_t pipelines = 0, pipelineFailures = 0, shaders = 0, layouts = 0, framebuffers = 0, descriptorSets = 0, views = 0, samplers = 0;
    double        pipelineMs = 0;
};

struct Counters
{
    std::uint64_t                                        srvWrites = 0, samplerWrites = 0, tablesWritten = 0;
    std::array<std::uint64_t, std::size_t(PCall::Count)> plume{};
};

using UploadRef = NativeUploadRef;
using DrawPlan  = NativeDrawPlan;

struct ResolvePlan
{
    std::uint32_t source = 0, destination = 0;
    bool          depth = false;
    DrawPlan      helper;
};

struct PassPlan
{
    std::uint32_t                             target   = 0;
    bool                                      anyDepth = false;
    std::vector<NativeRenderFramePass::Clear> clears;
    std::vector<DrawPlan>                     draws;
    std::vector<ResolvePlan>                  resolves;
    // Live parity runs: a sampled producer pass draws over its whole target in place of its clear, from the seed
    // target in `producerSource`, in the target's format `producer`.
    std::optional<NativeDrawReplayTargetFormat> producer;
    std::uint32_t                               producerSource = kNone;
    std::vector<DrawPlan>                       producerDraws;
};

struct FramePlan
{
    std::vector<PassPlan>   passes;
    std::size_t             draws = 0, resolves = 0, clears = 0, uploadBytes = 0;
    std::set<std::uint32_t> tables, samplerTables;
    std::size_t             viewDescriptors = 0, samplerDescriptors = 0;
};

struct SlotDef
{
    std::uint32_t               placeholder = 0;
    bool                        cube        = false;
    std::array<std::uint8_t, 4> swizzle{ 0, 1, 2, 3 };
    // Vulkan only: a placeholder of the other dimension, written into the array the slot does not use.
    std::uint32_t filler = kNone;
};

struct Placeholder
{
    NativeDrawReplayTextureFormat  format = NativeDrawReplayTextureFormat::Rgba8;
    bool                           cube   = false;
    RenderFormat                   render = RenderFormat::R8G8B8A8_UNORM;
    DXGI_FORMAT                    dxgi   = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::unique_ptr<RenderTexture> texture;
    ID3D12Resource*                resource = nullptr;
    // Parity runs only: the texture's own extent and mips, and the bytes uploaded into every subresource.
    std::uint32_t                                         width = 4, height = 4, mips = 1;
    std::shared_ptr<const NativeDrawReplayTextureVersion> content;
    bool                                                  real = false;
    // Live parity runs only: a target's color texture a table samples in place of an owned texture.
    RenderTexture* alias = nullptr;

    RenderTexture* Texture() const
    {
        return alias ? alias : texture.get();
    }
};

struct TargetSet
{
    std::uint32_t                                 width = 0, height = 0, samples = 1, colorCount = 4;
    std::array<RenderFormat, 4>                   formats{};
    std::array<DXGI_FORMAT, 4>                    dxgi{};
    std::array<std::unique_ptr<RenderTexture>, 4> color;
    std::unique_ptr<RenderTexture>                depth;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 4>    rtv{};
    D3D12_CPU_DESCRIPTOR_HANDLE                   dsv{};
    std::unique_ptr<RenderFramebuffer>            framebufferColor, framebufferDepth;
};

struct RawPipeline
{
    ComPtr<ID3D12PipelineState> pso;
};

// Live parity runs: the resolve stand-in that copies texel (0, 0) of its source over its destination, as HLSL and as
// the SPIR-V DXC made of the same source.
constexpr const char*            kCopyVertexHlsl  = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }";
constexpr const char*            kCopyPixelHlsl   = "Texture2D<float4> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return tex.Load(int3(0, 0, 0)); }";
const std::vector<std::uint32_t> kCopyVertexSpirv = {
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

const std::vector<std::uint32_t> kCopyPixelSpirv = {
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

struct PlumePipeline
{
    std::unique_ptr<RenderPipeline> pipeline;
    ID3D12PipelineState*            d3d   = nullptr;
    bool                            valid = false;
};

using ViewKey   = NativeViewKey;
using DrawState = NativeRecorderDrawState;
using Recorder  = NativeFrameRecorder;

using rerevved::tests::recording_keys::ClearsSlot;
using rerevved::tests::recording_keys::kAllColorSlots;
using rerevved::tests::recording_keys::recordDraw;

} // namespace cmp
} // namespace

namespace
{
namespace cmp
{

std::uint64_t hashBytes(std::span<const std::uint8_t> bytes)
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto byte : bytes)
        hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}

std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

// What the recipes ask for that the Plume D3D12 pipeline description cannot
// carry, counted over the draws of the capture's frames.
struct Expressiveness
{
    std::uint64_t           draws = 0, partialSampleMask = 0, independentBlend = 0, unboundMask = 0, blendFactorUse = 0, depthDraws = 0, stencilDraws = 0, alphaToCoverage = 0, logicOp = 0;
    std::uint64_t           cubeSlots = 0, swizzleSlots = 0, textureSlots = 0, borderSamplers = 0, samplerSlots = 0, anisotropicSamplers = 0, mipBiasSamplers = 0;
    std::set<std::uint32_t> sampleMasks, stencilRefs;
    std::set<std::string>   borders;
};

class World
{
public:
    std::unique_ptr<RenderInterface>                          iface;
    std::unique_ptr<RenderDevice>                             device;
    D3D12Device*                                              device12 = nullptr;
    ID3D12Device*                                             d3d      = nullptr;
    std::unique_ptr<RenderCommandQueue>                       queue;
    std::vector<std::unique_ptr<TargetSet>>                   targets;
    std::map<std::string, std::uint32_t>                      targetIndex;
    std::vector<std::unique_ptr<Placeholder>>                 placeholders;
    std::vector<std::vector<SlotDef>>                         tables;
    std::map<std::string, std::uint32_t>                      tableIndex;
    std::vector<std::vector<NativeDrawReplaySampler>>         samplerTables;
    std::map<std::string, std::uint32_t>                      samplerTableIndex;
    std::map<std::string, std::unique_ptr<RenderSampler>>     samplers;
    std::map<std::string, std::unique_ptr<RenderTextureView>> views;

    std::unique_ptr<RenderBuffer> upload;
    std::uint8_t*                 uploadMapped = nullptr;
    std::uint64_t                 uploadCursor = 0, uploadCapacity = 0;

    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    UINT                         rtvStride = 0, dsvStride = 0, rtvUsed = 0, dsvUsed = 0;

    std::array<ComPtr<ID3D12RootSignature>, kLayouts>           rawSignatures;
    std::array<std::unique_ptr<RenderPipelineLayout>, kLayouts> plumeLayouts;
    std::vector<RawPipeline>                                    rawPipelines;
    std::vector<PlumePipeline>                                  plumePipelines;
    std::map<std::string, std::uint32_t>                        rawPipelineIndex, plumePipelineIndex;
    std::map<const void*, std::unique_ptr<RenderShader>>        shaders;
    std::map<const void*, std::uint64_t>                        shaderHash;
    Created                                                     rawCreated, plumeCreated;
    Expressiveness                                              expressiveness;
    // Vulkan route: the SPIR-V module of each DXIL byte vector the recipes name, keyed by that vector's data
    // pointer, and the failures the bench itself detects (Plume prints the others to stderr).
    bool                                                                    vulkan = false;
    std::map<const void*, std::shared_ptr<const std::vector<std::uint8_t>>> spirvOf;
    std::map<std::string, std::uint64_t>                                    failures;
    std::uint32_t                                                           helperRaw = kNone, helperPlume = kNone, helperStride = 0;
    UploadRef                                                               helperConstants, helperVertex;
    bool                                                                    unavailable = false;
    // Cross-API parity runs: textures carry the capture's own bytes (or seeded content), the resolve stand-in is the
    // one-target helper pipeline on both APIs and the root constants are zero-padded as on Vulkan.
    bool parity         = false;
    bool seededTextures = false;
    // Timing runs: one placeholder object per guest texture, so a per-texture view cache hits only as in production.
    bool                                 distinctTextures = false;
    std::map<std::string, std::uint32_t> distinctPlaceholders;
    // Live parity runs: a frame texture is sampled from the target its producer pass resolved into, in this frame.
    bool                                                  sampleResolves = false;
    std::map<std::uint64_t, std::uint32_t>                resolvedTargets;
    std::map<std::uint32_t, std::uint32_t>                aliasOf;
    std::size_t                                           resolvedSamples = 0, resolveCopies = 0, producerDraws = 0;
    std::map<NativeDrawReplayTargetFormat, std::uint32_t> copyPipelines;
    std::vector<std::unique_ptr<RenderShader>>            copyShaders;
    // The one-texel target the producer draws copy from; ResetTargets fills it with its own color.
    std::uint32_t seed = kNone;

    ~World()
    {
        // VMA asserts on a buffer destroyed while still mapped.
        if (upload && uploadMapped)
            upload->unmap();
    }

    // Counts a Vulkan object whose wrapper or native handle is missing; the D3D12 route has its own checks.
    template <class T>
    void Check(const T* object, const char* what)
    {
        if (vulkan && !(object && rerevved::tests::vulkan_bench::NativeValid(object)))
        {
            ++failures[what];
            FAIL("Plume returned a Vulkan object without a native handle: " << what);
        }
    }

    bool Init(std::uint64_t uploadBytes, std::string& error, bool parityRun = false)
    {
        parity = parityRun;
        iface  = plume::CreateD3D12Interface();
        if (!iface)
        {
            error = "Plume could not create its D3D12 interface";
            return false;
        }
        device = iface->createDevice();
        if (!device)
        {
            error = "Plume could not create a D3D12 device";
            return false;
        }
        device12 = dynamic_cast<D3D12Device*>(device.get());
        if (!device12)
        {
            error = "Plume device is not D3D12";
            return false;
        }
        d3d   = device12->d3d;
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.NumDescriptors = 512;
        if (FAILED(d3d->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&rtvHeap))))
            return false;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        if (FAILED(d3d->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&dsvHeap))))
            return false;
        rtvStride = d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        dsvStride = d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        // A parity run gives the helper the same zeroed 64 KiB constant range as the Vulkan route.
        uploadCapacity = uploadBytes + 4096 + (parity ? 65536 : 0);
        upload         = device->createBuffer(RenderBufferDesc::UploadBuffer(uploadCapacity + (parity ? 65536 : 0)));
        if (!upload)
        {
            error = "could not create the upload buffer";
            return false;
        }
        uploadMapped = static_cast<std::uint8_t*>(upload->map());
        if (!uploadMapped)
        {
            error = "could not map the upload buffer";
            return false;
        }
        if (parity)
        {
            std::memset(uploadMapped, 0, uploadCapacity + 65536);
            helperConstants = Put(std::vector<std::uint8_t>(65536, 0), 256);
        }
        else
            helperConstants = Put({}, 256);
        return true;
    }

    bool InitVulkan(std::uint64_t uploadBytes, std::string& error)
    {
        vulkan = true;
        iface  = rerevved::tests::vulkan_bench::CreateInterface();
        if (!iface)
        {
            error       = "Plume could not create its Vulkan interface";
            unavailable = true;
            return false;
        }
        device = iface->createDevice();
        if (!device || !rerevved::tests::vulkan_bench::IsVulkanDevice(*device))
        {
            error       = "Plume could not create a Vulkan device";
            unavailable = true;
            return false;
        }
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        if (!queue)
        {
            error = "Plume could not create a Vulkan command queue";
            return false;
        }
        // Room for the helper's zeroed 64 KiB constant range on top of the draw data. Plume's Vulkan root descriptors cover
        // min(buffer size, maxUniformBufferRange) bytes from each offset, so the buffer ends 64 KiB past the last constants.
        uploadCapacity = uploadBytes + 4096 + 65536;
        upload         = device->createBuffer(RenderBufferDesc::UploadBuffer(uploadCapacity + 65536, RenderBufferFlag::VERTEX | RenderBufferFlag::INDEX | RenderBufferFlag::CONSTANT));
        if (!upload || !rerevved::tests::vulkan_bench::NativeValid(upload.get()))
        {
            error = "could not create the upload buffer";
            return false;
        }
        uploadMapped = static_cast<std::uint8_t*>(upload->map());
        if (!uploadMapped)
        {
            error = "could not map the upload buffer";
            return false;
        }
        // Every byte a constant range can expose starts defined, padding included; the helper's range is all zeros.
        std::memset(uploadMapped, 0, uploadCapacity + 65536);
        helperConstants = Put(std::vector<std::uint8_t>(65536, 0), 256);
        return true;
    }

    UploadRef Put(std::span<const std::uint8_t> bytes, std::uint64_t alignment)
    {
        uploadCursor = alignUp(uploadCursor, alignment);
        UploadRef ref{ uploadCursor, bytes.size() };
        if (!bytes.empty())
            std::memcpy(uploadMapped + uploadCursor, bytes.data(), bytes.size());
        uploadCursor += std::max<std::uint64_t>(bytes.size(), alignment == 256 ? 256 : 1);
        return ref;
    }

    D3D12_GPU_VIRTUAL_ADDRESS UploadAddress(const UploadRef& ref) const
    {
        return static_cast<D3D12Buffer*>(upload.get())->d3d->GetGPUVirtualAddress() + ref.offset;
    }

    std::uint32_t PlaceholderFor(NativeDrawReplayTextureFormat format, bool cube)
    {
        for (std::uint32_t index = 0; index < placeholders.size(); ++index)
            if (placeholders[index]->format == format && placeholders[index]->cube == cube)
                return index;
        auto holder               = std::make_unique<Placeholder>();
        holder->format            = format;
        holder->cube              = cube;
        const auto [render, dxgi] = benchTextureFormat(format);
        holder->render            = render;
        holder->dxgi              = dxgi;
        holder->texture           = device->createTexture(cube ? RenderTextureDesc::Texture(RenderTextureDimension::TEXTURE_2D, 4, 4, 1, 1, 6, render, RenderTextureFlag::CUBE) : RenderTextureDesc::Texture2D(4, 4, 1, render));
        Check(holder->texture.get(), "placeholder texture handle");
        holder->resource = holder->texture && !vulkan ? static_cast<D3D12Texture*>(holder->texture.get())->d3d : nullptr;
        if (parity)
            holder->content = SeededContent(std::format("placeholder{}:{}", int(format), cube), { 4, 4, format, 1, cube ? NativeDrawReplayTextureDimension::TextureCube : NativeDrawReplayTextureDimension::Texture2D });
        placeholders.push_back(std::move(holder));
        return std::uint32_t(placeholders.size() - 1);
    }

    // A frame texture is keyed by its slot in the frame, as the pool hands a texture of that kind back each frame;
    // any other by its version or bytes object, as production keeps one texture per guest texture. Never by content,
    // and always with the extent, mips, format and dimension, so two guest textures never share one.
    std::uint32_t DistinctPlaceholderFor(const NativeDrawReplayTexture& texture, bool cube)
    {
        const auto object = texture.frameTextureId   ? std::format("F{}", texture.frameTextureId)
                            : texture.textureVersion ? std::format("V{}", reinterpret_cast<std::uintptr_t>(texture.textureVersion.get()))
                            : texture.sharedBytes    ? std::format("S{}", reinterpret_cast<std::uintptr_t>(texture.sharedBytes.get()))
                                                     : std::format("P{}", reinterpret_cast<std::uintptr_t>(texture.payloadBytes().data()));
        const auto key    = std::format("{}.{}x{}.m{}.f{}.d{}.c{}", object, texture.width, texture.height, texture.mipLevels, int(texture.format), int(texture.dimension), cube);
        if (const auto found = distinctPlaceholders.find(key); found != distinctPlaceholders.end())
            return found->second;
        auto holder               = std::make_unique<Placeholder>();
        holder->format            = texture.format;
        holder->cube              = cube;
        const auto [render, dxgi] = benchTextureFormat(texture.format);
        holder->render            = render;
        holder->dxgi              = dxgi;
        holder->texture           = device->createTexture(cube ? RenderTextureDesc::Texture(RenderTextureDimension::TEXTURE_2D, 4, 4, 1, 1, 6, render, RenderTextureFlag::CUBE) : RenderTextureDesc::Texture2D(4, 4, 1, render));
        Check(holder->texture.get(), "placeholder texture handle");
        holder->resource = holder->texture && !vulkan ? static_cast<D3D12Texture*>(holder->texture.get())->d3d : nullptr;
        placeholders.push_back(std::move(holder));
        const auto index = std::uint32_t(placeholders.size() - 1);
        distinctPlaceholders.emplace(key, index);
        return index;
    }

    // The placeholder that samples color slot 0 of a single-sample RGBA8 or RGB10A2 target set, or kNone for another.
    std::uint32_t AliasFor(std::uint32_t target)
    {
        if (const auto found = aliasOf.find(target); found != aliasOf.end())
            return found->second;
        const auto& set = *targets[target];
        if (set.samples != 1 || (set.formats[0] != RenderFormat::R8G8B8A8_UNORM && set.formats[0] != RenderFormat::R10G10B10A2_UNORM))
            return kNone;
        auto holder      = std::make_unique<Placeholder>();
        holder->format   = set.formats[0] == RenderFormat::R8G8B8A8_UNORM ? NativeDrawReplayTextureFormat::Rgba8 : NativeDrawReplayTextureFormat::Rgb10a2;
        holder->render   = set.formats[0];
        holder->dxgi     = set.dxgi[0];
        holder->alias    = set.color[0].get();
        holder->width    = set.width;
        holder->height   = set.height;
        holder->resource = !vulkan ? static_cast<D3D12Texture*>(holder->alias)->d3d : nullptr;
        placeholders.push_back(std::move(holder));
        const auto index = std::uint32_t(placeholders.size() - 1);
        aliasOf.emplace(target, index);
        return index;
    }

    // Parity runs: counts of the texture content kinds the plans use.
    struct AssetStats
    {
        std::uint32_t                textures = 0, real = 0, seededFrame = 0, seededOther = 0, cubes = 0, mipped = 0;
        std::uint64_t                contentBytes = 0;
        std::map<int, std::uint32_t> formats;
    } assets;

    static void FillSeeded(std::vector<std::uint8_t>& bytes, NativeDrawReplayTextureFormat format, std::uint64_t seed)
    {
        const auto half = [](float value)
        {
            const auto bits     = std::bit_cast<std::uint32_t>(value);
            const int  exponent = int((bits >> 23) & 255) - 127 + 15;
            return exponent <= 0 ? std::uint16_t(0) : std::uint16_t((exponent << 10) | ((bits >> 13) & 0x3FF));
        };
        const auto unit = [&](std::uint64_t index)
        {
            return float(rerevved::tests::parity::Mix(seed ^ (index * 0x9E3779B97F4A7C15ULL)) >> 40) / 16777216.0F;
        };
        switch (format)
        {
            case NativeDrawReplayTextureFormat::Rgba16Float:
            case NativeDrawReplayTextureFormat::Rg16Float:
                // Finite halves in [0, 1), so that no texel is NaN or infinity.
                for (std::size_t lane = 0; lane * 2 < bytes.size(); ++lane)
                {
                    const auto value    = half(unit(lane));
                    bytes[lane * 2]     = std::uint8_t(value);
                    bytes[lane * 2 + 1] = std::uint8_t(value >> 8);
                }
                break;
            case NativeDrawReplayTextureFormat::R32Float:
                for (std::size_t lane = 0; lane * 4 < bytes.size(); ++lane)
                {
                    const auto value = std::bit_cast<std::uint32_t>(unit(lane));
                    for (std::size_t byte = 0; byte < 4; ++byte)
                        bytes[lane * 4 + byte] = std::uint8_t(value >> (8 * byte));
                }
                break;
            default:
                // Any bytes are valid texels of the normalized and block-compressed formats.
                for (std::size_t word = 0; word * 8 < bytes.size(); ++word)
                {
                    const auto value = rerevved::tests::parity::Mix(seed ^ (word * 0x9E3779B97F4A7C15ULL));
                    for (std::size_t byte = 0; byte < 8 && word * 8 + byte < bytes.size(); ++byte)
                        bytes[word * 8 + byte] = std::uint8_t(value >> (8 * byte));
                }
                break;
        }
    }

    // Deterministic content of a layout that differs per key and per texel, in the layout's own mips and faces.
    static std::shared_ptr<const NativeDrawReplayTextureVersion> SeededContent(const std::string& key, const NativeDrawReplayTextureLayout& layout)
    {
        std::size_t bytes = 0, subresources = 0;
        if (!SizeNativeDrawReplayTextureLayout(layout, bytes, subresources))
            return nullptr;
        NativeDrawReplayTexture texture;
        texture.width     = layout.width;
        texture.height    = layout.height;
        texture.format    = layout.format;
        texture.mipLevels = layout.mipLevels;
        texture.dimension = layout.dimension;
        texture.bytes.resize(bytes);
        FillSeeded(texture.bytes, layout.format, rerevved::tests::parity::Mix(hashBytes({ reinterpret_cast<const std::uint8_t*>(key.data()), key.size() })));
        std::string error;
        if (!CopyNativeDrawReplayTextureVersion(texture, error))
            return nullptr;
        return texture.textureVersion;
    }

    std::map<std::string, std::uint32_t> assetIndex;

    // The texture of one recipe slot with its own extent, mips, faces and content: the capture's payload when it carries
    // one, seeded content for a frame texture (whose producer is a resolve this bench stands in for).
    std::uint32_t AssetFor(std::uint32_t frame, const NativeDrawReplayTexture& texture)
    {
        const bool                          cube = texture.dimension == NativeDrawReplayTextureDimension::TextureCube;
        const NativeDrawReplayTextureLayout layout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
        const std::string                   key = std::format("{}|{}x{}|{}|{}|{}", TextureIdentity(frame, texture), texture.width, texture.height, int(texture.format), texture.mipLevels, cube);
        if (const auto found = assetIndex.find(key); found != assetIndex.end())
            return found->second;
        auto holder               = std::make_unique<Placeholder>();
        holder->format            = texture.format;
        holder->cube              = cube;
        holder->real              = true;
        holder->width             = texture.width;
        holder->height            = texture.height;
        holder->mips              = texture.mipLevels;
        const auto [render, dxgi] = benchTextureFormat(texture.format);
        holder->render            = render;
        holder->dxgi              = dxgi;
        if (!seededTextures && !texture.frameTextureId && texture.textureVersion)
        {
            holder->content = texture.textureVersion;
            ++assets.real;
        }
        else if (!seededTextures && !texture.frameTextureId && !texture.payloadBytes().empty())
        {
            NativeDrawReplayTexture copy = texture;
            std::string             error;
            if (CopyNativeDrawReplayTextureVersion(copy, error))
                holder->content = copy.textureVersion;
            ++assets.real;
        }
        else
        {
            holder->content = SeededContent(std::format("{}|{}x{}|{}|{}|{}", SeedIdentity(frame, texture), texture.width, texture.height, int(texture.format), texture.mipLevels, cube), layout);
            ++(texture.frameTextureId ? assets.seededFrame : assets.seededOther);
        }
        if (!holder->content)
            FAIL("a texture asset has no content: " << key);
        holder->texture = device->createTexture(cube ? RenderTextureDesc::Texture(RenderTextureDimension::TEXTURE_2D, texture.width, texture.height, 1, texture.mipLevels, 6, render, RenderTextureFlag::CUBE) : RenderTextureDesc::Texture2D(texture.width, texture.height, texture.mipLevels, render));
        if (!holder->texture || (vulkan && !rerevved::tests::vulkan_bench::NativeValid(holder->texture.get())))
            FAIL("Plume could not create a sampled texture: " << key);
        holder->resource = !vulkan ? static_cast<D3D12Texture*>(holder->texture.get())->d3d : nullptr;
        ++assets.textures;
        assets.cubes += cube;
        assets.mipped += texture.mipLevels > 1;
        assets.contentBytes += holder->content->Payload()->size();
        ++assets.formats[int(texture.format)];
        placeholders.push_back(std::move(holder));
        assetIndex[key] = std::uint32_t(placeholders.size() - 1);
        return assetIndex[key];
    }

    // `separate` keeps a synthetic producer pass off the attachment that captured draws render to (parity runs only).
    std::uint32_t TargetFor(std::uint32_t width, std::uint32_t height, std::uint32_t samples, std::array<NativeDrawReplayTargetFormat, 4> formats, std::uint32_t colorCount, const char* group = "")
    {
        samples         = std::max<std::uint32_t>(samples, 1);
        std::string key = std::format("{}x{}x{}:{}:{}.{}.{}.{}{}", width, height, samples, colorCount, int(formats[0]), int(formats[1]), int(formats[2]), int(formats[3]), group);
        if (const auto found = targetIndex.find(key); found != targetIndex.end())
            return found->second;
        auto set        = std::make_unique<TargetSet>();
        set->width      = width;
        set->height     = height;
        set->samples    = samples;
        set->colorCount = colorCount;
        std::array<const RenderTexture*, 4> colors{};
        for (std::uint32_t slot = 0; slot < colorCount; ++slot)
        {
            const auto [render, dxgi] = benchTargetFormat(formats[slot]);
            set->formats[slot]        = render;
            set->dxgi[slot]           = dxgi;
            set->color[slot]          = device->createTexture(RenderTextureDesc::ColorTarget(width, height, render, RenderMultisampling(samples)));
            colors[slot]              = set->color[slot].get();
            Check(set->color[slot].get(), "color target texture handle");
            if (!vulkan)
            {
                set->rtv[slot] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
                set->rtv[slot].ptr += SIZE_T(rtvUsed++) * rtvStride;
                d3d->CreateRenderTargetView(static_cast<D3D12Texture*>(set->color[slot].get())->d3d, nullptr, set->rtv[slot]);
            }
        }
        set->framebufferColor = device->createFramebuffer(RenderFramebufferDesc(colors.data(), colorCount));
        Check(set->framebufferColor.get(), "color framebuffer handle");
        ++plumeCreated.framebuffers;
        if (colorCount == 4)
        {
            set->depth = device->createTexture(RenderTextureDesc::DepthTarget(width, height, RenderFormat::D24_UNORM_S8_UINT, RenderMultisampling(samples)));
            Check(set->depth.get(), "depth target texture handle");
            if (!vulkan)
            {
                set->dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
                set->dsv.ptr += SIZE_T(dsvUsed++) * dsvStride;
                // The texture is typeless (R24G8), so the raw view names its format.
                D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
                dsvDesc.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
                dsvDesc.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
                d3d->CreateDepthStencilView(static_cast<D3D12Texture*>(set->depth.get())->d3d, &dsvDesc, set->dsv);
            }
            set->framebufferDepth = device->createFramebuffer(RenderFramebufferDesc(colors.data(), colorCount, set->depth.get()));
            Check(set->framebufferDepth.get(), "depth framebuffer handle");
            ++plumeCreated.framebuffers;
        }
        targets.push_back(std::move(set));
        targetIndex[key] = std::uint32_t(targets.size() - 1);
        return targetIndex[key];
    }

    std::uint32_t TableFor(const std::string& key, std::vector<SlotDef> slots)
    {
        if (const auto found = tableIndex.find(key); found != tableIndex.end())
            return found->second;
        tables.push_back(std::move(slots));
        tableIndex[key] = std::uint32_t(tables.size() - 1);
        return tableIndex[key];
    }

    std::uint32_t SamplerTableFor(const std::string& key, std::vector<NativeDrawReplaySampler> list)
    {
        if (const auto found = samplerTableIndex.find(key); found != samplerTableIndex.end())
            return found->second;
        samplerTables.push_back(std::move(list));
        samplerTableIndex[key] = std::uint32_t(samplerTables.size() - 1);
        return samplerTableIndex[key];
    }

    ID3D12RootSignature* RawSignature(std::uint32_t textureCount)
    {
        auto& slot = rawSignatures[textureCount];
        if (!slot)
        {
            std::string error;
            if (!CreateNativeReplayDrawRootSignature(d3d, textureCount, slot, error))
                return nullptr;
        }
        return slot.Get();
    }

    RenderPipelineLayout* PlumeLayout(std::uint32_t textureCount)
    {
        auto& slot = plumeLayouts[textureCount];
        if (!slot)
        {
            slot = CreateNativePlumeDrawLayout(*device, textureCount);
            Check(slot.get(), "pipeline layout handle");
            ++plumeCreated.layouts;
        }
        return slot.get();
    }

    RenderShader* PlumeShader(std::span<const std::uint8_t> bytes)
    {
        const auto found = shaders.find(bytes.data());
        if (found != shaders.end())
            return found->second.get();
        auto shader = device->createShader(bytes.data(), bytes.size(), "main", RenderShaderFormat::DXIL);
        ++plumeCreated.shaders;
        auto* raw = shader.get();
        shaders.emplace(bytes.data(), std::move(shader));
        return raw;
    }

    // The Vulkan shader for a recipe stage, or null when the SPIR-V pack has no variant for it.
    RenderShader* SpirvShader(std::span<const std::uint8_t> dxil)
    {
        const auto mapped = spirvOf.find(dxil.data());
        if (mapped == spirvOf.end() || !mapped->second || mapped->second->empty())
            return nullptr;
        const auto found = shaders.find(mapped->second.get());
        if (found != shaders.end())
            return found->second.get();
        auto shader = device->createShader(mapped->second->data(), mapped->second->size(), "main", RenderShaderFormat::SPIRV);
        ++plumeCreated.shaders;
        if (!rerevved::tests::vulkan_bench::ShaderValid(shader.get()))
            FAIL("Plume returned a Vulkan shader without a native handle");
        auto* raw = shader.get();
        shaders.emplace(mapped->second.get(), std::move(shader));
        return raw;
    }

    ComPtr<ID3D12PipelineState> MakeRawPipeline(const NativeDrawReplayRecipe& recipe, const NativeRenderFramePass::Target& target, std::uint32_t textureCount, bool depth)
    {
        const auto       inputElements = NativeReplayInputLayout(recipe.vertexAttributeCount);
        const auto       blends        = NativeDrawReplayPsoBlends(recipe);
        D3D12_BLEND_DESC blend{};
        blend.AlphaToCoverageEnable  = recipe.blend.alphaToCoverage ? TRUE : FALSE;
        blend.IndependentBlendEnable = blends.independent ? TRUE : FALSE;
        for (std::size_t index = 0; index < 8; ++index)
        {
            const auto& slot          = blends.slots[index];
            auto&       out           = blend.RenderTarget[index];
            out.BlendEnable           = slot.enabled ? TRUE : FALSE;
            out.SrcBlend              = benchBlendD3D12(slot.sourceColor);
            out.DestBlend             = benchBlendD3D12(slot.destinationColor);
            out.BlendOp               = benchBlendOpD3D12(slot.colorOp);
            out.SrcBlendAlpha         = benchBlendD3D12(slot.sourceAlpha);
            out.DestBlendAlpha        = benchBlendD3D12(slot.destinationAlpha);
            out.BlendOpAlpha          = benchBlendOpD3D12(slot.alphaOp);
            out.RenderTargetWriteMask = slot.writeMask;
        }
        D3D12_RASTERIZER_DESC raster{};
        raster.FillMode              = D3D12_FILL_MODE_SOLID;
        raster.CullMode              = static_cast<D3D12_CULL_MODE>(recipe.rasterizer.cull + 1);
        raster.FrontCounterClockwise = recipe.rasterizer.frontCounterClockwise;
        raster.DepthClipEnable       = recipe.rasterizer.depthClip ? TRUE : FALSE;
        raster.MultisampleEnable     = TRUE;
        D3D12_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable      = recipe.depth.enabled;
        ds.DepthWriteMask   = recipe.depth.writeEnabled ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc        = static_cast<D3D12_COMPARISON_FUNC>(recipe.depth.compare);
        ds.StencilEnable    = recipe.stencil.enabled;
        ds.StencilReadMask  = recipe.stencil.readMask;
        ds.StencilWriteMask = recipe.stencil.writeMask;
        const auto face     = [](const NativeDrawReplayStencilState::Face& value)
        {
            return D3D12_DEPTH_STENCILOP_DESC{ static_cast<D3D12_STENCIL_OP>(value.fail), static_cast<D3D12_STENCIL_OP>(value.depthFail), static_cast<D3D12_STENCIL_OP>(value.pass), static_cast<D3D12_COMPARISON_FUNC>(value.compare) };
        };
        ds.FrontFace = face(recipe.stencil.front);
        ds.BackFace  = face(recipe.stencil.back);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = RawSignature(textureCount);
        pso.VS             = { recipe.vertexShaderBytes().data(), recipe.vertexShaderBytes().size() };
        if (!recipe.depthOnly)
            pso.PS = { recipe.pixelShaderBytes().data(), recipe.pixelShaderBytes().size() };
        pso.BlendState            = blend;
        pso.SampleMask            = NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask);
        pso.RasterizerState       = raster;
        pso.DepthStencilState     = ds;
        pso.DSVFormat             = depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN;
        pso.InputLayout           = { inputElements.data(), static_cast<UINT>(inputElements.size()) };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets      = 4;
        pso.SampleDesc            = { std::max<std::uint32_t>(recipe.sampleCount, 1), 0 };
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            pso.RTVFormats[slot] = benchTargetFormat(NativeRenderFrameSlotFormat(target, slot)).second;
        ComPtr<ID3D12PipelineState> out;
        if (FAILED(d3d->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&out))))
            return {};
        return out;
    }

    // `helper` makes the resolve stand-in: one RGBA8 target of one sample, no depth.
    std::unique_ptr<RenderPipeline> MakePlumePipeline(const NativeDrawReplayRecipe& recipe, const NativeRenderFramePass::Target& target, std::uint32_t textureCount, bool depth, bool helper = false)
    {
        const RenderShader* vertexShader = nullptr;
        const RenderShader* pixelShader  = nullptr;
        if (vulkan)
        {
            vertexShader = SpirvShader(recipe.vertexShaderBytes());
            pixelShader  = recipe.depthOnly ? nullptr : SpirvShader(recipe.pixelShaderBytes());
            if (!vertexShader || (!recipe.depthOnly && !pixelShader))
            {
                ++failures[vertexShader ? "no SPIR-V variant mapped for the pixel stage" : "no SPIR-V variant mapped for the vertex stage"];
                return nullptr;
            }
        }
        else
        {
            vertexShader = PlumeShader(recipe.vertexShaderBytes());
            pixelShader  = recipe.depthOnly ? nullptr : PlumeShader(recipe.pixelShaderBytes());
        }
        std::array<NativeDrawReplayTargetFormat, 4> slotFormats{};
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            slotFormats[slot] = NativeRenderFrameSlotFormat(target, slot);
        auto desc        = MakeNativeGuestPipelineDesc(recipe, textureCount, slotFormats);
        desc.depthFormat = depth && !helper ? std::optional<NativeDepthFormat>(NativeDepthFormat::D24S8) : std::nullopt;
        // Bench only: the production factory refuses a sample mask that clears a sample. The earlier evidence recorded such captures
        // with a full mask, so the bench keeps that to stay comparable (the capture's masks are 1 and 15, which are full anyway).
        desc.rasterSampleMask = 0xFFFFFFFFU;
        if (helper)
        {
            desc.renderTargetCount     = 1;
            desc.targetFormats         = { NativeDrawReplayTargetFormat::Rgba8 };
            desc.depthEnabled          = false;
            desc.depthWriteEnabled     = false;
            desc.stencilEnabled        = false;
            desc.blend.alphaToCoverage = false;
            desc.sampleCount           = 1;
        }
        auto created = CreateNativePlumeGraphicsPipeline(*device, PlumeLayout(textureCount), vertexShader, pixelShader, desc);
        if (created.refusal)
            ++failures[created.refusal];
        return std::move(created.object);
    }

    std::uint64_t ShaderId(std::span<const std::uint8_t> bytes)
    {
        const auto found = shaderHash.find(bytes.data());
        if (found != shaderHash.end())
            return found->second;
        return shaderHash.emplace(bytes.data(), hashBytes(bytes)).first->second;
    }

    // Both pipelines of a draw; created at first sight, timed apart from recording.
    void PipelinesFor(const NativeDrawReplayRecipe& recipe, const NativeRenderFramePass::Target& target, std::uint32_t textureCount, bool depth, DrawPlan& plan)
    {
        const auto  blends = NativeDrawReplayPsoBlends(recipe);
        std::string state  = std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}", textureCount, recipe.sampleCount, NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask), depth, recipe.vertexAttributeCount, recipe.depthOnly, recipe.depth.enabled, recipe.depth.writeEnabled, recipe.depth.compare, recipe.rasterizer.cull, recipe.rasterizer.frontCounterClockwise, recipe.rasterizer.depthClip, recipe.blend.alphaToCoverage, blends.independent);
        for (std::uint32_t slot = 0; slot < 4; ++slot)
        {
            const auto& blend = blends.slots[slot];
            state += std::format("|t{}b{}.{}.{}.{}.{}.{}.{}.{}", int(NativeRenderFrameSlotFormat(target, slot)), blend.enabled, int(blend.sourceColor), int(blend.destinationColor), int(blend.colorOp), int(blend.sourceAlpha), int(blend.destinationAlpha), int(blend.alphaOp), blend.writeMask);
        }
        const auto& stencil = recipe.stencil;
        state += std::format("|s{}.{}.{}.{}.{}.{}.{}.{}.{}.{}.{}.{}", stencil.enabled, stencil.readMask, stencil.writeMask, int(stencil.front.compare), int(stencil.front.fail), int(stencil.front.depthFail), int(stencil.front.pass), int(stencil.back.compare), int(stencil.back.fail), int(stencil.back.depthFail), int(stencil.back.pass), 0);
        const std::string shaderPart = std::format("|v{:016x}p{:016x}", ShaderId(recipe.vertexShaderBytes()), recipe.depthOnly ? 0 : ShaderId(recipe.pixelShaderBytes()));
        const std::string rawKey     = state + shaderPart;
        const std::string plumeKey   = rawKey;
        if (vulkan)
            plan.rawPipeline = 0;
        else if (const auto found = rawPipelineIndex.find(rawKey); found != rawPipelineIndex.end())
            plan.rawPipeline = found->second;
        else
        {
            const auto  start = std::chrono::steady_clock::now();
            RawPipeline entry;
            entry.pso = MakeRawPipeline(recipe, target, textureCount, depth);
            rawCreated.pipelineMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            ++rawCreated.pipelines;
            rawCreated.pipelineFailures += entry.pso ? 0 : 1;
            rawPipelines.push_back(std::move(entry));
            plan.rawPipeline         = std::uint32_t(rawPipelines.size() - 1);
            rawPipelineIndex[rawKey] = plan.rawPipeline;
        }
        if (const auto found = plumePipelineIndex.find(plumeKey); found != plumePipelineIndex.end())
            plan.plumePipeline = found->second;
        else
        {
            const auto    start = std::chrono::steady_clock::now();
            PlumePipeline entry;
            entry.pipeline = MakePlumePipeline(recipe, target, textureCount, depth);
            plumeCreated.pipelineMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            ++plumeCreated.pipelines;
            if (entry.pipeline && !vulkan)
                entry.d3d = static_cast<D3D12GraphicsPipeline*>(entry.pipeline.get())->d3d;
            entry.valid = vulkan ? entry.pipeline && rerevved::tests::vulkan_bench::PipelineValid(entry.pipeline.get()) : entry.d3d != nullptr;
            plumeCreated.pipelineFailures += entry.valid ? 0 : 1;
            plumePipelines.push_back(std::move(entry));
            plan.plumePipeline           = std::uint32_t(plumePipelines.size() - 1);
            plumePipelineIndex[plumeKey] = plan.plumePipeline;
        }
    }

    // The seed identity of a texture slot: stable across process runs, so seeded content is reproducible.
    static std::string SeedIdentity(std::uint32_t frame, const NativeDrawReplayTexture& texture)
    {
        if (texture.frameTextureId)
            return std::format("F{}:{}", frame, texture.frameTextureId);
        const auto bytes = texture.textureVersion && texture.textureVersion->Payload() ? std::span<const std::uint8_t>(*texture.textureVersion->Payload()) : texture.payloadBytes();
        return std::format("B{}:{:016x}", bytes.size(), hashBytes(bytes));
    }

    static std::string TextureIdentity(std::uint32_t frame, const NativeDrawReplayTexture& texture)
    {
        if (texture.frameTextureId)
            return std::format("F{}:{}", frame, texture.frameTextureId);
        if (texture.textureVersion)
            return std::format("V{}", reinterpret_cast<std::uintptr_t>(texture.textureVersion.get()));
        if (texture.sharedBytes)
            return std::format("S{}", reinterpret_cast<std::uintptr_t>(texture.sharedBytes.get()));
        const auto bytes = texture.payloadBytes();
        return std::format("B{}:{:016x}", bytes.size(), hashBytes(bytes));
    }

    static std::string SamplerText(const NativeDrawReplaySampler& sampler)
    {
        return std::format("{}{}{}.{}.{}.{}.{}.{:g},{:g},{:g},{:g}.{:g}.{:g}.{:g}", sampler.minLinear, sampler.magLinear, sampler.mipLinear, int(sampler.anisotropy), sampler.address[0], sampler.address[1], sampler.address[2], sampler.border[0], sampler.border[1], sampler.border[2], sampler.border[3], sampler.minLod, sampler.maxLod, sampler.mipBias);
    }

    void Account(const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount, const std::vector<NativeDrawReplaySampler>& samplerList)
    {
        auto& e = expressiveness;
        ++e.draws;
        const auto mask = NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask);
        const auto full = recipe.sampleCount >= 32 ? 0xFFFFFFFFU : (1U << std::max<std::uint32_t>(recipe.sampleCount, 1)) - 1;
        e.sampleMasks.insert(mask);
        e.partialSampleMask += (mask & full) != full;
        const auto blends = NativeDrawReplayPsoBlends(recipe);
        e.independentBlend += blends.independent;
        e.unboundMask += recipe.maskUnboundTargets;
        bool factor = false;
        for (std::size_t slot = 0; slot < 4; ++slot)
        {
            const auto& blend = blends.slots[slot];
            for (const auto value : { blend.sourceColor, blend.destinationColor, blend.sourceAlpha, blend.destinationAlpha })
                factor = factor || (blend.enabled && (value == NativeDrawReplayBlendFactor::BlendFactor || value == NativeDrawReplayBlendFactor::InverseBlendFactor));
        }
        e.blendFactorUse += factor;
        e.depthDraws += recipe.depth.enabled || recipe.stencil.enabled;
        e.stencilDraws += recipe.stencil.enabled;
        if (recipe.stencil.enabled)
            e.stencilRefs.insert(recipe.stencil.reference);
        e.alphaToCoverage += recipe.blend.alphaToCoverage;
        e.logicOp += recipe.blend.logicOpEnabled;
        for (std::uint32_t slot = 0; slot < textureCount; ++slot)
        {
            const auto& texture = recipe.textures[slot];
            ++e.textureSlots;
            e.cubeSlots += texture.dimension == NativeDrawReplayTextureDimension::TextureCube;
            e.swizzleSlots += texture.swizzle != std::array<std::uint8_t, 4>{ 0, 1, 2, 3 };
            const auto& sampler = samplerList[slot];
            ++e.samplerSlots;
            const bool zero  = sampler.border == std::array<float, 4>{ 0, 0, 0, 0 };
            const bool black = sampler.border == std::array<float, 4>{ 0, 0, 0, 1 };
            const bool white = sampler.border == std::array<float, 4>{ 1, 1, 1, 1 };
            if (sampler.address[0] == 4 || sampler.address[1] == 4 || sampler.address[2] == 4)
            {
                if (!(zero || black || white))
                    ++e.borderSamplers;
                e.borders.insert(std::format("{:g},{:g},{:g},{:g}", sampler.border[0], sampler.border[1], sampler.border[2], sampler.border[3]));
            }
            e.anisotropicSamplers += sampler.anisotropy != 0;
            e.mipBiasSamplers += sampler.mipBias != 0.0F;
        }
    }

    DrawPlan MakeDraw(const NativeDrawReplayRecipe& recipe, const NativeRenderFramePass::Target& target, std::uint32_t targetId, std::uint32_t frame)
    {
        DrawPlan plan;
        plan.target        = targetId;
        plan.depth         = recipe.depth.enabled || recipe.stencil.enabled;
        plan.textureCount  = std::uint32_t(std::popcount(recipe.textureMask));
        plan.viewport      = { recipe.viewport.x, recipe.viewport.y, recipe.viewport.width, recipe.viewport.height, recipe.viewport.minDepth, recipe.viewport.maxDepth };
        plan.scissor       = { recipe.scissor.left, recipe.scissor.top, recipe.scissor.right, recipe.scissor.bottom };
        plan.stencilRef    = recipe.stencil.reference;
        plan.vertexStride  = recipe.vertexStrideBytes;
        plan.indexCount    = recipe.indexCount;
        plan.vertex        = Put(recipe.vertexBytes(), 16);
        const auto indices = recipe.indexSpan();
        plan.index         = Put({ reinterpret_cast<const std::uint8_t*>(indices.data()), indices.size() * 4 }, 16);
        plan.cbv[0]        = Put(recipe.vertexConstants, 256);
        plan.cbv[1]        = Put(recipe.pixelConstants, 256);
        plan.cbv[2]        = Put(recipe.sharedConstants, 256);
        std::vector<SlotDef>                 slots;
        std::vector<NativeDrawReplaySampler> samplerList;
        std::string                          tableKey, samplerKey;
        for (std::uint32_t slot = 0; slot < plan.textureCount; ++slot)
        {
            const auto& texture = recipe.textures[slot];
            SlotDef     def;
            def.cube            = texture.dimension == NativeDrawReplayTextureDimension::TextureCube;
            const auto resolved = sampleResolves && texture.frameTextureId && !def.cube ? resolvedTargets.find(texture.frameTextureId) : resolvedTargets.end();
            if (resolved != resolvedTargets.end())
            {
                def.placeholder = AliasFor(resolved->second);
                REQUIRE(def.placeholder != kNone);
                ++resolvedSamples;
            }
            else
                def.placeholder = parity ? AssetFor(frame, texture) : distinctTextures ? DistinctPlaceholderFor(texture, def.cube)
                                                                                       : PlaceholderFor(texture.format, def.cube);
            def.swizzle = texture.swizzle;
            if (vulkan)
                def.filler = PlaceholderFor(texture.format, !def.cube);
            slots.push_back(def);
            samplerList.push_back(recipe.samplers.size() > slot ? recipe.samplers[slot] : recipe.sampler);
            tableKey += std::format("{}.{}{}{}{}{}|", TextureIdentity(frame, texture), def.placeholder, def.swizzle[0], def.swizzle[1], def.swizzle[2], def.swizzle[3]);
            samplerKey += SamplerText(samplerList.back()) + "|";
        }
        if (plan.textureCount)
        {
            plan.tableId        = TableFor(tableKey, std::move(slots));
            plan.samplerTableId = SamplerTableFor(samplerKey, samplerList);
        }
        Account(recipe, plan.textureCount, samplerList);
        PipelinesFor(recipe, target, plan.textureCount, plan.depth, plan);
        if (plan.textureCount == 1 && helperRaw == kNone)
        {
            helperRaw   = plan.rawPipeline;
            helperPlume = plan.plumePipeline;
            if (vulkan || parity)
            {
                // The stand-in must match the resolve destination's one-target pass.
                const auto    start = std::chrono::steady_clock::now();
                PlumePipeline entry;
                entry.pipeline = MakePlumePipeline(recipe, target, 1, false, true);
                plumeCreated.pipelineMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                ++plumeCreated.pipelines;
                if (entry.pipeline && !vulkan)
                    entry.d3d = static_cast<D3D12GraphicsPipeline*>(entry.pipeline.get())->d3d;
                entry.valid = vulkan ? entry.pipeline && rerevved::tests::vulkan_bench::PipelineValid(entry.pipeline.get()) : entry.d3d != nullptr;
                plumeCreated.pipelineFailures += entry.valid ? 0 : 1;
                plumePipelines.push_back(std::move(entry));
                helperPlume  = std::uint32_t(plumePipelines.size() - 1);
                helperStride = recipe.vertexAttributeCount * 16;
                // The capture vertex shader has inputs, so the helper draw needs a vertex buffer for its three vertices.
                helperVertex = Put(std::vector<std::uint8_t>(std::size_t(helperStride) * 3, 0), 16);
            }
        }
        return plan;
    }

    // Live parity runs: a resolve of a single-sample color source becomes a draw that samples the source target and covers
    // the destination, so what a later draw samples there depends on the source pass. kNone in the plan's rawPipeline when
    // the source cannot be sampled this way.
    DrawPlan MakeCopy(std::uint32_t source, std::uint32_t destination, NativeDrawReplayTargetFormat format = NativeDrawReplayTargetFormat::Rgba8)
    {
        DrawPlan plan;
        plan.rawPipeline   = kNone;
        const auto sampled = AliasFor(source);
        if (sampled == kNone || helperRaw == kNone)
            return plan;
        auto copyPipeline = copyPipelines.try_emplace(format, kNone).first;
        if (copyPipeline->second == kNone)
        {
            std::vector<std::uint8_t> vertexBytes, pixelBytes;
            if (vulkan)
            {
                const auto bytesOf = [](const std::vector<std::uint32_t>& words)
                {
                    const auto* data = reinterpret_cast<const std::uint8_t*>(words.data());
                    return std::vector<std::uint8_t>(data, data + words.size() * 4);
                };
                vertexBytes = bytesOf(kCopyVertexSpirv);
                pixelBytes  = bytesOf(kCopyPixelSpirv);
            }
            else
                for (const auto& [text, profile, into] : { std::tuple{ kCopyVertexHlsl, "vs_5_1", &vertexBytes }, std::tuple{ kCopyPixelHlsl, "ps_5_1", &pixelBytes } })
                {
                    ComPtr<ID3DBlob> code, errors;
                    REQUIRE(SUCCEEDED(D3DCompile(text, std::strlen(text), nullptr, nullptr, nullptr, "main", profile, 0, 0, &code, &errors)));
                    const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
                    into->assign(data, data + code->GetBufferSize());
                }
            if (copyShaders.empty())
            {
                const auto shaderFormat = vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL;
                copyShaders.push_back(device->createShader(vertexBytes.data(), vertexBytes.size(), "main", shaderFormat));
                copyShaders.push_back(device->createShader(pixelBytes.data(), pixelBytes.size(), "main", shaderFormat));
            }
            NativeGraphicsPipelineDesc desc;
            desc.vertexShader      = vertexBytes;
            desc.pixelShader       = pixelBytes;
            desc.textureCount      = 1;
            desc.renderTargetCount = 1;
            desc.targetFormats[0]  = format;
            auto          created  = CreateNativePlumeGraphicsPipeline(*device, PlumeLayout(1), copyShaders[0].get(), copyShaders[1].get(), desc);
            PlumePipeline entry;
            entry.pipeline = std::move(created.object);
            if (entry.pipeline && !vulkan)
                entry.d3d = static_cast<D3D12GraphicsPipeline*>(entry.pipeline.get())->d3d;
            entry.valid = vulkan ? entry.pipeline && rerevved::tests::vulkan_bench::PipelineValid(entry.pipeline.get()) : entry.d3d != nullptr;
            UNSCOPED_INFO("the resolve copy pipeline is created: " << (created.refusal ? created.refusal : "device failure"));
            REQUIRE(entry.valid);
            plumePipelines.push_back(std::move(entry));
            copyPipeline->second = std::uint32_t(plumePipelines.size() - 1);
        }
        plan.indexed       = false;
        plan.target        = destination;
        plan.textureCount  = 1;
        plan.rawPipeline   = helperRaw;
        plan.plumePipeline = copyPipeline->second;
        plan.viewport      = { 0, 0, float(targets[destination]->width), float(targets[destination]->height), 0, 1 };
        plan.scissor       = { 0, 0, std::int32_t(targets[destination]->width), std::int32_t(targets[destination]->height) };
        plan.cbv[1]        = helperConstants;
        std::vector<SlotDef> slots{ SlotDef{ sampled, false, { 0, 1, 2, 3 }, vulkan ? PlaceholderFor(NativeDrawReplayTextureFormat::Rgba8, true) : kNone } };
        plan.tableId        = TableFor(std::format("copy{}", source), slots);
        plan.samplerTableId = SamplerTableFor("helper", { NativeDrawReplaySampler{} });
        return plan;
    }

    std::uint32_t Seed()
    {
        if (seed == kNone)
            seed = TargetFor(1, 1, 1, {}, 1, "#seed");
        return seed;
    }

    // The resolve's helper draw stands in with the first one-texture pipeline
    // of the capture; the real helper shaders are compiled at run time.
    DrawPlan MakeHelper(std::uint32_t destination)
    {
        DrawPlan plan;
        plan.indexed       = false;
        plan.target        = destination;
        plan.textureCount  = 1;
        plan.rawPipeline   = helperRaw;
        plan.plumePipeline = helperPlume;
        plan.viewport      = { 0, 0, float(targets[destination]->width), float(targets[destination]->height), 0, 1 };
        plan.scissor       = { 0, 0, std::int32_t(targets[destination]->width), std::int32_t(targets[destination]->height) };
        plan.cbv[1]        = helperConstants;
        plan.vertex        = helperVertex;
        plan.vertexStride  = helperStride;
        std::vector<SlotDef> slots{ SlotDef{ PlaceholderFor(NativeDrawReplayTextureFormat::Rgba8, false), false, { 0, 1, 2, 3 }, vulkan ? PlaceholderFor(NativeDrawReplayTextureFormat::Rgba8, true) : kNone } };
        plan.tableId        = TableFor("helper", slots);
        plan.samplerTableId = SamplerTableFor("helper", { NativeDrawReplaySampler{} });
        return plan;
    }
};

} // namespace cmp
} // namespace

namespace
{
namespace cmp
{

D3D12_SAMPLER_DESC rawSampler(const NativeDrawReplaySampler& sampler)
{
    D3D12_SAMPLER_DESC desc{};
    desc.Filter         = sampler.anisotropy > 1 ? D3D12_FILTER_ANISOTROPIC : D3D12_ENCODE_BASIC_FILTER(sampler.minLinear ? 1 : 0, sampler.magLinear ? 1 : 0, sampler.mipLinear ? 1 : 0, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    desc.AddressU       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address[0]);
    desc.AddressV       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address[1]);
    desc.AddressW       = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address[2]);
    desc.MipLODBias     = sampler.mipBias;
    desc.MaxAnisotropy  = sampler.anisotropy > 1 ? 1U << (sampler.anisotropy - 1) : 1;
    desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    for (int channel = 0; channel < 4; ++channel)
        desc.BorderColor[channel] = sampler.border[channel];
    desc.MinLOD = sampler.minLod;
    desc.MaxLOD = sampler.maxLod > 0.0F ? sampler.maxLod : D3D12_FLOAT32_MAX;
    return desc;
}

// Bench only. The production sampler matches the raw executor (anisotropic for every nonzero value, maxLod used as given,
// a border outside Plume's three refused). This bench's rawSampler above maps maxLod 0 to unlimited and is anisotropic only
// above 1, and the earlier evidence took the nearest border, so the bench's Plume side keeps those rules to stay comparable.
RenderSamplerDesc benchPlumeSampler(const NativeDrawReplaySampler& sampler)
{
    auto desc = MakeNativePlumeSamplerDesc(sampler).desc;
    if (sampler.maxLod <= 0.0F)
        desc.maxLOD = FLT_MAX;
    if (sampler.anisotropy == 1)
    {
        desc.anisotropyEnabled = false;
        desc.maxAnisotropy     = 1;
    }
    return desc;
}

constexpr std::uint8_t kUnknown = 0, kWrite = 1, kRead = 2;

class RawRecorder final : public Recorder
{
public:
    RawRecorder(World& world, const std::vector<FramePlan>& plans, Counters& counters)
    : w_(world)
    , counters_(counters)
    {
        w_.d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_));
        w_.d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(&real_));
        real_->Close();
        proxy_            = new CountingList(real_.Get(), &stats);
        std::size_t views = 0, samplers = 0;
        for (const auto& plan : plans)
        {
            views    = std::max(views, plan.viewDescriptors);
            samplers = std::max(samplers, plan.samplerDescriptors);
        }
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = UINT(views + 16);
        heap.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        w_.d3d->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&viewHeap_));
        heap.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        heap.NumDescriptors = UINT(samplers + 16);
        w_.d3d->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&samplerHeap_));
        viewStride_    = w_.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        samplerStride_ = w_.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        tableEpoch_.assign(w_.tables.size(), 0);
        tableGpu_.assign(w_.tables.size(), {});
        samplerEpoch_.assign(w_.samplerTables.size(), 0);
        samplerGpu_.assign(w_.samplerTables.size(), {});
        state_.assign(w_.targets.size(), {});
    }

    ~RawRecorder() override
    {
        proxy_->Release();
    }

    bool ok() const
    {
        return viewHeap_ && samplerHeap_ && allocator_ && real_;
    }

    void SetCounting(bool on)
    {
        counting_ = on;
    }

    ID3D12GraphicsCommandList* List() const
    {
        return counting_ ? static_cast<ID3D12GraphicsCommandList*>(proxy_) : real_.Get();
    }

    void Begin() override
    {
        allocator_->Reset();
        List()->Reset(allocator_.Get(), nullptr);
        ++epoch_;
        viewCursor_    = 0;
        samplerCursor_ = 0;
        // A frame list binds its owner's heaps once after reset.
        ID3D12DescriptorHeap* heaps[2] = { viewHeap_.Get(), samplerHeap_.Get() };
        List()->SetDescriptorHeaps(2, heaps);
    }

    void End() override
    {
        List()->Close();
    }

    void Transition(std::uint32_t target, bool write, bool depth) override
    {
        auto&      set   = *w_.targets[target];
        auto&      state = state_[target];
        const auto want  = write ? kWrite : kRead;
        for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
            if (state[slot] != want)
            {
                Barrier(static_cast<D3D12Texture*>(set.color[slot].get())->d3d, state[slot] == kWrite ? D3D12_RESOURCE_STATE_RENDER_TARGET : (state[slot] == kRead ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON), write ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                state[slot] = want;
            }
        if (write && depth && set.depth && state[4] != kWrite)
        {
            Barrier(static_cast<D3D12Texture*>(set.depth.get())->d3d, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            state[4] = kWrite;
        }
    }

    void BindTarget(std::uint32_t target, bool depth) override
    {
        auto& set = *w_.targets[target];
        List()->OMSetRenderTargets(set.colorCount, set.rtv.data(), FALSE, depth && set.depth ? &set.dsv : nullptr);
    }

    void Clear(std::uint32_t target, const NativeRenderFramePass::Clear& clear) override
    {
        auto&      set  = *w_.targets[target];
        const RECT rect = { clear.rectangle.left, clear.rectangle.top, clear.rectangle.right, clear.rectangle.bottom };
        if (clear.color)
            for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
                if (ClearsSlot(clear, slot))
                    List()->ClearRenderTargetView(set.rtv[slot], clear.colorValue.data(), 1, &rect);
        if ((clear.depth || clear.stencil) && set.depth)
            List()->ClearDepthStencilView(set.dsv, (clear.depth ? D3D12_CLEAR_FLAG_DEPTH : D3D12_CLEAR_FLAGS(0)) | (clear.stencil ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0)), clear.depthValue, clear.stencilValue, 1, &rect);
    }

    void SetViewport(const NativeRecordViewport& viewport) override
    {
        const D3D12_VIEWPORT value{ viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth };
        List()->RSSetViewports(1, &value);
    }

    void SetScissor(const NativeRecordRect& scissor) override
    {
        const D3D12_RECT value{ scissor.left, scissor.top, scissor.right, scissor.bottom };
        List()->RSSetScissorRects(1, &value);
    }

    void SetLayout(std::uint32_t textureCount) override
    {
        List()->SetGraphicsRootSignature(w_.RawSignature(textureCount));
    }

    std::uint32_t PipelineOf(const DrawPlan& draw) const override
    {
        return draw.rawPipeline;
    }

    void SetPipeline(const DrawPlan& draw) override
    {
        List()->SetPipelineState(w_.rawPipelines[draw.rawPipeline].pso.Get());
    }

    void SetStencil(std::uint32_t reference) override
    {
        List()->OMSetStencilRef(reference);
    }

    void SetTopology() override
    {
        List()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }

    void SetVertex(const DrawPlan& draw) override
    {
        D3D12_VERTEX_BUFFER_VIEW view{ w_.UploadAddress(draw.vertex), UINT(draw.vertex.size), draw.vertexStride };
        List()->IASetVertexBuffers(0, 1, &view);
    }

    void SetIndex(const DrawPlan& draw) override
    {
        D3D12_INDEX_BUFFER_VIEW view{ w_.UploadAddress(draw.index), UINT(draw.index.size), DXGI_FORMAT_R32_UINT };
        List()->IASetIndexBuffer(&view);
    }

    void SetConstants(std::uint32_t slot, const UploadRef& where) override
    {
        List()->SetGraphicsRootConstantBufferView(slot, w_.UploadAddress(where));
    }

    void SetTables(const DrawPlan& draw) override
    {
        EnsureTable(draw.tableId);
        EnsureSamplers(draw.samplerTableId);
        List()->SetGraphicsRootDescriptorTable(3, tableGpu_[draw.tableId]);
        List()->SetGraphicsRootDescriptorTable(4, samplerGpu_[draw.samplerTableId]);
    }

    void Draw(const DrawPlan& draw) override
    {
        if (draw.indexed)
            List()->DrawIndexedInstanced(draw.indexCount, 1, 0, 0, 0);
        else
            List()->DrawInstanced(3, 1, 0, 0);
    }

    CallStats stats;

private:
    void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter  = after;
        List()->ResourceBarrier(1, &barrier);
    }

    void EnsureTable(std::uint32_t id)
    {
        if (tableEpoch_[id] == epoch_)
            return;
        tableEpoch_[id]   = epoch_;
        const auto& slots = w_.tables[id];
        const auto  count = std::uint32_t(slots.size());
        auto        cpu   = viewHeap_->GetCPUDescriptorHandleForHeapStart();
        auto        gpu   = viewHeap_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(viewCursor_) * viewStride_;
        gpu.ptr += UINT64(viewCursor_) * viewStride_;
        tableGpu_[id] = gpu;
        for (std::uint32_t slot = 0; slot < count; ++slot)
        {
            const auto&                     def    = slots[slot];
            const auto&                     holder = *w_.placeholders[def.placeholder];
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format                  = holder.dxgi;
            desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(def.swizzle[0], def.swizzle[1], def.swizzle[2], def.swizzle[3]);
            if (def.cube)
            {
                desc.ViewDimension            = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray.MipLevels = 1;
                desc.Texture2DArray.ArraySize = 6;
            }
            else
            {
                desc.ViewDimension       = D3D12_SRV_DIMENSION_TEXTURE2D;
                desc.Texture2D.MipLevels = 1;
            }
            auto handle = cpu;
            handle.ptr += SIZE_T(slot) * viewStride_;
            w_.d3d->CreateShaderResourceView(holder.resource, &desc, handle);
            D3D12_SHADER_RESOURCE_VIEW_DESC cube = desc;
            cube.ViewDimension                   = D3D12_SRV_DIMENSION_TEXTURECUBE;
            cube.TextureCube.MipLevels           = 1;
            handle                               = cpu;
            handle.ptr += SIZE_T(count + slot) * viewStride_;
            w_.d3d->CreateShaderResourceView(def.cube ? holder.resource : nullptr, &cube, handle);
        }
        viewCursor_ += 2 * count;
        counters_.srvWrites += 2 * count;
        ++counters_.tablesWritten;
    }

    void EnsureSamplers(std::uint32_t id)
    {
        if (samplerEpoch_[id] == epoch_)
            return;
        samplerEpoch_[id] = epoch_;
        const auto& list  = w_.samplerTables[id];
        auto        cpu   = samplerHeap_->GetCPUDescriptorHandleForHeapStart();
        auto        gpu   = samplerHeap_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(samplerCursor_) * samplerStride_;
        gpu.ptr += UINT64(samplerCursor_) * samplerStride_;
        samplerGpu_[id] = gpu;
        for (std::size_t slot = 0; slot < list.size(); ++slot)
        {
            const auto desc   = rawSampler(list[slot]);
            auto       handle = cpu;
            handle.ptr += SIZE_T(slot) * samplerStride_;
            w_.d3d->CreateSampler(&desc, handle);
        }
        samplerCursor_ += std::uint32_t(list.size());
        counters_.samplerWrites += list.size();
    }

    World&                                   w_;
    Counters&                                counters_;
    ComPtr<ID3D12CommandAllocator>           allocator_;
    ComPtr<ID3D12GraphicsCommandList>        real_;
    CountingList*                            proxy_    = nullptr;
    bool                                     counting_ = false;
    ComPtr<ID3D12DescriptorHeap>             viewHeap_, samplerHeap_;
    UINT                                     viewStride_ = 0, samplerStride_ = 0;
    std::uint32_t                            viewCursor_ = 0, samplerCursor_ = 0, epoch_ = 0;
    std::vector<std::uint32_t>               tableEpoch_, samplerEpoch_;
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tableGpu_, samplerGpu_;
    std::vector<std::array<std::uint8_t, 5>> state_;
};

// The bench's objects behind the production Plume recorder: the tables are written from placeholder textures.
class PlumeResources : public NativePlumeResources
{
public:
    PlumeResources(World& world, Counters& counters)
    : w_(world)
    , counters_(counters)
    {
        viewSets_.resize(w_.tables.size());
        cubeSets_.resize(w_.tables.size());
        samplerSets_.resize(w_.samplerTables.size());
        tableEpoch_.assign(w_.tables.size(), 0);
        samplerEpoch_.assign(w_.samplerTables.size(), 0);
        tableViews_.resize(w_.tables.size());
        samplerPointers_.resize(w_.samplerTables.size());
    }

    const NativePlumeTarget& Target(std::uint32_t target) const override
    {
        while (targets_.size() <= target)
        {
            const auto&       set = *w_.targets[targets_.size()];
            NativePlumeTarget entry;
            entry.colorCount = set.colorCount;
            for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
                entry.color[slot] = set.color[slot].get();
            entry.depth            = set.depth.get();
            entry.framebufferColor = set.framebufferColor.get();
            entry.framebufferDepth = set.framebufferDepth.get();
            targets_.push_back(entry);
        }
        return targets_[target];
    }

    const RenderPipelineLayout* Layout(std::uint32_t textureCount) override
    {
        return w_.PlumeLayout(textureCount);
    }

    const RenderPipeline* Pipeline(const DrawPlan& draw) const override
    {
        return w_.plumePipelines[draw.plumePipeline].pipeline.get();
    }

    const RenderBuffer* Upload(std::uint32_t) const override
    {
        return w_.upload.get();
    }

    // Live mode: the tables come from the production resources in one batch per recording, made
    // and released as the stream thread makes and retires them. Null returns to the bench's own tables.
    void UseProduction(NativePlumeFrameResources* production)
    {
        if (production_)
            production_->AbandonBatch();
        production_      = production;
        productionEpoch_ = 0;
    }

    NativePlumeTables Tables(const DrawPlan& draw, std::uint32_t epoch) override
    {
        if (production_)
            return ProductionTables(draw, epoch);
        EnsureTable(draw.tableId, epoch);
        EnsureSamplers(draw.samplerTableId, epoch);
        return { viewSets_[draw.tableId].get(), cubeSets_[draw.tableId].get(), samplerSets_[draw.samplerTableId].get() };
    }

protected:
    NativePlumeTables ProductionTables(const DrawPlan& draw, std::uint32_t epoch)
    {
        if (productionEpoch_ != epoch)
        {
            // Beginning a batch releases the last one, as its retirement does on the stream thread.
            production_->BeginBatch(0);
            productionEpoch_ = epoch;
            productionTables_.assign(w_.tables.size(), kNone);
            productionSamplers_.clear();
        }
        const auto&                                                     defs         = w_.tables[draw.tableId];
        std::uint32_t                                                   integerSlots = 0;
        std::array<NativePlumeTableSlot, kNativeDrawReplayTextureSlots> slots;
        for (std::size_t index = 0; index < defs.size(); ++index)
        {
            const auto& holder  = *w_.placeholders[defs[index].placeholder];
            auto&       slot    = slots[index];
            slot.texture        = holder.Texture();
            slot.desc.width     = holder.width;
            slot.desc.height    = holder.height;
            slot.desc.mipLevels = std::uint16_t(holder.mips);
            slot.desc.arraySize = std::uint16_t(holder.cube ? 6 : 1);
            slot.desc.format    = NativeTextureFormatOf(holder.format);
            slot.desc.usage     = kNativeTextureSampled | kNativeTextureCopyDest;
            slot.cube           = defs[index].cube;
            slot.swizzle        = defs[index].swizzle;
            integerSlots |= NativePlumeSlotIsInteger(slot) ? 1U << index : 0U;
        }
        auto& table = productionTables_[draw.tableId];
        if (table == kNone)
        {
            const auto added = production_->AddTable({ slots.data(), defs.size() });
            if (added.id == kNativeRecordNone)
                FAIL("the production resources refused a table: " << (added.refusal ? added.refusal : "device failure"));
            table = added.id;
            counters_.srvWrites += 2 * defs.size();
            ++counters_.tablesWritten;
        }
        auto& samplers = productionSamplers_[{ draw.samplerTableId, integerSlots }];
        if (!samplers.second)
        {
            const auto& list  = w_.samplerTables[draw.samplerTableId];
            const auto  added = production_->AddSamplerTable(list, integerSlots);
            if (added.id == kNativeRecordNone)
                FAIL("the production resources refused a sampler table: " << (added.refusal ? added.refusal : "device failure"));
            samplers = { added.id, true };
            counters_.samplerWrites += list.size();
        }
        DrawPlan mapped       = draw;
        mapped.tableId        = table;
        mapped.samplerTableId = samplers.first;
        return production_->Tables(mapped, epoch);
    }

    const RenderTextureView* ViewFor(std::uint32_t holder, bool cubeView, const std::array<std::uint8_t, 4>& swizzle)
    {
        const bool identity = swizzle == std::array<std::uint8_t, 4>{ 0, 1, 2, 3 };
        if (identity && !cubeView)
            return nullptr;
        const std::string key  = std::format("{}:{}:{}{}{}{}", holder, cubeView, swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
        auto&             slot = w_.views[key];
        if (!slot)
        {
            const auto&           placeholder = *w_.placeholders[holder];
            RenderTextureViewDesc desc        = cubeView ? RenderTextureViewDesc::TextureCube(placeholder.render) : RenderTextureViewDesc::Texture2D(placeholder.render);
            desc.componentMapping             = RenderComponentMapping(NativePlumeSwizzle(swizzle[0]), NativePlumeSwizzle(swizzle[1]), NativePlumeSwizzle(swizzle[2]), NativePlumeSwizzle(swizzle[3]));
            slot                              = placeholder.Texture()->createTextureView(desc);
            w_.Check(slot.get(), "texture view handle");
            ++w_.plumeCreated.views;
        }
        return slot.get();
    }

    void EnsureTable(std::uint32_t id, std::uint32_t epoch)
    {
        if (tableEpoch_[id] == epoch)
            return;
        tableEpoch_[id]   = epoch;
        const auto& slots = w_.tables[id];
        const auto  count = std::uint32_t(slots.size());
        if (!viewSets_[id])
        {
            const RenderDescriptorRange range(RenderDescriptorRangeType::TEXTURE, 0, count);
            viewSets_[id] = w_.device->createDescriptorSet(RenderDescriptorSetDesc(&range, 1));
            cubeSets_[id] = w_.device->createDescriptorSet(RenderDescriptorSetDesc(&range, 1));
            w_.Check(viewSets_[id].get(), "texture descriptor set handle");
            w_.Check(cubeSets_[id].get(), "cube descriptor set handle");
            w_.plumeCreated.descriptorSets += 2;
        }
        if (w_.vulkan)
        {
            // Both arrays are statically used by some shaders, so every element of both gets a view of the right
            // dimension: the slot's own texture in its array and the filler of the other dimension in the other.
            auto& pair = tableViews_[id];
            if (pair.empty())
                for (const auto& def : slots)
                    pair.push_back(def.cube ? std::pair{ ViewFor(def.filler, false, def.swizzle), ViewFor(def.placeholder, true, def.swizzle) } : std::pair{ ViewFor(def.placeholder, false, def.swizzle), ViewFor(def.filler, true, def.swizzle) });
            for (std::uint32_t slot = 0; slot < count; ++slot)
            {
                const auto& def         = slots[slot];
                auto*       texture2d   = w_.placeholders[def.cube ? def.filler : def.placeholder]->Texture();
                auto*       textureCube = w_.placeholders[def.cube ? def.placeholder : def.filler]->Texture();
                viewSets_[id]->setTexture(slot, texture2d, RenderTextureLayout::SHADER_READ, pair[slot].first);
                cubeSets_[id]->setTexture(slot, textureCube, RenderTextureLayout::SHADER_READ, pair[slot].second);
            }
            counters_.srvWrites += 2 * count;
            ++counters_.tablesWritten;
            return;
        }
        auto& views = tableViews_[id];
        if (views.empty())
            for (const auto& def : slots)
                views.push_back({ ViewFor(def.placeholder, false, def.swizzle), def.cube ? ViewFor(def.placeholder, true, def.swizzle) : nullptr });
        for (std::uint32_t slot = 0; slot < count; ++slot)
        {
            const auto& def    = slots[slot];
            const auto& holder = *w_.placeholders[def.placeholder];
            viewSets_[id]->setTexture(slot, holder.Texture(), RenderTextureLayout::SHADER_READ, views[slot].first);
            cubeSets_[id]->setTexture(slot, def.cube ? holder.Texture() : nullptr, RenderTextureLayout::SHADER_READ, views[slot].second);
        }
        counters_.srvWrites += 2 * count;
        ++counters_.tablesWritten;
    }

    void EnsureSamplers(std::uint32_t id, std::uint32_t epoch)
    {
        if (samplerEpoch_[id] == epoch)
            return;
        samplerEpoch_[id] = epoch;
        const auto& list  = w_.samplerTables[id];
        if (!samplerSets_[id])
        {
            const RenderDescriptorRange range(RenderDescriptorRangeType::SAMPLER, 0, std::uint32_t(list.size()));
            samplerSets_[id] = w_.device->createDescriptorSet(RenderDescriptorSetDesc(&range, 1));
            w_.Check(samplerSets_[id].get(), "sampler descriptor set handle");
            ++w_.plumeCreated.descriptorSets;
        }
        auto& pointers = samplerPointers_[id];
        if (pointers.empty())
            for (const auto& entry : list)
            {
                auto& sampler = w_.samplers[World::SamplerText(entry)];
                if (!sampler)
                {
                    sampler = w_.device->createSampler(benchPlumeSampler(entry));
                    w_.Check(sampler.get(), "sampler handle");
                    ++w_.plumeCreated.samplers;
                }
                pointers.push_back(sampler.get());
            }
        for (std::size_t slot = 0; slot < list.size(); ++slot)
            samplerSets_[id]->setSampler(std::uint32_t(slot), pointers[slot]);
        counters_.samplerWrites += list.size();
    }

    World&                                                                                  w_;
    Counters&                                                                               counters_;
    std::vector<std::unique_ptr<RenderDescriptorSet>>                                       viewSets_, cubeSets_, samplerSets_;
    std::vector<std::uint32_t>                                                              tableEpoch_, samplerEpoch_;
    std::vector<std::vector<std::pair<const RenderTextureView*, const RenderTextureView*>>> tableViews_;
    std::vector<std::vector<RenderSampler*>>                                                samplerPointers_;
    mutable std::vector<NativePlumeTarget>                                                  targets_;
    NativePlumeFrameResources*                                                              production_      = nullptr;
    std::uint32_t                                                                           productionEpoch_ = 0;
    std::vector<std::uint32_t>                                                              productionTables_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<std::uint32_t, bool>>       productionSamplers_;
};

// The bench's recorder: the production Plume recorder over the bench's objects, with D3D12 call counting on top.
class PlumeRecorder : protected PlumeResources, public NativePlumeFrameRecorder
{
public:
    PlumeRecorder(World& world, Counters& counters)
    : PlumeResources(world, counters)
    , NativePlumeFrameRecorder(static_cast<PlumeResources&>(*this), world.queue->createCommandList())
    {
        // The bench filters binds itself, so each mode records the binds it asks for.
        SetStateFiltering(false);
        list12_ = dynamic_cast<D3D12CommandList*>(list_.get());
        if (list12_ && list12_->d3d)
        {
            real_  = list12_->d3d;
            proxy_ = new CountingList(real_, &stats);
        }
    }

    ~PlumeRecorder() override
    {
        if (list12_)
            list12_->d3d = real_;
        if (proxy_)
            proxy_->Release();
    }

    bool ok() const
    {
        return list12_ && proxy_;
    }

    using PlumeResources::UseProduction;

    void SetCounting(bool on)
    {
        if (list12_)
            list12_->d3d = on ? static_cast<ID3D12GraphicsCommandList*>(proxy_) : real_;
    }

    CallStats stats;

protected:
    D3D12CommandList*          list12_ = nullptr;
    ID3D12GraphicsCommandList* real_   = nullptr;
    CountingList*              proxy_  = nullptr;

public:
    // Counts the Plume calls into the bench counters while true.
    struct CountingFlag
    {
        explicit CountingFlag(PlumeRecorder& owner)
        : owner_(owner)
        {
        }

        CountingFlag(const CountingFlag&) = delete;

        CountingFlag& operator=(bool on)
        {
            on_ = on;
            owner_.SetCallCounts(on ? &owner_.counters_.plume : nullptr);
            return *this;
        }

        CountingFlag& operator=(const CountingFlag& other)
        {
            return *this = other.on_;
        }

    private:
        PlumeRecorder& owner_;
        bool           on_ = false;
    } countingCalls{ *this };
};

// The Vulkan route records through PlumeRecorder, but Plume's Vulkan draw needs every root descriptor of the layout set
// (D3D12 only needs the ones the shader reads), so the slots the helper draw does not use get the zeroed constant range.
// The parity bench records both APIs through it so that they bind the same root arguments.
class CompletingPlumeRecorder : public PlumeRecorder
{
public:
    using PlumeRecorder::PlumeRecorder;

    bool ok() const
    {
        return w_.vulkan ? rerevved::tests::vulkan_bench::NativeValid(list_.get()) : PlumeRecorder::ok();
    }

    std::size_t RootSets() const
    {
        return rerevved::tests::vulkan_bench::RootSetCount(*list_);
    }

    std::uint64_t RootSetsCreated() const
    {
        return rerevved::tests::vulkan_bench::RootSetsCreated(*list_);
    }

    void Begin() override
    {
        PlumeRecorder::Begin();
        layoutSet_ = false;
        bound_     = 0;
    }

    // A different layout drops the root descriptors, in Plume as in D3D12.
    void SetLayout(std::uint32_t textureCount) override
    {
        if (!layoutSet_ || textureCount != layout_)
            bound_ = 0;
        layoutSet_ = true;
        layout_    = textureCount;
        PlumeRecorder::SetLayout(textureCount);
    }

    void SetConstants(std::uint32_t slot, const UploadRef& where) override
    {
        bound_ |= 1u << slot;
        PlumeRecorder::SetConstants(slot, where);
    }

    void Draw(const DrawPlan& draw) override
    {
        for (std::uint32_t slot = 0; slot < 3; ++slot)
            if (!(bound_ & (1u << slot)))
                SetConstants(slot, w_.helperConstants);
        PlumeRecorder::Draw(draw);
    }

private:
    bool          layoutSet_ = false;
    std::uint32_t layout_    = 0;
    std::uint32_t bound_     = 0;
};

// The parity control's recorder: while armed, the next framebuffer bind is dropped, as a dedupe that skipped a needed
// bind would, when the framebuffer still targeted takes the same draw. A target the frame left in shader-read layout is
// declared for writing around that draw and back after it, so the frame stays valid and only renders to the wrong target.
class ControlPlumeRecorder final : public CompletingPlumeRecorder
{
public:
    using CompletingPlumeRecorder::CompletingPlumeRecorder;

    bool        armDrop      = false;
    std::size_t droppedBinds = 0;

    void Begin() override
    {
        CompletingPlumeRecorder::Begin();
        lastTarget_ = kNone;
        restore_    = kNone;
        writing_.clear();
    }

    void Transition(std::uint32_t target, bool write, bool depth) override
    {
        writing_[target] = write;
        CompletingPlumeRecorder::Transition(target, write, depth);
    }

    void BindTarget(std::uint32_t target, bool depth) override
    {
        if (std::exchange(armDrop, false) && lastTarget_ != kNone && lastTarget_ != target && Takes(lastTarget_, lastDepth_, target, depth))
        {
            ++droppedBinds;
            if (!writing_[lastTarget_])
            {
                restore_ = lastTarget_;
                CompletingPlumeRecorder::Transition(lastTarget_, true, false);
            }
            return;
        }
        lastTarget_ = target;
        lastDepth_  = depth;
        CompletingPlumeRecorder::BindTarget(target, depth);
    }

    void Draw(const DrawPlan& draw) override
    {
        CompletingPlumeRecorder::Draw(draw);
        if (restore_ != kNone)
            CompletingPlumeRecorder::Transition(std::exchange(restore_, kNone), false, false);
    }

private:
    // Same extent, color formats and samples, and neither framebuffer has depth.
    bool Takes(std::uint32_t held, bool heldDepth, std::uint32_t wanted, bool wantedDepth) const
    {
        const auto& a = *w_.targets[held];
        const auto& b = *w_.targets[wanted];
        if ((heldDepth && a.framebufferDepth) || (wantedDepth && b.framebufferDepth) || a.samples != b.samples || a.colorCount != b.colorCount || a.width != b.width || a.height != b.height)
            return false;
        return std::equal(a.formats.begin(), a.formats.begin() + a.colorCount, b.formats.begin());
    }

    std::uint32_t                 lastTarget_ = kNone, restore_ = kNone;
    bool                          lastDepth_ = false;
    std::map<std::uint32_t, bool> writing_;
};

// The production resources the live pattern takes its tables from, as the stream thread configures them on the device:
// SPIR-V on Vulkan, the shared cube set of the play defaults on D3D12. The bench's textures outlive them, as the view cache needs.
std::unique_ptr<NativePlumeFrameResources> makeProduction(World& owner, bool viewCache = false)
{
    NativePlumeFrameResourcesOptions options;
    options.viewCache     = viewCache;
    options.shaderFormat  = owner.vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL;
    options.sharedCubeSet = true;
    options.uploadBytes   = 1U << 20;
    auto created          = NativePlumeFrameResources::Create(*owner.device, *owner.queue, options);
    INFO("the production resources start: " << (created.refusal ? created.refusal : "device failure"));
    REQUIRE(created.object);
    return std::move(created.object);
}

// The parity bench's replays: only the passes over `onlyTarget` (all when kNone), only the draws with a frame-order
// index below `drawLimit` and different from `skipDraw`, and no resolves when `onlyTarget` is set.
struct FrameFilter
{
    std::uint32_t onlyTarget = kNone;
    std::size_t   drawLimit  = ~std::size_t(0);
    std::size_t   skipDraw   = ~std::size_t(0);
    // The baseline replay runs the clears of the pass that starts at the limit; a later replay stops before it.
    bool inclusive = false;
    // The live replay declares the target's layouts before every draw, as the stream thread does.
    bool live = false;
    // Control only: set before each producer draw, so the recorder drops each producer bind it can misdirect.
    bool* armDrop = nullptr;
};

// With live the target's layouts are declared before every draw, as the stream thread does.
void recordFrame(Recorder& recorder, const FramePlan& frame, bool dedupe, bool live = false)
{
    recorder.Begin();
    DrawState last;
    for (const auto& pass : frame.passes)
    {
        recorder.Transition(pass.target, true, pass.anyDepth);
        if (!pass.clears.empty() && last.target.Set({ pass.target, true }, dedupe))
            recorder.BindTarget(pass.target, true);
        for (const auto& clear : pass.clears)
            recorder.Clear(pass.target, clear);
        for (const auto& draw : pass.draws)
        {
            if (live)
                recorder.Transition(pass.target, true, pass.anyDepth);
            recordDraw(recorder, draw, last, dedupe);
        }
        for (const auto& resolve : pass.resolves)
        {
            recorder.Transition(resolve.source, false, false);
            recorder.Transition(resolve.destination, true, false);
            if (resolve.helper.rawPipeline != kNone)
                recordDraw(recorder, resolve.helper, last, dedupe);
            recorder.Transition(resolve.destination, false, false);
        }
    }
    recorder.End();
}

// The parity case's replay: a prefix of a frame, or a frame with one draw left out, never run by the timed cases.
void recordFilteredFrame(Recorder& recorder, const FramePlan& frame, bool dedupe, const FrameFilter* filter)
{
    recorder.Begin();
    DrawState   last;
    std::size_t index = 0;
    for (const auto& pass : frame.passes)
    {
        if (filter && (filter->inclusive ? index > filter->drawLimit : index >= filter->drawLimit) && !pass.draws.empty())
            break;
        if (filter && filter->onlyTarget != kNone && pass.target != filter->onlyTarget)
        {
            index += pass.draws.size();
            continue;
        }
        recorder.Transition(pass.target, true, pass.anyDepth);
        if (!pass.clears.empty() && last.target.Set({ pass.target, true }, dedupe))
            recorder.BindTarget(pass.target, true);
        for (const auto& clear : pass.clears)
            recorder.Clear(pass.target, clear);
        for (const auto& draw : pass.producerDraws)
        {
            recorder.Transition(pass.producerSource, false, false);
            if (filter && filter->live)
                recorder.Transition(pass.target, true, pass.anyDepth);
            if (filter && filter->armDrop)
                *filter->armDrop = true;
            recordDraw(recorder, draw, last, dedupe);
        }
        for (const auto& draw : pass.draws)
        {
            const bool wanted = !filter || (index < filter->drawLimit && index != filter->skipDraw);
            ++index;
            if (wanted && filter && filter->live)
                recorder.Transition(pass.target, true, pass.anyDepth);
            if (wanted)
                recordDraw(recorder, draw, last, dedupe);
        }
        if (filter && filter->onlyTarget != kNone)
            continue;
        for (const auto& resolve : pass.resolves)
        {
            recorder.Transition(resolve.source, false, false);
            recorder.Transition(resolve.destination, true, false);
            if (resolve.helper.rawPipeline != kNone)
                recordDraw(recorder, resolve.helper, last, dedupe);
            recorder.Transition(resolve.destination, false, false);
        }
    }
    recorder.End();
}

} // namespace cmp
} // namespace

namespace
{
namespace cmp
{

FramePlan buildFramePlan(World& world, const FrameShape& shape, std::uint32_t frame)
{
    FramePlan plan;
    world.resolvedTargets.clear();
    for (const auto& pass : shape.frame.passes)
    {
        PassPlan                                    planned;
        std::array<NativeDrawReplayTargetFormat, 4> formats{};
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            formats[slot] = NativeRenderFrameSlotFormat(pass.target, slot);
        const bool sampledProducer = world.sampleResolves && pass.admittedDraws.empty() && std::ranges::any_of(pass.resolves, [](const auto& resolve)
                                                                                                               {
                                                                                                                   return !resolve.depth;
                                                                                                               });
        planned.target             = world.TargetFor(pass.target.width, pass.target.height, pass.target.sampleCount, formats, sampledProducer ? 1 : 4, world.parity && pass.admittedDraws.empty() ? "#producer" : "");
        if (sampledProducer)
            planned.producer = formats[0];
        else
            planned.clears = pass.clears;
        // Parity runs clear every bound slot so that each read-back slot has defined contents.
        if (world.parity)
            for (auto& clear : planned.clears)
                clear.colorTargets = kAllColorSlots;
        for (const auto& clear : planned.clears)
        {
            planned.anyDepth = planned.anyDepth || clear.depth || clear.stencil;
            ++plan.clears;
        }
        for (const auto& admitted : pass.admittedDraws)
        {
            planned.draws.push_back(world.MakeDraw(admitted->Recipe(), pass.target, planned.target, frame));
            planned.anyDepth = planned.anyDepth || planned.draws.back().depth;
            ++plan.draws;
        }
        for (const auto& resolve : pass.resolves)
        {
            ResolvePlan resolved;
            resolved.source      = planned.target;
            resolved.destination = world.TargetFor(std::max<std::uint32_t>(resolve.width, 1), std::max<std::uint32_t>(resolve.height, 1), 1, {}, 1);
            resolved.depth       = resolve.depth;
            if (world.sampleResolves && !resolve.depth)
                world.resolvedTargets[resolve.textureId] = resolved.destination;
            planned.resolves.push_back(resolved);
            ++plan.resolves;
        }
        plan.passes.push_back(std::move(planned));
    }
    return plan;
}

void finishPlan(World& world, FramePlan& plan)
{
    for (auto& pass : plan.passes)
    {
        if (pass.producer)
        {
            pass.producerSource = world.Seed();
            pass.producerDraws.push_back(world.MakeCopy(pass.producerSource, pass.target, *pass.producer));
            REQUIRE(pass.producerDraws.back().rawPipeline != kNone);
            ++world.producerDraws;
        }
        for (auto& resolve : pass.resolves)
        {
            if (world.sampleResolves && !resolve.depth)
                resolve.helper = world.MakeCopy(resolve.source, resolve.destination);
            if (world.sampleResolves && !resolve.depth && resolve.helper.rawPipeline != kNone)
            {
                ++world.resolveCopies;
                continue;
            }
            if (world.helperRaw != kNone)
                resolve.helper = world.MakeHelper(resolve.destination);
            else
                resolve.helper.rawPipeline = kNone;
        }
        const auto note = [&](const DrawPlan& draw)
        {
            if (draw.tableId != kNone && plan.tables.insert(draw.tableId).second)
                plan.viewDescriptors += 2 * world.tables[draw.tableId].size();
            if (draw.samplerTableId != kNone && plan.samplerTables.insert(draw.samplerTableId).second)
                plan.samplerDescriptors += world.samplerTables[draw.samplerTableId].size();
        };
        for (const auto& draw : pass.draws)
        {
            note(draw);
            plan.uploadBytes += draw.vertex.size + draw.index.size + draw.cbv[0].size + draw.cbv[1].size + draw.cbv[2].size;
        }
        for (const auto& resolve : pass.resolves)
            if (resolve.helper.rawPipeline != kNone)
                note(resolve.helper);
    }
}

double median(std::vector<double> values)
{
    if (values.empty())
        return 0;
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

std::vector<std::string> runningBuildProcesses()
{
    std::vector<std::string> found;
    const HANDLE             snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return found;
    PROCESSENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32First(snapshot, &entry); more; more = Process32Next(snapshot, &entry))
    {
        std::string name = entry.szExeFile;
        for (const char* watch : { "cmake.exe", "ninja.exe", "cl.exe", "link.exe", "clang-cl.exe", "lld-link.exe", "ctest.exe", "rerevved.exe", "dxc.exe", "msbuild.exe" })
            if (_stricmp(name.c_str(), watch) == 0)
                found.push_back(name);
    }
    CloseHandle(snapshot);
    return found;
}

struct CpuTimes
{
    std::uint64_t idle = 0, total = 0;
};

CpuTimes cpuTimes()
{
    FILETIME idle{}, kernel{}, user{};
    GetSystemTimes(&idle, &kernel, &user);
    const auto value = [](const FILETIME& time)
    {
        return std::uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime;
    };
    return { value(idle), value(kernel) + value(user) };
}

double busyPercent(const CpuTimes& before, const CpuTimes& after)
{
    const auto total = after.total - before.total;
    return total ? 100.0 * (1.0 - double(after.idle - before.idle) / double(total)) : 0.0;
}

} // namespace cmp
} // namespace

TEST_CASE("frame_capture_recording", "[.][renderer-research][native-recording][timeout-3000]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = environment("REREVVED_FRAME_CAPTURE"), pack = environment("REREVVED_BLACK_PACK"), out = environment("REREVVED_BLACK_OUT");
    if (capture.empty() || pack.empty() || out.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK and REREVVED_BLACK_OUT (a new folder) to time the recording thread on a capture's frames");
    REREVVED_RESTORE_CVAR(native_vertex_residency);
    REREVVED_RESTORE_CVAR(native_vertex_residency_exact);
    REREVVED_RESTORE_CVAR(native_rtv_write_cache);
    REREVVED_RESTORE_CVAR(native_srv_table_reuse);
    REREVVED_RESTORE_CVAR(native_readback_pool);
    REREVVED_RESTORE_CVAR(native_forecast_at_admission);
    REREVVED_RESTORE_CVAR(native_forecast_verify);
    REREVVED_RESTORE_CVAR(native_skip_null_cube_srv);
    REREVVED_RESTORE_CVAR(native_skip_dead_draw_setup);
    const auto options = parseOptions();
    std::filesystem::create_directories(out);
    std::ofstream log(std::filesystem::path(out) / "recording.txt");
    const auto    say = [&](const std::string& text)
    {
        std::cout << text;
        log << text;
    };
    std::string header;
    auto        recipes = collectRecipes(capture, pack, header);
    say(header + std::format(", collected {} recipes\n", recipes.size()));
    census(recipes, log);

    std::map<std::uint64_t, std::vector<NativeDrawReplayRecipe>> byFrame;
    for (auto& entry : recipes)
        byFrame[entry.frame].push_back(std::move(entry.recipe));
    recipes.clear();
    std::vector<FrameShape> shapes;
    for (auto& [number, draws] : byFrame)
    {
        shapes.push_back(buildFrame(std::move(draws), options));
        say(std::format("frame {}: {} draws in {} passes ({} producers, {} presented)\n", number, shapes.back().draws, shapes.back().passes, shapes.back().producers, shapes.back().presentedPasses));
    }

    std::string adapterText;
    auto        adapter = pickAdapter(adapterText);
    UNSCOPED_INFO("a hardware adapter exists");
    REQUIRE(adapter);
    if (options.debugLayer)
    {
        ComPtr<ID3D12Debug> debug;
        UNSCOPED_INFO("the debug layer is available");
        REQUIRE(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))));
        debug->EnableDebugLayer();
    }
    ComPtr<ID3D12Device> device;
    UNSCOPED_INFO("the adapter makes a device");
    REQUIRE(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    say("adapter: " + adapterText + '\n');
    {
        const auto                            begin = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point last;
        for (int read = 0; read < 1000000; ++read)
            last = std::chrono::steady_clock::now();
        say(std::format("steady_clock::now costs {:.1f} ns per read\n", std::chrono::duration<double, std::nano>(last - begin).count() / 1e6));
    }
    say(std::format("options: residency {} (exact {}), rtv_cache {}, srv_reuse {}, readback_pool {}, surface_pool {}, timing {}, digest {}, readback {}, packets {}, control {}, forecast {}, forecast_verify {}, skip_null_cube {}, skip_dead_setup {}, debug_layer {}; warm {} cycles, {} windows of {} cycles\n", options.residency, options.residencyExact, options.rtvCache, options.srvReuse, options.readbackPool, options.surfacePool, !options.timingOff, options.digest, options.readback, options.packets, options.control, options.forecast, options.forecastVerify, options.skipNullCube, options.skipDeadSetup, options.debugLayer, options.warm, options.windows, options.cycles));

    REXCVAR_SET(native_vertex_residency, options.residency);
    REXCVAR_SET(native_vertex_residency_exact, options.residencyExact);
    REXCVAR_SET(native_rtv_write_cache, options.rtvCache);
    REXCVAR_SET(native_srv_table_reuse, options.srvReuse);
    REXCVAR_SET(native_readback_pool, options.readbackPool);
    REXCVAR_SET(native_surface_texture_pool, options.surfacePool);
    REXCVAR_SET(native_forecast_at_admission, options.forecast);
    REXCVAR_SET(native_forecast_verify, options.forecastVerify);
    REXCVAR_SET(native_skip_null_cube_srv, options.skipNullCube);
    REXCVAR_SET(native_skip_dead_draw_setup, options.skipDeadSetup);
    NativeRendererD3D12::SetDefaultDrawStreamQueueDepth(NativeRendererD3D12::kDrawStreamQueueDepth);
    NativeRendererD3D12::SetDefaultDirectStream(true);
    NativeRendererD3D12 renderer;
    std::string         error;
    const auto          published = std::make_shared<std::uint64_t>(0);
    UNSCOPED_INFO("the title stream starts: " + error);
    REQUIRE(renderer.StartTitleDrawStream(error, D3D12GraphicsDevice(device.Get()), [published](NativeOutputHandle, NativeOutputCompletion)
                                          {
                                              auto lease = std::make_shared<NativeOutputLease>(++*published);
                                              lease->Cancel();
                                              return lease;
                                          }));
    renderer.SetPipelineTiming(!options.timingOff);

    std::map<std::size_t, std::uint64_t>                        digests, producerDigests;
    std::map<std::size_t, std::map<std::uint64_t, std::size_t>> producerNonzero;
    std::map<std::size_t, std::pair<std::size_t, std::size_t>>  digestSizes;
    const auto                                                  run = [&](std::size_t cycles)
    {
        struct Work
        {
            std::vector<NativeRenderFrame> packets;
            NativeRenderFrame              frame;
        };
        std::vector<Work> queue;
        for (std::size_t cycle = 0; cycle < cycles; ++cycle)
            for (const auto& shape : shapes)
                queue.push_back({ shape.packets, shape.frame });
        std::vector<std::shared_ptr<NativeRenderFrameTicket>>                tickets;
        std::vector<std::vector<std::shared_future<NativeDrawReplayResult>>> packetFutures;
        // A packet's resolve readbacks stay live until its result is dropped, as the
        // title's completion source drops them once consumed.
        const auto drain = [&](std::size_t work)
        {
            if (packetFutures[work].empty())
                return;
            std::map<std::uint64_t, std::uint64_t> byTexture;
            for (std::size_t index = 0; index < packetFutures[work].size(); ++index)
            {
                const auto& recorded = packetFutures[work][index].get();
                UNSCOPED_INFO(std::format("the bench packet {} of frame {} records: {}", index, work, recorded.error));
                REQUIRE(recorded.success);
                if (!options.digest)
                    continue;
                const auto fenced = tickets[work]->Completion().get();
                REQUIRE(fenced.success);
                for (const auto& [id, readback] : recorded.rawReadbacks)
                {
                    std::vector<std::uint8_t> texels;
                    std::uint32_t             pitch = 0;
                    std::string               readError;
                    UNSCOPED_INFO("a producer readback reads: " + readError);
                    REQUIRE(readback->Read(texels, pitch, readError));
                    byTexture[id]                             = fnv(texels) ^ pitch;
                    producerNonzero[work % shapes.size()][id] = static_cast<std::size_t>(std::ranges::count_if(texels, [](std::uint8_t byte)
                                                                                                               {
                                                                                                                   return byte != 0;
                                                                                                               }));
                }
            }
            if (options.digest)
            {
                std::uint64_t combined = 1469598103934665603ULL;
                for (const auto& [id, hash] : byTexture)
                    combined = (combined ^ hash) * 1099511628211ULL;
                const auto seen = producerDigests.try_emplace(work % shapes.size(), combined);
                UNSCOPED_INFO("a repeated frame produces the same producer textures");
                REQUIRE(seen.first->second == combined);
            }
            packetFutures[work].clear();
        };
        const auto started = std::chrono::steady_clock::now();
        for (auto& work : queue)
        {
            auto& futures = packetFutures.emplace_back();
            for (auto& packet : work.packets)
            {
                std::shared_future<NativeDrawReplayResult> recording;
                const bool                                 queuedPacket = renderer.QueueRenderFramePasses(std::move(packet), recording, error);
                UNSCOPED_INFO("the bench packet queues: " + error);
                REQUIRE(queuedPacket);
                futures.push_back(std::move(recording));
            }
            std::shared_ptr<NativeRenderFrameTicket> ticket;
            const bool                               queued = renderer.QueueRenderFrame(std::move(work.frame), ticket, error);
            if (!queued)
                for (std::size_t earlier = 0; earlier < packetFutures.size(); ++earlier)
                    for (auto& recording : packetFutures[earlier])
                        if (recording.wait_for(std::chrono::seconds(5)) == std::future_status::ready && !recording.get().success)
                            UNSCOPED_INFO("a bench packet failed: " + recording.get().error);
            UNSCOPED_INFO("the bench frame queues: " + error);
            REQUIRE(queued);
            tickets.push_back(std::move(ticket));
            if (packetFutures.size() > 3)
                drain(packetFutures.size() - 4);
        }
        for (std::size_t work = 0; work < packetFutures.size(); ++work)
            drain(work);
        for (std::size_t index = 0; index < tickets.size(); ++index)
        {
            const auto recording = tickets[index]->Recording().get();
            UNSCOPED_INFO("the bench frame records: " + recording.error);
            REQUIRE(recording.success);
            const auto completion = tickets[index]->Completion().get();
            UNSCOPED_INFO("the bench frame completes: " + completion.error);
            REQUIRE(completion.success);
            if (options.digest)
            {
                const auto hash   = fnv(completion.resolvedOutput);
                const auto slot   = index % shapes.size();
                const auto seen   = digests.try_emplace(slot, hash);
                digestSizes[slot] = { completion.resolvedOutput.size(), static_cast<std::size_t>(std::ranges::count_if(completion.resolvedOutput, [](std::uint8_t byte)
                                                                                                                       {
                                                                                                                           return byte != 0;
                                                                                                                       })) };
                if (options.dump && seen.second)
                {
                    const std::uint32_t          headerBytes = 54, size = headerBytes + static_cast<std::uint32_t>(completion.resolvedOutput.size());
                    std::array<std::uint8_t, 54> bmp{};
                    const auto                   put = [&](std::size_t at, std::uint32_t value, std::size_t bytes)
                    {
                        for (std::size_t byte = 0; byte < bytes; ++byte)
                            bmp[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
                    };
                    bmp[0] = 'B';
                    bmp[1] = 'M';
                    put(2, size, 4);
                    put(10, headerBytes, 4);
                    put(14, 40, 4);
                    put(18, 1280, 4);
                    put(22, static_cast<std::uint32_t>(-720), 4);
                    put(26, 1, 2);
                    put(28, 32, 2);
                    std::ofstream image(std::filesystem::path(out) / std::format("frame{}.bmp", slot), std::ios::binary);
                    image.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                    image.write(reinterpret_cast<const char*>(completion.resolvedOutput.data()), static_cast<std::streamsize>(completion.resolvedOutput.size()));
                }
                UNSCOPED_INFO("a repeated frame renders the same pixels");
                REQUIRE(seen.first->second == hash);
            }
        }
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    };

    run(options.warm);
    std::vector<Window> windows;
    for (std::size_t index = 0; index < options.windows; ++index)
    {
        Window window;
        window.frames      = options.cycles * shapes.size();
        window.before      = renderer.ReplayTimingStats();
        window.cacheBefore = renderer.ReplayCacheStats();
        window.cpuBefore   = threadCpuNanoseconds(window.before.streamThreadId);
        window.wallMs      = run(options.cycles);
        window.after       = renderer.ReplayTimingStats();
        window.cacheAfter  = renderer.ReplayCacheStats();
        window.cpuAfter    = threadCpuNanoseconds(window.after.streamThreadId);
        std::ostringstream text;
        if (options.timingOff)
            text << std::format("window {}: {} frames, wall {:.2f} ms/frame (timing off)\n", index, window.frames, window.wallMs / double(window.frames));
        else
            report(window, index, text);
        say(text.str());
        windows.push_back(window);
    }
    if (options.digest)
        for (const auto& [slot, hash] : digests)
            say(std::format("digest frame slot {}: {:016x} ({} bytes, {} nonzero)\n", slot, hash, digestSizes[slot].first, digestSizes[slot].second));
    if (options.digest)
        for (const auto& [slot, hash] : producerDigests)
        {
            std::string nonzero;
            for (const auto& [id, count] : producerNonzero[slot])
                nonzero += std::format(" {}:{}", id, count);
            say(std::format("producer textures frame slot {}: {:016x} ({} readbacks; nonzero bytes by texture id{})\n", slot, hash, producerNonzero[slot].size(), nonzero));
        }
    if (options.debugLayer)
    {
        ComPtr<ID3D12InfoQueue> queue;
        REQUIRE(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))));
        std::map<int, std::size_t>         bySeverity;
        std::map<std::string, std::size_t> byMessage;
        for (UINT64 index = 0; index < queue->GetNumStoredMessagesAllowedByRetrievalFilter(); ++index)
        {
            SIZE_T size = 0;
            REQUIRE(SUCCEEDED(queue->GetMessage(index, nullptr, &size)));
            std::vector<std::uint8_t> bytes(size);
            auto*                     message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            REQUIRE(SUCCEEDED(queue->GetMessage(index, message, &size)));
            ++bySeverity[message->Severity];
            ++byMessage[std::format("severity {} id {}: {}", int(message->Severity), int(message->ID), std::string(message->pDescription).substr(0, 160))];
        }
        say(std::format("debug layer: {} stored messages ({} corruption, {} error, {} warning, {} info, {} message)\n", queue->GetNumStoredMessagesAllowedByRetrievalFilter(), bySeverity[0], bySeverity[1], bySeverity[2], bySeverity[3], bySeverity[4]));
        for (const auto& [text, count] : byMessage)
            say(std::format("  {} x {}\n", count, text));
    }
    renderer.Shutdown();
}

TEST_CASE("native_recording_bench_plume", "[.][renderer-research][native-recording][timeout-3000]")
{
    using namespace cmp;
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = environment("REREVVED_FRAME_CAPTURE"), pack = environment("REREVVED_BLACK_PACK"), out = environment("REREVVED_BLACK_OUT");
    if (capture.empty() || pack.empty() || out.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK and REREVVED_BLACK_OUT (a new folder) to compare raw D3D12 and Plume recording of a capture's frames");
    std::filesystem::create_directories(out);
    std::ofstream log(std::filesystem::path(out) / "plume-compare.txt");
    const auto    say = [&](const std::string& text)
    {
        std::cout << text;
        log << text;
    };
    std::size_t windows = 7, cycles = 10;
    if (const auto text = environment("REREVVED_PLUME_WINDOWS"); !text.empty())
        windows = std::stoul(text);
    if (const auto text = environment("REREVVED_PLUME_CYCLES"); !text.empty())
        cycles = std::stoul(text);

    const auto  startProcesses = runningBuildProcesses();
    std::string header;
    auto        recipes = collectRecipes(capture, pack, header);
    say(header + std::format(", collected {} recipes\n", recipes.size()));
    std::map<std::uint64_t, std::vector<NativeDrawReplayRecipe>> byFrame;
    for (auto& entry : recipes)
        byFrame[entry.frame].push_back(std::move(entry.recipe));
    recipes.clear();
    const BenchOptions      options;
    std::vector<FrameShape> shapes;
    std::uint64_t           uploadBytes = 4096;
    for (auto& [number, draws] : byFrame)
    {
        for (const auto& draw : draws)
            uploadBytes += draw.vertexBytes().size() + draw.indexSpan().size() * 4 + draw.vertexConstants.size() + draw.pixelConstants.size() + draw.sharedConstants.size() + 2 * 16 + 3 * 512;
        shapes.push_back(buildFrame(std::move(draws), options));
    }

    World       world;
    std::string error;
    UNSCOPED_INFO("the Plume D3D12 device starts: " + error);
    REQUIRE(world.Init(uploadBytes, error));
    say(std::format("adapter: {}\n", world.device->getDescription().name));
    std::vector<FramePlan> plans;
    std::uint32_t          frameNumber = 0;
    for (const auto& shape : shapes)
        plans.push_back(buildFramePlan(world, shape, frameNumber++));
    for (auto& plan : plans)
        finishPlan(world, plan);
    UNSCOPED_INFO("the raw pipelines create");
    CHECK(world.rawCreated.pipelineFailures == 0);
    CHECK(world.plumeCreated.pipelineFailures == 0);
    say(std::format("pipelines created: raw {} ({:.0f} ms, {} failed), plume {} ({:.0f} ms, {} failed); plume layouts {}, shaders {}, framebuffers {}, textures sampled through {} placeholders, {} target sets\n", world.rawCreated.pipelines, world.rawCreated.pipelineMs, world.rawCreated.pipelineFailures, world.plumeCreated.pipelines, world.plumeCreated.pipelineMs, world.plumeCreated.pipelineFailures, world.plumeCreated.layouts, world.plumeCreated.shaders, world.plumeCreated.framebuffers, world.placeholders.size(), world.targets.size()));
    {
        std::size_t draws = 0, passes = 0, resolves = 0, clears = 0, views = 0, samplers = 0, upload = 0, tables = 0;
        for (const auto& plan : plans)
        {
            draws += plan.draws;
            passes += plan.passes.size();
            resolves += plan.resolves;
            clears += plan.clears;
            views += plan.viewDescriptors;
            samplers += plan.samplerDescriptors;
            upload += plan.uploadBytes;
            tables += plan.tables.size();
        }
        const double frames = double(plans.size());
        say(std::format("frames {}: per frame {:.1f} draws, {:.1f} passes, {:.1f} resolves, {:.1f} clears, {:.1f} distinct texture tables, {:.0f} view and {:.0f} sampler descriptors written, upload {:.2f} MB (written once, not timed); helper draw for resolves: {}\n", plans.size(), draws / frames, passes / frames, resolves / frames, clears / frames, tables / frames, views / frames, samplers / frames, upload / frames / 1048576.0, world.helperRaw != kNone ? "first one-texture pipeline" : "none (no one-texture draw)"));
        say(std::format("distinct: {} texture tables, {} sampler tables\n", world.tables.size(), world.samplerTables.size()));
    }

    Counters      rawCounters, plumeCounters;
    RawRecorder   raw(world, plans, rawCounters);
    PlumeRecorder plume(world, plumeCounters);
    UNSCOPED_INFO("both recorders start");
    REQUIRE(raw.ok());
    REQUIRE(plume.ok());

    const auto cycleAll = [&](Recorder& recorder, bool dedupe, std::size_t count)
    {
        for (std::size_t cycle = 0; cycle < count; ++cycle)
            for (const auto& plan : plans)
                recordFrame(recorder, plan, dedupe);
    };

    struct Measured
    {
        CallStats     stats;
        Counters      counters;
        std::uint64_t allocations = 0;
        std::uint64_t frames      = 0;
    };

    const auto count = [&](bool isPlume, bool dedupe) -> Measured
    {
        Recorder& recorder = isPlume ? static_cast<Recorder&>(plume) : static_cast<Recorder&>(raw);
        auto&     counters = isPlume ? plumeCounters : rawCounters;
        cycleAll(recorder, dedupe, 2);
        Measured result;
        if (isPlume)
        {
            plume.stats = CallStats{};
            plume.SetCounting(true);
            plume.countingCalls = true;
            counters.plume.fill(0);
        }
        else
        {
            raw.stats = CallStats{};
            raw.SetCounting(true);
        }
        const auto before = counters;
        {
            rerevved::tests::allocation::ScopedAllocationCount allocations;
            cycleAll(recorder, dedupe, 2);
            result.allocations = allocations.Count();
        }
        if (isPlume)
        {
            plume.SetCounting(false);
            plume.countingCalls = false;
            result.stats        = plume.stats;
        }
        else
        {
            raw.SetCounting(false);
            result.stats = raw.stats;
        }
        result.counters = counters;
        result.counters.srvWrites -= before.srvWrites;
        result.counters.samplerWrites -= before.samplerWrites;
        result.counters.tablesWritten -= before.tablesWritten;
        result.frames = 2 * plans.size();
        return result;
    };

    std::size_t indexedDraws = 0, helperDraws = 0;
    for (const auto& plan : plans)
        for (const auto& pass : plan.passes)
        {
            indexedDraws += pass.draws.size();
            for (const auto& resolve : pass.resolves)
                helperDraws += resolve.helper.rawPipeline != kNone;
        }

    const auto                                    cpuStart = cpuTimes();
    std::map<bool, std::pair<Measured, Measured>> measured;
    for (const bool dedupe : { false, true })
    {
        measured[dedupe]        = { count(false, dedupe), count(true, dedupe) };
        const auto& rawResult   = measured[dedupe].first;
        const auto& plumeResult = measured[dedupe].second;
        UNSCOPED_INFO("both paths record the same draws");
        CHECK(rawResult.stats.Total(Call::DrawIndexedInstanced) == plumeResult.stats.Total(Call::DrawIndexedInstanced));
        CHECK(rawResult.stats.Total(Call::DrawInstanced) == plumeResult.stats.Total(Call::DrawInstanced));
        CHECK(rawResult.stats.Total(Call::DrawIndexedInstanced) == indexedDraws * 2);
        CHECK(rawResult.stats.Total(Call::DrawInstanced) == helperDraws * 2);
        CHECK(rawResult.stats.Total(Call::Close) == rawResult.frames);
        CHECK(plumeResult.stats.Total(Call::Close) == plumeResult.frames);
    }

    const auto timing = [&](bool dedupe)
    {
        std::vector<double> rawMedians, plumeMedians;
        cycleAll(raw, dedupe, 3);
        cycleAll(plume, dedupe, 3);
        for (std::size_t window = 0; window < windows; ++window)
        {
            const auto timeOne = [&](Recorder& recorder)
            {
                std::vector<double> samples;
                for (std::size_t cycle = 0; cycle < cycles; ++cycle)
                    for (const auto& plan : plans)
                    {
                        const auto begin = std::chrono::steady_clock::now();
                        recordFrame(recorder, plan, dedupe);
                        samples.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
                    }
                return median(samples);
            };
            if (window % 2 == 0)
            {
                rawMedians.push_back(timeOne(raw));
                plumeMedians.push_back(timeOne(plume));
            }
            else
            {
                plumeMedians.push_back(timeOne(plume));
                rawMedians.push_back(timeOne(raw));
            }
        }
        return std::pair{ rawMedians, plumeMedians };
    };
    std::map<bool, std::pair<std::vector<double>, std::vector<double>>> times;
    for (const bool dedupe : { false, true })
        times[dedupe] = timing(dedupe);
    const auto cpuEnd = cpuTimes();

    // Counts: D3D12 runtime calls per frame, then the descriptor and allocation work.
    for (const bool dedupe : { false, true })
    {
        const auto&  rawResult   = measured[dedupe].first;
        const auto&  plumeResult = measured[dedupe].second;
        const double frames      = double(rawResult.frames);
        say(std::format("\n== counts, {} state sets, per frame (average of {} frames) ==\n", dedupe ? "deduplicated" : "as recorded today (every set per draw)", rawResult.frames));
        say(std::format("{:<36}{:>12}{:>12}\n", "D3D12 command-list call", "raw", "plume"));
        std::uint64_t rawTotal = 0, plumeTotal = 0;
        for (std::size_t call = 0; call < kCallCount; ++call)
        {
            const auto r = rawResult.stats.calls[call], p = plumeResult.stats.calls[call];
            rawTotal += r;
            plumeTotal += p;
            if (r || p)
                say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", rec::kCallNames[call], double(r) / frames, double(p) / frames));
        }
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "all calls", double(rawTotal) / frames, double(plumeTotal) / frames));
        std::uint64_t rawState = 0, plumeState = 0, rawRedundant = 0, plumeRedundant = 0;
        for (const auto call : kStateCalls)
        {
            rawState += rawResult.stats.calls[std::size_t(call)];
            plumeState += plumeResult.stats.calls[std::size_t(call)];
            rawRedundant += rawResult.stats.redundant[std::size_t(call)];
            plumeRedundant += plumeResult.stats.redundant[std::size_t(call)];
        }
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "state-set calls", double(rawState) / frames, double(plumeState) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "  of them repeating the last value", double(rawRedundant) / frames, double(plumeRedundant) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "resource barriers inside barrier calls", double(rawResult.stats.barriers) / frames, double(plumeResult.stats.barriers) / frames));
        for (const auto call : kStateCalls)
            if (rawResult.stats.redundant[std::size_t(call)] || plumeResult.stats.redundant[std::size_t(call)])
                say(std::format("  repeated {:<28}{:>12.1f}{:>12.1f}\n", rec::kCallNames[std::size_t(call)], double(rawResult.stats.redundant[std::size_t(call)]) / frames, double(plumeResult.stats.redundant[std::size_t(call)]) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "SRV descriptor writes", double(rawResult.counters.srvWrites) / frames, double(plumeResult.counters.srvWrites) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "sampler descriptor writes", double(rawResult.counters.samplerWrites) / frames, double(plumeResult.counters.samplerWrites) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "texture tables written", double(rawResult.counters.tablesWritten) / frames, double(plumeResult.counters.tablesWritten) / frames));
        say(std::format("{:<36}{:>12.1f}{:>12.1f}\n", "operator new calls (C++ allocations)", double(rawResult.allocations) / frames, double(plumeResult.allocations) / frames));
        std::string plumeCalls;
        for (std::size_t call = 0; call < std::size_t(PCall::Count); ++call)
            if (plumeResult.counters.plume[call])
                plumeCalls += std::format(" {}={:.1f}", kPlumeCallNames[call], double(plumeResult.counters.plume[call]) / frames);
        say("Plume interface calls per frame:" + plumeCalls + '\n');
    }
    say(std::format("\nPlume objects created over the run: {} descriptor sets, {} texture views, {} samplers, {} framebuffers, {} layouts, {} pipelines ({} raw pipelines)\n", world.plumeCreated.descriptorSets, world.plumeCreated.views, world.plumeCreated.samplers, world.plumeCreated.framebuffers, world.plumeCreated.layouts, world.plumeCreated.pipelines, world.rawCreated.pipelines));

    // Timing.
    say(std::format("\n== timing, recording one frame (list reset to close), median over {} windows of {} frames, windows interleave raw and plume ==\n", windows, cycles * plans.size()));
    say(std::format("machine: system CPU busy {:.0f}% over the timing runs; build-tool processes at start: {}\n", busyPercent(cpuStart, cpuEnd), startProcesses.empty() ? std::string("none") : [&]
                                                                                                                                                     {
                                                                                                                                                         std::string names;
                                                                                                                                                         for (const auto& name : startProcesses)
                                                                                                                                                             names += name + " ";
                                                                                                                                                         return names;
                                                                                                                                                     }()));
    for (const bool dedupe : { false, true })
    {
        const auto& [rawTimes, plumeTimes] = times[dedupe];
        const auto minOf                   = [](const std::vector<double>& values)
        {
            return *std::ranges::min_element(values);
        };
        const auto maxOf = [](const std::vector<double>& values)
        {
            return *std::ranges::max_element(values);
        };
        const double rawMedian = median(rawTimes), plumeMedian = median(plumeTimes);
        const double difference = plumeMedian - rawMedian;
        const double spread     = std::max(maxOf(rawTimes) - minOf(rawTimes), maxOf(plumeTimes) - minOf(plumeTimes));
        say(std::format("{}: raw {:.3f} ms (windows {:.3f}..{:.3f}), plume {:.3f} ms (windows {:.3f}..{:.3f}); plume/raw {:.3f}; difference {:+.3f} ms, window spread {:.3f} ms -> {}\n", dedupe ? "deduplicated" : "as recorded today", rawMedian, minOf(rawTimes), maxOf(rawTimes), plumeMedian, minOf(plumeTimes), maxOf(plumeTimes), plumeMedian / rawMedian, difference, spread, std::abs(difference) > spread ? "difference exceeds the spread" : "spread exceeds the difference"));
    }

    // Expressiveness: what the capture's draws ask for that Plume's pipeline description or descriptor model cannot carry.
    const auto& e = world.expressiveness;
    std::string masks, refs, borders;
    for (const auto mask : e.sampleMasks)
        masks += std::format(" {}", mask);
    for (const auto ref : e.stencilRefs)
        refs += std::format(" {}", ref);
    for (const auto& border : e.borders)
        borders += " [" + border + "]";
    say(std::format("\n== what the draws ask for ({} draws counted once per frame occurrence) ==\n", e.draws));
    say(std::format("raster sample masks used:{}; draws with a partial mask (Plume sets 0xFFFFFFFF): {}\n", masks, e.partialSampleMask));
    say(std::format("draws needing independent per-target blend (Plume enables it when the targets differ): {}; draws masking unbound targets to zero write mask: {}\n", e.independentBlend, e.unboundMask));
    say(std::format("draws using blend factor or inverse blend factor: {} (neither path sets blend constants); alpha-to-coverage draws {}; logic-op draws {}\n", e.blendFactorUse, e.alphaToCoverage, e.logicOp));
    say(std::format("draws with depth or stencil: {} (D24S8 on both routes); stencil draws {}, distinct stencil references:{}\n", e.depthDraws, e.stencilDraws, refs));
    say(std::format("pipelines: raw {}, plume {} (the stencil reference is dynamic in Plume's pipeline)\n", world.rawCreated.pipelines, world.plumeCreated.pipelines));
    say(std::format("texture slots {}: cube {}, non-identity swizzle {}; sampler slots {}: border sampler states Plume cannot represent {}, anisotropic {}, mip bias {}; borders used:{}\n", e.textureSlots, e.cubeSlots, e.swizzleSlots, e.samplerSlots, e.borderSamplers, e.anisotropicSamplers, e.mipBiasSamplers, borders));
    say(std::format("descriptor use per frame: {:.0f} view descriptors against Plume's heap of 65536 and {:.0f} sampler descriptors against its heap of 1024, both shared by every set alive\n", double(std::ranges::max(plans | std::views::transform([](const FramePlan& plan)
                                                                                                                                                                                                                                                       {
                                                                                                                                                                                                                                                           return plan.viewDescriptors;
                                                                                                                                                                                                                                                       }))),
                    double(std::ranges::max(plans | std::views::transform([](const FramePlan& plan)
                                                                          {
                                                                              return plan.samplerDescriptors;
                                                                          })))));
    const auto endProcesses = runningBuildProcesses();
    say(std::format("build-tool processes at end: {}\n", endProcesses.size()));
}

TEST_CASE("native_recording_vulkan", "[.][renderer-research][native-recording][timeout-3000]")
{
    // Records the capture's frames through PlumeRecorder on a Plume Vulkan device with the SPIR-V variants of a dual
    // shader pack, submits each frame and waits for it. REREVVED_VULKAN_PACK names a folder holding that pack's pack.toml.
    using namespace cmp;
    namespace vkb = rerevved::tests::vulkan_bench;
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = environment("REREVVED_FRAME_CAPTURE"), pack = environment("REREVVED_BLACK_PACK"), spirvPackDirectory = environment("REREVVED_VULKAN_PACK"), out = environment("REREVVED_BLACK_OUT");
    if (capture.empty() || pack.empty() || spirvPackDirectory.empty() || out.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK (the DXIL pack the capture names), REREVVED_VULKAN_PACK (a dual pack folder with pack.toml) and REREVVED_BLACK_OUT (a new folder) to record the capture on Vulkan");
    if (!vkb::RuntimePresent())
        SKIP("The Vulkan loader (vulkan-1.dll) is not installed");
    std::filesystem::create_directories(out);
    std::ofstream log(std::filesystem::path(out) / "vulkan-record.txt");
    const auto    say = [&](const std::string& text)
    {
        std::cout << text;
        log << text;
    };
    std::size_t windows = 7, cycles = 10;
    if (const auto text = environment("REREVVED_PLUME_WINDOWS"); !text.empty())
        windows = std::stoul(text);
    if (const auto text = environment("REREVVED_PLUME_CYCLES"); !text.empty())
        cycles = std::stoul(text);
    if (windows == 0 || cycles == 0)
        SKIP("REREVVED_PLUME_WINDOWS and REREVVED_PLUME_CYCLES must each be at least 1: the timing step needs samples");
    const auto startProcesses = runningBuildProcesses();

    // Recipes from the DXIL pack the capture names, then the SPIR-V pack of the same stages.
    std::string                       header;
    std::shared_ptr<NativeCorpusPack> dxilPack;
    CollectStats                      collected;
    auto                              recipes = collectRecipes(capture, pack, header, &dxilPack, &collected);
    say(header + std::format(", collected {} recipes\n", recipes.size()));
    say(std::format("replay: {} draws, {} built, {} read or registry errors, {} draws that differ from the capture\n", collected.draws, collected.built, collected.replayErrors, collected.mismatches));
    REQUIRE(collected.replayErrors == 0);
    REQUIRE(collected.mismatches == 0);
    REQUIRE(collected.draws == collected.built);
    NativeCorpusPack        spirvPack;
    NativeCorpusPackOptions spirvOptions;
    spirvOptions.format        = NativeShaderFormat::Spirv;
    spirvOptions.prepareVertex = &PrepareCorpusVertexStage;
    std::string packError;
    UNSCOPED_INFO("the SPIR-V pack loads: " + packError);
    REQUIRE(LoadNativeCorpusPack(spirvPackDirectory, spirvPack, packError, spirvOptions));
    // The inputs of the recorded runs: the dual pack and the DXIL pack it was compared with.
    const bool recordedInputs = spirvPack.identity().packDigest == "f77a63fb7aecc7b33896c438e792220d68e8e48731d80bdcf5dad568dc544ef2" && dxilPack->identity().packDigest == "535cce743f1791d6d51d31b7e419e3f5bcbb4c7c3f4f4f0c826b3d6313023f45";
    say(std::format("SPIR-V pack: {} stages, pack digest {}, corpus digest {}; DXIL pack: {} stages, pack digest {}, corpus digest {}\n", spirvPack.stages().size(), spirvPack.identity().packDigest, spirvPack.identity().corpusDigest, dxilPack->stages().size(), dxilPack->identity().packDigest, dxilPack->identity().corpusDigest));

    World         world;
    std::string   error;
    std::uint64_t uploadBytes = 4096;
    std::uint32_t maxTextures = 0, maxAnisotropy = 1;
    for (const auto& entry : recipes)
    {
        const auto& draw  = entry.recipe;
        const auto  slots = std::uint32_t(std::popcount(draw.textureMask));
        maxTextures       = std::max(maxTextures, slots);
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            const auto& sampler = draw.samplers.size() > slot ? draw.samplers[slot] : draw.sampler;
            if (sampler.anisotropy > 1)
                maxAnisotropy = std::max<std::uint32_t>(maxAnisotropy, 1U << (sampler.anisotropy - 1));
        }
        uploadBytes += draw.vertexBytes().size() + draw.indexSpan().size() * 4 + draw.vertexConstants.size() + draw.pixelConstants.size() + draw.sharedConstants.size() + 2 * 16 + 3 * 512;
    }
    UNSCOPED_INFO("the Plume Vulkan device starts: " + error);
    const bool started = world.InitVulkan(uploadBytes, error);
    if (!started && world.unavailable)
        SKIP("No Vulkan device: " + error);
    REQUIRE(started);
    const auto needs = vkb::CheckDeviceNeeds(*world.device, maxTextures, maxAnisotropy);
    if (!needs.missing.empty())
        SKIP("The Vulkan device lacks what the bench needs: " + needs.missing);
    say("\n== step 1: device ==\n" + vkb::DescribeDevice(*world.device));
    say("upload buffer: " + vkb::DescribeBufferMemory(*world.upload) + '\n');

    // Step 2: map each DXIL variant of the DXIL pack to the SPIR-V variant of the same stage and key.
    const bool            allowPackMismatch = environment("REREVVED_VULKAN_ALLOW_PACK_MISMATCH") == "1";
    std::set<const void*> mismatchedDxil;
    std::size_t           variants = 0, mapped = 0, noStage = 0, noVariant = 0, stageMismatch = 0, identityChecked = 0, identityAbsent = 0, identityMismatch = 0;
    for (const auto& stage : dxilPack->stages())
    {
        const auto* other = spirvPack.FindStage(stage.id);
        for (const auto& variant : stage.variants)
        {
            if (!variant.dxil || variant.dxil->empty())
                continue;
            ++variants;
            if (!other)
            {
                ++noStage;
                continue;
            }
            // The microcode identity of the stage must agree before any variant of it is trusted.
            if (other->wordDigest != stage.wordDigest)
            {
                ++stageMismatch;
                continue;
            }
            const auto match = std::ranges::find_if(other->variants, [&](const NativeCorpusVariant& candidate)
                                                    {
                                                        return candidate.centroidInputs == variant.centroidInputs && candidate.screenSpacePosition == variant.screenSpacePosition && candidate.userClipPlane == variant.userClipPlane && candidate.textureBindings == variant.textureBindings;
                                                    });
            if (match == other->variants.end() || !match->spirv || match->spirv->empty())
            {
                ++noVariant;
                continue;
            }
            // The DXIL object digest is the identity both packs carry; a variant whose digests differ is unresolved.
            if (variant.dxilDigest.empty() || match->dxilDigest.empty())
            {
                ++identityAbsent;
                mismatchedDxil.insert(variant.dxil->data());
                if (!allowPackMismatch)
                    continue;
            }
            else
            {
                ++identityChecked;
                if (variant.dxilDigest != match->dxilDigest)
                {
                    ++identityMismatch;
                    mismatchedDxil.insert(variant.dxil->data());
                    // Only the explicit override maps a variant of a different corpus; its draws are counted below.
                    if (!allowPackMismatch)
                        continue;
                }
            }
            world.spirvOf[variant.dxil->data()] = match->spirv;
            ++mapped;
        }
    }
    {
        std::set<std::pair<const void*, const void*>> pairs, resolvedPairs;
        std::set<const void*>                         vertexStages, pixelStages, unresolvedVertex, unresolvedPixel;
        std::size_t                                   resolvedDraws = 0, mismatchedDraws = 0;
        for (const auto& entry : recipes)
        {
            const auto& recipe   = entry.recipe;
            const void* vertex   = recipe.vertexShaderBytes().data();
            const void* pixel    = recipe.depthOnly ? nullptr : recipe.pixelShaderBytes().data();
            const bool  vertexOk = world.spirvOf.contains(vertex), pixelOk = recipe.depthOnly || world.spirvOf.contains(pixel);
            pairs.insert({ vertex, pixel });
            mismatchedDraws += mismatchedDxil.contains(vertex) || (pixel && mismatchedDxil.contains(pixel));
            vertexStages.insert(vertex);
            if (pixel)
                pixelStages.insert(pixel);
            if (vertexOk && pixelOk)
            {
                resolvedPairs.insert({ vertex, pixel });
                ++resolvedDraws;
            }
            if (!vertexOk)
                unresolvedVertex.insert(vertex);
            if (!pixelOk)
                unresolvedPixel.insert(pixel);
        }
        say(std::format("\n== step 2: shaders ==\nDXIL variants in the DXIL pack {}, mapped to a SPIR-V variant by stage id and variant key {}, stage missing from the SPIR-V pack {}, variant key missing {}\n", variants, mapped, noStage, noVariant));
        say(std::format("pack identity: same corpus digest {}, same adapter digest {}; stages whose microcode digest differs {} variants; DXIL object digest compared for {} variants, absent on one side for {}, mismatching {}; {}\n", dxilPack->identity().corpusDigest == spirvPack.identity().corpusDigest, dxilPack->identity().adapterDigest == spirvPack.identity().adapterDigest, stageMismatch, identityChecked, identityAbsent, identityMismatch, allowPackMismatch ? "those variants were MAPPED ANYWAY by REREVVED_VULKAN_ALLOW_PACK_MISMATCH=1" : "those variants are left unresolved"));
        say(std::format("capture shader pairs: {} distinct vertex+pixel pairs ({} vertex stages, {} pixel stages), resolved to SPIR-V {} ({} vertex and {} pixel stages unresolved); draws whose pair resolves {} of {}; draws that use a variant whose DXIL digest differs or is absent {}{}\n", pairs.size(), vertexStages.size(), pixelStages.size(), resolvedPairs.size(), unresolvedVertex.size(), unresolvedPixel.size(), resolvedDraws, recipes.size(), mismatchedDraws, allowPackMismatch ? " (mapped anyway: REREVVED_VULKAN_ALLOW_PACK_MISMATCH is set, the SPIR-V is not proven to be the shader the capture names)" : " (left unresolved)"));
    }

    std::map<std::uint64_t, std::vector<NativeDrawReplayRecipe>> byFrame;
    for (auto& entry : recipes)
        byFrame[entry.frame].push_back(std::move(entry.recipe));
    recipes.clear();
    const BenchOptions      options;
    std::vector<FrameShape> shapes;
    for (auto& [number, draws] : byFrame)
        shapes.push_back(buildFrame(std::move(draws), options));

    // Step 3: pipelines.
    std::vector<FramePlan>   plans;
    std::vector<std::string> stderrLines;
    {
        vkb::StderrCapture capturePlume((std::filesystem::path(out) / "plume-stderr-pipelines.txt").string());
        std::uint32_t      frameNumber = 0;
        world.distinctTextures         = true;
        for (const auto& shape : shapes)
            plans.push_back(buildFramePlan(world, shape, frameNumber++));
        for (auto& plan : plans)
            finishPlan(world, plan);
        stderrLines = capturePlume.Stop();
    }
    {
        INFO("Plume prints its Vulkan creation failures to stderr; the first is: " << (stderrLines.empty() ? std::string("none") : stderrLines.front()));
        REQUIRE(stderrLines.empty());
    }
    std::size_t plannedDraws = 0, unusableDraws = 0, helperPlanned = 0, helperUnusable = 0;
    for (const auto& plan : plans)
        for (const auto& pass : plan.passes)
        {
            for (const auto& draw : pass.draws)
            {
                ++plannedDraws;
                unusableDraws += !world.plumePipelines[draw.plumePipeline].valid;
            }
            for (const auto& resolve : pass.resolves)
                if (resolve.helper.rawPipeline != kNone)
                {
                    ++helperPlanned;
                    helperUnusable += !world.plumePipelines[resolve.helper.plumePipeline].valid;
                }
        }
    {
        std::map<std::string, std::uint64_t> distinct = world.failures;
        for (const auto& line : stderrLines)
            ++distinct[line];
        say(std::format("\n== step 3: pipelines ==\nplume pipelines attempted {} ({:.0f} ms), created {}, failed {} (includes the helper stand-in); layouts {}, shaders created {}, framebuffers {}, textures sampled through {} placeholders, {} target sets\n", world.plumeCreated.pipelines, world.plumeCreated.pipelineMs, world.plumeCreated.pipelines - world.plumeCreated.pipelineFailures, world.plumeCreated.pipelineFailures, world.plumeCreated.layouts, world.plumeCreated.shaders, world.plumeCreated.framebuffers, world.placeholders.size(), world.targets.size()));
        say(std::format("draws planned {} (indexed) and {} helper draws; draws on a failed or unmapped pipeline {} and {}\n", plannedDraws, helperPlanned, unusableDraws, helperUnusable));
        say(std::format("distinct failure messages: {}\n", distinct.size()));
        for (const auto& [text, count] : distinct)
            say(std::format("  {} x {}\n", count, text));
    }
    REQUIRE(world.plumeCreated.pipelineFailures == 0);
    REQUIRE(unusableDraws == 0);
    REQUIRE(helperUnusable == 0);
    REQUIRE(world.failures.empty());
    {
        const TargetSet* withDepth = nullptr;
        for (const auto& set : world.targets)
            if (set->depth)
            {
                withDepth = set.get();
                break;
            }
        REQUIRE(withDepth);
        const auto format = vkb::ImageFormat(*withDepth->depth);
        say(std::format("depth target: Vulkan format {} ({}); device supports D24_UNORM_S8_UINT: {}\n", format, format == needs.d24VkFormat ? "D24_UNORM_S8_UINT, as on D3D12" : "stand-in for D24_UNORM_S8_UINT, depth precision differs from D3D12", needs.depth24Supported));
        if (needs.depth24Supported)
            REQUIRE(format == needs.d24VkFormat);
    }
    REQUIRE(vkb::FlushMappedBuffer(*world.upload));

    // Step 4: record each frame, submit it and wait.
    Counters                counters;
    CompletingPlumeRecorder recorder(world, counters);
    UNSCOPED_INFO("the Vulkan recorder starts");
    REQUIRE(recorder.ok());
    auto fence = world.device->createCommandFence();
    REQUIRE(vkb::NativeValid(fence.get()));
    const auto submit = [&](const RenderCommandList& list, std::string& status) -> bool
    {
        const auto* lists     = &list;
        const auto  submitted = world.queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get());
        if (submitted.status != RenderSubmitStatus::SUBMITTED)
        {
            status = std::format("submit status {} native {}", int(submitted.status), submitted.nativeCode);
            return false;
        }
        const auto waited = world.queue->waitForCommandFence(fence.get(), 120ULL * 1000000000ULL);
        if (waited.status != RenderWaitStatus::SIGNALED)
        {
            // The fence, command buffer and everything the list references may still be in flight, and Plume offers no
            // device-wide wait, so unwinding would destroy them under the GPU: report and leave without destructors.
            status = std::format("wait status {} native {}", int(waited.status), waited.nativeCode);
            say("FAILED: " + status + "; the GPU work may still be pending, so the process exits without destroying its Vulkan objects\n");
            log.flush();
            std::cout.flush();
            std::_Exit(3);
        }
        return true;
    };
    {
        // The placeholders are sampled in SHADER_READ; fill each with one fixed byte pattern first so that the GPU result does not depend on
        // unwritten memory.
        auto pattern = world.device->createBuffer(RenderBufferDesc::UploadBuffer(4096));
        REQUIRE(vkb::NativeValid(pattern.get()));
        auto* patternBytes = static_cast<std::uint8_t*>(pattern->map());
        REQUIRE(patternBytes);
        for (std::size_t index = 0; index < 4096; ++index)
            patternBytes[index] = index % 2 ? 0x3C : 0x00;
        REQUIRE(vkb::FlushMappedBuffer(*pattern));
        pattern->unmap();
        auto setup = world.queue->createCommandList();
        REQUIRE(vkb::NativeValid(setup.get()));
        std::vector<RenderTextureBarrier> toCopy, toRead;
        for (const auto& holder : world.placeholders)
        {
            toCopy.emplace_back(holder->texture.get(), RenderTextureLayout::COPY_DEST);
            toRead.emplace_back(holder->texture.get(), RenderTextureLayout::SHADER_READ);
        }
        setup->begin();
        setup->barriers(RenderBarrierStage::COPY, nullptr, 0, toCopy.data(), std::uint32_t(toCopy.size()));
        for (const auto& holder : world.placeholders)
            for (std::uint32_t layer = 0; layer < (holder->cube ? 6U : 1U); ++layer)
                setup->copyTextureRegion(RenderTextureCopyLocation::Subresource(holder->texture.get(), 0, layer), RenderTextureCopyLocation::PlacedFootprint(pattern.get(), holder->render, 4, 4, 1, 4));
        setup->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, toRead.data(), std::uint32_t(toRead.size()));
        setup->end();
        std::string status;
        UNSCOPED_INFO("the placeholder setup list runs: " + status);
        REQUIRE(submit(*setup, status));
    }
    say("\n== step 4: record, submit, wait ==\n");

    struct RunResult
    {
        std::size_t         frames = 0, failed = 0;
        std::vector<double> record, submitWait;
        std::string         firstFailure;
        Counters            counters;
    };

    const auto runFrames = [&](bool dedupe, std::size_t cyclesToRun) -> RunResult
    {
        RunResult result;
        counters.plume.fill(0);
        recorder.countingCalls = true;
        for (std::size_t cycle = 0; cycle < cyclesToRun; ++cycle)
            for (const auto& plan : plans)
            {
                const auto begin = std::chrono::steady_clock::now();
                recordFrame(recorder, plan, dedupe);
                const auto  recorded = std::chrono::steady_clock::now();
                std::string status;
                const bool  ok   = submit(*recorder.List(), status);
                const auto  done = std::chrono::steady_clock::now();
                ++result.frames;
                result.record.push_back(std::chrono::duration<double, std::milli>(recorded - begin).count());
                result.submitWait.push_back(std::chrono::duration<double, std::milli>(done - recorded).count());
                if (!ok)
                {
                    // The command buffer or fence may still be pending after a timeout: record and submit nothing more.
                    ++result.failed;
                    result.firstFailure    = status;
                    recorder.countingCalls = false;
                    result.counters        = counters;
                    return result;
                }
            }
        recorder.countingCalls = false;
        result.counters        = counters;
        return result;
    };
    std::map<bool, RunResult> runs;
    {
        vkb::StderrCapture captureRun((std::filesystem::path(out) / "plume-stderr-run.txt").string());
        for (const bool dedupe : { false, true })
        {
            runs[dedupe] = runFrames(dedupe, 2);
            say(std::format("{}: {} frames submitted and waited, {} failed{}\n", dedupe ? "deduplicated" : "as recorded today", runs[dedupe].frames, runs[dedupe].failed, runs[dedupe].firstFailure.empty() ? std::string() : " (" + runs[dedupe].firstFailure + ")"));
            REQUIRE(runs[dedupe].failed == 0);
        }
        stderrLines = captureRun.Stop();
    }
    REQUIRE(world.failures.empty());
    say(std::format("Plume or driver messages on stderr during the run: {}\n", stderrLines.size()));
    INFO("the first stderr line of the run: " << (stderrLines.empty() ? std::string("none") : stderrLines.front()));
    REQUIRE(stderrLines.empty());
    {
        std::map<std::string, std::uint64_t> distinct;
        for (const auto& line : stderrLines)
            ++distinct[line];
        for (const auto& [text, count] : distinct)
            say(std::format("  {} x {}\n", count, text));
    }
    for (const bool dedupe : { false, true })
    {
        const auto&  result = runs[dedupe];
        const double frames = double(std::max<std::size_t>(result.frames, 1));
        say(std::format("\n{} (per frame, over {} frames): indexed draws recorded {:.1f}, helper draws {:.1f}; median record {:.3f} ms, median submit+GPU wait {:.3f} ms (record spread {:.3f}..{:.3f}, wait spread {:.3f}..{:.3f})\n", dedupe ? "deduplicated" : "as recorded today", result.frames, double(result.counters.plume[std::size_t(PCall::DrawIndexedInstanced)]) / frames, double(result.counters.plume[std::size_t(PCall::DrawInstanced)]) / frames, median(result.record), median(result.submitWait), result.record.empty() ? 0.0 : *std::ranges::min_element(result.record), result.record.empty() ? 0.0 : *std::ranges::max_element(result.record), result.submitWait.empty() ? 0.0 : *std::ranges::min_element(result.submitWait), result.submitWait.empty() ? 0.0 : *std::ranges::max_element(result.submitWait)));
        std::string plumeCalls;
        for (std::size_t call = 0; call < std::size_t(PCall::Count); ++call)
            if (result.counters.plume[call])
                plumeCalls += std::format(" {}={:.1f}", kPlumeCallNames[call], double(result.counters.plume[call]) / frames);
        say("Plume interface calls per frame:" + plumeCalls + '\n');
    }
    say(std::format("Plume root descriptor sets in the last recorded frame: {}\n", recorder.RootSets()));
    say(std::format("Plume Vulkan objects created: {} descriptor sets ({} of them root descriptor sets), {} texture views, {} samplers, {} framebuffers, {} layouts, {} pipelines\n", world.plumeCreated.descriptorSets + recorder.RootSetsCreated(), recorder.RootSetsCreated(), world.plumeCreated.views, world.plumeCreated.samplers, world.plumeCreated.framebuffers, world.plumeCreated.layouts, world.plumeCreated.pipelines));

    // Read-backs after two more runs of the frames, to see whether the GPU result repeats: the presentable 4x multisampled target (resolved
    // to one sample first) and a resolve destination (the output of the helper stand-in draw).
    {
        const TargetSet* presentable = nullptr;
        const TargetSet* destination = nullptr;
        for (const auto& plan : plans)
            for (const auto& pass : plan.passes)
            {
                const auto& source = *world.targets[pass.target];
                if (source.samples == 4 && source.width == 1280 && source.height == 720 && source.colorCount == 4 && source.formats[0] == RenderFormat::R8G8B8A8_UNORM)
                    presentable = &source;
                for (const auto& resolve : pass.resolves)
                    if (world.targets[resolve.destination]->samples == 1 && world.targets[resolve.destination]->formats[0] == RenderFormat::R8G8B8A8_UNORM)
                        destination = world.targets[resolve.destination].get();
            }
        const auto readBack = [&](const char* name, const TargetSet* set, bool resolve)
        {
            INFO(std::format("readback {}", name));
            REQUIRE(set != nullptr);
            std::vector<std::uint64_t> digests;
            std::vector<std::size_t>   nonzero;
            const std::uint64_t        bytes    = std::uint64_t(set->width) * set->height * 4;
            auto                       readback = world.device->createBuffer(RenderBufferDesc::ReadbackBuffer(bytes));
            auto                       list     = world.queue->createCommandList();
            auto                       single   = resolve ? world.device->createTexture(RenderTextureDesc::ColorTarget(set->width, set->height, RenderFormat::R8G8B8A8_UNORM)) : nullptr;
            REQUIRE(vkb::NativeValid(readback.get()));
            REQUIRE(vkb::NativeValid(list.get()));
            REQUIRE((!resolve || vkb::NativeValid(single.get())));
            for (int repeat = 0; repeat < 2; ++repeat)
            {
                REQUIRE(runFrames(false, 1).failed == 0);
                list->begin();
                RenderTexture* copied = set->color[0].get();
                if (resolve)
                {
                    const RenderTextureBarrier before[2] = { RenderTextureBarrier(set->color[0].get(), RenderTextureLayout::RESOLVE_SOURCE), RenderTextureBarrier(single.get(), RenderTextureLayout::RESOLVE_DEST) };
                    list->barriers(RenderBarrierStage::COPY, nullptr, 0, before, 2);
                    list->resolveTexture(single.get(), set->color[0].get());
                    copied = single.get();
                }
                const RenderTextureBarrier barrier(copied, RenderTextureLayout::COPY_SOURCE);
                list->barriers(RenderBarrierStage::COPY, nullptr, 0, &barrier, 1);
                list->copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(readback.get(), RenderFormat::R8G8B8A8_UNORM, set->width, set->height, 1, set->width), RenderTextureCopyLocation::Subresource(copied), 0, 0, 0);
                REQUIRE(vkb::RecordHostReadBarrier(*list, *readback));
                list->end();
                std::string status;
                const bool  submitted = submit(*list, status);
                INFO(status);
                REQUIRE(submitted);
                // The copy moved the target out of the layout the recorder believes it is in.
                recorder.ResetLayoutCache();
                const auto* data = static_cast<const std::uint8_t*>(readback->map());
                REQUIRE(data != nullptr);
                REQUIRE(vkb::InvalidateMappedBuffer(*readback));
                std::vector<std::uint8_t> texels(data, data + bytes);
                readback->unmap();
                digests.push_back(fnv(texels));
                nonzero.push_back(std::size_t(std::ranges::count_if(texels, [](std::uint8_t byte)
                                                                    {
                                                                        return byte != 0;
                                                                    })));
                if (repeat == 0)
                {
                    // A bottom-up 32-bit BMP of the texels, red and blue swapped, for a look at the frame.
                    const std::uint32_t          headerBytes = 54, size = headerBytes + std::uint32_t(bytes);
                    std::array<std::uint8_t, 54> bmp{};
                    const auto                   put = [&](std::size_t at, std::uint32_t value, std::size_t count)
                    {
                        for (std::size_t byte = 0; byte < count; ++byte)
                            bmp[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
                    };
                    bmp[0] = 'B';
                    bmp[1] = 'M';
                    put(2, size, 4);
                    put(10, headerBytes, 4);
                    put(14, 40, 4);
                    put(18, set->width, 4);
                    put(22, static_cast<std::uint32_t>(-std::int32_t(set->height)), 4);
                    put(26, 1, 2);
                    put(28, 32, 2);
                    for (std::size_t texel = 0; texel + 3 < texels.size(); texel += 4)
                        std::swap(texels[texel], texels[texel + 2]);
                    std::ofstream image(std::filesystem::path(out) / (std::string(resolve ? "presentable" : "destination") + ".bmp"), std::ios::binary);
                    image.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                    image.write(reinterpret_cast<const char*>(texels.data()), static_cast<std::streamsize>(texels.size()));
                }
            }
            say(std::format("readback {} ({}x{} RGBA8{}): digests {:016x} {:016x}, {} of {} bytes nonzero\n", name, set->width, set->height, resolve ? ", resolved from 4 samples" : "", digests[0], digests[1], nonzero[0], bytes));
            REQUIRE(digests[0] == digests[1]);
            // On the recorded inputs and device the presentable target has the digest of the previous route (per-draw constant sets, raw readback);
            // multisample resolve precision is implementation-defined, so any other device only has to repeat itself.
            if (resolve && recordedInputs && world.device->getDescription().name == std::string("NVIDIA GeForce RTX 5060") && vkb::DriverVersion(*world.device) == 0x98960000 && plannedDraws == 7348 && helperPlanned == 66)
                REQUIRE(digests[0] == 0x1bdb0bd62dd104b9ULL);
            // The presentable target is drawn into by the capture; the resolve destination is only the stand-in the helper draws with, and stays blank.
            REQUIRE((!resolve || nonzero[0] > 0));
        };
        say("\n");
        vkb::StderrCapture captureRead((std::filesystem::path(out) / "plume-stderr-readback.txt").string());
        readBack("presentable target", presentable, true);
        readBack("resolve destination", destination, false);
        stderrLines = captureRead.Stop();
        INFO("the first stderr line of the readbacks: " << (stderrLines.empty() ? std::string("none") : stderrLines.front()));
        REQUIRE(stderrLines.empty());
    }
    // Step 5: recording cost against the same plans on the Plume D3D12 route, interleaved; no list is submitted from here on.
    {
        World       d3d12World;
        std::string d3d12Error;
        UNSCOPED_INFO("the Plume D3D12 device starts: " + d3d12Error);
        REQUIRE(d3d12World.Init(uploadBytes, d3d12Error));
        std::vector<FramePlan> d3d12Plans;
        std::uint32_t          frameNumber = 0;
        d3d12World.distinctTextures        = true;
        for (const auto& shape : shapes)
            d3d12Plans.push_back(buildFramePlan(d3d12World, shape, frameNumber++));
        for (auto& plan : d3d12Plans)
            finishPlan(d3d12World, plan);
        Counters      d3d12Counters;
        PlumeRecorder d3d12Recorder(d3d12World, d3d12Counters);
        UNSCOPED_INFO("the D3D12 recorder starts");
        REQUIRE(d3d12Recorder.ok());
        say(std::format("\n== step 5: counts and timing against Plume on D3D12 (adapter {}) ==\n", d3d12World.device->getDescription().name));
        say(std::format("D3D12 route pipelines {} ({} failed); Vulkan route pipelines {} ({} failed)\n", d3d12World.plumeCreated.pipelines, d3d12World.plumeCreated.pipelineFailures, world.plumeCreated.pipelines, world.plumeCreated.pipelineFailures));
        REQUIRE(d3d12World.plumeCreated.pipelineFailures == 0);
        std::size_t d3d12Draws = 0, d3d12Helpers = 0;
        for (const auto& plan : d3d12Plans)
            for (const auto& pass : plan.passes)
            {
                d3d12Draws += pass.draws.size();
                for (const auto& resolve : pass.resolves)
                    d3d12Helpers += resolve.helper.rawPipeline != kNone;
            }
        say(std::format("recorded draws per capture pass: d3d12 {} indexed + {} helper, vulkan {} indexed + {} helper\n", d3d12Draws, d3d12Helpers, plannedDraws, helperPlanned));
        REQUIRE(d3d12Draws == plannedDraws);
        REQUIRE(d3d12Helpers == helperPlanned);

        // The live pattern: the bench sets everything, the production recorder filters every bind but the framebuffer,
        // and the tables come from the production resources, made per recording and released with it.
        struct Mode
        {
            const char* name   = "";
            bool        dedupe = false, live = false;
            // native_plume_framebuffer_dedupe on the Vulkan recorder and native_plume_view_cache on its
            // resources; D3D12 records as without them.
            bool vulkanFramebufferDedupe = false, vulkanViewCache = false;
        };

        const auto measure = [&](const Mode& mode)
        {
            std::unique_ptr<NativePlumeFrameResources> d3d12Production, vulkanProduction;
            if (mode.live)
            {
                d3d12Production  = makeProduction(d3d12World);
                vulkanProduction = makeProduction(world, mode.vulkanViewCache);
                d3d12Recorder.UseProduction(d3d12Production.get());
                recorder.UseProduction(vulkanProduction.get());
            }
            d3d12Recorder.SetStateFiltering(mode.live);
            recorder.SetStateFiltering(mode.live);
            recorder.SetFramebufferDedupe(mode.vulkanFramebufferDedupe);
            const auto cycleAll = [&](PlumeRecorder& rec, const std::vector<FramePlan>& list, std::size_t count)
            {
                for (std::size_t cycle = 0; cycle < count; ++cycle)
                    for (const auto& plan : list)
                        recordFrame(rec, plan, mode.dedupe, mode.live);
            };
            cycleAll(d3d12Recorder, d3d12Plans, 3);
            cycleAll(recorder, plans, 3);
            d3d12Counters.plume.fill(0);
            counters.plume.fill(0);
            recorder.countingCalls      = true;
            d3d12Recorder.countingCalls = true;
            const auto viewsBefore      = vulkanProduction ? vulkanProduction->Stats() : NativePlumeFrameResourcesStats{};
            cycleAll(d3d12Recorder, d3d12Plans, 2);
            cycleAll(recorder, plans, 2);
            recorder.countingCalls      = false;
            d3d12Recorder.countingCalls = false;
            const double countedFrames  = double(2 * plans.size());
            if (vulkanProduction)
            {
                const auto after = vulkanProduction->Stats();
                say(std::format("{}: vulkan table views per frame: {:.1f} created, {:.1f} taken from the view cache, {} kept\n", mode.name, double(after.views - viewsBefore.views) / countedFrames, double(after.viewCacheHits - viewsBefore.viewCacheHits) / countedFrames, vulkanProduction->CachedViews()));
            }
            say(std::format("\n{}: Plume interface calls per frame\n{:<30}{:>12}{:>12}\n", mode.name, "call", "d3d12", "vulkan"));
            for (std::size_t call = 0; call < std::size_t(PCall::Count); ++call)
                if (d3d12Counters.plume[call] || counters.plume[call])
                    say(std::format("{:<30}{:>12.1f}{:>12.1f}\n", kPlumeCallNames[call], double(d3d12Counters.plume[call]) / countedFrames, double(counters.plume[call]) / countedFrames));
            for (const auto call : { PCall::DrawIndexedInstanced, PCall::DrawInstanced })
                REQUIRE(d3d12Counters.plume[std::size_t(call)] == counters.plume[std::size_t(call)]);
            std::vector<double> d3d12Medians, vulkanMedians;
            for (std::size_t window = 0; window < windows; ++window)
            {
                const auto timeOne = [&](PlumeRecorder& rec, const std::vector<FramePlan>& list)
                {
                    std::vector<double> samples;
                    for (std::size_t cycle = 0; cycle < cycles; ++cycle)
                        for (const auto& plan : list)
                        {
                            const auto begin = std::chrono::steady_clock::now();
                            recordFrame(rec, plan, mode.dedupe, mode.live);
                            samples.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
                        }
                    return median(samples);
                };
                if (window % 2 == 0)
                {
                    d3d12Medians.push_back(timeOne(d3d12Recorder, d3d12Plans));
                    vulkanMedians.push_back(timeOne(recorder, plans));
                }
                else
                {
                    vulkanMedians.push_back(timeOne(recorder, plans));
                    d3d12Medians.push_back(timeOne(d3d12Recorder, d3d12Plans));
                }
            }
            const auto minOf = [](const std::vector<double>& values)
            {
                return *std::ranges::min_element(values);
            };
            const auto maxOf = [](const std::vector<double>& values)
            {
                return *std::ranges::max_element(values);
            };
            const double d3d12Median = median(d3d12Medians), vulkanMedian = median(vulkanMedians);
            const double difference = vulkanMedian - d3d12Median;
            const double spread     = std::max(maxOf(d3d12Medians) - minOf(d3d12Medians), maxOf(vulkanMedians) - minOf(vulkanMedians));
            say(std::format("{}: recording one frame (list reset to close), median over {} windows of {} frames: d3d12 {:.3f} ms (windows {:.3f}..{:.3f}), vulkan {:.3f} ms (windows {:.3f}..{:.3f}); vulkan/d3d12 {:.3f}; difference {:+.3f} ms, window spread {:.3f} ms -> {}\n", mode.name, windows, cycles * plans.size(), d3d12Median, minOf(d3d12Medians), maxOf(d3d12Medians), vulkanMedian, minOf(vulkanMedians), maxOf(vulkanMedians), vulkanMedian / d3d12Median, difference, spread, std::abs(difference) > spread ? "difference exceeds the spread" : "spread exceeds the difference"));
            const double drawsPerFrame = double(plannedDraws + helperPlanned) / double(plans.size());
            say(std::format("{}: us per recorded draw ({:.1f} draws per frame): d3d12 {:.3f}, vulkan {:.3f}; vulkan/d3d12 {:.3f}\n", mode.name, drawsPerFrame, d3d12Median * 1e3 / drawsPerFrame, vulkanMedian * 1e3 / drawsPerFrame, vulkanMedian / d3d12Median));
            d3d12Recorder.SetStateFiltering(false);
            recorder.SetStateFiltering(false);
            recorder.SetFramebufferDedupe(false);
            d3d12Recorder.UseProduction(nullptr);
            recorder.UseProduction(nullptr);
        };
        const auto cpuStart = cpuTimes();
        for (const Mode& mode : { Mode{ "as recorded today", false, false }, Mode{ "deduplicated", true, false }, Mode{ "live", false, true }, Mode{ "live, framebuffer dedupe", false, true, true }, Mode{ "live, framebuffer dedupe and view cache", false, true, true, true } })
            measure(mode);
        say(std::format("machine: system CPU busy {:.0f}% over the timing runs\n", busyPercent(cpuStart, cpuTimes())));
    }
    say(std::format("\nmachine: build-tool processes at start: {}, at end: {}\n", startProcesses.empty() ? std::string("none") : std::to_string(startProcesses.size()), runningBuildProcesses().size()));
    for (const bool dedupe : { false, true })
        CHECK(runs[dedupe].failed == 0);
    CHECK(unusableDraws == 0);
}

namespace
{
namespace cmp
{

// A slot of a target set, the unit the parity bench reads back and compares: color slots 0 to 3, 4 for the depth plane
// and 5 for the stencil plane.
// The channel layout of a read-back slot (depth and stencil words compare as plain bytes).
rerevved::tests::parity::Layout LayoutOf(const TargetSet& set, std::uint32_t slot)
{
    if (slot < 4 && set.formats[slot] == RenderFormat::R10G10B10A2_UNORM)
        return rerevved::tests::parity::Layout::Rgb10a2;
    if (slot < 4 && set.formats[slot] == RenderFormat::R16G16_SNORM)
        return rerevved::tests::parity::Layout::Rg16;
    if (slot == 4)
        return rerevved::tests::parity::Layout::Depth24;
    if (slot == 5)
        return rerevved::tests::parity::Layout::Stencil8;
    return rerevved::tests::parity::Layout::Rgba8;
}

struct SlotRef
{
    std::uint32_t set  = 0;
    std::uint32_t slot = 0;
};

// One API's side of the parity comparison: its world, plans, recorder and the calls that run a frame and read back
// color targets.
struct ParitySide
{
    std::string                           name;
    std::unique_ptr<World>                world = std::make_unique<World>();
    std::vector<FramePlan>                plans;
    Counters                              counters;
    std::unique_ptr<ControlPlumeRecorder> recorder;
    // REREVVED_PARITY_LIVE: the production resources of the live recording.
    std::unique_ptr<NativePlumeFrameResources> live;
    std::unique_ptr<RenderCommandFence>        fence;
    std::unique_ptr<RenderCommandList>         readList;
    const TargetSet*                           presentable = nullptr;
    std::function<void(const std::string&)>    say;
    // Control only: this side leaves out the draw with this frame-order index of this frame.
    std::size_t skipFrame = ~std::size_t(0), skipDraw = ~std::size_t(0);

    struct ReadObjects
    {
        std::unique_ptr<RenderBuffer>      buffer;
        std::unique_ptr<RenderTexture>     single;
        std::uint32_t                      pitch = 0, rowBytes = 0, rows = 0;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    };

    std::map<std::pair<std::uint32_t, std::uint32_t>, ReadObjects> readObjects;

    // A list whose creation failed has null native handles; begin() on it would crash.
    bool ListValid(const RenderCommandList* list) const
    {
        if (!list)
            return false;
        if (world->vulkan)
            return rerevved::tests::vulkan_bench::NativeValid(list);
        const auto* native = static_cast<const D3D12CommandList*>(list);
        return native->isValid() && native->d3d && native->commandAllocator;
    }

    bool Submit(const RenderCommandList& list, std::string& status)
    {
        const auto* lists     = &list;
        const auto  submitted = world->queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get());
        if (submitted.status != RenderSubmitStatus::SUBMITTED)
        {
            status = std::format("{}: submit status {} native {}", name, int(submitted.status), submitted.nativeCode);
            say("FAILED: " + status + "; the GPU may hold queued work, so the process exits without destroying its objects\n");
            std::cout.flush();
            std::_Exit(3);
        }
        const auto waited = world->queue->waitForCommandFence(fence.get(), 120ULL * 1000000000ULL);
        if (waited.status != RenderWaitStatus::SIGNALED)
        {
            // Nothing the GPU may still read can be destroyed, and Plume offers no device-wide wait: leave without destructors.
            status = std::format("{}: wait status {} native {}", name, int(waited.status), waited.nativeCode);
            say("FAILED: " + status + "; the GPU work may still be pending, so the process exits without destroying its objects\n");
            std::cout.flush();
            std::_Exit(3);
        }
        return true;
    }

    // Copies every texture's content into it on the GPU through one staging buffer: rows padded to 256 bytes and
    // subresources placed at 512 bytes, which both D3D12 and Vulkan accept.
    bool UploadTextures(std::string& status, std::uint64_t& stagingBytes, std::size_t& copies)
    {
        struct Slice
        {
            Placeholder*                       holder;
            NativeDrawReplayTextureSubresource sub;
            std::uint64_t                      offset;
            std::uint32_t                      pitch;
        };

        std::vector<Slice> slices;
        std::uint64_t      total = 0;
        for (auto& holder : world->placeholders)
        {
            if (!holder->content)
                continue;
            for (const auto& sub : holder->content->Subresources())
            {
                const auto pitch = std::uint32_t(alignUp(sub.rowBytes, 256));
                slices.push_back({ holder.get(), sub, total, pitch });
                total += alignUp(std::uint64_t(pitch) * sub.rowCount, 512);
            }
        }
        stagingBytes = total;
        copies       = slices.size();
        auto staging = world->device->createBuffer(RenderBufferDesc::UploadBuffer(std::max<std::uint64_t>(total, 512)));
        if (!staging || (world->vulkan && !rerevved::tests::vulkan_bench::NativeValid(staging.get())))
        {
            status = std::format("{}: could not create the {} byte texture staging buffer", name, total);
            return false;
        }
        auto* bytes = static_cast<std::uint8_t*>(staging->map());
        if (!bytes)
        {
            status = name + ": could not map the texture staging buffer";
            return false;
        }
        std::memset(bytes, 0, std::size_t(std::max<std::uint64_t>(total, 512)));
        for (const auto& slice : slices)
        {
            const auto& payload = *slice.holder->content->Payload();
            for (std::uint32_t row = 0; row < slice.sub.rowCount; ++row)
                std::memcpy(bytes + slice.offset + std::uint64_t(row) * slice.pitch, payload.data() + slice.sub.sourceOffset + std::size_t(row) * slice.sub.rowBytes, slice.sub.rowBytes);
        }
        if (world->vulkan && !rerevved::tests::vulkan_bench::FlushMappedBuffer(*staging))
        {
            staging->unmap();
            status = name + ": could not flush the staging buffer";
            return false;
        }
        staging->unmap();
        auto list = world->queue->createCommandList();
        if (!ListValid(list.get()))
        {
            staging->unmap();
            status = name + ": the texture upload list could not be created";
            return false;
        }
        std::vector<RenderTextureBarrier> toCopy, toRead;
        for (const auto& holder : world->placeholders)
            if (holder->content)
            {
                toCopy.emplace_back(holder->texture.get(), RenderTextureLayout::COPY_DEST);
                toRead.emplace_back(holder->texture.get(), RenderTextureLayout::SHADER_READ);
            }
        list->begin();
        list->barriers(RenderBarrierStage::COPY, nullptr, 0, toCopy.data(), std::uint32_t(toCopy.size()));
        for (const auto& slice : slices)
        {
            const auto&         holder   = *slice.holder;
            const std::uint32_t block    = RenderFormatBlockWidth(holder.render);
            const std::uint32_t width    = std::max(1U, holder.width >> slice.sub.mipLevel);
            const std::uint32_t height   = std::max(1U, holder.height >> slice.sub.mipLevel);
            const std::uint32_t rowWidth = slice.pitch / RenderFormatSize(holder.render) * block;
            list->copyTextureRegion(RenderTextureCopyLocation::Subresource(holder.texture.get(), slice.sub.mipLevel, slice.sub.arraySlice), RenderTextureCopyLocation::PlacedFootprint(staging.get(), holder.render, width, height, 1, rowWidth, slice.offset));
        }
        list->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, toRead.data(), std::uint32_t(toRead.size()));
        list->end();
        if (world->vulkan && !rerevved::tests::vulkan_bench::NativeValid(list.get()))
        {
            status = name + ": the texture upload list is not valid";
            return false;
        }
        return Submit(*list, status);
    }

    // Reads back target slots, as tightly packed rows of 4 byte texels: color slots 0 to 3 (a multisampled one is resolved
    // to a single sample first; every target format of the capture is 4 bytes per texel), slot 4 the depth of a
    // single-sample depth target (24 bits in the low bytes of each word, the top byte cleared) and slot 5 its stencil
    // (one byte widened to a word). Plume has no D3D12 copy of a depth plane, so the D3D12 side issues it raw.
    bool Read(const std::vector<SlotRef>& slots, std::vector<std::vector<std::uint8_t>>& out, std::string& status)
    {
        if (!readList)
        {
            readList = world->queue->createCommandList();
            if (!ListValid(readList.get()))
            {
                status = name + ": could not create the readback list";
                return false;
            }
        }
        readList->begin();
        for (const auto& ref : slots)
        {
            const auto& set     = *world->targets[ref.set];
            auto&       objects = readObjects[{ ref.set, ref.slot }];
            const bool  depth   = ref.slot >= 4;
            if (!objects.buffer)
            {
                std::uint64_t bufferBytes = 0;
                if (depth)
                {
                    REQUIRE(set.depth);
                    REQUIRE(set.samples == 1);
                    const std::uint32_t elem = ref.slot == 4 ? 4 : 1;
                    objects.rowBytes         = set.width * elem;
                    objects.rows             = set.height;
                    objects.pitch            = std::uint32_t(alignUp(objects.rowBytes, 256));
                    bufferBytes              = std::uint64_t(objects.pitch) * set.height;
                    if (!world->vulkan)
                    {
                        auto*                     resource = static_cast<D3D12Texture*>(set.depth.get())->d3d;
                        const D3D12_RESOURCE_DESC desc     = resource->GetDesc();
                        UINT                      rows     = 0;
                        UINT64                    rowSize = 0, total = 0;
                        world->d3d->GetCopyableFootprints(&desc, UINT(ref.slot - 4), 1, 0, &objects.footprint, &rows, &rowSize, &total);
                        objects.pitch    = objects.footprint.Footprint.RowPitch;
                        objects.rowBytes = std::uint32_t(rowSize);
                        objects.rows     = rows;
                        bufferBytes      = total;
                    }
                }
                else
                {
                    REQUIRE(RenderFormatSize(set.formats[ref.slot]) == 4);
                    objects.rowBytes = set.width * 4;
                    objects.rows     = set.height;
                    objects.pitch    = std::uint32_t(alignUp(std::uint64_t(set.width) * 4, 256));
                    bufferBytes      = std::uint64_t(objects.pitch) * set.height;
                }
                objects.buffer = world->device->createBuffer(RenderBufferDesc::ReadbackBuffer(bufferBytes));
                if (!depth && set.samples > 1)
                    objects.single = world->device->createTexture(RenderTextureDesc::ColorTarget(set.width, set.height, set.formats[ref.slot]));
                if (!objects.buffer || (!depth && set.samples > 1 && !objects.single) || (world->vulkan && !(rerevved::tests::vulkan_bench::NativeValid(objects.buffer.get()) && (!objects.single || rerevved::tests::vulkan_bench::NativeValid(objects.single.get())))))
                {
                    status = name + ": could not create the readback objects";
                    return false;
                }
            }
            if (depth)
            {
                const RenderTextureBarrier barrier(set.depth.get(), RenderTextureLayout::COPY_SOURCE);
                readList->barriers(RenderBarrierStage::COPY, nullptr, 0, &barrier, 1);
                if (world->vulkan)
                    readList->copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(objects.buffer.get(), ref.slot == 4 ? RenderFormat::R32_UINT : RenderFormat::R8_UNORM, set.width, set.height, 1, ref.slot == 4 ? objects.pitch / 4 : objects.pitch), RenderTextureCopyLocation::Subresource(set.depth.get()), 0, 0, 0);
                else
                {
                    D3D12_TEXTURE_COPY_LOCATION destination{}, source{};
                    destination.pResource       = static_cast<D3D12Buffer*>(objects.buffer.get())->d3d;
                    destination.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    destination.PlacedFootprint = objects.footprint;
                    source.pResource            = static_cast<D3D12Texture*>(set.depth.get())->d3d;
                    source.Type                 = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    source.SubresourceIndex     = UINT(ref.slot - 4);
                    static_cast<D3D12CommandList*>(readList.get())->d3d->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
                }
            }
            else
            {
                const RenderTexture* source = set.color[ref.slot].get();
                if (set.samples > 1)
                {
                    const RenderTextureBarrier before[2] = { RenderTextureBarrier(set.color[ref.slot].get(), RenderTextureLayout::RESOLVE_SOURCE), RenderTextureBarrier(objects.single.get(), RenderTextureLayout::RESOLVE_DEST) };
                    readList->barriers(RenderBarrierStage::COPY, nullptr, 0, before, 2);
                    readList->resolveTexture(objects.single.get(), set.color[ref.slot].get());
                    source = objects.single.get();
                    const RenderTextureBarrier after(objects.single.get(), RenderTextureLayout::COPY_SOURCE);
                    readList->barriers(RenderBarrierStage::COPY, nullptr, 0, &after, 1);
                }
                else
                {
                    const RenderTextureBarrier after(set.color[ref.slot].get(), RenderTextureLayout::COPY_SOURCE);
                    readList->barriers(RenderBarrierStage::COPY, nullptr, 0, &after, 1);
                }
                readList->copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(objects.buffer.get(), set.formats[ref.slot], set.width, set.height, 1, objects.pitch / 4), RenderTextureCopyLocation::Subresource(source), 0, 0, 0);
            }
            if (world->vulkan && !rerevved::tests::vulkan_bench::RecordHostReadBarrier(*readList, *objects.buffer))
            {
                status = name + ": could not record the host read barrier";
                return false;
            }
        }
        readList->end();
        if (world->vulkan && !rerevved::tests::vulkan_bench::NativeValid(readList.get()))
        {
            status = name + ": the readback list is not valid";
            return false;
        }
        if (!Submit(*readList, status))
            return false;
        // The copies moved the targets out of the layouts the recorder believes they are in.
        recorder->ResetLayoutCache();
        out.assign(slots.size(), {});
        for (std::size_t index = 0; index < slots.size(); ++index)
        {
            const auto& set     = *world->targets[slots[index].set];
            auto&       objects = readObjects[{ slots[index].set, slots[index].slot }];
            const auto* data    = static_cast<const std::uint8_t*>(objects.buffer->map());
            if (!data)
            {
                status = name + ": could not map a readback buffer";
                return false;
            }
            if (world->vulkan && !rerevved::tests::vulkan_bench::InvalidateMappedBuffer(*objects.buffer))
            {
                objects.buffer->unmap();
                status = name + ": could not invalidate a readback buffer";
                return false;
            }
            auto& texels = out[index];
            texels.assign(std::size_t(set.width) * set.height * 4, 0);
            for (std::uint32_t row = 0; row < set.height; ++row)
            {
                const auto* line = data + std::size_t(row) * objects.pitch;
                auto*       to   = &texels[std::size_t(row) * set.width * 4];
                if (slots[index].slot == 5)
                    for (std::uint32_t column = 0; column < set.width; ++column)
                        to[column * 4] = line[column];
                else
                {
                    std::memcpy(to, line, std::size_t(set.width) * 4);
                    if (slots[index].slot == 4)
                        for (std::uint32_t column = 0; column < set.width; ++column)
                            to[column * 4 + 3] = 0;
                }
            }
            objects.buffer->unmap();
        }
        return true;
    }

    // Clears every attachment of every target set to one sentinel, so a replay starts from contents no earlier replay
    // wrote and a write it misses, or a resolve target it samples before writing, shows in its pixels.
    bool ResetTargets(std::string& status)
    {
        auto list = world->queue->createCommandList();
        if (!ListValid(list.get()))
        {
            status = name + ": could not create the reset list";
            return false;
        }
        list->begin();
        for (const auto& set : world->targets)
        {
            const bool                        seed = world->seed != kNone && set == world->targets[world->seed];
            std::vector<RenderTextureBarrier> barriers;
            for (std::uint32_t slot = 0; slot < set->colorCount; ++slot)
                barriers.emplace_back(set->color[slot].get(), RenderTextureLayout::COLOR_WRITE);
            if (set->depth)
                barriers.emplace_back(set->depth.get(), RenderTextureLayout::DEPTH_WRITE);
            list->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, barriers.data(), std::uint32_t(barriers.size()));
            list->setFramebuffer(set->depth ? set->framebufferDepth.get() : set->framebufferColor.get());
            for (std::uint32_t slot = 0; slot < set->colorCount; ++slot)
                list->clearColor(slot, seed ? RenderColor(0.625F, 0.875F, 0.375F, 0.75F) : RenderColor(0.25F, 0.5F, 0.75F, 0.125F));
            if (set->depth)
                list->clearDepthStencil(true, true, 0.5F, 0x5A);
        }
        list->end();
        if (world->vulkan && !rerevved::tests::vulkan_bench::NativeValid(list.get()))
        {
            status = name + ": the reset list is not valid";
            return false;
        }
        if (!Submit(*list, status))
            return false;
        recorder->ResetLayoutCache();
        return true;
    }

    // Records one frame (a prefix of it with a filter), submits it, waits, and reads the slots back.
    bool RunFrame(std::size_t frame, const FrameFilter* filter, const std::vector<SlotRef>& slots, std::vector<std::vector<std::uint8_t>>& out, std::string& status)
    {
        FrameFilter merged;
        if (filter)
            merged = *filter;
        if (frame == skipFrame)
            merged.skipDraw = skipDraw;
        recordFilteredFrame(*recorder, plans[frame], false, &merged);
        if (!Submit(*recorder->List(), status))
            return false;
        return Read(slots, out, status);
    }

    // The frame as the stream thread records it: the recorder filters every bind but the framebuffer and the tables
    // come from the production resources. Their batch is released once the frame has been waited for.
    bool RunFrameLive(std::size_t frame, const std::vector<SlotRef>& slots, std::vector<std::vector<std::uint8_t>>& out, std::string& status, bool control = false)
    {
        FrameFilter filter;
        filter.live    = true;
        filter.armDrop = control ? &recorder->armDrop : nullptr;
        recorder->SetStateFiltering(true);
        recorder->SetFramebufferDedupe(world->vulkan);
        recorder->UseProduction(live.get());
        const bool ok = RunFrame(frame, &filter, slots, out, status);
        recorder->UseProduction(nullptr);
        recorder->SetFramebufferDedupe(false);
        recorder->SetStateFiltering(false);
        return ok;
    }

    const TargetSet* FindPresentable(const std::vector<FrameShape>& shapes) const
    {
        const TargetSet* found = nullptr;
        for (std::size_t frame = 0; frame < plans.size(); ++frame)
            for (std::size_t index = 0; index < plans[frame].passes.size(); ++index)
            {
                const auto& pass   = plans[frame].passes[index];
                const auto& source = *world->targets[pass.target];
                if (!::presentable(shapes[frame].frame.passes[index].target))
                    continue;
                if (source.samples == 4 && source.width == 1280 && source.height == 720 && source.colorCount == 4 && source.formats[0] == RenderFormat::R8G8B8A8_UNORM)
                    found = &source;
            }
        return found;
    }

    std::uint32_t IndexOf(const TargetSet* set) const
    {
        for (std::uint32_t index = 0; index < world->targets.size(); ++index)
            if (world->targets[index].get() == set)
                return index;
        return kNone;
    }
};

std::string slotName(std::uint32_t slot)
{
    return slot < 4 ? std::format("color slot {}", slot) : slot == 4 ? std::string("depth (24 bits)")
                                                                     : std::string("stencil");
}

// What a draw asks for, as short tags a table can group by.
std::vector<std::string> drawTags(const NativeDrawReplayRecipe& recipe, const DrawPlan& draw)
{
    std::vector<std::string> tags;
    tags.push_back(std::format("cull={}", recipe.rasterizer.cull == 0 ? "none" : recipe.rasterizer.cull == 1 ? "front"
                                                                                                             : "back"));
    tags.push_back(std::format("frontCCW={}", recipe.rasterizer.frontCounterClockwise));
    tags.push_back(std::format("depthClip={}", recipe.rasterizer.depthClip));
    tags.push_back(recipe.depth.enabled ? std::format("depth=on func={} write={}", recipe.depth.compare, recipe.depth.writeEnabled) : std::string("depth=off"));
    tags.push_back(std::format("stencil={}", recipe.stencil.enabled));
    const auto  blends = NativeDrawReplayPsoBlends(recipe);
    const auto& blend  = blends.slots[0];
    tags.push_back(blend.enabled ? std::format("blend=on src={} dst={} op={} srcA={} dstA={} opA={}", int(blend.sourceColor), int(blend.destinationColor), int(blend.colorOp), int(blend.sourceAlpha), int(blend.destinationAlpha), int(blend.alphaOp)) : std::string("blend=off"));
    tags.push_back(std::format("writeMask={:x}", blend.writeMask));
    tags.push_back(std::format("alphaToCoverage={}", recipe.blend.alphaToCoverage));
    const auto mask = NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask);
    const auto full = recipe.sampleCount >= 32 ? 0xFFFFFFFFU : (1U << std::max<std::uint32_t>(recipe.sampleCount, 1)) - 1;
    tags.push_back(std::format("sampleMask={}", (mask & full) == full ? "full" : "partial"));
    tags.push_back(std::format("viewport.depth={:g}..{:g}", recipe.viewport.minDepth, recipe.viewport.maxDepth));
    tags.push_back(std::format("textures={}", draw.textureCount));
    bool cube = false, aniso = false, bias = false, border = false;
    for (std::uint32_t slot = 0; slot < draw.textureCount; ++slot)
    {
        const auto& texture = recipe.textures[slot];
        const auto& sampler = recipe.samplers.size() > slot ? recipe.samplers[slot] : recipe.sampler;
        cube                = cube || texture.dimension == NativeDrawReplayTextureDimension::TextureCube;
        aniso               = aniso || sampler.anisotropy > 1;
        bias                = bias || sampler.mipBias != 0.0F;
        border              = border || sampler.address[0] == 4 || sampler.address[1] == 4;
        tags.push_back(std::format("texfmt={}{}", int(texture.format), texture.frameTextureId ? " frame" : ""));
    }
    tags.push_back(std::format("cube={}", cube));
    tags.push_back(std::format("anisotropy={}", aniso));
    tags.push_back(std::format("mipBias={}", bias));
    tags.push_back(std::format("borderAddress={}", border));
    tags.push_back(std::format("depthOnly={}", recipe.depthOnly));
    tags.push_back(std::format("vs={:08x}", std::uint32_t(hashBytes(recipe.vertexShaderBytes()))));
    tags.push_back(recipe.depthOnly ? std::string("ps=none") : std::format("ps={:08x}", std::uint32_t(hashBytes(recipe.pixelShaderBytes()))));
    return tags;
}

} // namespace cmp
} // namespace

TEST_CASE("native_recording_parity", "[.][renderer-research][native-recording][timeout-3000]")
{
    // Records the capture's frames through Plume on D3D12 (DXIL) and on Vulkan (SPIR-V of the dual pack), with the same
    // content in every texture, submits each frame, reads back every color target the draws write and compares both APIs.
    // Differing images are a finding, not a failure: the case fails only on execution errors.
    using namespace cmp;
    namespace vkb = rerevved::tests::vulkan_bench;
    namespace par = rerevved::tests::parity;
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = environment("REREVVED_FRAME_CAPTURE"), pack = environment("REREVVED_BLACK_PACK"), spirvPackDirectory = environment("REREVVED_VULKAN_PACK"), out = environment("REREVVED_BLACK_OUT");
    if (capture.empty() || pack.empty() || spirvPackDirectory.empty() || out.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK (the DXIL pack the capture names), REREVVED_VULKAN_PACK (a dual pack folder with pack.toml) and REREVVED_BLACK_OUT (a new folder) to compare Vulkan with D3D12");
    if (!vkb::RuntimePresent())
        SKIP("The Vulkan loader (vulkan-1.dll) is not installed");
    std::filesystem::create_directories(out);
    std::ofstream log(std::filesystem::path(out) / "parity.txt");
    const auto    say = [&](const std::string& text)
    {
        std::cout << text;
        log << text;
        log.flush();
    };
    const bool seeded = environment("REREVVED_PARITY_TEXTURES") == "seeded";

    std::string                       header;
    std::shared_ptr<NativeCorpusPack> dxilPack;
    CollectStats                      collected;
    auto                              recipes = collectRecipes(capture, pack, header, &dxilPack, &collected);
    say(header + std::format(", collected {} recipes\n", recipes.size()));
    REQUIRE(collected.replayErrors == 0);
    REQUIRE(collected.mismatches == 0);
    REQUIRE(collected.draws == collected.built);
    NativeCorpusPack        spirvPack;
    NativeCorpusPackOptions spirvOptions;
    spirvOptions.format        = NativeShaderFormat::Spirv;
    spirvOptions.prepareVertex = &PrepareCorpusVertexStage;
    std::string packError;
    UNSCOPED_INFO("the SPIR-V pack loads: " + packError);
    REQUIRE(LoadNativeCorpusPack(spirvPackDirectory, spirvPack, packError, spirvOptions));
    say(std::format("SPIR-V pack digest {}, DXIL pack digest {}; texture content: {}\n", spirvPack.identity().packDigest, dxilPack->identity().packDigest, seeded ? "seeded for every texture (REREVVED_PARITY_TEXTURES=seeded)" : "the capture's own payloads, seeded only for frame textures"));

    std::uint64_t uploadBytes = 4096;
    std::uint32_t maxTextures = 0, maxAnisotropy = 1;
    for (const auto& entry : recipes)
    {
        const auto& draw  = entry.recipe;
        const auto  slots = std::uint32_t(std::popcount(draw.textureMask));
        maxTextures       = std::max(maxTextures, slots);
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            const auto& sampler = draw.samplers.size() > slot ? draw.samplers[slot] : draw.sampler;
            if (sampler.anisotropy > 1)
                maxAnisotropy = std::max<std::uint32_t>(maxAnisotropy, 1U << (sampler.anisotropy - 1));
        }
        uploadBytes += draw.vertexBytes().size() + draw.indexSpan().size() * 4 + draw.vertexConstants.size() + draw.pixelConstants.size() + draw.sharedConstants.size() + 2 * 16 + 3 * 512;
    }

    ParitySide d3d, vulkan;
    d3d.name    = "d3d12";
    vulkan.name = "vulkan";
    d3d.say = vulkan.say = say;
    {
        std::string error;
        UNSCOPED_INFO("the Plume D3D12 device starts: " + error);
        const bool started = d3d.world->Init(uploadBytes, error, true);
        if (!started && !d3d.world->iface)
            SKIP("No D3D12 device: " + error);
        REQUIRE(started);
    }
    vulkan.world->parity = true;

    {
        std::string error;
        UNSCOPED_INFO("the Plume Vulkan device starts: " + error);
        const bool started = vulkan.world->InitVulkan(uploadBytes, error);
        if (!started && vulkan.world->unavailable)
            SKIP("No Vulkan device: " + error);
        REQUIRE(started);
    }
    d3d.world->seededTextures = vulkan.world->seededTextures = seeded;
    const auto needs                                         = vkb::CheckDeviceNeeds(*vulkan.world->device, maxTextures, maxAnisotropy);
    if (!needs.missing.empty())
        SKIP("The Vulkan device lacks what the bench needs: " + needs.missing);
    say(std::format("D3D12 adapter: {}\n== Vulkan device ==\n{}", d3d.world->device->getDescription().name, vkb::DescribeDevice(*vulkan.world->device)));

    // The DXIL variants of the capture's stages and the SPIR-V variants of the same stage and key.
    {
        std::size_t variants = 0, mapped = 0, unresolved = 0;
        for (const auto& stage : dxilPack->stages())
        {
            const auto* other = spirvPack.FindStage(stage.id);
            for (const auto& variant : stage.variants)
            {
                if (!variant.dxil || variant.dxil->empty())
                    continue;
                ++variants;
                if (!other || other->wordDigest != stage.wordDigest)
                {
                    ++unresolved;
                    continue;
                }
                const auto match = std::ranges::find_if(other->variants, [&](const NativeCorpusVariant& candidate)
                                                        {
                                                            return candidate.centroidInputs == variant.centroidInputs && candidate.screenSpacePosition == variant.screenSpacePosition && candidate.userClipPlane == variant.userClipPlane && candidate.textureBindings == variant.textureBindings;
                                                        });
                if (match == other->variants.end() || !match->spirv || match->spirv->empty() || variant.dxilDigest.empty() || match->dxilDigest != variant.dxilDigest)
                {
                    ++unresolved;
                    continue;
                }
                vulkan.world->spirvOf[variant.dxil->data()] = match->spirv;
                ++mapped;
            }
        }
        say(std::format("DXIL variants {}, mapped to SPIR-V of the same stage, key and DXIL object digest {}, unresolved {}\n", variants, mapped, unresolved));
        for (const auto& entry : recipes)
        {
            const auto& recipe = entry.recipe;
            REQUIRE(vulkan.world->spirvOf.contains(recipe.vertexShaderBytes().data()));
            REQUIRE((recipe.depthOnly || vulkan.world->spirvOf.contains(recipe.pixelShaderBytes().data())));
        }
    }

    std::map<std::uint64_t, std::vector<NativeDrawReplayRecipe>> byFrame;
    for (auto& entry : recipes)
        byFrame[entry.frame].push_back(std::move(entry.recipe));
    recipes.clear();
    const BenchOptions      options;
    std::vector<FrameShape> shapes;
    for (auto& [number, draws] : byFrame)
        shapes.push_back(buildFrame(std::move(draws), options));

    // REREVVED_PARITY_LIVE=1: each API also records every frame as the live stream thread does, on Vulkan with
    // native_plume_framebuffer_dedupe and native_plume_view_cache, which must give the bytes of the bench's own
    // recording on the same API. Frame textures are then sampled from the targets their producer passes resolved into.
    const bool live = environment("REREVVED_PARITY_LIVE") == "1";
    // REREVVED_PARITY_LIVE_CONTROL=1: before each producer draw of a live Vulkan replay, ControlPlumeRecorder is armed
    // to drop that draw's framebuffer bind, so several binds can drop per replay; the live comparison must find them.
    const bool               liveControl = live && environment("REREVVED_PARITY_LIVE_CONTROL") == "1";
    std::vector<std::string> stderrLines;
    {
        vkb::StderrCapture capturePlume((std::filesystem::path(out) / "plume-stderr-build.txt").string());
        for (auto* side : { &d3d, &vulkan })
        {
            side->world->sampleResolves = live;
            std::uint32_t frameNumber   = 0;
            for (const auto& shape : shapes)
                side->plans.push_back(buildFramePlan(*side->world, shape, frameNumber++));
            for (auto& plan : side->plans)
                finishPlan(*side->world, plan);
        }
        stderrLines = capturePlume.Stop();
    }
    REQUIRE(stderrLines.empty());
    for (auto* side : { &d3d, &vulkan })
    {
        const auto& world = *side->world;
        say(std::format("{}: pipelines {} ({} failed), layouts {}, shaders {}, framebuffers {}, target sets {}\n", side->name, world.plumeCreated.pipelines, world.plumeCreated.pipelineFailures, world.plumeCreated.layouts, world.plumeCreated.shaders, world.plumeCreated.framebuffers, world.targets.size()));
        REQUIRE(world.plumeCreated.pipelineFailures == 0);
        REQUIRE(world.failures.empty());
    }
    {
        const auto& assets = vulkan.world->assets;
        std::string formats;
        for (const auto& [format, count] : assets.formats)
            formats += std::format(" format{}={}", format, count);
        say(std::format("\n== textures ==\nsampled textures {} ({} with the capture's payload, {} seeded frame textures, {} seeded otherwise), cubes {}, with mips {}, content {} bytes;{}\n", assets.textures, assets.real, assets.seededFrame, assets.seededOther, assets.cubes, assets.mipped, assets.contentBytes, formats));
        say(std::format("plus {} 4x4 textures of the other dimension and for the helper; dimensions present: 2D and cube (no 3D texture is sampled); formats are all unorm or float (no signed or sRGB sampled formats)\n", vulkan.world->placeholders.size() - assets.textures));
        REQUIRE(d3d.world->assets.textures == assets.textures);
        REQUIRE(d3d.world->assets.contentBytes == assets.contentBytes);
    }
    d3d.presentable    = d3d.FindPresentable(shapes);
    vulkan.presentable = vulkan.FindPresentable(shapes);
    REQUIRE(d3d.presentable);
    REQUIRE(vulkan.presentable);
    const auto presentIndex = d3d.IndexOf(d3d.presentable);
    REQUIRE(presentIndex == vulkan.IndexOf(vulkan.presentable));

    // The target sets the draws write, and which draws and resolves each takes.
    std::vector<SlotRef> slots;
    {
        std::map<std::uint32_t, std::size_t> drawsOf, passesOf;
        std::size_t                          passes = 0, resolves = 0, fromPresentable = 0, helperDraws = 0, producerResolves = 0;
        std::set<std::string>                kinds;
        for (const auto& plan : vulkan.plans)
            for (const auto& pass : plan.passes)
            {
                ++passes;
                if (!pass.draws.empty())
                {
                    drawsOf[pass.target] += pass.draws.size();
                    ++passesOf[pass.target];
                }
                for (const auto& resolve : pass.resolves)
                {
                    ++resolves;
                    fromPresentable += resolve.source == presentIndex;
                    producerResolves += pass.draws.empty();
                    helperDraws += resolve.helper.rawPipeline != kNone;
                    kinds.insert(std::format("{}x{} {}", vulkan.world->targets[resolve.destination]->width, vulkan.world->targets[resolve.destination]->height, resolve.depth ? "depth" : "color"));
                }
            }
        say("\n== target sets the draws write ==\n");
        for (const auto& [index, draws] : drawsOf)
        {
            const auto& set = *vulkan.world->targets[index];
            say(std::format("set {}: {}x{} {} samples, {} color slots, format {}{}, {} draws in {} passes over {} frames{}\n", index, set.width, set.height, set.samples, set.colorCount, int(set.formats[0]), set.depth ? " with depth" : "", draws, passesOf[index], vulkan.plans.size(), index == presentIndex ? " (presentable)" : ""));
            for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
                slots.push_back({ index, slot });
            // Draws that write only depth are visible only in the depth plane; a multisampled depth image cannot be copied.
            if (set.depth && set.samples == 1)
            {
                slots.push_back({ index, 4 });
                slots.push_back({ index, 5 });
            }
        }
        {
            struct Kinds
            {
                std::size_t draws = 0, depthOnly = 0, noColorWrite = 0, depthWrite = 0, stencil = 0;
            };

            std::map<std::uint32_t, Kinds> kindsOf;
            for (std::size_t frame = 0; frame < vulkan.plans.size(); ++frame)
                for (std::size_t pass = 0; pass < vulkan.plans[frame].passes.size(); ++pass)
                {
                    const auto& planned = vulkan.plans[frame].passes[pass];
                    for (std::size_t draw = 0; draw < planned.draws.size(); ++draw)
                    {
                        const auto& recipe = shapes[frame].frame.passes[pass].admittedDraws[draw]->Recipe();
                        auto&       kinds  = kindsOf[planned.target];
                        ++kinds.draws;
                        kinds.depthOnly += recipe.depthOnly;
                        kinds.noColorWrite += NativeDrawReplayPsoBlends(recipe).slots[0].writeMask == 0;
                        kinds.depthWrite += recipe.depth.enabled && recipe.depth.writeEnabled;
                        kinds.stencil += recipe.stencil.enabled;
                    }
                }
            // Geometry of the draws of each set: how many have an empty scissor, a viewport that misses the target, or no indices.
            for (const auto& [index, kinds] : kindsOf)
            {
                const auto&           set          = *vulkan.world->targets[index];
                std::size_t           emptyScissor = 0, emptyViewport = 0, noIndices = 0, outside = 0, total = 0;
                std::set<std::string> viewports;
                for (std::size_t frame = 0; frame < vulkan.plans.size(); ++frame)
                    for (const auto& planned : vulkan.plans[frame].passes)
                        if (planned.target == index)
                            for (const auto& draw : planned.draws)
                            {
                                ++total;
                                emptyScissor += draw.scissor.right <= draw.scissor.left || draw.scissor.bottom <= draw.scissor.top;
                                emptyViewport += draw.viewport.Width <= 0 || draw.viewport.Height <= 0;
                                noIndices += draw.indexCount == 0;
                                outside += draw.scissor.left >= LONG(set.width) || draw.scissor.top >= LONG(set.height) || draw.viewport.TopLeftX >= float(set.width) || draw.viewport.TopLeftY >= float(set.height) || draw.viewport.TopLeftX + draw.viewport.Width <= 0 || draw.viewport.TopLeftY + draw.viewport.Height <= 0;
                                if (viewports.size() < 6)
                                    viewports.insert(std::format("[{:g},{:g} {:g}x{:g} z {:g}..{:g} scissor {},{},{},{}]", draw.viewport.TopLeftX, draw.viewport.TopLeftY, draw.viewport.Width, draw.viewport.Height, draw.viewport.MinDepth, draw.viewport.MaxDepth, draw.scissor.left, draw.scissor.top, draw.scissor.right, draw.scissor.bottom));
                            }
                std::string sample;
                for (const auto& text : viewports)
                    sample += text + " ";
                say(std::format("set {} geometry: {} draws, {} with an empty scissor, {} with an empty viewport, {} with no indices, {} with a scissor or viewport outside the {}x{} target; first viewports {}\n", index, total, emptyScissor, emptyViewport, noIndices, outside, set.width, set.height, sample));
            }
            for (const auto& [index, kinds] : kindsOf)
            {
                std::size_t shown = 0;
                for (const auto& planned : vulkan.plans[0].passes)
                    if (planned.target == index)
                        for (std::size_t draw = 0; draw < planned.draws.size() && shown < 4; draw += std::max<std::size_t>(planned.draws.size() / 4, 1), ++shown)
                        {
                            std::string joined;
                            const auto& recipe = shapes[0].frame.passes[&planned - vulkan.plans[0].passes.data()].admittedDraws[draw]->Recipe();
                            for (const auto& tag : drawTags(recipe, planned.draws[draw]))
                                joined += tag + "; ";
                            {
                                const auto words = [](std::span<const std::uint8_t> bytes)
                                {
                                    std::size_t n = 0;
                                    for (std::size_t i = 0; i + 4 <= bytes.size(); i += 4)
                                    {
                                        std::uint32_t w;
                                        std::memcpy(&w, &bytes[i], 4);
                                        n += w != 0;
                                    }
                                    return n;
                                };
                                const auto vb = recipe.vertexBytes();
                                float      f[4]{};
                                std::memcpy(f, vb.data(), std::min<std::size_t>(16, vb.size()));
                                std::uint32_t maxIndex = 0;
                                for (const auto i : recipe.indexSpan())
                                    maxIndex = std::max(maxIndex, std::uint32_t(i));
                                float c[4]{};
                                std::memcpy(c, recipe.vertexConstants.data(), std::min<std::size_t>(16, recipe.vertexConstants.size()));
                                // Which fraction of the first attribute's positions lands inside the clip volume if constants 0..3 are matrix rows or columns.
                                std::array<float, 16> m{};
                                std::memcpy(m.data(), recipe.vertexConstants.data(), std::min<std::size_t>(64, recipe.vertexConstants.size()));
                                std::size_t insideRows = 0, insideColumns = 0, verts = recipe.vertexStrideBytes >= 16 ? vb.size() / recipe.vertexStrideBytes : 0;
                                for (std::size_t v = 0; v < verts; ++v)
                                {
                                    float q[4]{};
                                    std::memcpy(q, &vb[v * recipe.vertexStrideBytes], 16);
                                    q[3] = 1.0F;
                                    for (int layout = 0; layout < 2; ++layout)
                                    {
                                        float out[4]{};
                                        for (int i = 0; i < 4; ++i)
                                            for (int j = 0; j < 4; ++j)
                                                out[i] += q[j] * (layout ? m[j * 4 + i] : m[i * 4 + j]);
                                        const bool in = out[3] > 0 && std::abs(out[0]) <= out[3] && std::abs(out[1]) <= out[3] && out[2] >= 0 && out[2] <= out[3];
                                        (layout ? insideColumns : insideRows) += in;
                                    }
                                }
                                say(std::format("DIAG clip set {} draw {}: positions inside the clip volume as rows {} / columns {} of {}\n", index, draw, insideRows, insideColumns, verts));
                                say(std::format("DIAG set {} draw {}: vc nonzero words {}/{}, pc {}, shared {}, vertex nonzero words {}/{}, first vertex {:g} {:g} {:g} {:g}, max index {} (vertices {}), vc[0] {:g} {:g} {:g} {:g}, viewport {:g},{:g} {:g}x{:g}, scissor {},{},{},{}\n", index, draw, words(recipe.vertexConstants), recipe.vertexConstants.size() / 4, words(recipe.pixelConstants), words(recipe.sharedConstants), words(vb), vb.size() / 4, f[0], f[1], f[2], f[3], maxIndex, recipe.vertexStrideBytes ? vb.size() / recipe.vertexStrideBytes : 0, c[0], c[1], c[2], c[3], planned.draws[draw].viewport.TopLeftX, planned.draws[draw].viewport.TopLeftY, planned.draws[draw].viewport.Width, planned.draws[draw].viewport.Height, planned.draws[draw].scissor.left, planned.draws[draw].scissor.top, planned.draws[draw].scissor.right, planned.draws[draw].scissor.bottom));
                            }
                            say(std::format("set {} sample draw {}: {} indices, stride {}, vertex bytes {}, vertex constants {} bytes, pixel constants {} bytes; {}\n", index, draw, planned.draws[draw].indexCount, planned.draws[draw].vertexStride, planned.draws[draw].vertex.size, recipe.vertexConstants.size(), recipe.pixelConstants.size(), joined));
                        }
            }
            // The depth state each set's draws were captured with, and what the capture carries as initial contents.
            {
                std::map<std::uint32_t, std::map<std::string, std::size_t>> states;
                for (std::size_t frame = 0; frame < vulkan.plans.size(); ++frame)
                    for (std::size_t pass = 0; pass < vulkan.plans[frame].passes.size(); ++pass)
                    {
                        const auto& planned = vulkan.plans[frame].passes[pass];
                        for (std::size_t draw = 0; draw < planned.draws.size(); ++draw)
                        {
                            const auto& recipe = shapes[frame].frame.passes[pass].admittedDraws[draw]->Recipe();
                            ++states[planned.target][std::format("depth enabled {} write {} compare {} initialClear {:g} initialSamples {} bytes, initialSample0 {} bytes, clearColor {},{},{},{}, sample mask {}", recipe.depth.enabled, recipe.depth.writeEnabled, recipe.depth.compare, recipe.depth.initialClear, recipe.depth.initialSamples.size(), recipe.initialSample0.size(), recipe.clearColor[0], recipe.clearColor[1], recipe.clearColor[2], recipe.clearColor[3], (NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask) & ((1U << std::max<std::uint32_t>(recipe.sampleCount, 1)) - 1)) == ((1U << std::max<std::uint32_t>(recipe.sampleCount, 1)) - 1) ? "full" : "PARTIAL (uncovered: Plume sets 0xFFFFFFFF)")];
                        }
                    }
                for (const auto& [index, kinds] : states)
                    for (const auto& [text, count] : kinds)
                        say(std::format("DIAG state set {}: {} draws with {}\n", index, count, text));
            }
            for (const auto& [index, kinds] : kindsOf)
                say(std::format("set {} draws: {} total, {} depth-only (no pixel shader), {} with color slot 0 write mask 0, {} writing depth, {} with stencil\n", index, kinds.draws, kinds.depthOnly, kinds.noColorWrite, kinds.depthWrite, kinds.stencil));
        }
        say("passes with draws, as frame:pass(target, first frame-order draw index, draws):");
        for (std::size_t frame = 0; frame < vulkan.plans.size(); ++frame)
        {
            std::size_t first = 0;
            for (std::size_t pass = 0; pass < vulkan.plans[frame].passes.size(); ++pass)
            {
                const auto& planned = vulkan.plans[frame].passes[pass];
                if (!planned.draws.empty())
                    say(std::format(" {}:{}({},{},{})", frame, pass, planned.target, first, planned.draws.size()));
                first += planned.draws.size();
            }
        }
        say(std::format("\n\n== resolves ==\n{} passes and {} resolves in {} frames; {} resolves read the presentable target and {} belong to a producer pass with no draws; each is replaced by one helper draw of the first one-texture pipeline into a one-target RGBA8 destination ({} helper draws, zero constants, one placeholder texture; {} destination kinds)\n", passes, resolves, vulkan.plans.size(), fromPresentable, producerResolves, helperDraws, kinds.size()));
        say(std::format("the real route resolves with the HLSL of native_renderer_d3d12.cpp (kFrameResolveShaderSource and the guest-word and depth variants), compiled at run time with D3DCompile; the pack holds no resolve shader and no SPIR-V of it, so the stand-in is identical on both APIs{}\n", live ? "; with REREVVED_PARITY_LIVE a frame texture a later draw samples is the 2D target its producer's stand-in wrote" : " and no frame texture a later draw samples holds a resolve result (frame textures get seeded content)"));
    }
    REQUIRE(std::ranges::any_of(slots, [&](const SlotRef& ref)
                                {
                                    return ref.set == presentIndex && ref.slot == 0;
                                }));

    // Recorders and fences.
    for (auto* side : { &d3d, &vulkan })
    {
        side->recorder = std::make_unique<ControlPlumeRecorder>(*side->world, side->counters);
        side->fence    = side->world->device->createCommandFence();
        REQUIRE(static_cast<CompletingPlumeRecorder*>(side->recorder.get())->ok());
        REQUIRE(side->fence);
        REQUIRE((!side->world->vulkan || vkb::NativeValid(side->fence.get())));
        REQUIRE((!side->world->vulkan || vkb::FlushMappedBuffer(*side->world->upload)));
    }
    if (live)
        for (auto* side : { &d3d, &vulkan })
        {
            side->live = makeProduction(*side->world, side->world->vulkan);
            say(std::format("{}: live replays sample {} frame texture slots from the targets their producer passes resolved into; {} producer passes draw over their target from the seed and {} resolves copy texel (0, 0) of their single-sample source over the destination\n", side->name, side->world->resolvedSamples, side->world->producerDraws, side->world->resolveCopies));
        }
    if (liveControl)
        say("CONTROL: the live Vulkan replays drop each producer draw's framebuffer bind after a barrier that the target still bound could take, as a dedupe that skipped a needed bind would; the live comparison must find it\n");
    if (const auto text = environment("REREVVED_PARITY_SKIP"); !text.empty())
    {
        // Control: the Vulkan side leaves out one draw ("frame:frame-order index"), which the comparison must find.
        const auto colon = text.find(':');
        vulkan.skipFrame = std::stoul(text.substr(0, colon));
        vulkan.skipDraw  = std::stoul(text.substr(colon + 1));
        REQUIRE(vulkan.skipFrame < vulkan.plans.size());
        std::size_t inFrame = 0;
        for (const auto& pass : vulkan.plans[vulkan.skipFrame].passes)
            inFrame += pass.draws.size();
        INFO("the control's draw index is outside the frame's " << inFrame << " draws");
        REQUIRE(vulkan.skipDraw < inFrame);
        say(std::format("CONTROL: the Vulkan side skips draw {} of frame {} (the frame has {} draws)\n", vulkan.skipDraw, vulkan.skipFrame, inFrame));
    }
    {
        vkb::StderrCapture captureUpload((std::filesystem::path(out) / "plume-stderr-upload.txt").string());
        for (auto* side : { &d3d, &vulkan })
        {
            std::string   status;
            std::uint64_t stagingBytes = 0;
            std::size_t   copies       = 0;
            const auto    start        = std::chrono::steady_clock::now();
            const bool    uploaded     = side->UploadTextures(status, stagingBytes, copies);
            INFO(status);
            REQUIRE(uploaded);
            say(std::format("{}: uploaded {} subresource copies through {} staging bytes in {:.0f} ms\n", side->name, copies, stagingBytes, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()));
        }
        stderrLines = captureUpload.Stop();
        INFO("the first stderr line of the uploads: " << (stderrLines.empty() ? std::string("none") : stderrLines.front()));
        REQUIRE(stderrLines.empty());
    }

    // The comparison: each capture frame recorded and submitted on both APIs, then every written target read back. The
    // frames run twice to show that each API repeats itself.
    const std::size_t frames = d3d.plans.size();
    // A set holds defined contents only from the first frame with a draw into it.
    std::map<std::uint32_t, std::size_t> firstUse;
    for (std::size_t frame = frames; frame-- > 0;)
        for (const auto& pass : d3d.plans[frame].passes)
            if (!pass.draws.empty())
                firstUse[pass.target] = frame;
    const auto slotsFor = [&](std::size_t frame)
    {
        std::vector<SlotRef> chosen;
        for (const auto& ref : slots)
            if (firstUse[ref.set] <= frame)
                chosen.push_back(ref);
        return chosen;
    };
    std::size_t                                                                    comparedSlotFrames = 0;
    std::vector<std::vector<std::uint8_t>>                                         presentable12(frames), presentableVk(frames);
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<par::ImageDiff>> diffs;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::uint64_t>>  digests12, digestsVk;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t>               touched;
    // Depth planes: the largest difference in 24-bit units and the texels that differ by more than 256 units (about 1.5e-5).
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<std::uint32_t, std::uint64_t>> depthDelta;
    // The smallest and largest depth word and the number of texels below the first one, over the frames of the D3D12 side.
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::array<std::uint32_t, 3>> depthRange;
    const std::uint32_t                                                             width = d3d.presentable->width, height = d3d.presentable->height;
    const auto                                                                      hashOf = [](const std::vector<std::uint8_t>& bytes)
    {
        return fnv(bytes);
    };
    for (const auto& ref : slots)
    {
        diffs[{ ref.set, ref.slot }].assign(frames, par::ImageDiff{});
        digests12[{ ref.set, ref.slot }].assign(frames, 0);
        digestsVk[{ ref.set, ref.slot }].assign(frames, 0);
    }
    std::size_t       nondeterministic12 = 0, nondeterministicVk = 0;
    std::size_t       liveCompared = 0, liveDiffer12 = 0, liveDifferVk = 0;
    std::uint64_t     baselineDigest = 0;
    const std::size_t controlFrame   = vulkan.skipFrame;
    std::uint64_t     controlPixels  = 0;
    {
        vkb::StderrCapture captureRun((std::filesystem::path(out) / "plume-stderr-run.txt").string());
        for (int pass = 0; pass < 2; ++pass)
            for (std::size_t frame = 0; frame < frames; ++frame)
            {
                std::string                            status;
                std::vector<std::vector<std::uint8_t>> a, b;
                const auto                             fs = slotsFor(frame);
                comparedSlotFrames += pass == 0 ? fs.size() : 0;
                // With the live replays every replay starts from the sentinel, not from what the previous one left.
                if (live)
                    REQUIRE((d3d.ResetTargets(status) && vulkan.ResetTargets(status)));
                const bool okD3d = d3d.RunFrame(frame, nullptr, fs, a, status);
                INFO(status);
                REQUIRE(okD3d);
                const bool okVk = vulkan.RunFrame(frame, nullptr, fs, b, status);
                INFO(status);
                REQUIRE(okVk);
                if (live)
                {
                    std::vector<std::vector<std::uint8_t>> liveD3d, liveVk;
                    const bool                             okLive = d3d.ResetTargets(status) && d3d.RunFrameLive(frame, fs, liveD3d, status) && vulkan.ResetTargets(status) && vulkan.RunFrameLive(frame, fs, liveVk, status, liveControl);
                    INFO(status);
                    REQUIRE(okLive);
                    for (std::size_t index = 0; index < fs.size(); ++index)
                    {
                        ++liveCompared;
                        liveDiffer12 += liveD3d[index] != a[index];
                        liveDifferVk += liveVk[index] != b[index];
                    }
                }
                if (frame == controlFrame)
                {
                    // The control's baseline: the same Vulkan frame without the skip, in this process, run in both passes.
                    std::vector<std::vector<std::uint8_t>> baseline;
                    vulkan.skipFrame  = ~std::size_t(0);
                    const bool okBase = vulkan.RunFrame(frame, nullptr, fs, baseline, status);
                    vulkan.skipFrame  = controlFrame;
                    INFO(status);
                    REQUIRE(okBase);
                    for (std::size_t index = 0; index < fs.size(); ++index)
                        if (fs[index].set == presentIndex && fs[index].slot == 0)
                        {
                            const auto& set = *d3d.world->targets[fs[index].set];
                            if (pass == 0)
                            {
                                baselineDigest = hashOf(baseline[index]);
                                controlPixels  = par::Compare(baseline[index], b[index], set.width, set.height).pixels - par::Compare(baseline[index], b[index], set.width, set.height).equal;
                            }
                            else
                                nondeterministicVk += baselineDigest != hashOf(baseline[index]);
                        }
                }
                for (std::size_t index = 0; index < fs.size(); ++index)
                {
                    const auto  key = std::pair{ fs[index].set, fs[index].slot };
                    const auto& set = *d3d.world->targets[fs[index].set];
                    if (pass == 0)
                    {
                        diffs[key][frame]     = par::Compare(a[index], b[index], set.width, set.height, LayoutOf(set, fs[index].slot));
                        digests12[key][frame] = hashOf(a[index]);
                        digestsVk[key][frame] = hashOf(b[index]);
                        for (std::size_t texel = 1; texel < a[index].size() / 4; ++texel)
                            touched[key] += std::memcmp(&a[index][texel * 4], a[index].data(), 4) != 0;
                        if (fs[index].slot == 4)
                            for (std::size_t texel = 0; texel < a[index].size() / 4; ++texel)
                            {
                                std::uint32_t x = 0, y = 0;
                                std::memcpy(&x, &a[index][texel * 4], 4);
                                std::memcpy(&y, &b[index][texel * 4], 4);
                                const auto delta = x > y ? x - y : y - x;
                                auto&      range = depthRange[key];
                                if (frame == firstUse[fs[index].set] && texel == 0)
                                    range = { x, x, x };
                                range[0]              = std::min(range[0], x);
                                range[1]              = std::max(range[1], x);
                                depthDelta[key].first = std::max(depthDelta[key].first, delta);
                                depthDelta[key].second += delta > 256;
                            }
                        if (fs[index].set == presentIndex && fs[index].slot == 0)
                        {
                            presentable12[frame] = a[index];
                            presentableVk[frame] = b[index];
                        }
                    }
                    else
                    {
                        nondeterministic12 += digests12[key][frame] != hashOf(a[index]);
                        nondeterministicVk += digestsVk[key][frame] != hashOf(b[index]);
                    }
                }
            }
        stderrLines = captureRun.Stop();
        INFO("the first stderr line of the run: " << (stderrLines.empty() ? std::string("none") : stderrLines.front()));
        REQUIRE(stderrLines.empty());
    }
    say(std::format("\nrepeat: {} of the {} slot-frames gave different bytes on a second run on d3d12, {} on vulkan{}\n", nondeterministic12, comparedSlotFrames, nondeterministicVk, nondeterministic12 + nondeterministicVk ? "; PARITY NONDETERMINISTIC" : ""));
    if (live)
    {
        say(std::format("live recording against the bench's own, same API, each from the sentinel: {} slot-frames compared per API, differing d3d12 {}, vulkan {}\n", liveCompared, liveDiffer12, liveDifferVk));
        CHECK(liveDiffer12 == 0);
        if (liveControl)
        {
            say(std::format("CONTROL result: {}; {} producer binds dropped\n", liveDifferVk ? "valid" : "INVALID (the dropped binds changed nothing)", vulkan.recorder->droppedBinds));
            REQUIRE(vulkan.recorder->droppedBinds > 0);
            REQUIRE(liveDifferVk > 0);
        }
        else
            CHECK(liveDifferVk == 0);
    }
    if (controlFrame != ~std::size_t(0))
    {
        const bool invalid = nondeterministicVk != 0;
        say(std::format("CONTROL result: {}; skipping draw {} of frame {} changed {} presentable color pixels on Vulkan against the Vulkan baseline of this process\n", invalid ? "INVALID (the Vulkan replay is nondeterministic)" : controlPixels ? "valid"
                                                                                                                                                                                                                                                    : "INVALID (the skip changed nothing)",
                        vulkan.skipDraw,
                        controlFrame,
                        controlPixels));
        REQUIRE(!invalid);
        REQUIRE(controlPixels > 0);
    }

    par::ImageDiff total;
    std::uint32_t  left = width, top = height, right = 0, bottom = 0;
    say("\n== PARITY, presentable target (D3D12 vs Vulkan, 4x resolved to 1 sample, color slot 0) ==\n");
    const auto accumulate = [](par::ImageDiff& into, const par::ImageDiff& diff)
    {
        into.channels = diff.channels;
        into.pixels += diff.pixels;
        into.equal += diff.equal;
        into.over1 += diff.over1;
        into.over8 += diff.over8;
        for (int channel = 0; channel < 4; ++channel)
        {
            into.maxDiff[channel] = std::max(into.maxDiff[channel], diff.maxDiff[channel]);
            into.sumDiff[channel] += diff.sumDiff[channel];
        }
    };
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const auto& diff = diffs[{ presentIndex, 0 }][frame];
        accumulate(total, diff);
        if (diff.right > diff.left)
        {
            left   = std::min(left, diff.left);
            top    = std::min(top, diff.top);
            right  = std::max(right, diff.right);
            bottom = std::max(bottom, diff.bottom);
        }
        say(std::format("PARITY frame {}: {}x{}, equal {} of {} ({:.4f}%), differ by more than 1: {}, by more than 8: {}, max abs diff R{} G{} B{} A{}, mean abs diff {:.4f} ({}), bounding box of differing pixels [{},{}]-[{},{}); digests d3d12 {:016x} vulkan {:016x}\n", frame, width, height, diff.equal, diff.pixels, diff.pixels ? 100.0 * double(diff.equal) / double(diff.pixels) : 0.0, diff.over1, diff.over8, diff.maxDiff[0], diff.maxDiff[1], diff.maxDiff[2], diff.maxDiff[3], diff.MeanDiff(), diff.PerChannel(), diff.left, diff.top, diff.right, diff.bottom, digests12[{ presentIndex, 0 }][frame], digestsVk[{ presentIndex, 0 }][frame]));
        REQUIRE(par::WriteBmp(std::filesystem::path(out) / std::format("frame{}-d3d12.bmp", frame), width, height, presentable12[frame]));
        REQUIRE(par::WriteBmp(std::filesystem::path(out) / std::format("frame{}-vulkan.bmp", frame), width, height, presentableVk[frame]));
        REQUIRE(par::WriteBmp(std::filesystem::path(out) / std::format("frame{}-difference.bmp", frame), width, height, par::DifferenceImage(presentable12[frame], presentableVk[frame])));
    }
    say(std::format("PARITY total: {} frames, {} pixels, equal {} ({:.4f}%), differ by more than 1: {} ({:.4f}%), by more than 8: {} ({:.4f}%), max abs diff R{} G{} B{} A{}, mean abs diff {:.4f} ({}), bounding box [{},{}]-[{},{})\n", frames, total.pixels, total.equal, total.pixels ? 100.0 * double(total.equal) / double(total.pixels) : 0.0, total.over1, total.pixels ? 100.0 * double(total.over1) / double(total.pixels) : 0.0, total.over8, total.pixels ? 100.0 * double(total.over8) / double(total.pixels) : 0.0, total.maxDiff[0], total.maxDiff[1], total.maxDiff[2], total.maxDiff[3], total.MeanDiff(), total.PerChannel(), right > left ? left : 0, right > left ? top : 0, right, bottom));
    {
        std::set<std::uint64_t> distinct12, distinctVk;
        std::size_t             blank12 = 0, blankVk = 0;
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            distinct12.insert(digests12[{ presentIndex, 0 }][frame]);
            distinctVk.insert(digestsVk[{ presentIndex, 0 }][frame]);
            blank12 += std::ranges::all_of(presentable12[frame], [](std::uint8_t byte)
                                           {
                                               return byte == 0;
                                           });
            blankVk += std::ranges::all_of(presentableVk[frame], [](std::uint8_t byte)
                                           {
                                               return byte == 0;
                                           });
        }
        say(std::format("presentable images: blank frames d3d12 {}, vulkan {}; distinct digests across the {} frames d3d12 {}, vulkan {}\n", blank12, blankVk, frames, distinct12.size(), distinctVk.size()));
    }
    // Every target the draws write, over all frames. Slots no draw writes are only cleared and compare equal trivially.
    par::ImageDiff everything;
    say("\n== PARITY, every slot of the target sets that have captured draws, summed over the frames each is in use ==\n");
    for (const auto& ref : slots)
    {
        const auto&    set = *d3d.world->targets[ref.set];
        par::ImageDiff sum;
        std::size_t    framesDiffering = 0;
        for (const auto& diff : diffs[{ ref.set, ref.slot }])
        {
            accumulate(sum, diff);
            framesDiffering += diff.equal != diff.pixels;
        }
        accumulate(everything, sum);
        say(std::format("PARITY set {} {} ({}x{}, {} samples, format {}): {} texels, equal {} ({:.4f}%), differ by more than 1: {}, by more than 8: {}, max channel diff {} ({}), frames that differ {} of {}; texels that differ from the first texel (drawn or not cleared away), summed over frames: {}{}\n", ref.set, slotName(ref.slot), set.width, set.height, set.samples, ref.slot < 4 ? int(set.formats[ref.slot]) : -1, sum.pixels, sum.equal, sum.pixels ? 100.0 * double(sum.equal) / double(sum.pixels) : 0.0, sum.over1, sum.over8, sum.MaxOverall(), sum.PerChannel(), framesDiffering, frames, touched[{ ref.set, ref.slot }], ref.slot == 4 ? std::format("; largest depth difference {} of 16777215 units, texels differing by more than 256 units {}; depth words over the frames: first texel {:#x}, minimum {:#x}, maximum {:#x}", depthDelta[{ ref.set, ref.slot }].first, depthDelta[{ ref.set, ref.slot }].second, depthRange[{ ref.set, ref.slot }][2], depthRange[{ ref.set, ref.slot }][0], depthRange[{ ref.set, ref.slot }][1]) : std::string()));
    }
    {
        std::set<std::uint32_t> compared;
        for (const auto& ref : slots)
            compared.insert(ref.set);
        std::size_t producers = 0, destinations = 0, others = 0;
        for (const auto& [key, index] : d3d.world->targetIndex)
        {
            if (compared.contains(index))
                continue;
            if (key.find("#producer") != std::string::npos)
                ++producers;
            else if (d3d.world->targets[index]->colorCount == 1)
                ++destinations;
            else
                ++others;
        }
        say(std::format("PARITY coverage: {} of {} allocated sets compared (the sets with captured draws); not compared: {} synthetic producer sets, {} helper-destination sets (resolve stand-ins), {} others\n", compared.size(), d3d.world->targets.size(), producers, destinations, others));
    }
    say(std::format("PARITY compared targets: {} texels, equal {} ({:.4f}%), differ by more than 1: {}, by more than 8: {}, max channel diff {}\n", everything.pixels, everything.equal, everything.pixels ? 100.0 * double(everything.equal) / double(everything.pixels) : 0.0, everything.over1, everything.over8, everything.MaxOverall()));

    // Which draws introduce the differences. For each target slot and frame that differs, every draw into the target set
    // is replayed as a prefix of its frame on both APIs; the draw after which a texel first differs is its culprit.
    const bool explain = environment("REREVVED_PARITY_EXPLAIN") == "1" || !environment("REREVVED_PARITY_COVERAGE").empty();
    if (explain)
    {
        struct Blame
        {
            std::size_t   frame = 0, pass = 0, draw = 0, global = 0;
            std::uint32_t set = 0, slot = 0;
            std::uint64_t coverD3d = 0, coverVk = 0, onlyD3d = 0, onlyVk = 0, introduced = 0, fixed = 0;
        };

        std::vector<Blame>       blames;
        std::vector<std::string> tagsOf;
        std::size_t              maxDraws = 100000;
        if (const auto text = environment("REREVVED_PARITY_MAXDRAWS"); !text.empty())
            maxDraws = std::stoul(text);
        const auto         explainStart = std::chrono::steady_clock::now();
        vkb::StderrCapture captureExplain((std::filesystem::path(out) / "plume-stderr-explain.txt").string());
        std::size_t        explained = 0;
        // REREVVED_PARITY_COVERAGE=<frames> replays the first frames' draws even where the images agree, to count the texels each draw changes.
        std::size_t explainFrames = frames;
        bool        coverage      = false;
        if (const auto text = environment("REREVVED_PARITY_COVERAGE"); !text.empty())
        {
            coverage      = true;
            explainFrames = std::min<std::size_t>(std::stoul(text), frames);
        }
        for (const auto& ref : slots)
            for (std::size_t frame = 0; frame < explainFrames; ++frame)
            {
                const auto& diff = diffs[{ ref.set, ref.slot }][frame];
                if (frame < firstUse[ref.set] || (diff.equal == diff.pixels && !coverage))
                    continue;
                // The threshold of "newly differing" (in bytes of a texel; a depth word differs in its low bytes first): more than 8 where some texel differs that much, else more than 1, else any.
                const std::uint32_t threshold = diff.over8 ? 8 : diff.over1 ? 1
                                                                            : 0;

                struct Entry
                {
                    std::size_t pass, draw, global;
                };

                std::vector<Entry> entries;
                std::size_t        global = 0;
                for (std::size_t pass = 0; pass < vulkan.plans[frame].passes.size(); ++pass)
                {
                    const auto& planned = vulkan.plans[frame].passes[pass];
                    for (std::size_t draw = 0; draw < planned.draws.size(); ++draw, ++global)
                        if (planned.target == ref.set)
                            entries.push_back({ pass, draw, global });
                }
                if (entries.size() > maxDraws)
                    entries.resize(maxDraws);
                const auto&                            set = *d3d.world->targets[ref.set];
                std::vector<std::vector<std::uint8_t>> prevA, prevB, nowA, nowB;
                std::string                            status;
                FrameFilter                            filter;
                filter.onlyTarget = ref.set;
                filter.drawLimit  = entries.empty() ? 0 : entries.front().global;
                filter.inclusive  = true;
                const std::vector<SlotRef> one{ ref };
                REQUIRE(d3d.RunFrame(frame, &filter, one, prevA, status));
                REQUIRE(vulkan.RunFrame(frame, &filter, one, prevB, status));
                const auto baseline = par::Compare(prevA[0], prevB[0], set.width, set.height, LayoutOf(set, ref.slot));
                say(std::format("explain set {} {} frame {}: {} draws into the set of {} in the frame, threshold {}; before any draw the images differ in {} texels by more than {}\n", ref.set, slotName(ref.slot), frame, entries.size(), global, threshold, threshold == 8 ? baseline.over8 : threshold == 1 ? baseline.over1
                                                                                                                                                                                                                                                                                                                : set.width * set.height - baseline.equal,
                                threshold));
                for (const auto& entry : entries)
                {
                    filter.drawLimit = entry.global + 1;
                    filter.inclusive = false;
                    REQUIRE(d3d.RunFrame(frame, &filter, one, nowA, status));
                    REQUIRE(vulkan.RunFrame(frame, &filter, one, nowB, status));
                    Blame blame;
                    blame.frame  = frame;
                    blame.pass   = entry.pass;
                    blame.draw   = entry.draw;
                    blame.global = entry.global;
                    blame.set    = ref.set;
                    blame.slot   = ref.slot;
                    for (std::size_t pixel = 0; pixel < std::size_t(set.width) * set.height; ++pixel)
                    {
                        const auto* a0       = &prevA[0][pixel * 4];
                        const auto* a1       = &nowA[0][pixel * 4];
                        const auto* b0       = &prevB[0][pixel * 4];
                        const auto* b1       = &nowB[0][pixel * 4];
                        const bool  changedA = std::memcmp(a0, a1, 4) != 0, changedB = std::memcmp(b0, b1, 4) != 0;
                        blame.coverD3d += changedA;
                        blame.coverVk += changedB;
                        blame.onlyD3d += changedA && !changedB;
                        blame.onlyVk += changedB && !changedA;
                        if (changedA || changedB)
                        {
                            const bool before = par::PixelDelta(a0, b0, LayoutOf(set, ref.slot)) > threshold, after = par::PixelDelta(a1, b1, LayoutOf(set, ref.slot)) > threshold;
                            blame.introduced += after && !before;
                            blame.fixed += before && !after;
                        }
                    }
                    blames.push_back(blame);
                    if (coverage && blame.coverD3d > 0)
                    {
                        const auto& planned = vulkan.plans[frame].passes[entry.pass].draws[entry.draw];
                        say(std::format("covering draw set {} {} f{} p{} d{}: {} indices, stride {}, {} texels changed on d3d12, {} on vulkan\n", ref.set, slotName(ref.slot), frame, entry.pass, entry.draw, planned.indexCount, planned.vertexStride, blame.coverD3d, blame.coverVk));
                    }
                    const auto& recipe = shapes[frame].frame.passes[entry.pass].admittedDraws[entry.draw]->Recipe();
                    std::string joined;
                    for (const auto& tag : drawTags(recipe, vulkan.plans[frame].passes[entry.pass].draws[entry.draw]))
                        joined += tag + "\n";
                    tagsOf.push_back(joined);
                    prevA.swap(nowA);
                    prevB.swap(nowB);
                }
                // The last prefix must equal the whole frame, or the replays are not repeatable.
                if (!entries.empty())
                {
                    std::vector<std::vector<std::uint8_t>> whole12, wholeVk;
                    REQUIRE(d3d.RunFrame(frame, nullptr, one, whole12, status));
                    REQUIRE(vulkan.RunFrame(frame, nullptr, one, wholeVk, status));
                    say(std::format("explain set {} {} frame {}: the final prefix equals the whole-frame image: d3d12 {}, vulkan {}\n", ref.set, slotName(ref.slot), frame, prevA[0] == whole12[0], prevB[0] == wholeVk[0]));
                }
                ++explained;
            }
        stderrLines = captureExplain.Stop();
        say(std::format("explain: {} slot-frames, {} prefix replay pairs in {:.1f} s, {} stderr lines\n", explained, blames.size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - explainStart).count(), stderrLines.size()));
        std::uint64_t introduced = 0, fixed = 0, coverD3d = 0, coverVk = 0, onlyD3d = 0, onlyVk = 0;
        std::size_t   drawsChangingD3d = 0, drawsChangingVk = 0, drawsIntroducing = 0;
        for (const auto& blame : blames)
        {
            introduced += blame.introduced;
            fixed += blame.fixed;
            coverD3d += blame.coverD3d;
            coverVk += blame.coverVk;
            onlyD3d += blame.onlyD3d;
            onlyVk += blame.onlyVk;
            drawsChangingD3d += blame.coverD3d > 0;
            drawsChangingVk += blame.coverVk > 0;
            drawsIntroducing += blame.introduced > 0;
        }
        say(std::format("explain totals over {} draws: draws that changed the d3d12 image {}, the vulkan image {}; draws after which some texel newly differs {}; texels written that changed d3d12 {} / vulkan {} (changed on one API only: d3d12 {}, vulkan {}); texels newly differing {} and no longer differing {}\n", blames.size(), drawsChangingD3d, drawsChangingVk, drawsIntroducing, coverD3d, coverVk, onlyD3d, onlyVk, introduced, fixed));
        {
            std::map<std::pair<std::uint32_t, std::uint32_t>, std::array<std::uint64_t, 4>> perSlot;
            for (const auto& blame : blames)
            {
                auto& row = perSlot[{ blame.set, blame.slot }];
                ++row[0];
                row[1] += blame.coverD3d > 0;
                row[2] += blame.coverVk > 0;
                row[3] += blame.coverD3d;
            }
            for (const auto& [key, row] : perSlot)
                say(std::format("explain coverage set {} {}: {} draws replayed, {} changed the d3d12 image, {} the vulkan image, d3d12 texels changed in total {}\n", key.first, slotName(key.second), row[0], row[1], row[2], row[3]));
        }
        std::vector<std::size_t> order(blames.size());
        std::iota(order.begin(), order.end(), std::size_t(0));
        std::ranges::sort(order, [&](std::size_t x, std::size_t y)
                          {
                              return blames[x].introduced > blames[y].introduced;
                          });
        say("\ntop draws by texels newly differing (set, slot, frame, pass, draw in pass):\n");
        for (std::size_t rank = 0; rank < std::min<std::size_t>(order.size(), 30); ++rank)
        {
            const auto& blame = blames[order[rank]];
            if (!blame.introduced)
                break;
            std::string tags = tagsOf[order[rank]];
            std::ranges::replace(tags, '\n', ' ');
            say(std::format("  set {} {} f{} p{} d{} (frame draw {}): newly differing {}, fixed {}, changed texels d3d12 {} vulkan {} (only d3d12 {}, only vulkan {}); {}\n", blame.set, slotName(blame.slot), blame.frame, blame.pass, blame.draw, blame.global, blame.introduced, blame.fixed, blame.coverD3d, blame.coverVk, blame.onlyD3d, blame.onlyVk, tags));
        }

        struct Group
        {
            std::size_t   draws = 0, introducing = 0;
            std::uint64_t introduced = 0, onlyOne = 0, covered = 0;
        };

        std::map<std::string, Group> groups;
        for (std::size_t index = 0; index < blames.size(); ++index)
        {
            std::stringstream lines(tagsOf[index]);
            std::string       tag;
            while (std::getline(lines, tag))
            {
                auto& group = groups[tag];
                ++group.draws;
                group.introducing += blames[index].introduced > 0;
                group.introduced += blames[index].introduced;
                group.onlyOne += blames[index].onlyD3d + blames[index].onlyVk;
                group.covered += std::max(blames[index].coverD3d, blames[index].coverVk);
            }
        }
        say("\ngroups of draws by what they ask for (draws, draws introducing differences, texels newly differing, texels changed on one API only, texels changed):\n");
        std::vector<std::pair<std::string, Group>> sorted(groups.begin(), groups.end());
        std::ranges::sort(sorted, [](const auto& x, const auto& y)
                          {
                              return x.second.introduced > y.second.introduced;
                          });
        for (const auto& [tag, group] : sorted)
            if (group.introduced || group.onlyOne)
                say(std::format("  {:<64} draws {:>5} introducing {:>5} newly differing {:>9} one-API-only {:>9} changed {:>10}\n", tag, group.draws, group.introducing, group.introduced, group.onlyOne, group.covered));
    }
    say(std::format("\nmachine: build-tool processes at end: {}\n", runningBuildProcesses().size()));
}

TEST_CASE("native_plume_vulkan_failures", "[.][renderer-research][native-recording][timeout-300]")
{
    // The failure paths of Plume's Vulkan command lists that need no validation layer: a draw with an unset root
    // descriptor, a root offset that breaks the range rule, a misaligned one, a refused texture-to-buffer copy and a root
    // layout over the device limits each leave the list failed, so its submit is refused and both fence waits return. A
    // texture-to-buffer copy with a nonzero destination position round-trips known texels.
    using namespace cmp;
    namespace vkb = rerevved::tests::vulkan_bench;
    rerevved::tests::ScopedLogging logging;
    if (!vkb::RuntimePresent())
        SKIP("The Vulkan loader (vulkan-1.dll) is not installed");
    auto iface = vkb::CreateInterface();
    if (!iface)
        SKIP("Plume could not create its Vulkan interface");
    auto device = iface->createDevice();
    if (!device || !vkb::IsVulkanDevice(*device))
        SKIP("Plume could not create a Vulkan device");
    auto queue = device->createCommandQueue(RenderCommandListType::DIRECT);
    auto fence = device->createCommandFence();
    REQUIRE(queue);
    REQUIRE(vkb::NativeValid(fence.get()));

    constexpr std::uint64_t constantBytes = 131072;
    auto                    constants     = device->createBuffer(RenderBufferDesc::UploadBuffer(constantBytes, RenderBufferFlag::CONSTANT));
    REQUIRE(vkb::NativeValid(constants.get()));
    const RenderRootDescriptorDesc root(0, 0, RenderRootDescriptorType::CONSTANT_BUFFER);
    RenderPipelineLayoutDesc       layoutDesc;
    layoutDesc.rootDescriptorDescs      = &root;
    layoutDesc.rootDescriptorDescsCount = 1;
    auto layout                         = device->createPipelineLayout(layoutDesc);
    REQUIRE(vkb::NativeValid(layout.get()));

    // A layout the device rejects (more dynamic uniform buffers than it allows): Plume still returns a wrapper, without a handle.
    std::vector<RenderRootDescriptorDesc> tooManyRoots;
    for (std::uint32_t index = 0; index <= vkb::MaxDynamicUniformBuffers(*device); ++index)
        tooManyRoots.emplace_back(index, 0, RenderRootDescriptorType::CONSTANT_BUFFER);
    RenderPipelineLayoutDesc tooMany;
    tooMany.rootDescriptorDescs      = tooManyRoots.data();
    tooMany.rootDescriptorDescsCount = std::uint32_t(tooManyRoots.size());
    auto rejected                    = device->createPipelineLayout(tooMany);
    CHECK_FALSE((rejected && vkb::NativeValid(rejected.get())));
    auto unflagged = device->createBuffer(RenderBufferDesc::UploadBuffer(constantBytes));
    REQUIRE(vkb::NativeValid(unflagged.get()));
    auto multisampled = device->createTexture(RenderTextureDesc::ColorTarget(16, 16, RenderFormat::R8G8B8A8_UNORM, RenderMultisampling(RenderSampleCount::COUNT_4)));
    REQUIRE(vkb::NativeValid(multisampled.get()));

    // The tracked layout of a texture, which a refused submission must leave as it found it.
    auto texture = device->createTexture(RenderTextureDesc::Texture2D(16, 16, 1, RenderFormat::R8G8B8A8_UNORM));
    REQUIRE(vkb::NativeValid(texture.get()));

    const auto submit = [&](RenderCommandList& list) -> RenderSubmitResult
    {
        const RenderCommandList* lists = &list;
        return queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get());
    };
    const auto control = [&]
    {
        auto list = queue->createCommandList();
        REQUIRE(vkb::NativeValid(list.get()));
        list->begin();
        list->end();
        const auto submitted = submit(*list);
        REQUIRE(submitted.status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
    };
    // Records the commands on a fresh list, around a barrier that moves the texture, and checks the refusal.
    const auto refused = [&](const char* what, const auto& record)
    {
        INFO(what);
        auto list = queue->createCommandList();
        REQUIRE(vkb::NativeValid(list.get()));
        const int before = vkb::TrackedLayout(*texture);
        list->begin();
        const RenderTextureBarrier barrier(texture.get(), RenderTextureLayout::SHADER_READ);
        list->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, &barrier, 1);
        record(*list);
        list->end();
        CHECK(submit(*list).status == RenderSubmitStatus::FAILED);
        CHECK(vkb::TrackedLayout(*texture) == before);
        CHECK(queue->waitForCommandFence(fence.get(), 1000000000ULL).status == RenderWaitStatus::FAILED);
        queue->waitForCommandFence(fence.get());
        // The list must be recorded again: a retry is refused and does not replay its barriers.
        CHECK(submit(*list).status == RenderSubmitStatus::FAILED);
        CHECK(vkb::TrackedLayout(*texture) == before);
    };

    control();
    refused("draw with the root descriptor unset", [&](RenderCommandList& list)
            {
                list.setGraphicsPipelineLayout(layout.get());
                list.drawInstanced(3, 1, 0, 0);
            });
    refused("root offset past the range rule", [&](RenderCommandList& list)
            {
                list.setGraphicsPipelineLayout(layout.get());
                list.setGraphicsRootDescriptor(RenderBufferReference(constants.get(), constantBytes - 256), 0);
                list.drawInstanced(3, 1, 0, 0);
            });
    refused("misaligned root offset", [&](RenderCommandList& list)
            {
                list.setGraphicsPipelineLayout(layout.get());
                list.setGraphicsRootDescriptor(RenderBufferReference(constants.get(), 1), 0);
                list.drawInstanced(3, 1, 0, 0);
            });
    refused("pipeline layout without a native handle", [&](RenderCommandList& list)
            {
                list.setGraphicsPipelineLayout(rejected.get());
                list.drawInstanced(3, 1, 0, 0);
            });
    refused("compute dispatch with a root descriptor layout", [&](RenderCommandList& list)
            {
                list.setComputePipelineLayout(layout.get());
                list.dispatch(1, 1, 1);
            });
    refused("root descriptor buffer without the constant usage flag", [&](RenderCommandList& list)
            {
                list.setGraphicsPipelineLayout(layout.get());
                list.setGraphicsRootDescriptor(RenderBufferReference(unflagged.get(), 0), 0);
                list.drawInstanced(3, 1, 0, 0);
            });
    refused("multisampled texture-to-buffer copy", [&](RenderCommandList& list)
            {
                auto target = RenderTextureCopyLocation::PlacedFootprint(constants.get(), RenderFormat::R8G8B8A8_UNORM, 16, 16, 1, 16, 0);
                list.copyTextureRegion(target, RenderTextureCopyLocation::Subresource(multisampled.get()), 0, 0, 0);
            });
    refused("texture-to-buffer footprint of another texel size", [&](RenderCommandList& list)
            {
                auto readback = RenderTextureCopyLocation::PlacedFootprint(constants.get(), RenderFormat::R16G16B16A16_FLOAT, 16, 16, 1, 16, 0);
                list.copyTextureRegion(readback, RenderTextureCopyLocation::Subresource(texture.get()), 0, 0, 0);
            });
    control();

    // A valid list batched with a failed one is refused with it and must be recorded again.
    {
        auto      good   = queue->createCommandList();
        auto      bad    = queue->createCommandList();
        const int before = vkb::TrackedLayout(*texture);
        good->begin();
        const RenderTextureBarrier barrier(texture.get(), RenderTextureLayout::SHADER_READ);
        good->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, &barrier, 1);
        good->end();
        bad->begin();
        bad->setGraphicsPipelineLayout(layout.get());
        bad->drawInstanced(3, 1, 0, 0);
        bad->end();
        const RenderCommandList* batch[2] = { good.get(), bad.get() };
        CHECK(queue->executeCommandListsChecked(batch, 2, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::FAILED);
        CHECK(submit(*good).status == RenderSubmitStatus::FAILED);
        CHECK(vkb::TrackedLayout(*texture) == before);
    }
    control();

    // Texture to buffer: 16x16 texels into a 32x32 footprint at (4, 2), the footprint itself 256 bytes into the buffer.
    constexpr std::uint32_t size = 16, footprint = 32;
    constexpr std::uint64_t bufferOffset = 256, bufferBytes = bufferOffset + footprint * footprint * 4;
    const auto              texel = [](std::uint32_t x, std::uint32_t y, std::uint32_t channel)
    {
        return std::uint8_t((x * 7 + y * 13 + channel * 31) & 0xFF);
    };
    auto upload   = device->createBuffer(RenderBufferDesc::UploadBuffer(size * size * 4));
    auto readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(bufferBytes));
    REQUIRE(vkb::NativeValid(upload.get()));
    REQUIRE(vkb::NativeValid(readback.get()));
    auto* source = static_cast<std::uint8_t*>(upload->map());
    REQUIRE(source);
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x)
            for (std::uint32_t channel = 0; channel < 4; ++channel)
                source[(y * size + x) * 4 + channel] = texel(x, y, channel);
    REQUIRE(vkb::FlushMappedBuffer(*upload));
    upload->unmap();
    auto* sink = static_cast<std::uint8_t*>(readback->map());
    REQUIRE(sink);
    std::memset(sink, 0xCD, bufferBytes);
    REQUIRE(vkb::FlushMappedBuffer(*readback));
    readback->unmap();

    auto list = queue->createCommandList();
    REQUIRE(vkb::NativeValid(list.get()));
    list->begin();
    const RenderTextureBarrier toDestination(texture.get(), RenderTextureLayout::COPY_DEST);
    list->barriers(RenderBarrierStage::COPY, nullptr, 0, &toDestination, 1);
    list->copyTextureRegion(RenderTextureCopyLocation::Subresource(texture.get()), RenderTextureCopyLocation::PlacedFootprint(upload.get(), RenderFormat::R8G8B8A8_UNORM, size, size, 1, size, 0), 0, 0, 0);
    const RenderTextureBarrier toSource(texture.get(), RenderTextureLayout::COPY_SOURCE);
    list->barriers(RenderBarrierStage::COPY, nullptr, 0, &toSource, 1);
    list->copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(readback.get(), RenderFormat::R8G8B8A8_UNORM, footprint, footprint, 1, footprint, bufferOffset), RenderTextureCopyLocation::Subresource(texture.get()), 4, 2, 0);
    REQUIRE(vkb::RecordHostReadBarrier(*list, *readback));
    list->end();
    REQUIRE(submit(*list).status == RenderSubmitStatus::SUBMITTED);
    REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
    const auto* data = static_cast<const std::uint8_t*>(readback->map());
    REQUIRE(data);
    REQUIRE(vkb::InvalidateMappedBuffer(*readback));
    std::size_t wrong = 0;
    for (std::uint64_t byte = 0; byte < bufferBytes; ++byte)
    {
        std::uint8_t expected = 0xCD;
        if (byte >= bufferOffset)
        {
            const std::uint64_t texelIndex = (byte - bufferOffset) / 4, x = texelIndex % footprint, y = texelIndex / footprint;
            if (x >= 4 && x < 4 + size && y >= 2 && y < 2 + size)
                expected = texel(std::uint32_t(x - 4), std::uint32_t(y - 2), std::uint32_t((byte - bufferOffset) % 4));
        }
        wrong += data[byte] != expected;
    }
    readback->unmap();
    std::cout << std::format("texture to buffer at (4, 2): {} of {} bytes differ from the expected layout\n", wrong, bufferBytes);
    CHECK(wrong == 0);
}

TEST_CASE("native_plume_depth_formats", "[.][renderer-research][native-recording][timeout-300]")
{
    // Creates each depth format with an optimized clear value, samples the typeless ones through the default
    // setTexture overload (and in a draw for D24S8) and clears it, with the D3D12 debug layer on; any debug-layer error fails the case.
    rerevved::tests::ScopedLogging logging;
    ComPtr<ID3D12Debug>            debug;
    UNSCOPED_INFO("the debug layer is available");
    REQUIRE(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))));
    debug->EnableDebugLayer();
    auto iface = plume::CreateD3D12Interface();
    UNSCOPED_INFO("Plume makes its D3D12 interface");
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    auto* device12 = dynamic_cast<plume::D3D12Device*>(device.get());
    REQUIRE(device12);
    ComPtr<ID3D12InfoQueue> infoQueue;
    REQUIRE(SUCCEEDED(device12->d3d->QueryInterface(IID_PPV_ARGS(&infoQueue))));
    infoQueue->ClearStoredMessages();
    auto queue = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
    auto list  = queue->createCommandList();
    auto fence = device->createCommandFence();
    CHECK(device->getCapabilities().depth24Stencil8);
    CHECK(device->getCapabilities().dynamicStencilReference);
    for (const auto format : { plume::RenderFormat::D24_UNORM_S8_UINT, plume::RenderFormat::D32_FLOAT_S8_UINT, plume::RenderFormat::D32_FLOAT })
    {
        UNSCOPED_INFO(std::format("format {}", int(format)));
        const auto clear   = plume::RenderClearValue::Depth(plume::RenderDepth(1.0f), format);
        auto       texture = device->createTexture(plume::RenderTextureDesc::DepthTarget(64, 64, format, plume::RenderMultisampling(), &clear));
        REQUIRE(texture);
        REQUIRE(static_cast<plume::D3D12Texture*>(texture.get())->d3d);
        const plume::RenderDescriptorRange range(plume::RenderDescriptorRangeType::TEXTURE, 0, 1);
        auto                               set = device->createDescriptorSet(plume::RenderDescriptorSetDesc(&range, 1));
        // A typed D32_FLOAT resource keeps the implicit view, which D3D12 rejects, so only the typeless formats are sampled.
        if (format != plume::RenderFormat::D32_FLOAT)
            set->setTexture(0, texture.get(), plume::RenderTextureLayout::SHADER_READ);
        auto framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(nullptr, 0, texture.get()));
        REQUIRE(framebuffer);
        list->begin();
        list->barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(texture.get(), plume::RenderTextureLayout::DEPTH_WRITE));
        list->setFramebuffer(framebuffer.get());
        list->clearDepthStencil(true, plume::RenderFormatIsStencil(format), 1.0f, 0);
        list->end();
        queue->executeCommandLists(list.get(), fence.get());
        queue->waitForCommandFence(fence.get());
        if (format != plume::RenderFormat::D24_UNORM_S8_UINT)
            continue;

        // A draw that samples the D24S8 texture bound through the default overload.
        const auto compile = [](const char* source, const char* target)
        {
            ComPtr<ID3DBlob> code, errors;
            const auto       hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &errors);
            UNSCOPED_INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
            REQUIRE(SUCCEEDED(hr));
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            return std::vector<std::uint8_t>(bytes, bytes + code->GetBufferSize());
        };
        const auto                           vertexBytes  = compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1");
        const auto                           pixelBytes   = compile("Texture2D<float> depthTexture : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return float4(depthTexture.Load(int3(0, 0, 0)), 0.0, 0.0, 1.0); }", "ps_5_1");
        auto                                 vertexShader = device->createShader(vertexBytes.data(), vertexBytes.size(), "main", plume::RenderShaderFormat::DXIL);
        auto                                 pixelShader  = device->createShader(pixelBytes.data(), pixelBytes.size(), "main", plume::RenderShaderFormat::DXIL);
        const plume::RenderDescriptorSetDesc sets[1]      = { { &range, 1 } };
        plume::RenderPipelineLayoutDesc      layoutDesc;
        layoutDesc.descriptorSetDescs            = sets;
        layoutDesc.descriptorSetDescsCount       = 1;
        auto                              layout = device->createPipelineLayout(layoutDesc);
        plume::RenderGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.pipelineLayout        = layout.get();
        pipelineDesc.vertexShader          = vertexShader.get();
        pipelineDesc.pixelShader           = pixelShader.get();
        pipelineDesc.renderTargetFormat[0] = plume::RenderFormat::R8G8B8A8_UNORM;
        pipelineDesc.renderTargetBlend[0]  = plume::RenderBlendDesc::Copy();
        pipelineDesc.renderTargetCount     = 1;
        auto pipeline                      = device->createGraphicsPipeline(pipelineDesc);
        REQUIRE(pipeline);
        auto                        color       = device->createTexture(plume::RenderTextureDesc::ColorTarget(4, 4, plume::RenderFormat::R8G8B8A8_UNORM));
        const plume::RenderTexture* colors[1]   = { color.get() };
        auto                        colorBuffer = device->createFramebuffer(plume::RenderFramebufferDesc(colors, 1));
        const plume::RenderViewport viewport(0.0f, 0.0f, 4.0f, 4.0f);
        const plume::RenderRect     scissor(0, 0, 4, 4);
        list->begin();
        list->barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(texture.get(), plume::RenderTextureLayout::SHADER_READ));
        list->barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(color.get(), plume::RenderTextureLayout::COLOR_WRITE));
        list->setFramebuffer(colorBuffer.get());
        list->setGraphicsPipelineLayout(layout.get());
        list->setPipeline(pipeline.get());
        list->setGraphicsDescriptorSet(set.get(), 0);
        list->setViewports(viewport);
        list->setScissors(scissor);
        list->drawInstanced(3, 1, 0, 0);
        list->end();
        queue->executeCommandLists(list.get(), fence.get());
        queue->waitForCommandFence(fence.get());
    }
    std::size_t errors = 0;
    for (UINT64 index = 0; index < infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter(); ++index)
    {
        SIZE_T size = 0;
        infoQueue->GetMessage(index, nullptr, &size);
        std::vector<std::uint8_t> bytes(size);
        auto*                     message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        infoQueue->GetMessage(index, message, &size);
        std::cout << std::format("debug layer severity {} id {}: {}\n", int(message->Severity), int(message->ID), message->pDescription);
        errors += message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
    }
    std::cout << std::format("debug layer messages: {} (errors and corruption: {})\n", infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter(), errors);
    CHECK(errors == 0);
}

namespace
{

// Rewrites each recipe's shared shader payloads to the variant of `to` with the same stage, variant
// key and DXIL digest, in the format `to` was loaded in. Returns the draws left unmapped.
std::size_t mapRecipesToPack(const NativeCorpusPack& from, const NativeCorpusPack& to, std::vector<CapturedRecipe>& recipes)
{
    std::map<const void*, std::shared_ptr<const std::vector<std::uint8_t>>> mapped;
    for (const auto& stage : from.stages())
    {
        const auto* other = to.FindStage(stage.id);
        if (!other || other->wordDigest != stage.wordDigest)
            continue;
        for (const auto& variant : stage.variants)
        {
            const auto& source = NativeCorpusVariantArtifact(variant);
            if (!source || variant.dxilDigest.empty())
                continue;
            const auto match = std::ranges::find_if(other->variants, [&](const NativeCorpusVariant& candidate)
                                                    {
                                                        return candidate.centroidInputs == variant.centroidInputs && candidate.screenSpacePosition == variant.screenSpacePosition && candidate.userClipPlane == variant.userClipPlane &&
                                                               candidate.textureBindings == variant.textureBindings && candidate.dxilDigest == variant.dxilDigest;
                                                    });
            if (match != other->variants.end() && NativeCorpusVariantArtifact(*match) && !NativeCorpusVariantArtifact(*match)->empty())
                mapped[source->data()] = NativeCorpusVariantArtifact(*match);
        }
    }
    std::size_t unmapped = 0;
    for (auto& entry : recipes)
    {
        const auto swap = [&](std::shared_ptr<const std::vector<std::uint8_t>>& payload)
        {
            if (!payload)
                return false;
            const auto found = mapped.find(payload->data());
            if (found == mapped.end())
                return false;
            payload = found->second;
            return true;
        };
        const bool vertex = swap(entry.recipe.sharedVertexShaderDxil);
        const bool pixel  = entry.recipe.depthOnly || swap(entry.recipe.sharedPixelShaderDxil);
        unmapped += !(vertex && pixel);
    }
    return unmapped;
}

// The key entries of the recipes' pipelines, deduplicated in first-use order: the offline generator.
std::vector<NativePipelineKeyEntry> generatePipelineKeys(const std::vector<CapturedRecipe>& recipes, const NativePipelineShaderIndex& index, plume::RenderShaderFormat format, std::size_t& inlined)
{
    std::vector<NativePipelineKeyEntry> entries;
    for (const auto& entry : recipes)
    {
        NativePipelineKeyEntry key;
        UNSCOPED_INFO("every capture draw has a pipeline key");
        REQUIRE(NativePipelineKeyEntryOf(entry.recipe, index, format, key));
        entries.push_back(std::move(key));
    }
    entries = MergeNativePipelineKeyEntries(entries, {});
    inlined = 0;
    for (std::size_t at = 0; at < entries.size(); ++at)
    {
        entries[at].order = static_cast<std::uint32_t>(at);
        inlined += !entries[at].vertexBytes.empty() || !entries[at].pixelBytes.empty();
    }
    return entries;
}

std::string pipelineKeyText(const NativePipelineKeyEntry& entry)
{
    std::string text(reinterpret_cast<const char*>(entry.vertex.data()), entry.vertex.size());
    text.append(reinterpret_cast<const char*>(entry.pixel.data()), entry.pixel.size());
    text.push_back(static_cast<char>(entry.depthOnly));
    text.append(reinterpret_cast<const char*>(entry.lookupState.data()), entry.lookupState.size());
    text.append(reinterpret_cast<const char*>(entry.descState.data()), entry.descState.size());
    return text;
}

struct PrecacheFrame
{
    std::size_t   draws     = 0;
    std::uint64_t executeNs = 0, recordingNs = 0, pipelines = 0, pipelineNs = 0;
    std::string   digest;
};

struct PrecachePass
{
    std::vector<PrecacheFrame>          frames;
    bool                                finishedInBudget = false;
    std::uint64_t                       waitNs           = 0;
    NativePipelinePrecacheStats         atFirstFrame, atEnd;
    NativePlumeFrameResourcesStats      resources;
    std::vector<NativePipelineKeyEntry> recorded;
};

// One replay of the frames on a fresh device and executor, with the precache attached as the
// producer attaches it. With keys, the pool builds them and the replay starts once it finished
// or the minimum load budget passed; otherwise the stream thread's builds are recorded.
PrecachePass runPrecachePass(bool vulkan, const std::vector<FrameShape>& shapes, const NativeCorpusPack& pack, const NativePipelineKeyFileIdentity& identity, std::vector<NativePipelineKeyEntry> keys)
{
    namespace vkb = rerevved::tests::vulkan_bench;
    auto iface    = vulkan ? vkb::CreateInterface() : plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    if (vulkan)
        REQUIRE(vkb::IsVulkanDevice(*device));
    PrecachePass               pass;
    NativePlumeExecutorOptions options;
    options.resources.shaderFormat = vulkan ? plume::RenderShaderFormat::SPIRV : plume::RenderShaderFormat::DXIL;
    auto created                   = NativePlumeExecutor::Create(*device, options);
    UNSCOPED_INFO(std::string("the executor starts: ") + (created.refusal ? created.refusal : ""));
    REQUIRE(created.object);
    auto          executor  = std::move(created.object);
    std::uint64_t published = 0;
    executor->SetOutputPublisher([&published](auto, auto) -> std::shared_ptr<NativeOutputLease>
                                 {
                                     return std::make_shared<NativeOutputLease>(++published);
                                 });
    executor->SetTiming(true);

    const bool                    build = !keys.empty();
    NativePipelinePrecacheOptions precacheOptions;
    precacheOptions.build        = build;
    precacheOptions.record       = !build;
    precacheOptions.shaderFormat = options.resources.shaderFormat;
    auto       precache          = std::make_shared<NativePipelinePrecache>(precacheOptions, NativePipelineShaderIndex(pack), identity, std::vector<NativePipelineKeyEntry>{}, std::move(keys));
    const auto begin             = std::chrono::steady_clock::now();
    executor->AttachPipelinePrecache(precache);
    if (build)
    {
        // 13.5 s is the shortest level load measured: the time the pool has before the first frame.
        pass.finishedInBudget = precache->WaitFinished(begin + std::chrono::milliseconds(13500));
        pass.waitNs           = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
    }
    pass.atFirstFrame = precache->Stats();
    for (const auto& shape : shapes)
    {
        PrecacheFrame           frame;
        const auto              before = executor->Stats().timing;
        NativePlumeFrameOutcome outcome;
        bool                    done  = false;
        const auto              start = std::chrono::steady_clock::now();
        UNSCOPED_INFO("the replayed frame is one the executor admits");
        REQUIRE(NativePlumeFrameRefusal(shape.frame) == nullptr);
        const auto submit = executor->Execute(shape.frame, [&](const NativePlumeFrameOutcome& value)
                                              {
                                                  outcome = value;
                                                  done    = true;
                                              });
        frame.executeNs   = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        UNSCOPED_INFO("the frame submits: " + submit.error);
        REQUIRE(submit.submitted);
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(60)));
        REQUIRE(done);
        UNSCOPED_INFO("the frame completes: " + outcome.error);
        REQUIRE(outcome.success);
        REQUIRE(!outcome.resolvedOutput.empty());
        const auto& after = executor->Stats().timing;
        frame.draws       = shape.draws;
        frame.recordingNs = after.recordingNs - before.recordingNs;
        frame.pipelines   = after.pipelines - before.pipelines;
        frame.pipelineNs  = after.pipelineNs - before.pipelineNs;
        frame.digest      = rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(outcome.resolvedOutput.data()), outcome.resolvedOutput.size()));
        pass.frames.push_back(std::move(frame));
    }
    pass.atEnd     = precache->Stats();
    pass.resources = executor->Resources().Stats();
    pass.recorded  = precache->RecordedEntries();
    REQUIRE(executor->Shutdown());
    return pass;
}

std::vector<CapturedRecipe> precacheRecipes(std::string& header, std::shared_ptr<NativeCorpusPack>& dxilPack)
{
    CollectStats collected;
    auto         recipes = collectRecipes(environment("REREVVED_FRAME_CAPTURE"), environment("REREVVED_BLACK_PACK"), header, &dxilPack, &collected);
    REQUIRE(collected.replayErrors == 0);
    REQUIRE(collected.mismatches == 0);
    REQUIRE(collected.draws == collected.built);
    return recipes;
}

void loadDualPack(NativeCorpusPack& pack, NativeShaderFormat format)
{
    NativeCorpusPackOptions options;
    options.format        = format;
    options.prepareVertex = &PrepareCorpusVertexStage;
    std::string error;
    UNSCOPED_INFO("the dual pack loads: " + error);
    REQUIRE(LoadNativeCorpusPack(environment("REREVVED_VULKAN_PACK"), pack, error, options));
}

} // namespace

TEST_CASE("native_pipeline_precache_replay", "[.][renderer-research][native-recording][timeout-3000]")
{
    // The native_pipeline_precache gate. Pass 1 replays the capture with recording on and writes the
    // key file; pass 2, on a fresh device and executor, builds that file's pipelines before its first
    // frame. Both run the dual pack the title ships, in the API's format. REREVVED_PRECACHE_API picks
    // d3d12 or vulkan; both by default.
    rerevved::tests::ScopedLogging logging;
    const auto                     out = environment("REREVVED_BLACK_OUT");
    if (environment("REREVVED_FRAME_CAPTURE").empty() || environment("REREVVED_BLACK_PACK").empty() || environment("REREVVED_VULKAN_PACK").empty() || out.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK (the DXIL pack the capture names), REREVVED_VULKAN_PACK (the dual pack folder) and REREVVED_BLACK_OUT (a new folder)");
    const auto        api  = environment("REREVVED_PRECACHE_API");
    std::vector<bool> apis = api == "d3d12" ? std::vector<bool>{ false } : api == "vulkan" ? std::vector<bool>{ true }
                                                                                           : std::vector<bool>{ false, true };
    std::filesystem::create_directories(out);
    std::ofstream log(std::filesystem::path(out) / "precache-replay.txt");
    const auto    say = [&](const std::string& text)
    {
        std::cout << text;
        log << text << std::flush;
    };
    const auto startProcesses = cmp::runningBuildProcesses();
    say(std::format("build processes at start: {}\n", startProcesses.size()));

    std::string                       header;
    std::shared_ptr<NativeCorpusPack> dxilPack;
    const auto                        captured = precacheRecipes(header, dxilPack);
    say(header + std::format(", {} recipes\n", captured.size()));
    const auto ms = [](std::uint64_t ns)
    {
        return double(ns) / 1e6;
    };

    for (const bool vulkan : apis)
    {
        const char* name = vulkan ? "vulkan" : "d3d12";
        // A gate that passes without its Vulkan half proves nothing about Vulkan.
        if (vulkan && !rerevved::tests::vulkan_bench::RuntimePresent())
            FAIL("Vulkan was requested and the Vulkan loader (vulkan-1.dll) is not installed; set REREVVED_PRECACHE_API=d3d12 to run the D3D12 half alone");
        NativeCorpusPack dual;
        loadDualPack(dual, vulkan ? NativeShaderFormat::Spirv : NativeShaderFormat::Dxil);
        auto recipes = captured;
        UNSCOPED_INFO("every capture draw maps to the dual pack's variant of its stage");
        REQUIRE(mapRecipesToPack(*dxilPack, dual, recipes) == 0);
        NativePipelineKeyFileIdentity identity;
        REQUIRE(NativePipelineKeyFileIdentityOf(dual.identity().packDigest, identity));
        const auto  format    = vulkan ? plume::RenderShaderFormat::SPIRV : plume::RenderShaderFormat::DXIL;
        std::size_t inlined   = 0;
        const auto  generated = generatePipelineKeys(recipes, NativePipelineShaderIndex(dual), format, inlined);

        std::map<std::uint64_t, std::vector<NativeDrawReplayRecipe>> byFrame;
        for (auto& entry : recipes)
            byFrame[entry.frame].push_back(std::move(entry.recipe));
        std::vector<FrameShape> shapes;
        for (auto& [number, draws] : byFrame)
        {
            shapes.push_back(buildFrame(std::move(draws), BenchOptions{}));
            shapes.back().frame.returnGpuOutput      = true;
            shapes.back().frame.returnResolvedOutput = true;
        }
        say(std::format("\n== {} ==\ndual pack {} ({}), {} frames, generator: {} distinct pipelines ({} with an inline payload)\n", name, dual.identity().packDigest, vulkan ? "SPIR-V" : "DXIL", shapes.size(), generated.size(), inlined));

        const auto  first = runPrecachePass(vulkan, shapes, dual, identity, {});
        const auto  file  = std::filesystem::path(out) / name / kNativePipelineKeyFileName;
        std::string error;
        UNSCOPED_INFO("the recorded keys are written: " + error);
        REQUIRE(SaveNativePipelineKeyFile(file, identity, first.recorded, error));
        auto loaded = LoadNativePipelineKeyFile(file, identity);
        UNSCOPED_INFO("the recorded file loads: " + loaded.detail);
        REQUIRE(loaded.status == NativePipelineKeyFileLoad::Loaded);
        std::set<std::string> recordedSet, generatedSet;
        for (const auto& entry : loaded.entries)
            recordedSet.insert(pipelineKeyText(entry));
        for (const auto& entry : generated)
            generatedSet.insert(pipelineKeyText(entry));
        say(std::format("pass 1: recorded {} keys ({} B file); the generator's set {} the recorded set\n", loaded.entries.size(), std::filesystem::file_size(file), recordedSet == generatedSet ? "equals" : "DIFFERS FROM"));

        const auto  second = runPrecachePass(vulkan, shapes, dual, identity, std::move(loaded.entries));
        const auto& p      = second.atFirstFrame;
        say(std::format("pass 2 precache before the first frame: finished {} (within 13.5 s: {}), entries {}, unresolved {}, skipped {}, created {}, refusals {}, failures {}, pool wall {:.1f} ms, summed build {:.1f} ms, waited {:.1f} ms\n", p.finished, second.finishedInBudget, p.entries, p.unresolved, p.skipped, p.created, p.refusals, p.failures, ms(p.wallNs), ms(p.buildNs), ms(second.waitNs)));
        const auto& e = second.atEnd;
        say(std::format("pass 2 at the end: adopted {}, duplicates {}, waits {}, taken {}, unknown {}, mismatches {}; resources adopted {}, first-hit mismatches {}, created {}\n", e.adopted, e.duplicates, e.waits, e.taken, e.unknown, e.mismatches, second.resources.pipelinesAdopted, second.resources.adoptedMismatches, second.resources.pipelinesCreated));
        std::uint64_t pipelines = 0;
        bool          digests   = first.frames.size() == second.frames.size();
        for (std::size_t frame = 0; frame < second.frames.size(); ++frame)
        {
            const auto& a = first.frames[frame];
            const auto& b = second.frames[frame];
            pipelines += b.pipelines;
            digests = digests && a.digest == b.digest;
            say(std::format("frame {}: {} draws; pass 1 execute {:.2f} ms, recording {:.2f} ms, pipelines {} ({:.2f} ms); pass 2 execute {:.2f} ms, recording {:.2f} ms, pipelines {}; digest {} {}\n", frame, a.draws, ms(a.executeNs), ms(a.recordingNs), a.pipelines, ms(a.pipelineNs), ms(b.executeNs), ms(b.recordingNs), b.pipelines, a.digest.substr(0, 16), a.digest == b.digest ? "equal" : "DIFFERS"));
        }
        const auto heavy = std::ranges::find_if(second.frames, [](const PrecacheFrame& frame)
                                                {
                                                    return frame.draws > 600;
                                                });
        REQUIRE(heavy != second.frames.end());
        const auto heavyIndex = std::size_t(heavy - second.frames.begin());
        say(std::format("first heavy frame {} ({} draws): stream thread execute {:.2f} ms in pass 1, {:.2f} ms in pass 2\n", heavyIndex, heavy->draws, ms(first.frames[heavyIndex].executeNs), ms(heavy->executeNs)));

        INFO(name);
        CHECK(second.finishedInBudget);
        CHECK(p.finished);
        CHECK(p.unresolved == 0);
        CHECK(p.skipped == 0);
        CHECK(p.failures == 0);
        CHECK(p.created == p.entries);
        CHECK(pipelines == 0);
        CHECK(second.resources.adoptedMismatches == 0);
        CHECK(e.mismatches == 0);
        CHECK(digests);
        CHECK(recordedSet == generatedSet);
    }
    const auto endProcesses = cmp::runningBuildProcesses();
    say(std::format("build processes at end: {}\n", endProcesses.size()));
}

TEST_CASE("native_pipeline_precache_generate", "[.][renderer-research][native-recording][timeout-3000]")
{
    // The offline generator: writes the shipped key file of the dual pack (pipeline-keys.bin, beside
    // the pack) from the capture's draws, named by pack variant so one file serves both APIs.
    // REREVVED_PRECACHE_SHIPPED_OUT names the file to write.
    rerevved::tests::ScopedLogging logging;
    const auto                     file = environment("REREVVED_PRECACHE_SHIPPED_OUT");
    if (environment("REREVVED_FRAME_CAPTURE").empty() || environment("REREVVED_BLACK_PACK").empty() || environment("REREVVED_VULKAN_PACK").empty() || file.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE, REREVVED_BLACK_PACK, REREVVED_VULKAN_PACK (the dual pack folder) and REREVVED_PRECACHE_SHIPPED_OUT (the file to write)");
    std::string                       header;
    std::shared_ptr<NativeCorpusPack> dxilPack;
    auto                              recipes = precacheRecipes(header, dxilPack);
    NativeCorpusPack                  dual;
    loadDualPack(dual, NativeShaderFormat::Dxil);
    REQUIRE(mapRecipesToPack(*dxilPack, dual, recipes) == 0);
    NativePipelineKeyFileIdentity identity;
    REQUIRE(NativePipelineKeyFileIdentityOf(dual.identity().packDigest, identity));
    std::size_t inlined = 0;
    const auto  entries = generatePipelineKeys(recipes, NativePipelineShaderIndex(dual), plume::RenderShaderFormat::DXIL, inlined);
    std::string error;
    UNSCOPED_INFO("the shipped key file is written: " + error);
    REQUIRE(SaveNativePipelineKeyFile(file, identity, entries, error));
    const auto loaded = LoadNativePipelineKeyFile(file, identity);
    REQUIRE(loaded.status == NativePipelineKeyFileLoad::Loaded);
    REQUIRE(loaded.entries.size() == entries.size());
    std::cout << std::format("{}; wrote {} pipeline keys ({} with an inline payload, usable on DXIL only) for pack {} to {} ({} B)\n", header, entries.size(), inlined, dual.identity().packDigest, file, std::filesystem::file_size(file));
}

#endif
