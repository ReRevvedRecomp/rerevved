// The production Plume recorders: call mapping over a recording command list,
// and an offscreen clear and readback through a real Plume D3D12 device. The
// guest-draw comparisons with the raw path are the hidden recording cases.

#include "gpu/d3d12/native_backend_formats.h"
#include "gpu/native_texture_footprint.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_formats.h"
#include "gpu/plume/native_plume_objects.h"
#include "gpu/plume/native_plume_recorder.h"

#include "native_plume_backend_probe.h"

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <wrl/client.h>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;

template <class T>
T* token(std::uintptr_t value)
{
    return reinterpret_cast<T*>(value);
}

// Logs the calls the recorders make; everything else is inert.
class LogList final : public RenderCommandList
{
public:
    std::vector<std::string>            log;
    std::vector<RenderTextureLayout>    layouts;
    std::vector<RenderBufferAccessBits> bufferAccess;
    std::vector<RenderBarrierStages>    bufferStages;
    RenderTextureCopyLocation           copyDestination, copySource;
    std::uint32_t                       copyX = 0, copyY = 0;
    const RenderFramebuffer*            framebuffer = nullptr;
    // The framebuffer whose render pass is open, modelled on Plume's Vulkan list.
    const RenderFramebuffer* openPass = nullptr;
    std::uint32_t            setIndex[8]{};
    RenderDescriptorSet*     sets[8]{};
    const RenderBuffer *     vertexBuffer = nullptr, *indexBuffer = nullptr, *rootBuffer = nullptr;

    void begin() override
    {
        openPass = nullptr;
        log.emplace_back("begin");
    }

    void end() override
    {
        openPass = nullptr;
        log.emplace_back("end");
    }

    void barriers(RenderBarrierStages stages, const RenderBufferBarrier* bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier* textureBarriers, uint32_t textureBarriersCount) override
    {
        openPass = nullptr;
        log.push_back(std::format("barriers buffers={} textures={}", bufferBarriersCount, textureBarriersCount));
        for (uint32_t index = 0; index < bufferBarriersCount; ++index)
            bufferAccess.push_back(bufferBarriers[index].accessBits), bufferStages.push_back(stages);
        for (uint32_t index = 0; index < textureBarriersCount; ++index)
            layouts.push_back(textureBarriers[index].layout);
    }

    void dispatch(uint32_t, uint32_t, uint32_t) override
    {
    }

    void traceRays(uint32_t, uint32_t, uint32_t, RenderBufferReference, const RenderShaderBindingGroupsInfo&) override
    {
    }

    void drawInstanced(uint32_t vertexCount, uint32_t, uint32_t, uint32_t) override
    {
        openPass = framebuffer;
        log.push_back(std::format("drawInstanced {}", vertexCount));
    }

    void drawIndexedInstanced(uint32_t indexCount, uint32_t, uint32_t, int32_t, uint32_t) override
    {
        openPass = framebuffer;
        log.push_back(std::format("drawIndexedInstanced {}", indexCount));
    }

    void setPipeline(const RenderPipeline* pipeline) override
    {
        log.push_back(std::format("setPipeline {}", reinterpret_cast<std::uintptr_t>(pipeline)));
    }

    void setComputePipelineLayout(const RenderPipelineLayout*) override
    {
    }

    void setComputePushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setComputeDescriptorSet(RenderDescriptorSet*, uint32_t) override
    {
    }

    void setGraphicsPipelineLayout(const RenderPipelineLayout* layout) override
    {
        log.push_back(std::format("setGraphicsPipelineLayout {}", reinterpret_cast<std::uintptr_t>(layout)));
    }

    void setGraphicsPushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setGraphicsDescriptorSet(RenderDescriptorSet* set, uint32_t index) override
    {
        log.push_back(std::format("setGraphicsDescriptorSet {} {}", index, reinterpret_cast<std::uintptr_t>(set)));
    }

    void setGraphicsRootDescriptor(RenderBufferReference reference, uint32_t index) override
    {
        rootBuffer = reference.ref;
        log.push_back(std::format("setGraphicsRootDescriptor {} {} {}", index, reinterpret_cast<std::uintptr_t>(reference.ref), reference.offset));
    }

    void setRaytracingPipelineLayout(const RenderPipelineLayout*) override
    {
    }

    void setRaytracingPushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setRaytracingDescriptorSet(RenderDescriptorSet*, uint32_t) override
    {
    }

    void setIndexBuffer(const RenderIndexBufferView* view) override
    {
        indexBuffer = view->buffer.ref;
        log.push_back(std::format("setIndexBuffer {} {} {}", view->buffer.offset, view->size, int(view->format)));
    }

    void setVertexBuffers(uint32_t, const RenderVertexBufferView* views, uint32_t, const RenderInputSlot* slots) override
    {
        vertexBuffer = views->buffer.ref;
        log.push_back(std::format("setVertexBuffers {} {} {}", views->buffer.offset, views->size, slots->stride));
    }

    void setViewports(const RenderViewport* viewports, uint32_t count) override
    {
        log.push_back(std::format("setViewports {} {} {}x{}", count, viewports->x, viewports->width, viewports->height));
    }

    void setScissors(const RenderRect* rects, uint32_t count) override
    {
        log.push_back(std::format("setScissors {} {} {} {} {}", count, rects->left, rects->top, rects->right, rects->bottom));
    }

    void setFramebuffer(const RenderFramebuffer* value) override
    {
        framebuffer = value;
        openPass    = nullptr;
        log.push_back("setFramebuffer");
    }

    void setDepthBias(float, float, float) override
    {
    }

    void setStencilReference(uint32_t reference) override
    {
        log.push_back(std::format("setStencilReference {}", reference));
    }

    void clearColor(uint32_t attachment, RenderColor color, const RenderRect*, uint32_t) override
    {
        openPass = framebuffer;
        log.push_back(std::format("clearColor {} {} {}", attachment, color.r, color.a));
    }

    void clearDepthStencil(bool depth, bool stencil, float depthValue, uint32_t stencilValue, const RenderRect*, uint32_t) override
    {
        openPass = framebuffer;
        log.push_back(std::format("clearDepthStencil {} {} {} {}", depth, stencil, depthValue, stencilValue));
    }

    void copyBufferRegion(RenderBufferReference destination, RenderBufferReference source, uint64_t size) override
    {
        openPass = nullptr;
        log.push_back(std::format("copyBufferRegion {} {} {}", destination.offset, source.offset, size));
    }

    void copyTextureRegion(const RenderTextureCopyLocation& destination, const RenderTextureCopyLocation& source, uint32_t x, uint32_t y, uint32_t, const RenderBox*) override
    {
        copyDestination = destination;
        copySource      = source;
        copyX           = x;
        copyY           = y;
        openPass        = nullptr;
        log.emplace_back("copyTextureRegion");
    }

    void copyBuffer(const RenderBuffer*, const RenderBuffer*) override
    {
        openPass = nullptr;
    }

    void copyTexture(const RenderTexture*, const RenderTexture*) override
    {
        openPass = nullptr;
    }

    void resolveTexture(const RenderTexture*, const RenderTexture*) override
    {
    }

    void resolveTextureRegion(const RenderTexture*, uint32_t, uint32_t, const RenderTexture*, const RenderRect*, RenderResolveMode) override
    {
    }

    void buildBottomLevelAS(const RenderAccelerationStructure*, RenderBufferReference, const RenderBottomLevelASBuildInfo&) override
    {
    }

    void buildTopLevelAS(const RenderAccelerationStructure*, RenderBufferReference, RenderBufferReference, const RenderTopLevelASBuildInfo&) override
    {
    }

    void discardTexture(const RenderTexture*) override
    {
    }

    void resetQueryPool(const RenderQueryPool*, uint32_t, uint32_t) override
    {
    }

    void writeTimestamp(const RenderQueryPool*, uint32_t) override
    {
    }
};

class TokenResources final : public NativePlumeResources
{
public:
    TokenResources()
    {
        target.colorCount = 2;
        for (std::uint32_t slot = 0; slot < 2; ++slot)
            target.color[slot] = token<RenderTexture>(0x100 + slot);
        target.depth            = token<RenderTexture>(0x200);
        target.framebufferColor = token<RenderFramebuffer>(0x300);
        target.framebufferDepth = token<RenderFramebuffer>(0x400);
        // Target 1 shares the first color texture of target 0.
        shared.colorCount = 1;
        shared.color[0]   = target.color[0];
    }

    const NativePlumeTarget& Target(std::uint32_t id) const override
    {
        return id == 1 ? shared : target;
    }

    const RenderPipelineLayout* Layout(std::uint32_t textureCount) override
    {
        return token<const RenderPipelineLayout>(0x1000 + textureCount);
    }

