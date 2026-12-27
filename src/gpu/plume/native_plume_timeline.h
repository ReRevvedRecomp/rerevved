#pragma once

#include "gpu/d3d12/native_gpu_timeline.h"

#include <plume_render_interface.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace rerevved::gpu
{

// Plume returns a wrapper even when the native creation failed.
bool NativePlumeFenceUsable(const plume::RenderCommandFence& fence);

bool NativePlumeListUsable(const plume::RenderCommandList& list);

// Submit, Completed and Wait may be called from any thread. A value completes when its fence and every
// earlier one have signaled. Destruction wakes and waits out the threads inside Wait; no other call may be
// running or start then, and the queue must outlive the timeline.
class NativePlumeTimeline final : public NativeGpuTimeline
{
public:
    using FenceFactory    = std::function<std::unique_ptr<plume::RenderCommandFence>()>;
    using ListFactory     = std::function<std::unique_ptr<plume::RenderCommandList>()>;
    using DeviceLostProbe = std::function<bool()>;

    struct SubmitResult
    {
        plume::RenderSubmitStatus status = plume::RenderSubmitStatus::FAILED;
        std::uint64_t             value  = 0;
    };

    // The probe is required because a loss after every fence retired is otherwise unseen.
    NativePlumeTimeline(plume::RenderCommandQueue& queue, FenceFactory makeFence, ListFactory makeEmptyList, DeviceLostProbe deviceLost);
    NativePlumeTimeline(plume::RenderCommandQueue& queue, plume::RenderDevice& device);
    ~NativePlumeTimeline() override;

    SubmitResult Submit(const plume::RenderCommandList** lists, std::uint32_t count);

    SubmitResult Signal();

    std::uint64_t Submitted() const;

    void          SetWaitSliceForTest(std::chrono::nanoseconds slice);
    std::uint32_t WaitersForTest() const;

    std::uint64_t Completed() const override;
    std::uint64_t Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const override;

private:
    struct InFlight
    {
        std::uint64_t                              value = 0;
        std::unique_ptr<plume::RenderCommandFence> fence;
        std::unique_ptr<plume::RenderCommandList>  list;
    };

    using Clock = std::chrono::steady_clock;

    SubmitResult SubmitLocked(const plume::RenderCommandList** lists, std::uint32_t count, std::unique_ptr<plume::RenderCommandList> owned);
    SubmitResult Refused() const;
    void         ReadProbe() const;
    void         PollRetire(std::uint64_t stopAt, Clock::time_point deadline) const;
    void         BlockOnOldest(std::unique_lock<std::mutex>& lock, std::uint64_t sliceNs, std::uint64_t stopAt, Clock::time_point deadline) const;
    void         Retire(InFlight&& entry) const;

    plume::RenderCommandQueue& queue_;
    FenceFactory               makeFence_;
    ListFactory                makeEmptyList_;
    DeviceLostProbe            deviceLost_;

    mutable std::mutex                                              mutex_;
    mutable std::condition_variable                                 changed_;
    mutable std::deque<InFlight>                                    inFlight_;
    mutable std::vector<std::unique_ptr<plume::RenderCommandFence>> spareFences_, quarantinedFences_;
    mutable std::vector<std::unique_ptr<plume::RenderCommandList>>  spareLists_, quarantinedLists_;
    mutable std::uint64_t                                           completed_ = 0;
    std::uint64_t                                                   submitted_ = 0;
    mutable std::uint32_t                                           waiters_   = 0;
    std::uint64_t                                                   sliceNs_   = 0;
    mutable bool                                                    waiting_   = false;
    mutable bool                                                    lost_      = false;
    bool                                                            closing_   = false;
};

} // namespace rerevved::gpu
