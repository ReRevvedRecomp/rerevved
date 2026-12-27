#pragma once

#include "native_draw_replay.h"
#include "native_vertex_residency.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace rerevved::gpu::vertex_residency
{

// Resident index spans use the vertex table class with an index owner.
// NativeDrawReplayIndices is deeply const, so the owner's identity proves its
// bytes; owner mode is the only mode an index table runs.
using IndexOwner = std::shared_ptr<const NativeDrawReplayIndices>;

struct IndexAccess
{
    static constexpr std::uint64_t kObjectBytes = sizeof(NativeDrawReplayIndices);

    static const std::uint8_t* Data(const NativeDrawReplayIndices& owner) noexcept
    {
        return reinterpret_cast<const std::uint8_t*>(owner.Values().data());
    }

    static std::size_t Size(const NativeDrawReplayIndices& owner) noexcept
    {
        return owner.Values().size_bytes();
    }

    static std::size_t Capacity(const NativeDrawReplayIndices& owner) noexcept
    {
        return owner.Capacity() * sizeof(std::uint32_t);
    }
};

using IndexRequest   = BasicRequest<IndexOwner>;
using IndexResidency = BasicResidency<IndexOwner, IndexAccess>;

// The stored representation of an index span: R32_UINT, little-endian words.
// A key with another variant never shares a span.
inline constexpr std::uint32_t kIndexVariantR32Little = 1;

inline constexpr std::uint64_t kIndexChunkBytes    = 4ULL << 20;
inline constexpr std::uint32_t kIndexChunkCount    = 4;
inline constexpr std::uint64_t kIndexHotChunkBytes = 1ULL << 20;

inline Limits IndexLimits(std::uint32_t batches)
{
    Limits limits;
    limits.chunkBytes    = kIndexChunkBytes;
    limits.chunkCount    = kIndexChunkCount;
    limits.hotChunkBytes = kIndexHotChunkBytes;
    limits.batches       = batches;
    return limits;
}

} // namespace rerevved::gpu::vertex_residency
