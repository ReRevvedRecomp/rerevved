#pragma once

// The guest repacks a volatile fur mesh for every shell pass; one pack per fur update serves them all.

#include <cstdint>
#include <unordered_map>

namespace rerevved::mesh_buffer_reuse
{

constexpr uint32_t kFurGeometryOffset  = 0;   // Fur object field read at 0x82E10C88.
constexpr uint32_t kGeometryDataOffset = 184; // Geometry field read at 0x82E10C94.
constexpr uint32_t kDataFlagsOffset    = 52;  // Data halfword read at 0x8250D2F0.

constexpr uint16_t kConsistencyMask = 0xF000; // Mask applied at 0x8250D2F4.
constexpr uint16_t kVolatile        = 0x8000; // Value fur setup stores at 0x82E113D4.

// Uploader visits without a fur update that end tracking: two frames of the effect's 20 passes.
constexpr uint32_t kVisitsWithoutUpdate = 40;

enum class Pass
{
    Untracked,
    Pack,
    Reuse,
};

struct Totals
{
    uint64_t packed = 0;
    uint64_t reused = 0;
};

class PackTracker
{
public:
    void Updated(uint32_t data)
    {
        Entry& entry = entries_[data];
        ++entry.generation;
        entry.visits = 0;
    }

    // Data that is no longer volatile is another object at a freed fur mesh's address.
    Pass Visit(uint32_t data, uint16_t flags, uint32_t buffers, uint32_t declaration)
    {
        const auto found = entries_.find(data);
        if (found == entries_.end())
        {
            return Pass::Untracked;
        }
        Entry& entry = found->second;
        if ((flags & kConsistencyMask) != kVolatile || ++entry.visits > kVisitsWithoutUpdate)
        {
            entries_.erase(found);
            return Pass::Untracked;
        }
        if (entry.packed == entry.generation && entry.buffers == buffers && entry.declaration == declaration)
        {
            ++totals_.reused;
            return Pass::Reuse;
        }
        entry.packed      = entry.generation;
        entry.buffers     = buffers;
        entry.declaration = declaration;
        ++totals_.packed;
        return Pass::Pack;
    }

    Totals GetTotals() const
    {
        return totals_;
    }

private:
    struct Entry
    {
        uint32_t generation  = 0;
        uint32_t packed      = 0;
        uint32_t buffers     = 0;
        uint32_t declaration = 0;
        uint32_t visits      = 0;
    };

    std::unordered_map<uint32_t, Entry> entries_;
    Totals                              totals_;
};

} // namespace rerevved::mesh_buffer_reuse
