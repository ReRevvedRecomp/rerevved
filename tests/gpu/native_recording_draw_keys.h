#pragma once

// The per-draw recording order and clear-slot test shared by the recording
// comparison bench and the default dedupe-key case.

#include "gpu/d3d12/native_frame_recorder.h"

#include <cstdint>

namespace rerevved::tests::recording_keys
{

using namespace rerevved::gpu;

// colorTargets is a bitmask of the slots a clear covers, as the production raw
// executor reads it; this is every slot of a four-target set.
constexpr std::uint8_t kAllColorSlots = 0xF;

constexpr bool ClearsSlot(const NativeRenderFramePass::Clear& clear, std::uint32_t slot) noexcept
{
    return slot < 8 && (clear.colorTargets & (1U << slot));
}

// The same call order as the D3D12 route's per-draw recording; with dedupe a
// state set that repeats the last value is skipped.
inline void recordDraw(NativeFrameRecorder& recorder, const NativeDrawPlan& draw, NativeRecorderDrawState& last, bool dedupe)
{
    const NativeViewKey view{ { draw.viewport.TopLeftX, draw.viewport.TopLeftY, draw.viewport.Width, draw.viewport.Height, draw.viewport.MinDepth, draw.viewport.MaxDepth } };
    if (last.viewport.Set(view, dedupe))
        recorder.SetViewport(draw.viewport);
    if (last.scissor.Set({ { draw.scissor.left, draw.scissor.top, draw.scissor.right, draw.scissor.bottom } }, dedupe))
        recorder.SetScissor(draw.scissor);
    if (last.layout.Set(draw.textureCount, dedupe))
    {
        recorder.SetLayout(draw.textureCount);
        last.InvalidateRootArguments();
    }
    if (last.pipeline.Set(recorder.PipelineOf(draw), dedupe))
        recorder.SetPipeline(draw);
    if (last.target.Set({ draw.target, draw.depth }, dedupe))
        recorder.BindTarget(draw.target, draw.depth);
    if (last.stencil.Set(draw.stencilRef, dedupe))
        recorder.SetStencil(draw.stencilRef);
    if (!dedupe || !last.topology)
    {
        recorder.SetTopology();
        last.topology = true;
    }
    // A non-indexed draw binds a vertex buffer only when its plan carries one (the Vulkan helper draw).
    if (draw.indexed || draw.vertex.size)
        if (last.vertex.Set({ draw.vertex.offset, draw.vertex.size, draw.vertexStride, draw.vertex.buffer }, dedupe))
            recorder.SetVertex(draw);
    if (draw.indexed)
        if (last.index.Set({ draw.index.offset, draw.index.size, 0, draw.index.buffer }, dedupe))
            recorder.SetIndex(draw);
    for (std::uint32_t slot = 0; slot < 3; ++slot)
        if (draw.indexed || slot == 1)
            if (last.cbv[slot].Set({ draw.cbv[slot].offset, draw.cbv[slot].buffer }, dedupe))
                recorder.SetConstants(slot, draw.cbv[slot]);
    if (draw.textureCount && last.tables.Set({ draw.tableId, draw.samplerTableId }, dedupe))
        recorder.SetTables(draw);
    recorder.Draw(draw);
}

} // namespace rerevved::tests::recording_keys
