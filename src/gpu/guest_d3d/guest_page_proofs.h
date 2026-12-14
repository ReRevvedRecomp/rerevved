#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace rerevved::gpu::guest_d3d
{

// Access answers for 4 KiB guest pages, valid for one host-only stretch of a
// draw: the owner clears it before the stretch and no guest code runs inside.
struct GuestPageProofs
{
    static constexpr std::size_t   kSlots     = 8;
    static constexpr std::uint32_t kPageShift = 12;

    std::array<std::uint32_t, kSlots> pages{};
    std::array<std::uint8_t, kSlots>  access{};
    std::array<std::uint8_t*, kSlots> hosts{};
    std::uint32_t                     used = 0, next = 0;
    // The slot that answered last, searched first: a draw asks one page in runs.
    std::uint32_t recent = 0;
    std::uint64_t hits = 0, queries = 0;

    void Clear() noexcept
    {
        used = next = recent = 0;
    }

    struct PageAnswer
    {
        std::uint8_t  access = 0;
        std::uint8_t* host   = nullptr;
    };

    std::uint8_t* RecentHost() const noexcept
    {
        return hosts[recent];
    }

    std::uint8_t* RecentHit(std::uint32_t first, std::uint32_t last, std::uint8_t& answer) noexcept
    {
        const auto page = first >> kPageShift;
        if (first > last || (last >> kPageShift) != page || recent >= used || pages[recent] != page || !hosts[recent])
            return nullptr;
        ++hits;
        answer = access[recent];
        return hosts[recent] + (first & ((1U << kPageShift) - 1));
    }

    // `query(low, high)` answers for a whole page (an access, or a PageAnswer that also keeps the host
    // address) or declines with nullopt. Declined answers and spans that cross a page are not kept.
    template <typename Query>
    std::optional<std::uint8_t> Access(std::uint32_t first, std::uint32_t last, Query&& query) noexcept
    {
        const auto page = first >> kPageShift;
        if (first > last || (last >> kPageShift) != page)
            return std::nullopt;
        if (recent < used && pages[recent] == page)
        {
            ++hits;
            return access[recent];
        }
        for (std::uint32_t i = 0; i < used; ++i)
            if (pages[i] == page)
            {
                ++hits;
                recent = i;
                return access[i];
            }
        const std::uint32_t low    = page << kPageShift;
        const auto          answer = query(low, low | ((1U << kPageShift) - 1));
        ++queries;
        if (!answer)
            return std::nullopt;
        const auto slot = used < kSlots ? used++ : next++ % kSlots;
        pages[slot]     = page;
        recent          = slot;
        if constexpr (std::is_same_v<std::decay_t<decltype(*answer)>, PageAnswer>)
        {
            access[slot] = answer->access;
            hosts[slot]  = answer->host;
        }
        else
        {
            access[slot] = *answer;
            hosts[slot]  = nullptr;
        }
        return access[slot];
    }
};

// A span over two pages is false without a query: one host pointer cannot be trusted across a heap boundary.
template <typename Access>
bool BlockHasAccess(std::uint32_t first, std::uint32_t size, unsigned needed, Access&& access) noexcept
{
    if (!size || first > 0xFFFFFFFFU - (size - 1))
        return false;
    const std::uint32_t last = first + (size - 1);
    if ((first >> GuestPageProofs::kPageShift) != (last >> GuestPageProofs::kPageShift))
        return false;
    const std::optional<std::uint8_t> answer = access(first, last);
    return answer && (*answer & needed) == needed;
}

// The owner clears it when the root ends and before guest code can run.
struct GuestBlockProof
{
    std::uint32_t base   = 0; // 0: none
    bool          verify = false;

    void Note(std::uint32_t block, bool verifySample) noexcept
    {
        base   = block;
        verify = verifySample;
    }

    void Clear() noexcept
    {
        if (!base)
            return;
        base   = 0;
        verify = false;
    }

    bool Take(std::uint32_t block, bool& verifySample) noexcept
    {
        const bool held = base && base == block;
        verifySample    = held && verify;
        Clear();
        return held;
    }
};

// Kept across draws until its owner drops it; `generation` ties the answer to the owner's epoch.
struct GuestDevicePin
{
    std::uint32_t base = 0, length = 0; // length 0: no pin
    std::uint8_t  access     = 0;
    std::uint64_t generation = 0;
    std::uint64_t hits = 0, proofs = 0;

    void Drop() noexcept
    {
        length = 0;
    }

    template <typename Query>
    bool Prove(std::uint32_t block, std::uint32_t size, std::uint64_t epoch, Query&& query) noexcept
    {
        if (length && base == block && length == size && generation == epoch)
            return true;
        Drop();
        if (!block || !size || block > 0xFFFFFFFFU - size)
            return false;
        ++proofs;
        const std::optional<std::uint8_t> answer = query(block, block + (size - 1));
        if (!answer)
            return false;
        base       = block;
        length     = size;
        access     = *answer;
        generation = epoch;
        return true;
    }

    std::optional<std::uint8_t> Access(std::uint32_t first, std::uint32_t last, std::uint64_t epoch) noexcept
    {
        if (!length)
            return std::nullopt;
        if (generation != epoch)
        {
            Drop();
            return std::nullopt;
        }
        if (first > last || first < base || last - base >= length)
            return std::nullopt;
        ++hits;
        return access;
    }
};

} // namespace rerevved::gpu::guest_d3d
