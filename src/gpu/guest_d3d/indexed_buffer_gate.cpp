#include "indexed_buffer_gate.h"

namespace rerevved::gpu::guest_d3d
{

IndexedBufferGate IndexedBufferConsumeGate(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics, std::uint8_t* tilingByte) noexcept
{
    if (!read || !graphics || graphics > 0xFFFFFFFFU - (kIndexedBufferTilingOffset + 3))
        return IndexedBufferGate::Unreadable;
    std::uint32_t word = 0;
    if (!read(base, graphics + kIndexedBufferTilingOffset, word))
        return IndexedBufferGate::Unreadable;
    return IndexedBufferGateFromWord(word, tilingByte);
}

} // namespace rerevved::gpu::guest_d3d
