#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>

namespace rerevved::gpu::guest_d3d
{

// The float shader constants a hit holds (device shadow [0x780, 0x2580)) as groups of four registers,
// 64 bytes each: vertex c0..c255, then pixel c0..c223. The guest's pending masks (big-endian u64 at
// G+0x0 vertex, G+0x8 pixel) hold one bit per group, group 0 the most significant.
inline constexpr std::size_t kHitDeltaGroupBytes   = 64;
inline constexpr std::size_t kHitDeltaVertexGroups = 64;
inline constexpr std::size_t kHitDeltaPixelGroups  = 56;
inline constexpr std::size_t kHitDeltaImageBytes   = (kHitDeltaVertexGroups + kHitDeltaPixelGroups) * kHitDeltaGroupBytes;
inline constexpr std::size_t kHitDeltaMaxGroups    = (kHitDeltaVertexGroups + kHitDeltaPixelGroups) / 2;

using HitConstantImage = std::span<std::uint8_t, kHitDeltaImageBytes>;
using HitConstantView  = std::span<const std::uint8_t, kHitDeltaImageBytes>;

struct HitDeltaMasks
{
    std::uint64_t vertex = 0, pixel = 0;

    friend constexpr bool operator==(const HitDeltaMasks&, const HitDeltaMasks&) = default;
};

// The pixel mask's bits below group 55 name registers the shadow does not hold.
inline constexpr std::uint64_t kHitDeltaPixelBits = ~std::uint64_t{ 0 } << (64 - kHitDeltaPixelGroups);

constexpr HitDeltaMasks NormalizeHitDeltaMasks(HitDeltaMasks masks) noexcept
{
    masks.pixel &= kHitDeltaPixelBits;
    return masks;
}

constexpr std::size_t HitDeltaGroups(HitDeltaMasks masks) noexcept
{
    masks = NormalizeHitDeltaMasks(masks);
    return std::size_t(std::popcount(masks.vertex)) + std::size_t(std::popcount(masks.pixel));
}

template <class Visit>
inline void ForEachHitDeltaGroup(HitDeltaMasks masks, Visit&& visit) noexcept
{
    masks = NormalizeHitDeltaMasks(masks);
    for (auto bits = masks.vertex; bits;)
    {
        const auto group = std::size_t(std::countl_zero(bits));
        bits &= ~(std::uint64_t{ 1 } << (63 - group));
        visit(group * kHitDeltaGroupBytes);
    }
    for (auto bits = masks.pixel; bits;)
    {
        const auto group = std::size_t(std::countl_zero(bits));
        bits &= ~(std::uint64_t{ 1 } << (63 - group));
        visit((kHitDeltaVertexGroups + group) * kHitDeltaGroupBytes);
    }
}

inline std::size_t PackHitDelta(HitConstantView image, HitDeltaMasks masks, HitConstantImage packed) noexcept
{
    std::size_t written = 0;
    ForEachHitDeltaGroup(masks, [&](std::size_t offset)
                         {
                             std::memcpy(packed.data() + written, image.data() + offset, kHitDeltaGroupBytes);
                             written += kHitDeltaGroupBytes;
                         });
    return written;
}

enum class HitConstantKind : std::uint8_t
{
    Full,
    Delta,
    Verify,
};

inline void SwapHitWords(std::uint8_t* to, const std::uint8_t* from, std::size_t words) noexcept
{
    for (std::size_t i = 0; i < words; ++i)
    {
        std::uint32_t value;
        std::memcpy(&value, from + i * 4, 4);
        value = std::byteswap(value);
        std::memcpy(to + i * 4, &value, 4);
    }
}

// The vertex part is the first kHitDeltaVertexGroups * 64 bytes, the pixel part the rest. The finisher
// holds `mutex` while it applies a hit and while it copies the image out.
struct HitConstantChain
{
    std::mutex                                    mutex;
    std::array<std::uint8_t, kHitDeltaImageBytes> image{};
    std::uint64_t                                 seq    = 0;
    bool                                          primed = false;
};

enum class HitChainStatus : std::uint8_t
{
    Applied,
    Verified, // a verify sample whose delta formed the full bytes
    Mismatch, // a verify sample whose delta did not form the full bytes
    SeqError, // the hit does not follow the chain's last hit
};

// A delta or a verify sample must carry the next sequence number; a verify sample first checks that
// the groups its masks leave out already hold its full bytes. `constants` is big-endian.
inline HitChainStatus ApplyHitConstants(HitConstantChain& chain, HitConstantKind kind, std::uint64_t seq, HitDeltaMasks masks, HitConstantView constants) noexcept
{
    if (kind != HitConstantKind::Full && (!chain.primed || seq != chain.seq + 1))
    {
        chain.primed = false;
        return HitChainStatus::SeqError;
    }
    HitChainStatus status = HitChainStatus::Applied;
    switch (kind)
    {
        case HitConstantKind::Full:
            SwapHitWords(chain.image.data(), constants.data(), kHitDeltaImageBytes / 4);
            break;
        case HitConstantKind::Delta:
        {
            std::size_t read = 0;
            ForEachHitDeltaGroup(masks, [&](std::size_t offset)
                                 {
                                     SwapHitWords(chain.image.data() + offset, constants.data() + read, kHitDeltaGroupBytes / 4);
                                     read += kHitDeltaGroupBytes;
                                 });
            break;
        }
        case HitConstantKind::Verify:
        {
            masks      = NormalizeHitDeltaMasks(masks);
            bool match = true;
            for (std::size_t group = 0; match && group < kHitDeltaVertexGroups + kHitDeltaPixelGroups; ++group)
            {
                const bool vertex = group < kHitDeltaVertexGroups;
                const auto bit    = 63 - (vertex ? group : group - kHitDeltaVertexGroups);
                if ((vertex ? masks.vertex : masks.pixel) >> bit & 1)
                    continue;
                for (std::size_t word = 0; match && word < kHitDeltaGroupBytes / 4; ++word)
                {
                    std::uint32_t full, held;
                    std::memcpy(&full, constants.data() + group * kHitDeltaGroupBytes + word * 4, 4);
                    std::memcpy(&held, chain.image.data() + group * kHitDeltaGroupBytes + word * 4, 4);
                    match = std::byteswap(full) == held;
                }
            }
            status = match ? HitChainStatus::Verified : HitChainStatus::Mismatch;
            SwapHitWords(chain.image.data(), constants.data(), kHitDeltaImageBytes / 4);
            break;
        }
    }
    chain.seq    = seq;
    chain.primed = true;
    return status;
}

} // namespace rerevved::gpu::guest_d3d