    const RenderPipeline* Pipeline(const NativeDrawPlan& draw) const override
    {
        return token<const RenderPipeline>(0x2000 + draw.plumePipeline);
    }

    const RenderBuffer* Upload(std::uint32_t buffer) const override
    {
        return token<const RenderBuffer>(0x3000 + 0x100 * buffer);
    }

    NativePlumeTables Tables(const NativeDrawPlan& draw, std::uint32_t recording) override
    {
        tableRequests.emplace_back(recording, draw.tableId);
        return { token<RenderDescriptorSet>(0x4000 + draw.tableId), token<RenderDescriptorSet>(0x5000 + draw.tableId), token<RenderDescriptorSet>(0x6000 + draw.samplerTableId) };
    }

    NativePlumeTarget                                    target, shared;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tableRequests;
};

bool contains(const std::vector<std::string>& log, const std::string& entry)
{
    return std::ranges::find(log, entry) != log.end();
}

std::size_t countOf(const std::vector<std::string>& log, std::string_view prefix)
{
    return static_cast<std::size_t>(std::ranges::count_if(log, [&](const std::string& entry)
                                                          {
                                                              return entry.starts_with(prefix);
                                                          }));
}

// The calls an executor makes for one draw, in its order.
void recordPlan(NativePlumeFrameRecorder& recorder, const NativeDrawPlan& draw)
{
    recorder.SetViewport(draw.viewport);
    recorder.SetScissor(draw.scissor);
    recorder.SetLayout(draw.textureCount);
    recorder.SetPipeline(draw);
    recorder.BindTarget(draw.target, draw.depth);
    recorder.SetStencil(draw.stencilRef);
    recorder.SetTopology();
    recorder.SetVertex(draw);
    recorder.SetIndex(draw);
    for (std::uint32_t slot = 0; slot < 3; ++slot)
        recorder.SetConstants(slot, draw.cbv[slot]);
    if (draw.textureCount)
        recorder.SetTables(draw);
    recorder.Draw(draw);
}

// A recorder over a logging list with a draw plan that sets every kind of bind.
// Reads the open render pass from the log list, as the recorder reads it from a Plume Vulkan list.
class ProbedRecorder final : public NativePlumeFrameRecorder
{
public:
    ProbedRecorder(NativePlumeResources& resources, std::unique_ptr<LogList> list)
    : NativePlumeFrameRecorder(resources, std::move(list))
    {
    }

    // Off, the probe reports the pass open on the bound framebuffer whatever ended it,
    // so only the recorder's own bookkeeping can force a bind.
    bool seesPassEnds = true;

protected:
    const RenderFramebuffer* OpenPassFramebuffer() const noexcept override
    {
        const auto* list = static_cast<const LogList*>(List());
        return seesPassEnds ? list->openPass : list->framebuffer;
    }
};

struct FilterRig
{
    FilterRig()
    {
        auto owned = std::make_unique<LogList>();
        list       = owned.get();
        auto made  = std::make_unique<ProbedRecorder>(resources, std::move(owned));
        probed     = made.get();
        recorder   = std::move(made);
        recorder->SetBindSkips(&skips);
        recorder->SetCallCounts(&counts);
        draw.indexed        = true;
        draw.textureCount   = 2;
        draw.tableId        = 5;
        draw.samplerTableId = 3;
        draw.plumePipeline  = 9;
        draw.vertexStride   = 32;
        draw.indexCount     = 12;
        draw.stencilRef     = 3;
        draw.vertex         = { 256, 96 };
        draw.index          = { 512, 48 };
        draw.viewport       = { 1, 2, 640, 480, 0, 1 };
        draw.scissor        = { 0, 0, 640, 480 };
        for (std::uint32_t slot = 0; slot < 3; ++slot)
            draw.cbv[slot] = { 768 + 256ULL * slot, 64 };
        recorder->Begin();
    }

    // The list's calls for one draw of the plan.
    std::vector<std::string> Record()
    {
        list->log.clear();
        recordPlan(*recorder, draw);
        return list->log;
    }

    TokenResources                            resources;
    LogList*                                  list   = nullptr;
    ProbedRecorder*                           probed = nullptr;
    std::unique_ptr<NativePlumeFrameRecorder> recorder;
    NativeDrawPlan                            draw;
    NativeBindSkips                           skips{};
    NativePlumeCallCounts                     counts{};
};

// What every draw makes: the framebuffer bind and the draw call.
const std::vector<std::string> kAlways{ "setFramebuffer", "drawIndexedInstanced 12" };

} // namespace

TEST_CASE("native_plume_recorder_calls", "[ctest][native-plume-recorder]")
{
    TokenResources           resources;
    auto                     owned = std::make_unique<LogList>();
    auto*                    list  = owned.get();
    NativePlumeFrameRecorder recorder(resources, std::move(owned));
    NativePlumeCallCounts    counts{};
    recorder.SetCallCounts(&counts);

    recorder.Begin();
    recorder.Transition(0, true, true);
    UNSCOPED_INFO("a write transition declares both color slots and the depth once");
    REQUIRE(list->layouts == std::vector<RenderTextureLayout>{ RenderTextureLayout::COLOR_WRITE, RenderTextureLayout::COLOR_WRITE, RenderTextureLayout::DEPTH_WRITE });
    recorder.Transition(0, true, true);
    UNSCOPED_INFO("a repeated transition records nothing");
    REQUIRE(list->layouts.size() == 3);
    recorder.Transition(0, false, false);
    UNSCOPED_INFO("a read transition moves the color slots only");
    REQUIRE(list->layouts.size() == 5);
    REQUIRE(list->layouts[3] == RenderTextureLayout::SHADER_READ);
    recorder.ResetLayoutCache();
    recorder.Transition(0, false, false);
    UNSCOPED_INFO("a reset cache declares again");
    REQUIRE(list->layouts.size() == 7);

    NativeRenderFramePass::Clear clear;
    clear.color        = true;
    clear.colorTargets = 3;
    clear.colorValue   = { 0.25F, 0.0F, 0.0F, 1.0F };
    clear.depth        = true;
    clear.stencil      = true;
    clear.depthValue   = 0.5F;
    clear.stencilValue = 7;
    clear.rectangle    = { 0, 0, 16, 16 };
    list->log.clear();
    recorder.Clear(0, clear);
    UNSCOPED_INFO("a clear issues one color clear per target and one depth-stencil clear");
    REQUIRE(list->log == std::vector<std::string>{ "clearColor 0 0.25 1", "clearColor 1 0.25 1", "clearDepthStencil true true 0.5 7" });

    UNSCOPED_INFO("colorTargets is a slot bitmask: only the named slots clear, and bits past the bound slots are ignored");
    clear.depth = clear.stencil = false;
    clear.colorTargets          = 0b10;
    list->log.clear();
    recorder.Clear(0, clear);
    REQUIRE(list->log == std::vector<std::string>{ "clearColor 1 0.25 1" });
    clear.colorTargets = 0b1101;
    list->log.clear();
    recorder.Clear(0, clear);
    REQUIRE(list->log == std::vector<std::string>{ "clearColor 0 0.25 1" });
    clear.colorTargets = 0;
    list->log.clear();
    recorder.Clear(0, clear);
    REQUIRE(list->log.empty());
    clear.colorTargets = 3;
    clear.depth = clear.stencil = true;

    list->log.clear();
    NativeDrawPlan draw;
    draw.indexed        = true;
    draw.textureCount   = 2;
    draw.tableId        = 5;
    draw.samplerTableId = 3;
    draw.plumePipeline  = 9;
    draw.vertexStride   = 32;
    draw.indexCount     = 12;
    draw.vertex         = { 256, 96 };
    draw.index          = { 512, 48 };
    draw.viewport       = { 1, 2, 640, 480, 0, 1 };
    draw.scissor        = { 0, 0, 640, 480 };
    recorder.BindTarget(0, true);
    UNSCOPED_INFO("a draw with depth binds the depth framebuffer");
    REQUIRE(list->framebuffer == resources.target.framebufferDepth);
    recorder.BindTarget(0, false);
    UNSCOPED_INFO("a draw without depth binds the color framebuffer");
    REQUIRE(list->framebuffer == resources.target.framebufferColor);
    list->log.clear();
    recorder.SetViewport(draw.viewport);
    recorder.SetScissor(draw.scissor);
    recorder.SetLayout(draw.textureCount);
    UNSCOPED_INFO("the pipeline of a plan is its Plume pipeline");
    REQUIRE(recorder.PipelineOf(draw) == 9);
    recorder.SetPipeline(draw);
    recorder.SetStencil(3);
    recorder.SetTopology();
    recorder.SetVertex(draw);
    recorder.SetIndex(draw);
    recorder.SetConstants(1, { 768, 64 });
    recorder.SetTables(draw);
    recorder.Draw(draw);
    draw.indexed = false;
    recorder.Draw(draw);
    const std::vector<std::string> expected{
        "setViewports 1 1 640x480",
        "setScissors 1 0 0 640 480",
        std::format("setGraphicsPipelineLayout {}", 0x1000 + 2),
        std::format("setPipeline {}", 0x2000 + 9),
        "setStencilReference 3",
        "setVertexBuffers 256 96 32",
        "setIndexBuffer 512 48 " + std::to_string(int(RenderFormat::R32_UINT)),
        std::format("setGraphicsRootDescriptor 1 {} 768", 0x3000),
        std::format("setGraphicsDescriptorSet 0 {}", 0x4000 + 5),
        std::format("setGraphicsDescriptorSet 2 {}", 0x5000 + 5),
        std::format("setGraphicsDescriptorSet 3 {}", 0x6000 + 3),
        "drawIndexedInstanced 12",
        "drawInstanced 3",
    };
    UNSCOPED_INFO("a draw records the raw recorder's calls in its order, with the topology call empty");
    REQUIRE(list->log == expected);
    UNSCOPED_INFO("tables are requested with the recording they belong to");
    REQUIRE(resources.tableRequests.size() == 1);
    REQUIRE(resources.tableRequests[0].second == 5);
    const std::uint32_t firstRecording = resources.tableRequests[0].first;

    recorder.End();
    recorder.Begin();
    recorder.SetTables(draw);
    UNSCOPED_INFO("a new recording takes a new epoch");
    REQUIRE(resources.tableRequests.back().first != firstRecording);
    const std::uint32_t      secondRecording = resources.tableRequests.back().first;
    NativePlumeFrameRecorder other(resources, std::make_unique<LogList>());
    other.Begin();
    other.SetTables(draw);
    UNSCOPED_INFO("a second recorder on the same resources never repeats an epoch");
    REQUIRE(resources.tableRequests.back().first != firstRecording);
    REQUIRE(resources.tableRequests.back().first != secondRecording);

    UNSCOPED_INFO("the counters follow the calls");
    CHECK(counts[std::size_t(NativePlumeCall::Begin)] == 2);
    CHECK(counts[std::size_t(NativePlumeCall::End)] == 1);
    CHECK(counts[std::size_t(NativePlumeCall::Barriers)] == 3);
    CHECK(counts[std::size_t(NativePlumeCall::ClearColor)] == 4);
    CHECK(counts[std::size_t(NativePlumeCall::ClearDepthStencil)] == 1);
    CHECK(counts[std::size_t(NativePlumeCall::SetFramebuffer)] == 2);
    CHECK(counts[std::size_t(NativePlumeCall::SetGraphicsDescriptorSet)] == 6);
    CHECK(counts[std::size_t(NativePlumeCall::DrawIndexedInstanced)] == 1);
    CHECK(counts[std::size_t(NativePlumeCall::DrawInstanced)] == 1);
    recorder.SetCallCounts(nullptr);
    recorder.End();
    UNSCOPED_INFO("a recorder without counters counts nothing");
    CHECK(counts[std::size_t(NativePlumeCall::End)] == 1);
}

