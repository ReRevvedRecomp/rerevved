#pragma once

#include "native_draw_replay.h"

#include <span>

namespace rerevved::gpu
{

using NativeTextureFetch = std::array<std::uint32_t, 6>;

struct NativeTextureMemoryRange
{
    std::uint32_t address = 0;
    std::uint32_t size    = 0;
};

struct NativeTextureMemoryRanges
{
    NativeTextureMemoryRange base;
    NativeTextureMemoryRange mips;
};

// Decodes one unpacked 2D base level. Fetch words are host-order values from
// the guest's big-endian shadow. The caller must keep the source bytes stable
// until DecodeNativeTexture returns. The result contains no mip chain.
bool GetNativeTextureMemoryRange(const NativeTextureFetch& fetch,
                                 NativeTextureMemoryRange& range,
                                 std::string&              error);
bool DecodeNativeTexture(const NativeTextureFetch&     fetch,
                         std::span<const std::uint8_t> source,
                         NativeDrawReplayTexture&      texture,
                         std::string&                  error);

bool GetNativeTextureMemoryRanges(const NativeTextureFetch&  fetch,
                                  NativeTextureMemoryRanges& ranges,
                                  std::string&               error);
bool DecodeNativeTexture(const NativeTextureFetch&     fetch,
                         std::span<const std::uint8_t> baseSource,
                         std::span<const std::uint8_t> mipSource,
                         NativeDrawReplayTexture&      texture,
                         std::string&                  error);

// native_texture_fast_untile: tiled decodes copy and swap each block directly instead of through the SDK's per-block callback
// where that writes the same bytes. With verify N, every Nth such untile runs both ways, serves the SDK's bytes and counts a
// difference; with `fast` off that is a compare alone. Set before decoding starts.
void SetNativeTextureFastUntile(bool fast, std::uint32_t verify) noexcept;

struct NativeTextureUntileCounts
{
    std::uint64_t fast = 0, sdk = 0, verified = 0, mismatches = 0;
};

NativeTextureUntileCounts NativeTextureUntileCountsSnapshot() noexcept;

bool DecodeNativeTextureVersioned(const NativeTextureFetch&     fetch,
                                  std::span<const std::uint8_t> baseSource,
                                  std::span<const std::uint8_t> mipSource,
                                  NativeDrawReplayTexture&      texture,
                                  std::string&                  error);

} // namespace rerevved::gpu
