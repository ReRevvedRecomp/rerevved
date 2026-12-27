#pragma once

#include "solid_draw_adapter.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// Replay of the fetch-word patch 0x826AD150 (called from 0x826ADD88), over guest big-endian bytes. The halfword
// at r1+80 is unwritten and only its bit 0 survives, which every swizzle-table mask insertion discards. A later
// write to a slot replaces an earlier one; each copy also stores 8 bytes at r1-8, which the plan does not report.
struct VertexFetchReplayInputs
{
    std::vector<std::uint8_t> records, templates, declaration, streamStrides, swizzleTable, formatTable;
    std::uint32_t             codeSlots = 0;
};

struct VertexFetchReplayWrite
{
    std::uint32_t                slot = 0, sourceRecord = 0, declarationElement = 0;
    std::array<std::uint32_t, 3> words{};
};

struct VertexFetchReplayPlan
{
    bool                                ok = false;
    std::string                         error;
    std::vector<VertexFetchReplayWrite> writes;
};

VertexFetchReplayPlan PlanVertexFetchReplay(const VertexFetchReplayInputs& inputs);

struct VertexFetchReplayRequest
{
    std::uint32_t shaderObject = 0, variant = 0, declaration = 0, streamStrides = 0, stackPointer = 0;
};

struct VertexFetchReplayRange
{
    std::uint64_t first = 0, size = 0;
};

struct VertexFetchReplaySource
{
    VertexFetchReplayInputs             inputs;
    std::vector<std::uint8_t>           metadata;
    std::vector<VertexFetchReplayRange> reads;
    std::uint32_t                       codeAddress = 0;
};

bool ReadVertexFetchReplayInputs(const GuestMemoryRead& read, const VertexFetchReplayRequest& request, VertexFetchReplaySource& source, std::string& error);

} // namespace rerevved::gpu::guest_d3d
