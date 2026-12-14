#pragma once

#include <cstdint>

namespace rerevved::gpu::guest_d3d
{

// G+0x2ABC top byte:mask 0x01 selects tile-record branch; 0x20 also blocks
// untiled. World census saw only 0x00/0x21; exact 0x21 alone enters tiled gate.
inline constexpr std::uint32_t kIndexedBufferTilingOffset = 0x2ABC;
inline constexpr std::uint8_t  kIndexedBufferTilingMask   = 0x21;
inline constexpr std::uint8_t  kIndexedBufferTiledByte    = 0x21;
// The tiled-record byte with the Z prepass bit 0x40. The root's tiled branch tests only bit 0x01 of
// this byte, so the root runs as for 0x21; only 0x826ADD88 and 0x826AC8C8 read 0x40, behind the dirty words.
inline constexpr std::uint8_t kIndexedBufferTiledPrepassByte = 0x61;

constexpr bool IndexedBufferTilingAdmits(std::uint8_t tilingByte) noexcept
{
    return (tilingByte & kIndexedBufferTilingMask) == 0;
}

using IndexedBufferWordReader = bool (*)(const std::uint8_t* base, std::uint32_t address, std::uint32_t& value);

enum class IndexedBufferGate : std::uint8_t
{
    Admit,
    TilingSet,
    TiledRecord,
    TiledPrepassRecord,
    Unreadable,
};

inline IndexedBufferGate IndexedBufferGateFromWord(std::uint32_t word, std::uint8_t* tilingByte = nullptr) noexcept
{
    const auto tiling = static_cast<std::uint8_t>(word >> 24);
    if (tilingByte)
        *tilingByte = tiling;
    if (tiling == kIndexedBufferTiledByte)
        return IndexedBufferGate::TiledRecord;
    if (tiling == kIndexedBufferTiledPrepassByte)
        return IndexedBufferGate::TiledPrepassRecord;
    return IndexedBufferTilingAdmits(tiling) ? IndexedBufferGate::Admit : IndexedBufferGate::TilingSet;
}

IndexedBufferGate IndexedBufferConsumeGate(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics, std::uint8_t* tilingByte = nullptr) noexcept;

} // namespace rerevved::gpu::guest_d3d
