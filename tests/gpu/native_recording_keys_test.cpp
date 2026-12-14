#include "gpu/d3d12/native_frame_recorder.h"

#include "native_recording_draw_keys.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

using namespace rerevved::gpu;
using namespace rerevved::tests;

namespace
{

// Logs which calls a draw made and with which buffer.
class DedupeLog final : public NativeFrameRecorder
{
public:
    std::vector<std::string> log;

    void Begin() override
    {
    }

    void End() override
    {
    }

    void Transition(std::uint32_t, bool, bool) override
    {
    }

    void Clear(std::uint32_t, const NativeRenderFramePass::Clear&) override
    {
    }

    void BindTarget(std::uint32_t, bool) override
    {
    }

    void SetViewport(const NativeRecordViewport&) override
    {
    }

    void SetScissor(const NativeRecordRect&) override
    {
    }

    void SetLayout(std::uint32_t) override
    {
    }

    std::uint32_t PipelineOf(const NativeDrawPlan&) const override
    {
        return 0;
    }

    void SetPipeline(const NativeDrawPlan&) override
    {
    }

    void SetStencil(std::uint32_t) override
    {
    }

    void SetTopology() override
    {
    }

    void SetVertex(const NativeDrawPlan& draw) override
    {
        log.push_back(std::format("vertex {} {}", draw.vertex.buffer, draw.vertex.offset));
    }

    void SetIndex(const NativeDrawPlan& draw) override
    {
        log.push_back(std::format("index {} {}", draw.index.buffer, draw.index.offset));
    }

    void SetConstants(std::uint32_t slot, const NativeUploadRef& where) override
    {
        log.push_back(std::format("cbv{} {} {}", slot, where.buffer, where.offset));
    }

    void SetTables(const NativeDrawPlan&) override
    {
    }

    void Draw(const NativeDrawPlan&) override
    {
    }
};

} // namespace

TEST_CASE("native_recording_dedupe_and_clear_keys", "[ctest][native-recording-keys]")
{
    UNSCOPED_INFO("identical ranges in different buffers are bound again, in the same buffer once");
    DedupeLog               recorder;
    NativeRecorderDrawState state;
    NativeDrawPlan          draw;
    draw.indexed      = true;
    draw.vertexStride = 16;
    draw.vertex       = { 64, 32, 1 };
    draw.index        = { 128, 12, 1 };
    for (auto& cbv : draw.cbv)
        cbv = { 256, 64, 1 };
    recording_keys::recordDraw(recorder, draw, state, true);
    REQUIRE(recorder.log.size() == 5);
    recorder.log.clear();
    recording_keys::recordDraw(recorder, draw, state, true);
    CHECK(recorder.log.empty());
    draw.vertex.buffer = draw.index.buffer = 2;
    for (auto& cbv : draw.cbv)
        cbv.buffer = 2;
    recording_keys::recordDraw(recorder, draw, state, true);
    CHECK(recorder.log == std::vector<std::string>{ "vertex 2 64", "index 2 128", "cbv0 2 256", "cbv1 2 256", "cbv2 2 256" });

    UNSCOPED_INFO("a clear's colorTargets is a slot bitmask");
    NativeRenderFramePass::Clear clear;
    const auto                   slots = [&](std::uint8_t mask)
    {
        clear.colorTargets = mask;
        std::vector<std::uint32_t> out;
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            if (recording_keys::ClearsSlot(clear, slot))
                out.push_back(slot);
        return out;
    };
    CHECK(slots(1) == std::vector<std::uint32_t>{ 0 });
    CHECK(slots(2) == std::vector<std::uint32_t>{ 1 });
    CHECK(slots(4) == std::vector<std::uint32_t>{ 2 });
    CHECK(slots(recording_keys::kAllColorSlots) == std::vector<std::uint32_t>{ 0, 1, 2, 3 });
}
