#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace rerevved::gpu
{

using SharedShaderBytes = std::shared_ptr<const std::vector<std::uint8_t>>;

// A hint only proposes: the caller checks that the entry at `position` still carries `serial`. The table keeps weak
// references, so a payload address is never taken for a new object while its slot holds it.
class GuestPipelineHints
{
public:
    struct Hint
    {
        std::uint64_t serial   = 0;
        std::uint32_t position = 0;
    };

    static std::uint64_t Tag(const void* vertex, const void* pixel, std::uint64_t stateDigest) noexcept
    {
        auto tag = stateDigest ^ (reinterpret_cast<std::uintptr_t>(vertex) * 0x9E3779B97F4A7C15ULL);
        tag ^= reinterpret_cast<std::uintptr_t>(pixel) * 0xC2B2AE3D27D4EB4FULL;
        return tag ^ (tag >> 29);
    }

    std::optional<Hint> Find(std::uint64_t tag, const SharedShaderBytes& vertex, const SharedShaderBytes& pixel) const noexcept
    {
        const auto& slot = slots_[tag % kSlots];
        if (!slot.used || slot.tag != tag || slot.vertexAddress != vertex.get() || slot.pixelAddress != pixel.get() || !same(slot.vertex, vertex) || !same(slot.pixel, pixel))
            return std::nullopt;
        return Hint{ slot.serial, slot.position };
    }

    void Store(std::uint64_t tag, const SharedShaderBytes& vertex, const SharedShaderBytes& pixel, std::uint64_t serial, std::uint32_t position)
    {
        slots_[tag % kSlots] = { true, tag, vertex.get(), pixel.get(), vertex, pixel, serial, position };
    }

    void Clear()
    {
        slots_ = {};
    }

private:
    static constexpr std::size_t kSlots = 256;

    struct Slot
    {
        bool                                           used          = false;
        std::uint64_t                                  tag           = 0;
        const void*                                    vertexAddress = nullptr;
        const void*                                    pixelAddress  = nullptr;
        std::weak_ptr<const std::vector<std::uint8_t>> vertex, pixel;
        std::uint64_t                                  serial   = 0;
        std::uint32_t                                  position = 0;
    };

    static bool same(const std::weak_ptr<const std::vector<std::uint8_t>>& held, const SharedShaderBytes& payload) noexcept
    {
        return !held.owner_before(payload) && !payload.owner_before(held);
    }

    std::array<Slot, kSlots> slots_{};
};

inline constexpr std::size_t kNoGuestPipelineEntry = static_cast<std::size_t>(-1);

struct GuestPipelineIdentity
{
    std::uint64_t            tag    = 0;
    const SharedShaderBytes* vertex = nullptr;
    const SharedShaderBytes* pixel  = nullptr;
};

template <class Entries, class Quick, class Full>
std::size_t FindGuestPipelineEntry(Entries& entries, GuestPipelineHints& hints, const GuestPipelineIdentity* identity, Quick&& quick, Full&& full, std::uint64_t& steps)
{
    if (identity)
        if (const auto hint = hints.Find(identity->tag, *identity->vertex, *identity->pixel); hint && hint->position < entries.size())
        {
            const auto& entry = entries[hint->position];
            ++steps;
            if (entry.serial == hint->serial && quick(entry))
                return hint->position;
        }
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        ++steps;
        if (full(entries[index]))
        {
            if (identity)
                hints.Store(identity->tag, *identity->vertex, *identity->pixel, entries[index].serial, static_cast<std::uint32_t>(index));
            return index;
        }
    }
    return kNoGuestPipelineEntry;
}

} // namespace rerevved::gpu
