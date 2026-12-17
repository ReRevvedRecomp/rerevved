#pragma once

#include "gpu/guest_d3d/native_frame_assembler.h"
#include "native_presentation.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace rerevved::gpu
{

// The caller serializes guest swaps and presentation callbacks. The two
// counts can differ when the guest produces more frames than the host shows.
class NativePerformance
{
public:
    using Clock = std::chrono::steady_clock;
    using Time  = Clock::time_point;

    struct Window
    {
        Clock::duration elapsed{}, longestFrame{}, longestSwap{}, assembly{}, longestAssembly{};
        std::uint64_t   shown = 0, intervals = 0, over33ms = 0, swaps = 0, partial = 0, failed = 0;
        std::uint64_t   attempted = 0, admitted = 0, skipped = 0, rejected = 0;
        Clock::duration frameTime{};
    };

    explicit NativePerformance(bool detailed)
    : detailed_(detailed)
    {
    }

    bool Detailed() const noexcept
    {
        return detailed_;
    }

    void Present(Time now, const PresentResult& result)
    {
        if (!ShowsNewFrame(result))
            return;
        if (!start_)
            start_ = now;
        ++window_.shown;
        if (lastPresent_)
        {
            const auto gap = now - *lastPresent_;
            ++window_.intervals;
            window_.frameTime += gap;
            window_.longestFrame = std::max(window_.longestFrame, gap);
            if (gap > std::chrono::milliseconds(33))
                ++window_.over33ms;
        }
        lastPresent_ = now;
    }

    void Swap(Time now, const guest_d3d::NativeAssembledFrame& result, Clock::duration assembly)
    {
        if (!start_)
            start_ = now;
        if (lastSwap_)
            window_.longestSwap = std::max(window_.longestSwap, now - *lastSwap_);
        lastSwap_ = now;
        ++window_.swaps;
        window_.partial += result.status == guest_d3d::NativeFrameStatus::Partial;
        window_.failed += result.status == guest_d3d::NativeFrameStatus::Failed;
        if (detailed_)
        {
            window_.assembly += assembly;
            window_.longestAssembly = std::max(window_.longestAssembly, assembly);
            window_.attempted += result.coverage.attempted;
            window_.admitted += result.coverage.admitted;
            for (const auto count : result.coverage.skipped)
                window_.skipped += count;
            for (const auto count : result.coverage.rejected)
                window_.rejected += count;
        }
    }

    std::optional<Window> Take(Time now, bool closing = false)
    {
        if (!start_ || (!window_.swaps && !window_.shown))
            return std::nullopt;
        const auto elapsed = now - *start_;
        if (!closing && elapsed < std::chrono::seconds(detailed_ ? 1 : 10))
            return std::nullopt;
        window_.elapsed = elapsed;
        // Preserve the previous timestamps so a hitch crossing the window
        // boundary is counted once, when the next frame arrives.
        start_ = now;
        return std::exchange(window_, {});
    }

private:
    bool                detailed_;
    std::optional<Time> start_, lastSwap_, lastPresent_;
    Window              window_;
};

} // namespace rerevved::gpu
