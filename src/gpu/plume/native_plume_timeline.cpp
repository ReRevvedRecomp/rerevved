#include "gpu/plume/native_plume_timeline.h"

#include <algorithm>

namespace rerevved::gpu
{

using namespace plume;

namespace
{

// Bounds device-loss detection and teardown latency while a fence wait cannot be interrupted.
constexpr std::uint64_t kSliceNs = 20000000;
constexpr std::uint64_t kDrainNs = 10ULL * 1000000000ULL;

} // namespace

bool NativePlumeFenceUsable(const RenderCommandFence& fence)
{
    return fence.isValid();
}

bool NativePlumeListUsable(const RenderCommandList& list)
{
    return list.isValid();
}

NativePlumeTimeline::NativePlumeTimeline(RenderCommandQueue& queue, FenceFactory makeFence, ListFactory makeEmptyList, DeviceLostProbe deviceLost)
: queue_(queue)
, makeFence_(std::move(makeFence))
, makeEmptyList_(std::move(makeEmptyList))
, deviceLost_(std::move(deviceLost))
{
}

NativePlumeTimeline::NativePlumeTimeline(RenderCommandQueue& queue, RenderDevice& device)
: NativePlumeTimeline(
      queue,
      [&device]
      {
          return device.createCommandFence();
      },
      [&queue]
      {
          return queue.createCommandList();
      },
      [&device]
      {
          return device.isDeviceLost();
      })
{
}

NativePlumeTimeline::~NativePlumeTimeline()
{
    std::unique_lock lock(mutex_);
    closing_ = true;
    changed_.notify_all();
    changed_.wait(lock, [this]
                  {
                      return waiters_ == 0 && !waiting_;
                  });

    if (deviceLost_ && deviceLost_())
    {
        // Nothing can be proven idle on a lost device; leak rather than free live objects.
        for (auto& entry : inFlight_)
        {
            entry.fence.release();
            entry.list.release();
        }
        for (auto& fence : quarantinedFences_)
            fence.release();
        for (auto& list : quarantinedLists_)
            list.release();
        return;
    }

    bool idle = true;
    for (auto& entry : inFlight_)
    {
        if (queue_.waitForCommandFence(entry.fence.get(), kDrainNs).status != RenderWaitStatus::SIGNALED)
        {
            idle = false;
            break;
        }
    }
    if (idle && !quarantinedFences_.empty())
    {
        // Queue work runs in order, so a fence signaled after a failed submission proves it idle.
        idle                                      = false;
        std::unique_ptr<RenderCommandFence> fence = makeFence_ ? makeFence_() : nullptr;
        std::unique_ptr<RenderCommandList>  list  = makeEmptyList_ ? makeEmptyList_() : nullptr;
        if (fence && NativePlumeFenceUsable(*fence) && list && NativePlumeListUsable(*list))
        {
            list->begin();
            list->end();
            const RenderCommandList* raw = list.get();
            if (queue_.executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED)
                idle = queue_.waitForCommandFence(fence.get(), kDrainNs).status == RenderWaitStatus::SIGNALED;
        }
        if (!idle)
        {
            fence.release();
            list.release();
        }
    }
    if (!idle)
    {
        for (auto& entry : inFlight_)
        {
            entry.fence.release();
            entry.list.release();
        }
        for (auto& fence : quarantinedFences_)
            fence.release();
        for (auto& list : quarantinedLists_)
            list.release();
        for (auto& fence : spareFences_)
            fence.release();
        for (auto& list : spareLists_)
            list.release();
    }
}

NativePlumeTimeline::SubmitResult NativePlumeTimeline::Refused() const
{
    return { lost_ ? RenderSubmitStatus::DEVICE_LOST : RenderSubmitStatus::FAILED, 0 };
}

NativePlumeTimeline::SubmitResult NativePlumeTimeline::Submit(const RenderCommandList** lists, std::uint32_t count)
{
    if (!lists || count == 0)
        return Signal();
    std::lock_guard lock(mutex_);
    return SubmitLocked(lists, count, nullptr);
}

NativePlumeTimeline::SubmitResult NativePlumeTimeline::Signal()
{
    std::lock_guard                    lock(mutex_);
    std::unique_ptr<RenderCommandList> list;
    if (!spareLists_.empty())
    {
        list = std::move(spareLists_.back());
        spareLists_.pop_back();
    }
    else if (makeEmptyList_)
    {
        list = makeEmptyList_();
        if (list && !NativePlumeListUsable(*list))
        {
            quarantinedLists_.push_back(std::move(list));
            list.reset();
        }
    }
    if (!list)
    {
        ReadProbe();
        return Refused();
    }
    // A list is recorded again for every submission; Vulkan lists submit once per recording.
    list->begin();
    list->end();
    const RenderCommandList* raw = list.get();
    return SubmitLocked(&raw, 1, std::move(list));
}

NativePlumeTimeline::SubmitResult NativePlumeTimeline::SubmitLocked(const RenderCommandList** lists, std::uint32_t count, std::unique_ptr<RenderCommandList> owned)
{
    ReadProbe();
    if (closing_ || lost_)
    {
        if (owned)
            spareLists_.push_back(std::move(owned));
        return { RenderSubmitStatus::DEVICE_LOST, 0 };
    }

    std::unique_ptr<RenderCommandFence> fence;
    if (!spareFences_.empty())
    {
        fence = std::move(spareFences_.back());
        spareFences_.pop_back();
    }
    else if (makeFence_)
    {
        fence = makeFence_();
        if (fence && !NativePlumeFenceUsable(*fence))
        {
            quarantinedFences_.push_back(std::move(fence));
            fence.reset();
        }
    }
    if (!fence)
    {
        if (owned)
            spareLists_.push_back(std::move(owned));
        ReadProbe();
        return Refused();
    }

    const RenderSubmitResult submitted = queue_.executeCommandListsChecked(lists, count, nullptr, 0, nullptr, 0, fence.get());
    if (submitted.status == RenderSubmitStatus::SUBMITTED)
    {
        inFlight_.push_back({ ++submitted_, std::move(fence), std::move(owned) });
        changed_.notify_all();
        return { submitted.status, submitted_ };
    }
    if (submitted.status == RenderSubmitStatus::FAILED && submitted.nothingQueued)
    {
        spareFences_.push_back(std::move(fence));
        if (owned)
            spareLists_.push_back(std::move(owned));
        ReadProbe();
        return { RenderSubmitStatus::FAILED, 0 };
    }
    // Otherwise Plume cannot say whether the lists or the fence signal were queued, so
    // the GPU may still use the fence and the list: both stay alive.
    lost_ = true;
    quarantinedFences_.push_back(std::move(fence));
    if (owned)
        quarantinedLists_.push_back(std::move(owned));
    changed_.notify_all();
    return { submitted.status, 0 };
}

std::uint32_t NativePlumeTimeline::WaitersForTest() const
{
    std::lock_guard lock(mutex_);
    return waiters_;
}

void NativePlumeTimeline::SetWaitSliceForTest(std::chrono::nanoseconds slice)
{
    std::lock_guard lock(mutex_);
    sliceNs_ = static_cast<std::uint64_t>(slice.count());
}

std::uint64_t NativePlumeTimeline::Submitted() const
{
    std::lock_guard lock(mutex_);
    return submitted_;
}

std::uint64_t NativePlumeTimeline::Completed() const
{
    std::lock_guard lock(mutex_);
    ReadProbe();
    if (!lost_ && !waiting_)
        PollRetire(UINT64_MAX, Clock::time_point::max());
    return lost_ ? kNativeGpuTimelineLost : completed_;
}

std::uint64_t NativePlumeTimeline::Wait(std::uint64_t value, Clock::time_point deadline) const
{
    std::unique_lock lock(mutex_);

    struct Counted
    {
        const NativePlumeTimeline& timeline;

        explicit Counted(const NativePlumeTimeline& t)
        : timeline(t)
        {
            ++timeline.waiters_;
        }

        ~Counted()
        {
            --timeline.waiters_;
            timeline.changed_.notify_all();
        }
    } counted(*this);

    for (;;)
    {
        ReadProbe();
        if (closing_ || lost_)
            return kNativeGpuTimelineLost;
        if (!waiting_)
            PollRetire(value, deadline);
        if (lost_)
            return kNativeGpuTimelineLost;
        if (completed_ >= value)
            return completed_;
        const auto now = Clock::now();
        if (now >= deadline)
            return completed_;
        const auto remaining = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
        const auto slice     = std::min(remaining, sliceNs_ ? sliceNs_ : kSliceNs);
        if (!inFlight_.empty() && !waiting_)
            BlockOnOldest(lock, slice, value, deadline);
        else
            changed_.wait_for(lock, std::chrono::nanoseconds(slice));
    }
}

void NativePlumeTimeline::ReadProbe() const
{
    if (!lost_ && deviceLost_ && deviceLost_())
        lost_ = true;
}

void NativePlumeTimeline::Retire(InFlight&& entry) const
{
    completed_ = entry.value;
    spareFences_.push_back(std::move(entry.fence));
    if (entry.list)
        spareLists_.push_back(std::move(entry.list));
}

void NativePlumeTimeline::PollRetire(std::uint64_t stopAt, Clock::time_point deadline) const
{
    while (!lost_ && !inFlight_.empty() && completed_ < stopAt && Clock::now() < deadline)
    {
        const RenderWaitResult waited = queue_.waitForCommandFence(inFlight_.front().fence.get(), 0);
        if (waited.status == RenderWaitStatus::TIMEOUT)
            return;
        if (waited.status != RenderWaitStatus::SIGNALED)
        {
            lost_ = true;
            break;
        }
        Retire(std::move(inFlight_.front()));
        inFlight_.pop_front();
    }
    changed_.notify_all();
}

void NativePlumeTimeline::BlockOnOldest(std::unique_lock<std::mutex>& lock, std::uint64_t sliceNs, std::uint64_t stopAt, Clock::time_point deadline) const
{
    // Only the thread that set waiting_ touches the oldest fence until it
    // reacquires the lock, and submissions only append, so the fence and the
    // entry stay put while the lock is released.
    waiting_                  = true;
    RenderCommandFence* fence = inFlight_.front().fence.get();
    lock.unlock();
    const RenderWaitResult waited = queue_.waitForCommandFence(fence, sliceNs);
    lock.lock();
    waiting_ = false;
    if (waited.status == RenderWaitStatus::SIGNALED)
    {
        Retire(std::move(inFlight_.front()));
        inFlight_.pop_front();
        PollRetire(stopAt, deadline);
    }
    else if (waited.status != RenderWaitStatus::TIMEOUT)
        lost_ = true;
    changed_.notify_all();
}

} // namespace rerevved::gpu
