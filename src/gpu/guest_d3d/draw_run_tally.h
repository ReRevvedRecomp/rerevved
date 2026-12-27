#pragma once

#include "native_draw_hook.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace rerevved::gpu::guest_d3d
{

// Why a run of consecutive lane draws ended: another ledger event came between two draws, the caller
// differs, another thread drew in between, a chain draw (one that was not a lane hit) took its place, or
// a lane draw's begin opened no record (a closed or failed ledger).
enum class DrawRunBreak : std::uint8_t
{
    Record,
    Caller,
    Hook,
    Thread,
    Chain,
    NoRecord,
    Count
};

inline constexpr std::size_t kDrawRunBreakCount  = static_cast<std::size_t>(DrawRunBreak::Count);
inline constexpr std::size_t kDrawRunBucketCount = 10;

inline constexpr std::array<std::string_view, kDrawRunBreakCount>  kDrawRunBreakNames{ "other_record", "caller", "hook", "thread", "chain", "no_record" };
inline constexpr std::array<std::string_view, kDrawRunBucketCount> kDrawRunBucketNames{ "1", "2", "3_4", "5_8", "9_16", "17_32", "33_64", "65_128", "129_256", "257_up" };

constexpr std::size_t DrawRunBucket(std::uint64_t length) noexcept
{
    return std::min<std::size_t>(std::bit_width(length - 1), kDrawRunBucketCount - 1);
}

struct DrawRunClosed
{
    std::uint64_t length = 0;
    DrawRunBreak  reason = DrawRunBreak::Record;
};

// Counts how many consecutive draws could have joined one ledger draw run: the same thread and caller
// with no other ledger record between them. One per thread; the caller supplies the ledger's record serial.
class DrawRunTracker
{
public:
    std::optional<DrawRunClosed> Begin(std::uint64_t serial, std::uint32_t caller, bool threadChanged) noexcept
    {
        std::optional<DrawRunClosed> closed;
        if (length_)
        {
            DrawRunBreak reason = DrawRunBreak::Record;
            if (threadChanged)
                reason = DrawRunBreak::Thread;
            else if (serial != serial_)
                reason = DrawRunBreak::Record;
            else if (caller != caller_)
                reason = DrawRunBreak::Caller;
            else
            {
                ++length_;
                return std::nullopt;
            }
            closed = DrawRunClosed{ length_, reason };
        }
        length_ = 1;
        caller_ = caller;
        return closed;
    }

    void Seen(std::uint64_t serial) noexcept
    {
        serial_ = serial;
    }

    // A chain draw ends the open run: as other_record when an event came since the run's last draw (judged by the
    // pre-draw serial), else as chain.
    std::optional<DrawRunClosed> Chain(std::uint64_t serial) noexcept
    {
        if (!length_)
            return std::nullopt;
        const DrawRunClosed closed{ length_, serial != serial_ ? DrawRunBreak::Record : DrawRunBreak::Chain };
        length_ = 0;
        return closed;
    }

    std::optional<DrawRunClosed> NoRecord() noexcept
    {
        if (!length_)
            return std::nullopt;
        const DrawRunClosed closed{ length_, DrawRunBreak::NoRecord };
        length_ = 0;
        return closed;
    }

    std::optional<DrawRunClosed> Flush() noexcept
    {
        if (!length_)
            return std::nullopt;
        const DrawRunClosed closed{ length_, DrawRunBreak::Record };
        length_ = 0;
        return closed;
    }

    std::uint64_t Generation() const noexcept
    {
        return generation_;
    }

    // Ties the open run to one ledger and one counter generation. A run begun under another is dropped
    // uncounted, so a reset or a new session never carries an old run into its totals.
    void Rebind(const void* source, std::uint64_t generation) noexcept
    {
        if (source != source_ || generation != generation_)
        {
            length_     = 0;
            source_     = source;
            generation_ = generation;
        }
    }

private:
    std::uint64_t length_ = 0, serial_ = 0, generation_ = 0;
    const void*   source_ = nullptr;
    std::uint32_t caller_ = 0;
};

} // namespace rerevved::gpu::guest_d3d