TEST_CASE("native_plume_recorder_upload_buffer_ids", "[ctest][native-plume-recorder]")
{
    TokenResources           resources;
    auto                     owned = std::make_unique<LogList>();
    auto*                    list  = owned.get();
    NativePlumeFrameRecorder recorder(resources, std::move(owned));
    NativeDrawPlan           draw;
    draw.vertexStride = 32;
    draw.vertex       = { 64, 96, 1 };
    draw.index        = { 128, 48, 2 };
    recorder.Begin();
    recorder.SetVertex(draw);
    recorder.SetIndex(draw);
    recorder.SetConstants(0, { 256, 64, 3 });
    UNSCOPED_INFO("each upload reference resolves the buffer its id names");
    CHECK(list->vertexBuffer == resources.Upload(1));
    CHECK(list->indexBuffer == resources.Upload(2));
    CHECK(list->rootBuffer == resources.Upload(3));
    UNSCOPED_INFO("the offset applies inside the named buffer");
    CHECK(contains(list->log, "setVertexBuffers 64 96 32"));
    CHECK(contains(list->log, "setIndexBuffer 128 48 " + std::to_string(int(RenderFormat::R32_UINT))));

    draw.vertex = { 64, 96 };
    recorder.SetVertex(draw);
    recorder.SetConstants(0, { 256, 64 });
    UNSCOPED_INFO("a reference without an id names the upload arena");
    CHECK(list->vertexBuffer == resources.Upload(0));
    CHECK(list->rootBuffer == resources.Upload(0));
    CHECK(resources.Upload(0) != resources.Upload(1));

    NativeRecorderDrawState state;
    UNSCOPED_INFO("the dedupe key tells the same range in two buffers apart");
    CHECK(state.vertex.Set({ 64, 96, 32, 1 }, true));
    CHECK(!state.vertex.Set({ 64, 96, 32, 1 }, true));
    CHECK(state.vertex.Set({ 64, 96, 32, 0 }, true));
}

TEST_CASE("native_plume_recorder_shared_texture_layout", "[ctest][native-plume-recorder]")
{
    TokenResources           resources;
    auto                     owned = std::make_unique<LogList>();
    auto*                    list  = owned.get();
    NativePlumeFrameRecorder recorder(resources, std::move(owned));
    recorder.Begin();
    recorder.Transition(0, true, false);
    REQUIRE(list->layouts.size() == 2);
    recorder.Transition(1, true, false);
    UNSCOPED_INFO("a target sharing a written texture declares nothing again");
    REQUIRE(list->layouts.size() == 2);
    recorder.Transition(1, false, false);
    UNSCOPED_INFO("reading through the second target moves the shared texture");
    REQUIRE(list->layouts.size() == 3);
    recorder.Transition(0, true, false);
    UNSCOPED_INFO("writing through the first target moves only the texture that read");
    REQUIRE(list->layouts.size() == 4);
    REQUIRE(list->layouts.back() == RenderTextureLayout::COLOR_WRITE);
}

TEST_CASE("native_plume_recorder_skips_repeated_binds", "[ctest][native-plume-recorder]")
{
    FilterRig  rig;
    const auto first = rig.Record();
    UNSCOPED_INFO("the first draw of a recording sets every bind once");
    REQUIRE(first.size() == 15);
    REQUIRE(countOf(first, "setGraphicsRootDescriptor") == 3);
    REQUIRE(countOf(first, "setGraphicsDescriptorSet") == 3);

    UNSCOPED_INFO("a draw that repeats it sets only the framebuffer, which every draw binds, and draws");
    CHECK(rig.Record() == kAlways);
    UNSCOPED_INFO("the resources still see every draw's tables");
    CHECK(rig.resources.tableRequests.size() == 2);

    UNSCOPED_INFO("the call counters count the calls made and the skips count the rest");
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetViewports)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetScissors)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetGraphicsPipelineLayout)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetPipeline)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetStencilReference)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetVertexBuffers)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetIndexBuffer)] == 1);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetGraphicsRootDescriptor)] == 3);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetGraphicsDescriptorSet)] == 3);
    CHECK(rig.counts[std::size_t(NativePlumeCall::SetFramebuffer)] == 2);
    CHECK(rig.counts[std::size_t(NativePlumeCall::DrawIndexedInstanced)] == 2);
    for (std::size_t kind = 0; kind < rig.skips.size(); ++kind)
    {
        UNSCOPED_INFO("bind kind " << kind);
        const bool skippable = kind != std::size_t(NativeBindKind::RenderTargets) && kind != std::size_t(NativeBindKind::Topology);
        CHECK(rig.skips[kind] == (skippable ? 1U : 0U));
    }
}

TEST_CASE("native_plume_recorder_filter_off_forwards_every_bind", "[ctest][native-plume-recorder]")
{
    FilterRig rig;
    rig.recorder->SetStateFiltering(false);
    rig.recorder->Begin();
    const auto first = rig.Record();
    REQUIRE(first.size() == 15);
    UNSCOPED_INFO("without filtering a repeated draw makes every call again");
    CHECK(rig.Record() == first);
    CHECK(rig.skips == NativeBindSkips{});
}

