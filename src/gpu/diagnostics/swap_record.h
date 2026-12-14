#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rerevved::gpu
{

// Running totals the swap thread reads at the end of each guest swap; a swap's record is the
// difference of two readings. Cycle deltas need valid readings from the same thread.
struct SwapCounters
{
    std::uint64_t buildNs = 0, builds = 0;
    std::uint64_t mirrorNs = 0, mirrorBytes = 0;
    std::uint64_t fenceWaitUs = 0;
    std::uint64_t gameCycles  = 0;
    std::uint32_t cycleThread = 0;
    bool          cyclesRead  = false;
};

// On the steady clock in nanoseconds since its epoch.
struct SwapRecord
{
    std::uint64_t swap = 0, startNs = 0, endNs = 0;
    std::uint64_t assemblyNs = 0;
    std::uint64_t reportNs   = 0; // the previous swap's timing report, which ran in this interval
    SwapCounters  delta;
    // Whether delta.gameCycles is known: both readings succeeded on the same thread, the later count not below the earlier.
    bool cyclesKnown = false;

    std::uint64_t DurationNs() const noexcept
    {
        return endNs - startNs;
    }
};

class SwapRecorder
{
public:
    static constexpr std::size_t kLongCapacity = 64;

    explicit SwapRecorder(std::uint64_t thresholdNs = 0) noexcept
    : thresholdNs_(thresholdNs)
    {
    }

    void Begin(std::uint64_t endNs, const SwapCounters& counters) noexcept;
    // One swap ended at `endNs` after `assemblyNs` of assembly. It overlapped another when `concurrent`
    // or when its sequence is not past every earlier one; its parts are exact only without overlap.
    void Swap(std::uint64_t sequence, std::uint64_t endNs, std::uint64_t assemblyNs, const SwapCounters& counters, bool concurrent = false) noexcept;

    void NoteReport(std::uint64_t ns) noexcept
    {
        pendingReportNs_ = ns;
    }

    std::span<const SwapRecord> LongSwaps() const noexcept
    {
        return { long_.data(), longKept_ };
    }

    std::uint64_t LongDropped() const noexcept
    {
        return longDropped_;
    }

    std::size_t Ranked(std::array<const SwapRecord*, kLongCapacity>& out) const noexcept;
    std::size_t FormatWindow(std::span<char> out) const;
    std::size_t FormatRecord(const SwapRecord& record, std::size_t rank, std::span<char> out) const;
    void        EndWindow() noexcept;

private:
    std::array<SwapRecord, kLongCapacity> long_{};
    std::size_t                           longKept_    = 0;
    std::uint64_t                         longDropped_ = 0, windowSwaps_ = 0, windowFirst_ = 0, windowLast_ = 0, windowOverlaps_ = 0;
    std::uint64_t                         maxSequence_ = 0;
    std::uint64_t                         thresholdNs_;
    SwapCounters                          last_{};
    std::uint64_t                         lastEndNs_ = 0, pendingReportNs_ = 0;
};

// Kept on the swap path without allocating; swaps past the capacity are counted, not kept.
class LongSwapList
{
public:
    static constexpr std::size_t kCapacity = SwapRecorder::kLongCapacity;

    void Note(std::uint64_t swap) noexcept
    {
        if (count_ < kCapacity)
            swaps_[count_++] = swap;
        else
            ++dropped_;
    }

    std::span<const std::uint64_t> Swaps() const noexcept
    {
        return { swaps_.data(), count_ };
    }

    std::uint64_t Dropped() const noexcept
    {
        return dropped_;
    }

    void Clear() noexcept
    {
        count_   = 0;
        dropped_ = 0;
    }

private:
    std::array<std::uint64_t, kCapacity> swaps_{};
    std::size_t                          count_   = 0;
    std::uint64_t                        dropped_ = 0;
};

// Two windows' long swaps in one buffer: a drain keeps the previous window's too, so a sample of
// its long swap that the sampler published only after that window's drain stays.
inline std::span<const std::uint64_t> JoinLongSwaps(const LongSwapList& earlier, const LongSwapList& later, std::array<std::uint64_t, 2 * LongSwapList::kCapacity>& out) noexcept
{
    std::size_t count = 0;
    for (const auto swap : earlier.Swaps())
        out[count++] = swap;
    for (const auto swap : later.Swaps())
        out[count++] = swap;
    return { out.data(), count };
}

} // namespace rerevved::gpu
