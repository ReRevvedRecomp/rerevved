#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace rerevved::gpu::diagnostics
{

// Waits of guest threads as spans on the steady clock. An end of 0 is a wait still open, and an
// open window is never overwritten: with every slot open a new wait is dropped and counted.
class WaitWindows
{
public:
    static constexpr std::size_t kSlots = 8;
    static constexpr std::size_t kNone  = ~std::size_t{ 0 };

    static std::uint64_t Now() noexcept
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    std::size_t Begin(std::uint64_t start) noexcept
    {
        const auto first = next_.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t tried = 0; tried < kSlots; ++tried)
        {
            const auto slot = (first + tried) % kSlots;
            if (open_[slot].exchange(true, std::memory_order_acquire))
                continue;
            ends_[slot].store(0, std::memory_order_relaxed);
            starts_[slot].store(start, std::memory_order_relaxed);
            horizon_.store(kOpen, std::memory_order_relaxed);
            return slot;
        }
        drops_.fetch_add(1, std::memory_order_relaxed);
        return kNone;
    }

    // A short wait still consumes a slot and can displace a completed wait.
    void End(std::size_t slot, std::uint64_t end, std::uint64_t keepNs) noexcept
    {
        if (slot == kNone)
            return;
        const auto start = starts_[slot].load(std::memory_order_relaxed);
        if (end - start < keepNs)
            starts_[slot].store(0, std::memory_order_relaxed);
        else
        {
            ends_[slot].store(end, std::memory_order_relaxed);
            std::uint64_t seen = latestEnd_.load(std::memory_order_relaxed);
            while (seen < end && !latestEnd_.compare_exchange_weak(seen, end, std::memory_order_relaxed))
            {
            }
        }
        open_[slot].store(false, std::memory_order_release);
        // A racing Begin can stay hidden until the next horizon update, which a diagnostic tolerates.
        if (std::none_of(open_.begin(), open_.end(), [](const std::atomic<bool>& flag)
                         {
                             return flag.load(std::memory_order_relaxed);
                         }))
            horizon_.store(latestEnd_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

    std::uint64_t Overlap(std::uint64_t from, std::uint64_t to) const noexcept
    {
        if (to <= from || horizon_.load(std::memory_order_relaxed) <= from)
            return 0;
        std::uint64_t total = 0;
        for (std::size_t slot = 0; slot < kSlots; ++slot)
        {
            const auto start = starts_[slot].load(std::memory_order_relaxed);
            if (!start)
                continue;
            const auto end   = ends_[slot].load(std::memory_order_relaxed);
            const auto begin = std::max(start, from);
            const auto stop  = end ? std::min(end, to) : to;
            if (stop > begin)
                total += stop - begin;
        }
        return total;
    }

    std::uint64_t TakeDrops() noexcept
    {
        return drops_.exchange(0, std::memory_order_relaxed);
    }

private:
    static constexpr std::uint64_t kOpen = ~std::uint64_t{ 0 };

    std::array<std::atomic<std::uint64_t>, kSlots> starts_{}, ends_{};
    std::array<std::atomic<bool>, kSlots>          open_{};
    std::atomic<std::uint64_t>                     next_{ 0 }, latestEnd_{ 0 }, horizon_{ 0 }, drops_{ 0 };
};

// Guest fence waits (0x8269BE70).
inline WaitWindows fenceWaitWindows;

} // namespace rerevved::gpu::diagnostics