TEST_CASE("native_plume_recorder_changed_bind_is_set_again", "[ctest][native-plume-recorder]")
{
    struct Change
    {
        const char*                          name;
        std::function<void(NativeDrawPlan&)> apply;
        const char*                          call;
        std::size_t                          times;
    };

    const std::vector<Change> changes{
        { "viewport", [](NativeDrawPlan& draw)
          {
              draw.viewport.Width = 320;
          },
          "setViewports",
          1 },
        { "scissor", [](NativeDrawPlan& draw)
          {
              draw.scissor.right = 320;
          },
          "setScissors",
          1 },
        { "pipeline", [](NativeDrawPlan& draw)
          {
              draw.plumePipeline = 10;
          },
          "setPipeline",
          1 },
        { "stencil reference", [](NativeDrawPlan& draw)
          {
              draw.stencilRef = 4;
          },
          "setStencilReference",
          1 },
        { "vertex offset", [](NativeDrawPlan& draw)
          {
              draw.vertex.offset = 1024;
          },
          "setVertexBuffers",
          1 },
        { "vertex stride", [](NativeDrawPlan& draw)
          {
              draw.vertexStride = 16;
          },
          "setVertexBuffers",
          1 },
        { "vertex buffer", [](NativeDrawPlan& draw)
          {
              draw.vertex.buffer = 1;
          },
          "setVertexBuffers",
          1 },
        { "index range", [](NativeDrawPlan& draw)
          {
              draw.index.offset = 1024;
          },
          "setIndexBuffer",
          1 },
        { "index buffer", [](NativeDrawPlan& draw)
          {
              draw.index.buffer = 1;
          },
          "setIndexBuffer",
          1 },
        { "one constant range", [](NativeDrawPlan& draw)
          {
              draw.cbv[1].offset += 256;
          },
          "setGraphicsRootDescriptor",
          1 },
        { "one constant buffer", [](NativeDrawPlan& draw)
          {
              draw.cbv[2].buffer = 1;
          },
          "setGraphicsRootDescriptor",
          1 },
        { "view table", [](NativeDrawPlan& draw)
          {
              draw.tableId = 6;
          },
          "setGraphicsDescriptorSet",
          3 },
        { "sampler table", [](NativeDrawPlan& draw)
          {
              draw.samplerTableId = 4;
          },
          "setGraphicsDescriptorSet",
          3 },
    };
    for (const auto& change : changes)
    {
        UNSCOPED_INFO("changed: " << change.name);
        FilterRig rig;
        rig.Record();
        change.apply(rig.draw);
        const auto log = rig.Record();
        CHECK(log.size() == kAlways.size() + change.times);
        CHECK(countOf(log, change.call) == change.times);
        UNSCOPED_INFO("the other binds stay skipped, and the changed one is tracked again");
        CHECK(rig.Record() == kAlways);
    }
}

TEST_CASE("native_plume_recorder_layout_change_drops_root_arguments", "[ctest][native-plume-recorder]")
{
    FilterRig rig;
    rig.Record();
    rig.draw.textureCount = 3;
    const auto log        = rig.Record();
    UNSCOPED_INFO("a different layout sets the root descriptors and tables again even though their values repeat");
    CHECK(countOf(log, "setGraphicsPipelineLayout") == 1);
    CHECK(countOf(log, "setGraphicsRootDescriptor") == 3);
    CHECK(countOf(log, "setGraphicsDescriptorSet") == 3);
    CHECK(countOf(log, "setViewports") == 0);
    CHECK(countOf(log, "setPipeline") == 0);
    CHECK(rig.Record() == kAlways);

    UNSCOPED_INFO("a draw without textures changes the layout and sets no tables; the next textured draw sets them");
    rig.draw.textureCount = 0;
    const auto bare       = rig.Record();
    CHECK(countOf(bare, "setGraphicsPipelineLayout") == 1);
    CHECK(countOf(bare, "setGraphicsRootDescriptor") == 3);
    CHECK(countOf(bare, "setGraphicsDescriptorSet") == 0);
    rig.draw.textureCount = 3;
    const auto textured   = rig.Record();
    CHECK(countOf(textured, "setGraphicsPipelineLayout") == 1);
    CHECK(countOf(textured, "setGraphicsRootDescriptor") == 3);
    CHECK(countOf(textured, "setGraphicsDescriptorSet") == 3);
}

TEST_CASE("native_plume_recorder_framebuffer_change_drops_viewport", "[ctest][native-plume-recorder]")
{
    FilterRig rig;
    rig.Record();
    UNSCOPED_INFO("a repeated framebuffer is no change");
    CHECK(rig.Record() == kAlways);
    rig.draw.depth = true;
    UNSCOPED_INFO("the viewport and scissor are set before the bind, so the draw that changes the framebuffer skips them");
    CHECK(rig.Record() == kAlways);
    UNSCOPED_INFO("the next draw sets them again; nothing else was dropped");
    const auto after = rig.Record();
    CHECK(after.size() == kAlways.size() + 2);
    CHECK(countOf(after, "setViewports") == 1);
    CHECK(countOf(after, "setScissors") == 1);
    CHECK(rig.Record() == kAlways);
}

TEST_CASE("native_plume_recorder_state_is_dropped_by_list_commands", "[ctest][native-plume-recorder]")
{
    struct Disturbance
    {
        const char*                     name;
        std::function<void(FilterRig&)> apply;
    };

    const std::vector<Disturbance> disturbances{
        { "a new recording", [](FilterRig& rig)
          {
              rig.recorder->End();
              rig.recorder->Begin();
          } },
        { "a recording begun over an open one", [](FilterRig& rig)
          {
              rig.recorder->Begin();
          } },
        { "a clear", [](FilterRig& rig)
          {
              NativeRenderFramePass::Clear clear;
              clear.color        = true;
              clear.colorTargets = 1;
              clear.rectangle    = { 0, 0, 16, 16 };
              rig.recorder->Clear(0, clear);
          } },
        { "a clear that clears nothing", [](FilterRig& rig)
          {
              rig.recorder->Clear(0, {});
          } },
        { "a helper command on the list", [](FilterRig& rig)
          {
              const RenderViewport helper(0.0F, 0.0F, 8.0F, 8.0F, 0.0F, 1.0F);
              rig.recorder->CommandList().setViewports(&helper, 1);
          } },
        { "a list handed out and not used", [](FilterRig& rig)
          {
              (void)rig.recorder->CommandList();
          } },
    };
    for (const auto& disturbance : disturbances)
    {
        UNSCOPED_INFO("after " << disturbance.name);
        FilterRig  rig;
        const auto full = rig.Record();
        REQUIRE(rig.Record() == kAlways);
        disturbance.apply(rig);
        UNSCOPED_INFO("the draw sets all of its state again");
        CHECK(rig.Record() == full);
        CHECK(rig.Record() == kAlways);
    }

    UNSCOPED_INFO("a transition leaves the draw state alone");
    FilterRig rig;
    rig.Record();
    rig.recorder->Transition(0, false, false);
    CHECK(rig.Record() == kAlways);
}

TEST_CASE("native_plume_recorder_framebuffer_dedupe", "[ctest][native-plume-recorder]")
{
    const std::vector<std::string> drawOnly{ "drawIndexedInstanced 12" };
    FilterRig                      rig;
    rig.recorder->SetFramebufferDedupe(true);
    rig.recorder->Begin();
    const auto full = rig.Record();
    REQUIRE(countOf(full, "setFramebuffer") == 1);
    UNSCOPED_INFO("a repeated framebuffer is not bound again while its pass is open, and nothing else changes");
    CHECK(rig.Record() == drawOnly);
    CHECK(rig.Record() == drawOnly);
    CHECK(rig.skips[std::size_t(NativeBindKind::RenderTargets)] == 2);

    UNSCOPED_INFO("a transition that emits a barrier ends the pass, so the next draw binds the framebuffer again");
    rig.recorder->Transition(0, true, false);
    REQUIRE(countOf(rig.list->log, "barriers") == 1);
    CHECK(rig.Record() == kAlways);
    CHECK(rig.Record() == drawOnly);
    UNSCOPED_INFO("a transition with nothing to declare emits no barrier and keeps it");
    rig.recorder->Transition(0, true, false);
    CHECK(rig.Record() == drawOnly);

    UNSCOPED_INFO("a different framebuffer is bound and drops the viewport and scissor as without the option");
    rig.draw.depth = true;
    CHECK(rig.Record() == kAlways);
    const auto after = rig.Record();
    CHECK(countOf(after, "setViewports") == 1);
    CHECK(countOf(after, "setScissors") == 1);
    CHECK(countOf(after, "setFramebuffer") == 0);
    CHECK(rig.Record() == drawOnly);
    rig.draw.depth = false;

    // Each is checked with a probe that still reports the pass open, so the
    // recorder's own bookkeeping forces the bind.
    const std::vector<std::pair<const char*, std::function<void(FilterRig&)>>> drops{
        { "a barrier", [](FilterRig& subject)
          {
              subject.recorder->Transition(0, true, false);
          } },
        { "a clear", [](FilterRig& subject)
          {
              subject.recorder->Clear(0, {});
          } },
        { "the list's end and a new recording", [](FilterRig& subject)
          {
              subject.recorder->End();
              subject.recorder->Begin();
          } },
        { "a list handed out for copies", [](FilterRig& subject)
          {
              NativePlumeCopyRecorder copies(subject.recorder->CommandList());
              copies.CopyTextureToBuffer({ { token<RenderTexture>(0x100) }, { token<RenderBuffer>(0x900) }, { 0, 4, 4, 1, 16, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
          } },
        { "a list handed out", [](FilterRig& subject)
          {
              (void)subject.recorder->CommandList();
          } },
        { "filtering turned back on", [](FilterRig& subject)
          {
              subject.recorder->SetStateFiltering(true);
          } },
    };
    for (const auto& [name, apply] : drops)
    {
        UNSCOPED_INFO("after " << name);
        FilterRig other;
        other.probed->seesPassEnds = false;
        other.recorder->SetFramebufferDedupe(true);
        other.recorder->Begin();
        other.Record();
        REQUIRE(other.Record() == drawOnly);
        apply(other);
        const auto next = other.Record();
        CHECK(countOf(next, "setFramebuffer") == 1);
        CHECK(other.list->framebuffer == token<RenderFramebuffer>(0x300));
        CHECK(other.Record() == drawOnly);
    }

    // A list kept from an earlier handout records past the recorder's
    // bookkeeping; the open pass the list reports then forces the bind.
    const std::vector<std::pair<const char*, std::function<void(RenderCommandList&)>>> retained{
        { "binds another framebuffer", [](RenderCommandList& raw)
          {
              raw.setFramebuffer(token<RenderFramebuffer>(0x400));
          } },
        { "binds another framebuffer and draws", [](RenderCommandList& raw)
          {
              raw.setFramebuffer(token<RenderFramebuffer>(0x400));
              raw.drawInstanced(3, 1, 0, 0);
          } },
        { "copies", [](RenderCommandList& raw)
          {
              raw.copyTextureRegion(RenderTextureCopyLocation::Subresource(token<RenderTexture>(0x100)), RenderTextureCopyLocation::Subresource(token<RenderTexture>(0x101)));
          } },
        { "copies a buffer", [](RenderCommandList& raw)
          {
              raw.copyBufferRegion({ token<RenderBuffer>(0x900), 0 }, { token<RenderBuffer>(0x901), 0 }, 16);
          } },
        { "emits a barrier", [](RenderCommandList& raw)
          {
              raw.barriers(RenderBarrierStage::COPY, nullptr, 0, nullptr, 0);
          } },
        { "ends", [](RenderCommandList& raw)
          {
              raw.end();
          } },
    };
    for (const auto& [name, apply] : retained)
    {
        UNSCOPED_INFO("after a retained list " << name);
        FilterRig other;
        other.recorder->SetFramebufferDedupe(true);
        other.recorder->Begin();
        auto& raw = other.recorder->CommandList();
        other.Record();
        REQUIRE(other.Record() == drawOnly);
        apply(raw);
        other.list->log.clear();
        const auto next = other.Record();
        CHECK(countOf(next, "setFramebuffer") == 1);
        CHECK(other.list->framebuffer == token<RenderFramebuffer>(0x300));
        CHECK(other.Record() == drawOnly);
    }

    UNSCOPED_INFO("a bind repeated before any draw opened the pass is not skipped");
    FilterRig closed;
    closed.recorder->SetFramebufferDedupe(true);
    closed.recorder->Begin();
    closed.recorder->BindTarget(0, false);
    closed.recorder->BindTarget(0, false);
    CHECK(countOf(closed.list->log, "setFramebuffer") == 2);

    UNSCOPED_INFO("a target without a color framebuffer binds no framebuffer after a barrier, never a skip of null");
    FilterRig depthOnly;
    depthOnly.resources.target.framebufferColor = nullptr;
    depthOnly.recorder->SetFramebufferDedupe(true);
    depthOnly.recorder->Begin();
    depthOnly.draw.depth = true;
    depthOnly.Record();
    REQUIRE(depthOnly.list->framebuffer == token<RenderFramebuffer>(0x400));
    depthOnly.list->log.clear();
    depthOnly.recorder->Transition(0, true, true);
    REQUIRE(countOf(depthOnly.list->log, "barriers") == 1);
    depthOnly.recorder->BindTarget(0, false);
    CHECK(countOf(depthOnly.list->log, "setFramebuffer") == 1);
    CHECK(depthOnly.list->framebuffer == nullptr);

    UNSCOPED_INFO("with filtering off every draw binds the framebuffer and sets everything");
    FilterRig unfiltered;
    unfiltered.recorder->SetFramebufferDedupe(true);
    unfiltered.recorder->SetStateFiltering(false);
    unfiltered.recorder->Begin();
    const auto first = unfiltered.Record();
    CHECK(unfiltered.Record() == first);

    UNSCOPED_INFO("with the option off every draw binds the framebuffer");
    FilterRig off;
    off.Record();
    CHECK(off.Record() == kAlways);
    CHECK(off.skips[std::size_t(NativeBindKind::RenderTargets)] == 0);

    UNSCOPED_INFO("on a list that is not a Plume Vulkan list the default probe reports no open pass");
    TokenResources           tokens;
    auto                     owned = std::make_unique<LogList>();
    auto*                    log   = owned.get();
    NativePlumeFrameRecorder plain(tokens, std::move(owned));
    plain.SetFramebufferDedupe(true);
    plain.Begin();
    NativeDrawPlan draw = rig.draw;
    recordPlan(plain, draw);
    recordPlan(plain, draw);
    CHECK(countOf(log->log, "setFramebuffer") == 2);
}

TEST_CASE("native_plume_copy_recorder_calls", "[ctest][native-plume-recorder]")
{
    LogList                 list;
    NativePlumeCopyRecorder copies(list);
    NativeTextureRef        texture{ token<RenderTexture>(0x100) };
    NativeBufferRef         buffer{ token<RenderBuffer>(0x200) };

    for (const auto& [use, layout] : { std::pair{ NativeTextureUse::Common, RenderTextureLayout::GENERAL },
                                       std::pair{ NativeTextureUse::ColorTarget, RenderTextureLayout::COLOR_WRITE },
                                       std::pair{ NativeTextureUse::DepthWrite, RenderTextureLayout::DEPTH_WRITE },
                                       std::pair{ NativeTextureUse::ShaderRead, RenderTextureLayout::SHADER_READ },
                                       std::pair{ NativeTextureUse::PixelShaderRead, RenderTextureLayout::SHADER_READ },
                                       std::pair{ NativeTextureUse::CopySource, RenderTextureLayout::COPY_SOURCE },
                                       std::pair{ NativeTextureUse::CopyDestination, RenderTextureLayout::COPY_DEST },
                                       std::pair{ NativeTextureUse::Present, RenderTextureLayout::PRESENT } })
    {
        list.layouts.clear();
        copies.TransitionTexture(texture, NativeTextureUse::Common, use);
        UNSCOPED_INFO("texture use " << int(use));
        REQUIRE(list.layouts == std::vector<RenderTextureLayout>{ layout });
    }
    copies.TransitionBuffer(buffer, NativeBufferUse::CopyDestination, NativeBufferUse::CopySource);
    copies.TransitionBuffer(buffer, NativeBufferUse::CopySource, NativeBufferUse::CopyDestination);
    UNSCOPED_INFO("a buffer is written only as a copy destination");
    REQUIRE(list.bufferAccess == std::vector<RenderBufferAccessBits>{ RenderBufferAccess::READ, RenderBufferAccess::WRITE });
    UNSCOPED_INFO("a buffer barrier names the copy stage, the only one that maps to copy states");
    REQUIRE(list.bufferStages == std::vector<RenderBarrierStages>{ RenderBarrierStage::COPY, RenderBarrierStage::COPY });

    list.log.clear();
    copies.CopyBuffer({ { token<RenderBuffer>(0x300) }, buffer, 64, 128, 256 });
    REQUIRE(list.log == std::vector<std::string>{ "copyBufferRegion 64 128 256" });

    // A 256-byte row of Rgba8 is 64 texels; of Bc1 (8-byte blocks of 4 texels) it is 128.
    NativeBufferTextureCopy toBuffer{ texture, buffer, { 512, 64, 32, 1, 256, NativeTextureFormat::Rgba8 }, 0, 5, 6 };
    copies.CopyTextureToBuffer(toBuffer);
    UNSCOPED_INFO("a readback names the buffer footprint as destination and the subresource as source");
    REQUIRE(list.copyDestination.type == RenderTextureCopyType::PLACED_FOOTPRINT);
    REQUIRE(list.copyDestination.buffer == buffer.object);
    CHECK(list.copyDestination.placedFootprint.format == RenderFormat::R8G8B8A8_UNORM);
    CHECK(list.copyDestination.placedFootprint.rowWidth == 64);
    CHECK(list.copyDestination.placedFootprint.width == 64);
    CHECK(list.copyDestination.placedFootprint.height == 32);
    CHECK(list.copyDestination.placedFootprint.offset == 512);
    REQUIRE(list.copySource.type == RenderTextureCopyType::SUBRESOURCE);
    CHECK(list.copySource.texture == texture.object);
    CHECK(list.copySource.subresource.mipLevel == 0);
    CHECK(list.copyX == 0);

    NativeBufferTextureCopy toTexture{ texture, buffer, { 1024, 128, 64, 1, 256, NativeTextureFormat::Bc1 }, 0, 8, 12 };
    copies.CopyBufferToTexture(toTexture);
    UNSCOPED_INFO("an upload names the subresource as destination at the copy's texel");
    REQUIRE(list.copyDestination.type == RenderTextureCopyType::SUBRESOURCE);
    CHECK(list.copyDestination.texture == texture.object);
    REQUIRE(list.copySource.type == RenderTextureCopyType::PLACED_FOOTPRINT);
    CHECK(list.copySource.placedFootprint.format == RenderFormat::BC1_UNORM);
    CHECK(list.copySource.placedFootprint.rowWidth == 128);
    CHECK(list.copyX == 8);
    CHECK(list.copyY == 12);

    UNSCOPED_INFO("a subresource past the first is refused by name and records nothing");
    CHECK(copies.Refusal() == nullptr);
    const auto before = list.log.size();
    copies.CopyTextureToBuffer({ texture, buffer, { 0, 64, 32, 1, 256, NativeTextureFormat::Rgba8 }, 7, 0, 0 });
    copies.CopyBufferToTexture({ texture, buffer, { 0, 64, 32, 1, 256, NativeTextureFormat::Rgba8 }, 1, 0, 0 });
    CHECK(list.log.size() == before);
    REQUIRE(copies.Refusal() != nullptr);
    CHECK(std::string(copies.Refusal()) == "texture subresource copy");

    UNSCOPED_INFO("with the mip count a linear subresource splits into its mip and array slice");
    // A texture of 5 mips and 3 slices: index 7 is slice 1, mip 2.
    NativeBufferTextureCopy slice{ texture, buffer, { 96, 16, 8, 1, 256, NativeTextureFormat::Rgba8 }, 7, 0, 0, 5 };
    copies.CopyTextureToBuffer(slice);
    REQUIRE(list.copySource.type == RenderTextureCopyType::SUBRESOURCE);
    CHECK(list.copySource.subresource.mipLevel == 2);
    CHECK(list.copySource.subresource.arrayIndex == 1);
    CHECK(list.copyDestination.placedFootprint.width == 16);
    CHECK(list.copyDestination.placedFootprint.offset == 96);
    copies.CopyBufferToTexture(slice);
    REQUIRE(list.copyDestination.type == RenderTextureCopyType::SUBRESOURCE);
    CHECK(list.copyDestination.subresource.mipLevel == 2);
    CHECK(list.copyDestination.subresource.arrayIndex == 1);
    slice.subresource = 14;
    copies.CopyBufferToTexture(slice);
    CHECK(list.copyDestination.subresource.mipLevel == 4);
    CHECK(list.copyDestination.subresource.arrayIndex == 2);
    slice.subresource = 4;
    copies.CopyTextureToBuffer(slice);
    CHECK(list.copySource.subresource.mipLevel == 4);
    CHECK(list.copySource.subresource.arrayIndex == 0);
    UNSCOPED_INFO("the first subresource never needs the mip count, and a mip count of one is slices only");
    slice.subresource = 0;
    slice.mipLevels   = 0;
    copies.CopyTextureToBuffer(slice);
    CHECK(list.copySource.subresource.mipLevel == 0);
    CHECK(list.copySource.subresource.arrayIndex == 0);
    slice.subresource = 3;
    slice.mipLevels   = 1;
    copies.CopyTextureToBuffer(slice);
    CHECK(list.copySource.subresource.mipLevel == 0);
    CHECK(list.copySource.subresource.arrayIndex == 3);

    UNSCOPED_INFO("a copy that names its true image extent hands it to Plume while the layout keeps the buffer rows");
    // The 2x2 mip of a Bc1 texture: its buffer layout is one 4x4 block.
    NativeBufferTextureCopy tiny{ texture, buffer, { 512, 4, 4, 1, 256, NativeTextureFormat::Bc1 }, 2, 0, 0, 3, 2, 2 };
    copies.CopyBufferToTexture(tiny);
    REQUIRE(list.copySource.type == RenderTextureCopyType::PLACED_FOOTPRINT);
    CHECK(list.copySource.placedFootprint.width == 2);
    CHECK(list.copySource.placedFootprint.height == 2);
    CHECK(list.copySource.placedFootprint.rowWidth == 128);
    CHECK(list.copySource.placedFootprint.offset == 512);
    CHECK(list.copyDestination.subresource.mipLevel == 2);
    copies.CopyTextureToBuffer(tiny);
    REQUIRE(list.copyDestination.type == RenderTextureCopyType::PLACED_FOOTPRINT);
    CHECK(list.copyDestination.placedFootprint.width == 2);
    CHECK(list.copyDestination.placedFootprint.height == 2);
    CHECK(list.copyDestination.placedFootprint.rowWidth == 128);
    UNSCOPED_INFO("each extent falls back to the layout's on its own when it is zero");
    tiny.imageHeight = 0;
    copies.CopyBufferToTexture(tiny);
    CHECK(list.copySource.placedFootprint.width == 2);
    CHECK(list.copySource.placedFootprint.height == 4);
    tiny.imageWidth  = 0;
    tiny.imageHeight = 3;
    copies.CopyTextureToBuffer(tiny);
    CHECK(list.copyDestination.placedFootprint.width == 4);
    CHECK(list.copyDestination.placedFootprint.height == 3);

    copies.CopyTexture({ { token<RenderTexture>(0x400) }, texture, 2, 4 });
    CHECK(list.copyDestination.texture == token<RenderTexture>(0x400));
    CHECK(list.copySource.texture == texture.object);
    CHECK(list.copyX == 2);
    CHECK(list.copyY == 4);
}

TEST_CASE("native_plume_recorder_discard_forgets_layouts", "[ctest][native-plume-recorder]")
{
    TokenResources           resources;
    auto                     owned = std::make_unique<LogList>();
    auto*                    list  = owned.get();
    NativePlumeFrameRecorder recorder(resources, std::move(owned));
    NativePlumeCopyRecorder  copies(*list, [&]
                                    {
                                       recorder.ResetLayoutCache();
                                    });
    const NativeTextureRef   texture{ token<RenderTexture>(0x500) };
    const NativeBufferRef    buffer{ token<RenderBuffer>(0x600) };

    recorder.Begin();
    recorder.Transition(0, true, true);
    const auto declared = list->layouts.size();
    REQUIRE(declared == 3);
    recorder.End();
    copies.CopyTextureToBuffer({ texture, buffer, { 0, 64, 32, 1, 256, NativeTextureFormat::Rgba8 }, 3, 0, 0 });
    REQUIRE(copies.Refusal() != nullptr);

    recorder.Begin();
    recorder.Transition(0, true, true);
    UNSCOPED_INFO("a retry after a refused copy declares the layouts again");
    CHECK(list->layouts.size() == declared * 2);
    recorder.End();
}

TEST_CASE("native_plume_objects_pure", "[ctest][native-plume-recorder]")
{
    UNSCOPED_INFO("swizzle values");
    CHECK(NativePlumeSwizzle(0) == RenderSwizzle::R);
    CHECK(NativePlumeSwizzle(3) == RenderSwizzle::A);
    CHECK(NativePlumeSwizzle(4) == RenderSwizzle::ZERO);
    CHECK(NativePlumeSwizzle(5) == RenderSwizzle::ONE);

    NativeDrawReplaySampler sampler;
    sampler.minLinear  = true;
    sampler.magLinear  = false;
    sampler.mipLinear  = true;
    sampler.anisotropy = 3;
    sampler.border     = { 1.0F, 1.0F, 1.0F, 1.0F };
    sampler.maxLod     = 0.0F;
    auto result        = MakeNativePlumeSamplerDesc(sampler);
    UNSCOPED_INFO("sampler fields");
    CHECK(result.refusal == nullptr);
    CHECK(result.desc.minFilter == RenderFilter::LINEAR);
    CHECK(result.desc.magFilter == RenderFilter::NEAREST);
    CHECK(result.desc.mipmapMode == RenderMipmapMode::LINEAR);
    CHECK(result.desc.anisotropyEnabled);
    CHECK(result.desc.maxAnisotropy == 4);
    CHECK(result.desc.borderColor == RenderBorderColor::OPAQUE_WHITE);
    UNSCOPED_INFO("maxLod zero stays zero, which clamps to mip zero as in the raw executor");
    CHECK(result.desc.maxLOD == 0.0F);

    UNSCOPED_INFO("anisotropy is on for every nonzero value, as in the raw executor");
    sampler.anisotropy = 1;
    result             = MakeNativePlumeSamplerDesc(sampler);
    CHECK(result.desc.anisotropyEnabled);
    CHECK(result.desc.maxAnisotropy == 1);
    sampler.anisotropy = 0;
    result             = MakeNativePlumeSamplerDesc(sampler);
    CHECK(!result.desc.anisotropyEnabled);

    const std::array<std::pair<std::array<float, 4>, RenderBorderColor>, 3> exact{ { { { 0, 0, 0, 0 }, RenderBorderColor::TRANSPARENT_BLACK }, { { 0, 0, 0, 1 }, RenderBorderColor::OPAQUE_BLACK }, { { 1, 1, 1, 1 }, RenderBorderColor::OPAQUE_WHITE } } };
    for (const auto& [border, color] : exact)
    {
        sampler.border = border;
        result         = MakeNativePlumeSamplerDesc(sampler);
        UNSCOPED_INFO("border " << border[0] << border[1] << border[2] << border[3]);
        CHECK(result.refusal == nullptr);
        CHECK(result.desc.borderColor == color);
    }
    UNSCOPED_INFO("a border Plume cannot name is refused by name");
    for (const std::array<float, 4> border : { std::array<float, 4>{ 0.5F, 0, 0.5F, 0 }, std::array<float, 4>{ 1, 1, 1, 0 }, std::array<float, 4>{ 0, 0, 0, 0.5F } })
    {
        sampler.border = border;
        result         = MakeNativePlumeSamplerDesc(sampler);
        REQUIRE(result.refusal != nullptr);
        CHECK(std::string(result.refusal) == "sampler border color");
    }
}

TEST_CASE("native_plume_formats_match_backend_table", "[ctest][native-plume-recorder]")
{
    for (std::size_t index = 0; index < kNativeResourceFormats.size(); ++index)
        CHECK(NativePlumeResourceFormat(static_cast<NativeTextureFormat>(index)) == NativeResourceFormatPlume(static_cast<NativeTextureFormat>(index)));
    for (std::size_t index = 0; index < kNativeTargetFormats.size(); ++index)
        CHECK(NativePlumeTargetFormat(static_cast<NativeDrawReplayTargetFormat>(index)) == NativeTargetFormatPlume(static_cast<NativeDrawReplayTargetFormat>(index)));
    CHECK(NativePlumeDepthFormat(NativeDepthFormat::D24S8) == NativeDepthFormatPlume(NativeDepthFormat::D24S8));
    for (std::size_t index = 0; index < kNativeBlendFactors.size(); ++index)
        CHECK(NativePlumeBlendFactor(static_cast<NativeDrawReplayBlendFactor>(index)) == NativeBlendFactorPlume(static_cast<NativeDrawReplayBlendFactor>(index)));
    for (std::size_t index = 0; index < kNativeBlendOps.size(); ++index)
        CHECK(NativePlumeBlendOp(static_cast<NativeDrawReplayBlendOp>(index)) == NativeBlendOpPlume(static_cast<NativeDrawReplayBlendOp>(index)));
    CHECK(kNativePlumeResourceFormats.size() == kNativeResourceFormats.size());
    CHECK(kNativePlumeTargetFormats.size() == kNativeTargetFormats.size());
    CHECK(kNativePlumeBlendFactors.size() == kNativeBlendFactors.size());
    CHECK(kNativePlumeBlendOps.size() == kNativeBlendOps.size());
}

namespace
{

bool deviceEnabled(std::string& why)
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
    {
        why = "Set REREVVED_TEST_NATIVE_D3D12=1 to run the Plume device checks";
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        why = "No D3D12 device; the Plume device checks did not run";
        return false;
    }
    return true;
}

class OneTarget final : public NativePlumeResources
{
public:
    const NativePlumeTarget& Target(std::uint32_t) const override
    {
        return target;
    }

    const RenderPipelineLayout* Layout(std::uint32_t) override
    {
        return nullptr;
    }

    const RenderPipeline* Pipeline(const NativeDrawPlan&) const override
    {
        return nullptr;
    }

    const RenderBuffer* Upload(std::uint32_t) const override
    {
        return nullptr;
    }

    NativePlumeTables Tables(const NativeDrawPlan&, std::uint32_t) override
    {
        return {};
    }

    NativePlumeTarget target;
};

} // namespace

TEST_CASE("native_plume_recorder_clear_readback", "[ctest][native-plume-recorder][native_gpu][timeout-120]")
{
    std::string why;
    if (!deviceEnabled(why))
        SKIP(why);
    auto iface = CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);

    // The neutral descriptions become Plume objects.
    constexpr std::uint32_t kSize = 64;
    NativeTextureDesc       colorDesc;
    colorDesc.width         = kSize;
    colorDesc.height        = kSize;
    colorDesc.format        = NativeTextureFormat::Rgba8;
    colorDesc.usage         = kNativeTextureColorTarget | kNativeTextureCopySource;
    colorDesc.initialUse    = NativeTextureInitialUse::ColorTarget;
    colorDesc.hasClearColor = true;
    colorDesc.clearColor    = { 0.0F, 0.0F, 0.0F, 0.0F };
    auto color              = CreateNativePlumeTexture(*device, colorDesc);
    REQUIRE(color.object);

    NativeTextureDesc depthDesc;
    depthDesc.width  = kSize;
    depthDesc.height = kSize;
    depthDesc.format = NativeTextureFormat::Depth24Stencil8;
    depthDesc.usage  = kNativeTextureDepthTarget;
    auto depth       = CreateNativePlumeTexture(*device, depthDesc);
    REQUIRE(depth.object);

    NativeBufferDesc readbackDesc;
    readbackDesc.size   = std::uint64_t(kSize) * kSize * 4;
    readbackDesc.usage  = kNativeBufferCopyDest;
    readbackDesc.memory = NativeBufferMemory::Readback;
    auto readback       = CreateNativePlumeBuffer(*device, readbackDesc);
    REQUIRE(readback.object);
    NativeBufferDesc uploadDesc;
    uploadDesc.size   = 4096;
    uploadDesc.usage  = kNativeUploadBufferUsage;
    uploadDesc.memory = NativeBufferMemory::Upload;
    REQUIRE(CreateNativePlumeBuffer(*device, uploadDesc).object);
    NativeBufferDesc localDesc;
    localDesc.size   = 4096;
    localDesc.usage  = kNativeBufferCopyDest;
    localDesc.memory = NativeBufferMemory::DeviceLocal;
    REQUIRE(CreateNativePlumeBuffer(*device, localDesc).object);

    UNSCOPED_INFO("a castable guest-word texture is created where the device can cast formats and refused by name where it cannot");
    NativeTextureDesc castable = colorDesc;
    castable.castable          = true;
    const auto castTexture     = CreateNativePlumeTexture(*device, castable);
    if (device->getCapabilities().castableFormats)
    {
        CHECK(castTexture.object);
        CHECK(castTexture.refusal == nullptr);
    }
    else
    {
        REQUIRE(!castTexture.object);
        REQUIRE(castTexture.refusal != nullptr);
        CHECK(std::string(castTexture.refusal) == "castable texture formats");
    }

    UNSCOPED_INFO("an alignment request and a target with mips or slices are refused by name");
    NativeTextureDesc aligned = colorDesc;
    aligned.alignment         = 65536;
    CHECK(std::string(CreateNativePlumeTexture(*device, aligned).refusal) == "texture placement alignment");
    NativeTextureDesc mipped = colorDesc;
    mipped.mipLevels         = 3;
    CHECK(std::string(CreateNativePlumeTexture(*device, mipped).refusal) == "render target array or mip chain");
    NativeTextureDesc sliced = depthDesc;
    sliced.arraySize         = 2;
    CHECK(std::string(CreateNativePlumeTexture(*device, sliced).refusal) == "render target array or mip chain");

    const RenderTexture* colors[1]   = { color.object.get() };
    auto                 framebuffer = device->createFramebuffer(RenderFramebufferDesc(colors, 1, depth.object.get()));
    REQUIRE(framebuffer);

    OneTarget resources;
    resources.target.colorCount       = 1;
    resources.target.color[0]         = color.object.get();
    resources.target.depth            = depth.object.get();
    resources.target.framebufferColor = framebuffer.get();
    resources.target.framebufferDepth = framebuffer.get();

    auto queue = device->createCommandQueue(RenderCommandListType::DIRECT);
    REQUIRE(queue);
    NativePlumeFrameRecorder recorder(resources, queue->createCommandList());
    NativePlumeCopyRecorder  copies(recorder.CommandList());

    NativeRenderFramePass::Clear clear;
    clear.color      = true;
    clear.depth      = true;
    clear.colorValue = { 1.0F, 0.0F, 1.0F, 1.0F };
    clear.rectangle  = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    recorder.Begin();
    recorder.Transition(0, true, true);
    recorder.BindTarget(0, true);
    recorder.Clear(0, clear);
    copies.TransitionTexture({ color.object.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
    copies.CopyTextureToBuffer({ { color.object.get() }, { readback.object.get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
    recorder.End();

    auto        fence     = device->createCommandFence();
    const auto* lists     = recorder.List();
    const auto  submitted = queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get());
    REQUIRE(submitted.status == RenderSubmitStatus::SUBMITTED);
    const auto waited = queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL);
    REQUIRE(waited.status == RenderWaitStatus::SIGNALED);

    const auto* bytes = static_cast<const std::uint8_t*>(readback.object->map());
    REQUIRE(bytes);
    std::size_t wrong = 0;
    for (std::size_t texel = 0; texel < std::size_t(kSize) * kSize; ++texel)
    {
        const std::uint8_t* pixel = bytes + texel * 4;
        if (pixel[0] != 255 || pixel[1] != 0 || pixel[2] != 255 || pixel[3] != 255)
            ++wrong;
    }
    readback.object->unmap();
    UNSCOPED_INFO("every texel of the cleared target reads back as the clear color");
    CHECK(wrong == 0);
}

TEST_CASE("native_plume_recorder_clear_mask_readback", "[ctest][native-plume-recorder][native_gpu][timeout-120]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);

    constexpr std::uint32_t kSize = 64;
    static_assert(kSize * 4 % 256 == 0, "D3D12 copies need a 256-byte row pitch");
    constexpr std::uint32_t kTargets = 4;
    NativeTextureDesc       colorDesc;
    colorDesc.width         = kSize;
    colorDesc.height        = kSize;
    colorDesc.format        = NativeTextureFormat::Rgba8;
    colorDesc.usage         = kNativeTextureColorTarget | kNativeTextureCopySource;
    colorDesc.initialUse    = NativeTextureInitialUse::ColorTarget;
    colorDesc.hasClearColor = true;
    colorDesc.clearColor    = { 0.0F, 0.0F, 0.0F, 0.0F };
    NativeBufferDesc readbackDesc;
    readbackDesc.size   = std::uint64_t(kSize) * kSize * 4;
    readbackDesc.usage  = kNativeBufferCopyDest;
    readbackDesc.memory = NativeBufferMemory::Readback;

    NativePlumeCreated<RenderTexture> colors[kTargets];
    NativePlumeCreated<RenderBuffer>  readbacks[kTargets];
    const RenderTexture*              raw[kTargets];
    for (std::uint32_t slot = 0; slot < kTargets; ++slot)
    {
        colors[slot] = CreateNativePlumeTexture(*device, colorDesc);
        REQUIRE(colors[slot].object);
        raw[slot]       = colors[slot].object.get();
        readbacks[slot] = CreateNativePlumeBuffer(*device, readbackDesc);
        REQUIRE(readbacks[slot].object);
    }
    auto framebuffer = device->createFramebuffer(RenderFramebufferDesc(raw, kTargets));
    REQUIRE(framebuffer);

    OneTarget resources;
    resources.target.colorCount = kTargets;
    for (std::uint32_t slot = 0; slot < kTargets; ++slot)
        resources.target.color[slot] = colors[slot].object.get();
    resources.target.framebufferColor = framebuffer.get();

    auto queue = device->createCommandQueue(RenderCommandListType::DIRECT);
    REQUIRE(queue);

    // Each mask runs on fresh contents: the first pass clears every slot to
    // black, the second clears only the masked slots to magenta.
    for (const std::uint8_t mask : { std::uint8_t(0b0010), std::uint8_t(0b0101), std::uint8_t(0b1111) })
    {
        NativePlumeFrameRecorder     recorder(resources, queue->createCommandList());
        NativePlumeCopyRecorder      copies(recorder.CommandList());
        NativeRenderFramePass::Clear black;
        black.color                         = true;
        black.colorTargets                  = 0b1111;
        black.colorValue                    = { 0.0F, 0.0F, 0.0F, 0.0F };
        black.rectangle                     = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
        NativeRenderFramePass::Clear masked = black;
        masked.colorTargets                 = mask;
        masked.colorValue                   = { 1.0F, 0.0F, 1.0F, 1.0F };
        recorder.Begin();
        recorder.Transition(0, true, false);
        recorder.BindTarget(0, false);
        recorder.Clear(0, black);
        recorder.Clear(0, masked);
        for (std::uint32_t slot = 0; slot < kTargets; ++slot)
        {
            copies.TransitionTexture({ colors[slot].object.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ { colors[slot].object.get() }, { readbacks[slot].object.get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
        }
        recorder.End();
        recorder.ResetLayoutCache();

        auto        fence     = device->createCommandFence();
        const auto* lists     = recorder.List();
        const auto  submitted = queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get());
        REQUIRE(submitted.status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);

        for (std::uint32_t slot = 0; slot < kTargets; ++slot)
        {
            const auto* bytes = static_cast<const std::uint8_t*>(readbacks[slot].object->map());
            REQUIRE(bytes);
            const bool          cleared = (mask >> slot) & 1;
            const std::uint8_t* pixel   = bytes + (kSize / 2 * kSize + kSize / 2) * 4;
            const bool          magenta = pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 255 && pixel[3] == 255;
            const bool          zero    = pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 0;
            readbacks[slot].object->unmap();
            UNSCOPED_INFO(std::format("mask {:#06b} slot {}", mask, slot));
            CHECK((cleared ? magenta : zero));
        }
    }
}

TEST_CASE("native_plume_copy_recorder_small_compressed_mip", "[ctest][native-plume-recorder][native_gpu][timeout-120]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);

    // An 8x8 Bc1 texture of three mips: mip 2 is 2x2 texels, one 4x4 block.
    NativeTextureDesc desc;
    desc.width     = 8;
    desc.height    = 8;
    desc.mipLevels = 3;
    desc.format    = NativeTextureFormat::Bc1;
    desc.usage     = kNativeTextureSampled | kNativeTextureCopyDest | kNativeTextureCopySource;
    auto texture   = CreateNativePlumeTexture(*device, desc);
    REQUIRE(texture.object);

    NativeTextureFootprint footprint;
    REQUIRE(NativeTextureFootprintOf(desc, 2, 0, footprint) == nullptr);
    UNSCOPED_INFO("the footprint keeps the true mip size apart from the block-rounded layout");
    REQUIRE(footprint.mipWidth == 2);
    REQUIRE(footprint.mipHeight == 2);
    REQUIRE(footprint.layout.width == 4);
    REQUIRE(footprint.layout.height == 4);

    // One block of eight bytes, in a row padded to 256.
    const std::array<std::uint8_t, 8> block{ 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    constexpr std::uint64_t           kBytes   = 1024;
    auto                              upload   = device->createBuffer(RenderBufferDesc::UploadBuffer(kBytes));
    auto                              readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(kBytes));
    REQUIRE((upload && readback));
    auto* mapped = static_cast<std::uint8_t*>(upload->map());
    REQUIRE(mapped);
    std::memset(mapped, 0, kBytes);
    std::memcpy(mapped + footprint.layout.offset, block.data(), block.size());
    upload->unmap();

    auto queue = device->createCommandQueue(RenderCommandListType::DIRECT);
    REQUIRE(queue);
    auto list = queue->createCommandList();
    REQUIRE(list);
    NativePlumeCopyRecorder copies(*list);
    NativeBufferTextureCopy copy;
    copy.texture     = { texture.object.get() };
    copy.buffer      = { upload.get() };
    copy.layout      = footprint.layout;
    copy.subresource = 2;
    copy.mipLevels   = desc.mipLevels;
    copy.imageWidth  = footprint.mipWidth;
    copy.imageHeight = footprint.mipHeight;
    list->begin();
    copies.TransitionTexture(copy.texture, NativeTextureUse::Common, NativeTextureUse::CopyDestination);
    copies.CopyBufferToTexture(copy);
    copies.TransitionTexture(copy.texture, NativeTextureUse::CopyDestination, NativeTextureUse::CopySource);
    copy.buffer = { readback.get() };
    copies.CopyTextureToBuffer(copy);
    list->end();
    CHECK(copies.Refusal() == nullptr);

    auto        fence = device->createCommandFence();
    const auto* lists = list.get();
    REQUIRE(queue->executeCommandListsChecked(&lists, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
    REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);

    const auto* bytes = static_cast<const std::uint8_t*>(readback->map());
    REQUIRE(bytes);
    UNSCOPED_INFO("the block of the 2x2 mip went up and came back unchanged");
    CHECK(std::memcmp(bytes + footprint.layout.offset, block.data(), block.size()) == 0);
    readback->unmap();
}
