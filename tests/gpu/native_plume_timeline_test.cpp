// The Plume completion timeline: its contract against a scripted queue, and
// real submissions through Plume on D3D12 and Vulkan, each on a machine that
// has the API.

#include "gpu/plume/native_plume_timeline.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include "native_plume_backend_probe.h"
#include "native_recording_vulkan_helpers.h"
#endif

using namespace rerevved::gpu;
using namespace plume;
using namespace std::chrono_literals;

namespace
{

// A list that records nothing.
class EmptyList final : public RenderCommandList
{
public:
    // Recorded since the last submission; Vulkan lists submit once per recording.
    bool fresh = false;

    void begin() override
    {
        fresh = true;
    }

    void end() override
    {
    }

    void barriers(RenderBarrierStages, const RenderBufferBarrier*, uint32_t, const RenderTextureBarrier*, uint32_t) override
    {
    }

    void dispatch(uint32_t, uint32_t, uint32_t) override
    {
    }

    void traceRays(uint32_t, uint32_t, uint32_t, RenderBufferReference, const RenderShaderBindingGroupsInfo&) override
    {
    }

    void drawInstanced(uint32_t, uint32_t, uint32_t, uint32_t) override
    {
    }

    void drawIndexedInstanced(uint32_t, uint32_t, uint32_t, int32_t, uint32_t) override
    {
    }

    void setPipeline(const RenderPipeline*) override
    {
    }

    void setComputePipelineLayout(const RenderPipelineLayout*) override
    {
    }

    void setComputePushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setComputeDescriptorSet(RenderDescriptorSet*, uint32_t) override
    {
    }

    void setGraphicsPipelineLayout(const RenderPipelineLayout*) override
    {
    }

    void setGraphicsPushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setGraphicsDescriptorSet(RenderDescriptorSet*, uint32_t) override
    {
    }

    void setGraphicsRootDescriptor(RenderBufferReference, uint32_t) override
    {
    }

    void setRaytracingPipelineLayout(const RenderPipelineLayout*) override
    {
    }

    void setRaytracingPushConstants(uint32_t, const void*, uint32_t, uint32_t) override
    {
    }

    void setRaytracingDescriptorSet(RenderDescriptorSet*, uint32_t) override
    {
    }

    void setIndexBuffer(const RenderIndexBufferView*) override
    {
    }

    void setVertexBuffers(uint32_t, const RenderVertexBufferView*, uint32_t, const RenderInputSlot*) override
    {
    }

    void setViewports(const RenderViewport*, uint32_t) override
    {
    }

    void setScissors(const RenderRect*, uint32_t) override
    {
    }

    void setFramebuffer(const RenderFramebuffer*) override
    {
    }

    void setDepthBias(float, float, float) override
    {
    }

    void setStencilReference(uint32_t) override
    {
    }

    void clearColor(uint32_t, RenderColor, const RenderRect*, uint32_t) override
    {
    }

    void clearDepthStencil(bool, bool, float, uint32_t, const RenderRect*, uint32_t) override
    {
    }

    void copyBufferRegion(RenderBufferReference, RenderBufferReference, uint64_t) override
    {
    }

    void copyTextureRegion(const RenderTextureCopyLocation&, const RenderTextureCopyLocation&, uint32_t, uint32_t, uint32_t, const RenderBox*) override
    {
    }

    void copyBuffer(const RenderBuffer*, const RenderBuffer*) override
    {
    }

    void copyTexture(const RenderTexture*, const RenderTexture*) override
    {
    }

    void resolveTexture(const RenderTexture*, const RenderTexture*) override
    {
    }

    void resolveTextureRegion(const RenderTexture*, uint32_t, uint32_t, const RenderTexture*, const RenderRect*, RenderResolveMode) override
    {
    }

    void buildBottomLevelAS(const RenderAccelerationStructure*, RenderBufferReference, const RenderBottomLevelASBuildInfo&) override
    {
    }

    void buildTopLevelAS(const RenderAccelerationStructure*, RenderBufferReference, RenderBufferReference, const RenderTopLevelASBuildInfo&) override
    {
    }

    void discardTexture(const RenderTexture*) override
    {
    }

    void resetQueryPool(const RenderQueryPool*, uint32_t, uint32_t) override
    {
    }

    void writeTimestamp(const RenderQueryPool*, uint32_t) override
    {
    }
};

// A queue whose "GPU" the test advances by hand, in any order.
class ScriptedQueue final : public RenderCommandQueue
{
public:
    struct Fence final : RenderCommandFence
    {
        std::atomic<bool> signaled{ false };
        bool              valid     = true;
        std::atomic<int>* destroyed = nullptr;

        ~Fence() override
        {
            if (destroyed)
                ++*destroyed;
        }

        bool isValid() const override
        {
            return valid;
        }
    };

    std::atomic<bool> lost{ false };
    // The status the next submissions return.
    RenderSubmitStatus nextSubmit    = RenderSubmitStatus::SUBMITTED;
    int                fencesCreated = 0, listsCreated = 0;
    std::atomic<int>   fencesDestroyed{ 0 }, listsDestroyed{ 0 }, blockingWaits{ 0 };
    // Submissions of a list that was not recorded again since its last one.
    int staleSubmits = 0;
    // Submissions that passed no list pointer or a count of zero.
    int                 badSubmits = 0;
    std::vector<Fence*> pending;
    std::mutex          mutex;

    bool nextFenceInvalid = false;
    // Whether a failed submission reports that nothing was queued.
    bool nextNothingQueued = false;

    std::unique_ptr<RenderCommandFence> MakeFence()
    {
        ++fencesCreated;
        auto fence       = std::make_unique<Fence>();
        fence->valid     = !nextFenceInvalid;
        fence->destroyed = &fencesDestroyed;
        return fence;
    }

    std::unique_ptr<RenderCommandList> MakeList()
    {
        ++listsCreated;
        return std::make_unique<EmptyList>();
    }

    // A list the test records itself, as a caller of Submit would.
    std::unique_ptr<RenderCommandList> MakeRecordedList()
    {
        auto list = MakeList();
        list->begin();
        list->end();
        return list;
    }

    // Signals the oldest count pending fences.
    void Complete(std::size_t count)
    {
        std::lock_guard lock(mutex);
        for (std::size_t index = 0; index < count && !pending.empty(); ++index)
        {
            pending.front()->signaled = true;
            pending.erase(pending.begin());
        }
    }

    // Signals the index-th pending fence alone.
    void CompleteAt(std::size_t index)
    {
        std::lock_guard lock(mutex);
        pending.at(index)->signaled = true;
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(index));
    }

    std::unique_ptr<RenderCommandList> createCommandList() override
    {
        return nullptr;
    }

    std::unique_ptr<RenderSwapChain> createSwapChain(const RenderSwapChainDesc&) override
    {
        return nullptr;
    }

    void executeCommandLists(const RenderCommandList**, uint32_t, RenderCommandSemaphore**, uint32_t, RenderCommandSemaphore**, uint32_t, RenderCommandFence*) override
    {
    }

    void waitForCommandFence(RenderCommandFence*) override
    {
    }

    RenderSubmitResult executeCommandListsChecked(const RenderCommandList** lists, uint32_t count, RenderCommandSemaphore**, uint32_t, RenderCommandSemaphore**, uint32_t, RenderCommandFence* signalFence) override
    {
        if (!lists || count == 0 || !lists[0])
            ++badSubmits;
        else
            for (uint32_t index = 0; index < count; ++index)
            {
                auto* list = const_cast<EmptyList*>(static_cast<const EmptyList*>(lists[index]));
                if (!list->fresh)
                    ++staleSubmits;
                list->fresh = false;
            }
        RenderSubmitResult result;
        result.status        = nextSubmit;
        result.nothingQueued = nextNothingQueued && nextSubmit != RenderSubmitStatus::SUBMITTED;
        if (nextSubmit == RenderSubmitStatus::SUBMITTED)
        {
            std::lock_guard lock(mutex);
            pending.push_back(static_cast<Fence*>(signalFence));
        }
        return result;
    }

    RenderWaitResult waitForCommandFence(RenderCommandFence* fence, uint64_t timeoutNs) override
    {
        auto*      scripted = static_cast<Fence*>(fence);
        const auto end      = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeoutNs);
        if (timeoutNs > 0)
            ++blockingWaits;
        for (;;)
        {
            RenderWaitResult result;
            if (lost)
            {
                result.status = RenderWaitStatus::DEVICE_LOST;
                return result;
            }
            if (scripted->signaled.exchange(false))
            {
                result.status = RenderWaitStatus::SIGNALED;
                return result;
            }
            if (std::chrono::steady_clock::now() >= end)
            {
                result.status = RenderWaitStatus::TIMEOUT;
                return result;
            }
            std::this_thread::sleep_for(100us);
        }
    }
};

struct Rig
{
    ScriptedQueue       queue;
    std::atomic<bool>   probeLost{ false };
    NativePlumeTimeline timeline;

    Rig()
    : timeline(
          queue,
          [this]
          {
              return queue.MakeFence();
          },
          [this]
          {
              return queue.MakeList();
          },
          [this]
          {
              return probeLost.load();
          })
    {
    }
};

auto Soon(std::chrono::milliseconds span = 20ms)
{
    return std::chrono::steady_clock::now() + span;
}

} // namespace

TEST_CASE("native_plume_timeline_scripted", "[ctest][native-plume-timeline]")
{
    Rig                      rig;
    auto&                    queue    = rig.queue;
    auto&                    timeline = rig.timeline;
    const NativeGpuTimeline& neutral  = timeline;

    {
        UNSCOPED_INFO("a new timeline is at zero and a wait on zero returns at once");
        REQUIRE(neutral.Completed() == 0);
        REQUIRE(timeline.Submitted() == 0);
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(0, start + 10s) == 0);
        REQUIRE(std::chrono::steady_clock::now() - start < 5s);
    }
    {
        UNSCOPED_INFO("each submission takes the next value and none completes until its fence signals");
        const auto first  = timeline.Signal();
        const auto second = timeline.Signal();
        const auto third  = timeline.Signal();
        REQUIRE(first.status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(first.value == 1);
        REQUIRE(second.value == 2);
        REQUIRE(third.value == 3);
        REQUIRE(timeline.Submitted() == 3);
        REQUIRE(neutral.Completed() == 0);
        queue.Complete(1);
        REQUIRE(neutral.Completed() == 1);
        queue.Complete(2);
        REQUIRE(neutral.Completed() == 3);
        UNSCOPED_INFO("a signal submits an empty list, never a null or empty batch");
        REQUIRE(queue.badSubmits == 0);
    }
    {
        UNSCOPED_INFO("a submission of recorded lists passes them through");
        const RenderCommandList* lists[2] = { rig.queue.MakeRecordedList().release(), rig.queue.MakeRecordedList().release() };
        const auto               value    = timeline.Submit(lists, 2).value;
        REQUIRE(value == 4);
        queue.Complete(1);
        REQUIRE(neutral.Wait(value, Soon(10s)) == 4);
        delete lists[0];
        delete lists[1];
        REQUIRE(queue.badSubmits == 0);
        UNSCOPED_INFO("a submission of no lists is a signal");
        REQUIRE(timeline.Submit(nullptr, 0).value == 5);
        queue.Complete(1);
        REQUIRE(neutral.Wait(5, Soon(10s)) == 5);
        REQUIRE(queue.badSubmits == 0);
    }
    {
        UNSCOPED_INFO("a wait on a reached value returns it without waiting for the deadline");
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(2, start + 10s) == 5);
        REQUIRE(std::chrono::steady_clock::now() - start < 5s);
    }
    {
        UNSCOPED_INFO("a wait on an unsubmitted value ends at its deadline with the current value");
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(9, Soon()) == 5);
        REQUIRE(std::chrono::steady_clock::now() - start >= 20ms);
    }
    {
        UNSCOPED_INFO("a wait on a submitted value that never completes ends at its deadline");
        const auto pendingValue = timeline.Signal().value;
        REQUIRE(pendingValue == 6);
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(pendingValue, Soon()) == 5);
        REQUIRE(std::chrono::steady_clock::now() - start >= 20ms);
        queue.Complete(1);
        REQUIRE(neutral.Wait(pendingValue, Soon(10s)) == 6);
    }
    {
        UNSCOPED_INFO("a wait wakes when its value completes before the deadline");
        const auto  value = timeline.Signal().value;
        std::thread complete(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                queue.Complete(1);
            });
        const auto waited = neutral.Wait(value, Soon(10s));
        complete.join();
        REQUIRE(waited == value);
    }
    {
        UNSCOPED_INFO("a wait on a value not yet submitted wakes when a later submission completes it");
        const std::uint64_t next = timeline.Submitted() + 1;
        std::thread         submit(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                timeline.Signal();
                queue.Complete(1);
            });
        const auto waited = neutral.Wait(next, Soon(10s));
        submit.join();
        REQUIRE(waited == next);
    }
    {
        UNSCOPED_INFO("fences and empty lists are pooled: submissions after completion create no new ones");
        const int fences = queue.fencesCreated, lists = queue.listsCreated;
        for (int round = 0; round < 5; ++round)
        {
            const auto value = timeline.Signal().value;
            queue.Complete(1);
            REQUIRE(neutral.Wait(value, Soon(10s)) == value);
        }
        REQUIRE(queue.fencesCreated == fences);
        REQUIRE(queue.listsCreated == lists);
        UNSCOPED_INFO("a pooled list is recorded again before every submission");
        REQUIRE(queue.staleSubmits == 0);
    }
    {
        UNSCOPED_INFO("a wait retires only up to its value; a later Completed retires the rest");
        const std::uint64_t first = timeline.Submitted() + 1;
        for (int round = 0; round < 40; ++round)
            timeline.Signal();
        queue.Complete(40);
        REQUIRE(neutral.Wait(first, Soon(10s)) == first);
        REQUIRE(neutral.Completed() == first + 39);
    }
}

TEST_CASE("native_plume_timeline_teardown", "[ctest][native-plume-timeline]")
{
    ScriptedQueue queue;
    auto          timeline = std::make_unique<NativePlumeTimeline>(
        queue, [&queue]
        {
            return queue.MakeFence();
        },
        [&queue]
        {
            return queue.MakeList();
        },
        []
        {
            return false;
        });
    const NativeGpuTimeline& neutral = *timeline;
    REQUIRE(timeline->Signal().value == 1);
    std::uint64_t waited = 0;
    std::thread   waiter([&]
                         {
                           waited = neutral.Wait(5, Soon(20s));
                         });
    UNSCOPED_INFO("the waiter is blocked on the oldest fence before the timeline is destroyed");
    while (queue.blockingWaits == 0)
        std::this_thread::yield();
    queue.Complete(1);
    timeline.reset();
    waiter.join();
    UNSCOPED_INFO("destruction ends the wait with the lost value and releases every fence and list it proved idle");
    REQUIRE(waited == kNativeGpuTimelineLost);
    REQUIRE(queue.fencesDestroyed == queue.fencesCreated);
}

TEST_CASE("native_plume_timeline_out_of_order", "[ctest][native-plume-timeline]")
{
    Rig                      rig;
    const NativeGpuTimeline& neutral = rig.timeline;
    for (int count = 0; count < 4; ++count)
        REQUIRE(rig.timeline.Signal().value == std::uint64_t(count + 1));

    UNSCOPED_INFO("a later fence that finishes first never advances the timeline past an unfinished earlier one");
    rig.queue.CompleteAt(3);
    REQUIRE(neutral.Completed() == 0);
    rig.queue.CompleteAt(1);
    REQUIRE(neutral.Completed() == 0);
    REQUIRE(neutral.Wait(4, Soon()) == 0);
    rig.queue.CompleteAt(0);
    UNSCOPED_INFO("the oldest finishing releases the finished run behind it and stops at the unfinished third");
    REQUIRE(neutral.Completed() == 2);
    rig.queue.CompleteAt(0);
    REQUIRE(neutral.Wait(4, Soon(10s)) == 4);
}

TEST_CASE("native_plume_timeline_submit_while_waiting", "[ctest][native-plume-timeline]")
{
    Rig                      rig;
    const NativeGpuTimeline& neutral = rig.timeline;
    const auto               first   = rig.timeline.Signal().value;
    std::uint64_t            waited  = 0;
    std::thread              waiter([&]
                                    {
                           waited = neutral.Wait(first + 30, Soon(20s));
                                    });
    UNSCOPED_INFO("the waiter is blocked on the oldest fence before the submissions start");
    while (rig.queue.blockingWaits == 0)
        std::this_thread::yield();

    UNSCOPED_INFO("a submitter and a poller are never blocked by a thread waiting on the oldest fence");
    std::chrono::nanoseconds worst{ 0 };
    for (int round = 0; round < 30; ++round)
    {
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(rig.timeline.Signal().status == RenderSubmitStatus::SUBMITTED);
        neutral.Completed();
        worst = std::max(worst, std::chrono::steady_clock::now() - start);
    }
    CHECK(worst < 250ms);
    rig.queue.Complete(100);
    waiter.join();
    REQUIRE(waited == first + 30);
}

TEST_CASE("native_plume_timeline_wake", "[ctest][native-plume-timeline]")
{
    ScriptedQueue       queue;
    std::atomic<int>    probes{ 0 };
    NativePlumeTimeline timeline(
        queue,
        [&queue]
        {
            return queue.MakeFence();
        },
        [&queue]
        {
            return queue.MakeList();
        },
        [&probes]
        {
            ++probes;
            return false;
        });
    const NativeGpuTimeline& neutral = timeline;

    {
        UNSCOPED_INFO("a waiter on an unsubmitted value sleeps on events, not on a millisecond poll, and still ends at its deadline");
        const int  before = probes;
        const auto start  = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(3, Soon(150ms)) == 0);
        REQUIRE(std::chrono::steady_clock::now() - start >= 150ms);
        CHECK(probes - before <= 25);
    }
    {
        UNSCOPED_INFO("a waiter on a pending fence blocks in few long fence waits");
        const auto value = timeline.Signal().value;
        const int  waits = queue.blockingWaits;
        REQUIRE(neutral.Wait(value, Soon(150ms)) == 0);
        CHECK(queue.blockingWaits - waits <= 25);
        queue.Complete(1);
        REQUIRE(neutral.Wait(value, Soon(10s)) == value);
    }
    {
        UNSCOPED_INFO("waiters of different values wake in value order as the fences signal");
        const auto                 first  = timeline.Signal().value;
        const auto                 second = timeline.Signal().value;
        std::atomic<std::uint64_t> order{ 0 };
        std::uint64_t              firstAt = 0, secondAt = 0;
        std::thread                a([&]
                                     {
                          neutral.Wait(first, Soon(10s));
                          firstAt = ++order;
                                     });
        std::thread                b([&]
                                     {
                          neutral.Wait(second, Soon(10s));
                          secondAt = ++order;
                                     });
        std::this_thread::sleep_for(30ms);
        REQUIRE(order == 0);
        queue.Complete(1);
        while (order < 1)
            std::this_thread::yield();
        std::this_thread::sleep_for(30ms);
        REQUIRE(order == 1);
        queue.Complete(1);
        a.join();
        b.join();
        CHECK(firstAt == 1);
        CHECK(secondAt == 2);
    }
}

namespace
{

// Polls a condition for at most five seconds; every loop of the wake tests is bounded.
template <class Condition>
bool Within(Condition&& condition)
{
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= end)
            return false;
        std::this_thread::sleep_for(100us);
    }
    return true;
}

} // namespace

TEST_CASE("native_plume_timeline_event_wakes", "[ctest][native-plume-timeline]")
{
    // The idle timeout is far beyond the 8 s deadlines, so a waiter that ends
    // well before its deadline was woken by an event, not by a timeout.
    ScriptedQueue       queue;
    NativePlumeTimeline timeline(queue, [&queue]
                                 {
                                     return queue.MakeFence();
                                 },
                                 [&queue]
                                 {
                                     return queue.MakeList();
                                 },
                                 []
                                 {
                                     return false;
                                 });
    timeline.SetWaitSliceForTest(60s);
    const NativeGpuTimeline& neutral = timeline;

    {
        UNSCOPED_INFO("a submission wakes a waiter that is asleep on a value not yet submitted, which then ends with the fence signal");
        std::atomic<bool> done{ false };
        std::uint64_t     waited = 0;
        std::thread       waiter(
            [&]
            {
                waited = neutral.Wait(1, Soon(8s));
                done   = true;
            });
        const bool    inside    = Within([&]
                                         {
                                       return timeline.WaitersForTest() == 1;
                                         });
        std::uint64_t submitted = 0;
        bool          blocked   = false;
        if (inside)
        {
            submitted = timeline.Signal().value;
            blocked   = Within([&]
                               {
                                 return queue.blockingWaits > 0;
                               });
            queue.Complete(1);
        }
        const bool finished = Within([&]
                                     {
                                         return done.load();
                                     });
        waiter.join();
        INFO("waiter entered Wait: " << inside << ", blocked on the fence after the submit: " << blocked << ", finished before its deadline: " << finished);
        REQUIRE(inside);
        REQUIRE(submitted == 1);
        REQUIRE(blocked);
        REQUIRE(finished);
        REQUIRE(waited == 1);
    }
    {
        UNSCOPED_INFO("destruction ends a waiter that is asleep inside Wait");
        auto doomed = std::make_unique<NativePlumeTimeline>(queue, [&queue]
                                                            {
                                                                return queue.MakeFence();
                                                            },
                                                            [&queue]
                                                            {
                                                                return queue.MakeList();
                                                            },
                                                            []
                                                            {
                                                                return false;
                                                            });
        doomed->SetWaitSliceForTest(60s);
        const NativeGpuTimeline& neutralDoomed = *doomed;
        std::atomic<bool>        done{ false };
        std::uint64_t            waited = 0;
        std::thread              waiter(
            [&]
            {
                waited = neutralDoomed.Wait(3, Soon(8s));
                done   = true;
            });
        const bool inside = Within([&]
                                   {
                                       return doomed->WaitersForTest() == 1;
                                   });
        if (inside)
        {
            const auto start = std::chrono::steady_clock::now();
            doomed.reset();
            CHECK(std::chrono::steady_clock::now() - start < 4s);
        }
        waiter.join();
        REQUIRE(inside);
        REQUIRE(waited == kNativeGpuTimelineLost);
    }
}

TEST_CASE("native_plume_timeline_failures", "[ctest][native-plume-timeline]")
{
    SECTION("a submission that never reaches the queue takes no value and the timeline keeps running")
    {
        ScriptedQueue       queue;
        NativePlumeTimeline noFence(queue, []
                                    {
                                        return std::unique_ptr<RenderCommandFence>();
                                    },
                                    [&queue]
                                    {
                                        return queue.MakeList();
                                    },
                                    []
                                    {
                                        return false;
                                    });
        REQUIRE(noFence.Signal().status == RenderSubmitStatus::FAILED);
        REQUIRE(noFence.Submitted() == 0);
        REQUIRE(noFence.Completed() == 0);
        NativePlumeTimeline noList(queue, [&queue]
                                   {
                                       return queue.MakeFence();
                                   },
                                   []
                                   {
                                       return std::unique_ptr<RenderCommandList>();
                                   },
                                   []
                                   {
                                       return false;
                                   });
        REQUIRE(noList.Signal().status == RenderSubmitStatus::FAILED);
        REQUIRE(noList.Completed() == 0);
        REQUIRE(queue.pending.empty());
    }
    SECTION("a creation failure while the device is lost reports the loss")
    {
        ScriptedQueue       queue;
        std::atomic<bool>   gone{ false };
        NativePlumeTimeline noList(queue, [&queue]
                                   {
                                       return queue.MakeFence();
                                   },
                                   []
                                   {
                                       return std::unique_ptr<RenderCommandList>();
                                   },
                                   [&gone]
                                   {
                                       return gone.load();
                                   });
        REQUIRE(noList.Signal().status == RenderSubmitStatus::FAILED);
        gone = true;
        REQUIRE(noList.Signal().status == RenderSubmitStatus::DEVICE_LOST);
        REQUIRE(noList.Completed() == kNativeGpuTimelineLost);
    }
    SECTION("a fence without its native object takes no value and reports failure")
    {
        Rig rig;
        rig.queue.nextFenceInvalid = true;
        const auto invalid         = rig.timeline.Signal();
        REQUIRE(invalid.status == RenderSubmitStatus::FAILED);
        REQUIRE(invalid.value == 0);
        REQUIRE(rig.timeline.Submitted() == 0);
        REQUIRE(rig.queue.pending.empty());
        UNSCOPED_INFO("the timeline keeps running and the next valid fence works");
        rig.queue.nextFenceInvalid = false;
        REQUIRE(rig.timeline.Signal().value == 1);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Completed() == 1);
        // The scripted GPU never signals the idle proof teardown would wait for.
        rig.queue.lost = true;
    }
    SECTION("a failed submit that queued nothing takes no value, keeps the timeline running and reuses its fence")
    {
        Rig rig;
        REQUIRE(rig.timeline.Signal().value == 1);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Completed() == 1);
        rig.queue.nextSubmit        = RenderSubmitStatus::FAILED;
        rig.queue.nextNothingQueued = true;
        const int  fences           = rig.queue.fencesCreated;
        const auto failed           = rig.timeline.Signal();
        REQUIRE(failed.status == RenderSubmitStatus::FAILED);
        REQUIRE(failed.value == 0);
        REQUIRE(rig.timeline.Submitted() == 1);
        REQUIRE(rig.timeline.Completed() == 1);
        UNSCOPED_INFO("nothing was queued, so nothing is kept alive and the next submission works");
        REQUIRE(rig.queue.fencesDestroyed == 0);
        rig.queue.nextSubmit = RenderSubmitStatus::SUBMITTED;
        REQUIRE(rig.timeline.Signal().value == 2);
        REQUIRE(rig.queue.fencesCreated == fences);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Wait(2, Soon(10s)) == 2);
        UNSCOPED_INFO("a DEVICE_LOST submit is a loss even when it reports nothing queued");
        rig.queue.nextSubmit = RenderSubmitStatus::DEVICE_LOST;
        REQUIRE(rig.timeline.Signal().status == RenderSubmitStatus::DEVICE_LOST);
        REQUIRE(rig.timeline.Completed() == kNativeGpuTimelineLost);
        rig.queue.lost = true;
    }
    SECTION("a submission that fails at the queue ends the timeline and its fence is not reused")
    {
        Rig rig;
        REQUIRE(rig.timeline.Signal().value == 1);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Completed() == 1);
        rig.queue.nextSubmit = RenderSubmitStatus::FAILED;
        const auto failed    = rig.timeline.Signal();
        REQUIRE(failed.status == RenderSubmitStatus::FAILED);
        REQUIRE(failed.value == 0);
        REQUIRE(rig.timeline.Submitted() == 1);
        REQUIRE(rig.timeline.Completed() == kNativeGpuTimelineLost);
        UNSCOPED_INFO("a lost timeline refuses later submissions and ends every wait");
        rig.queue.nextSubmit = RenderSubmitStatus::SUBMITTED;
        const int fences     = rig.queue.fencesCreated;
        REQUIRE(rig.timeline.Signal().status == RenderSubmitStatus::DEVICE_LOST);
        REQUIRE(rig.queue.fencesCreated == fences);
        REQUIRE(rig.timeline.Wait(5, Soon(10s)) == kNativeGpuTimelineLost);
        UNSCOPED_INFO("the GPU may still use the failed submission's fence and list, so the timeline keeps them alive");
        REQUIRE(rig.queue.fencesDestroyed == 0);
        // With the queue lost, teardown cannot prove it idle and leaks them instead of freeing.
        rig.queue.lost = true;
    }
    SECTION("device loss at submit ends the timeline")
    {
        Rig rig;
        REQUIRE(rig.timeline.Signal().value == 1);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Completed() == 1);
        rig.queue.nextSubmit = RenderSubmitStatus::DEVICE_LOST;
        REQUIRE(rig.timeline.Signal().status == RenderSubmitStatus::DEVICE_LOST);
        REQUIRE(rig.timeline.Completed() == kNativeGpuTimelineLost);
        REQUIRE(rig.timeline.Wait(5, Soon(10s)) == kNativeGpuTimelineLost);
    }
    SECTION("device loss during a wait ends it with the lost value")
    {
        Rig         rig;
        const auto  value = rig.timeline.Signal().value;
        std::thread lose(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                rig.queue.lost = true;
            });
        const auto start  = std::chrono::steady_clock::now();
        const auto waited = rig.timeline.Wait(value, Soon(10s));
        lose.join();
        REQUIRE(waited == kNativeGpuTimelineLost);
        REQUIRE(std::chrono::steady_clock::now() - start < 5s);
        REQUIRE(rig.timeline.Completed() == kNativeGpuTimelineLost);
    }
    SECTION("a loss the device reports after every fence retired is still seen")
    {
        Rig rig;
        REQUIRE(rig.timeline.Signal().value == 1);
        rig.queue.Complete(1);
        REQUIRE(rig.timeline.Completed() == 1);
        REQUIRE(rig.timeline.Wait(1, Soon(10s)) == 1);
        rig.probeLost = true;
        REQUIRE(rig.timeline.Completed() == kNativeGpuTimelineLost);
        REQUIRE(rig.timeline.Wait(1, Soon(10s)) == kNativeGpuTimelineLost);
        REQUIRE(rig.timeline.Signal().status == RenderSubmitStatus::DEVICE_LOST);
    }
    SECTION("a reported loss ends a wait on a value nothing will reach")
    {
        Rig         rig;
        std::thread lose(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                rig.probeLost = true;
            });
        const auto start  = std::chrono::steady_clock::now();
        const auto waited = rig.timeline.Wait(7, Soon(10s));
        lose.join();
        REQUIRE(waited == kNativeGpuTimelineLost);
        REQUIRE(std::chrono::steady_clock::now() - start < 5s);
    }
}

#if defined(_WIN32)

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

namespace vkb = rerevved::tests::vulkan_bench;

struct Gpu
{
    std::unique_ptr<RenderInterface>    iface;
    std::unique_ptr<RenderDevice>       device;
    std::unique_ptr<RenderCommandQueue> queue;
    std::unique_ptr<RenderCommandList>  list;

    // The API is present on this machine, so a failure here fails the case.
    void Open(bool vulkan)
    {
        iface = vulkan ? vkb::CreateInterface() : CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(queue);
        list = queue->createCommandList();
        REQUIRE(list);
    }
};

constexpr std::uint32_t kWords = 256;

std::unique_ptr<RenderBuffer> PatternBuffer(RenderDevice& device, std::uint32_t seed)
{
    auto buffer = device.createBuffer(RenderBufferDesc::UploadBuffer(kWords * 4));
    REQUIRE(buffer);
    auto* words = static_cast<std::uint32_t*>(buffer->map());
    REQUIRE(words);
    for (std::uint32_t index = 0; index < kWords; ++index)
        words[index] = seed + index;
    REQUIRE(buffer->flushMappedRange());
    buffer->unmap();
    return buffer;
}

} // namespace

TEST_CASE("native_plume_timeline_gpu", "[ctest][native-plume-timeline][native_gpu][timeout-180]")
{
    namespace probe  = rerevved::tests::plume_probe;
    const bool d3d12 = probe::D3D12Present(), vulkanPresent = probe::VulkanPresent();
    if (!d3d12 && !vulkanPresent)
        SKIP("neither a D3D12 nor a Vulkan device is present");
    for (const bool vulkan : { false, true })
    {
        INFO(std::format("backend {}", vulkan ? "Vulkan" : "D3D12"));
        if (!(vulkan ? vulkanPresent : d3d12))
        {
            std::cout << std::format("{} is not present on this machine; its half is skipped\n", vulkan ? "Vulkan" : "D3D12");
            continue;
        }
        Gpu gpu;
        gpu.Open(vulkan);
        NativePlumeTimeline      timeline(*gpu.queue, *gpu.device);
        const NativeGpuTimeline& neutral = timeline;

        UNSCOPED_INFO("a signal with no recorded work completes in order");
        REQUIRE(neutral.Completed() == 0);
        const auto signal = timeline.Signal();
        REQUIRE(signal.status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(signal.value == 1);
        REQUIRE(neutral.Wait(1, Soon(30s)) == 1);
        REQUIRE(neutral.Completed() == 1);

        UNSCOPED_INFO("a submitted copy is finished when its value completes");
        auto upload   = PatternBuffer(*gpu.device, 100);
        auto readback = gpu.device->createBuffer(RenderBufferDesc::ReadbackBuffer(kWords * 4));
        REQUIRE(readback);
        gpu.list->begin();
        gpu.list->copyBufferRegion(readback->at(0), upload->at(0), kWords * 4);
        if (vulkan)
            REQUIRE(vkb::RecordHostReadBarrier(*gpu.list, *readback));
        gpu.list->end();
        const RenderCommandList* lists[1] = { gpu.list.get() };
        const auto               copy     = timeline.Submit(lists, 1);
        REQUIRE(copy.status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(copy.value == 2);
        REQUIRE(neutral.Wait(copy.value, Soon(30s)) == 2);
        const auto* words = static_cast<const std::uint32_t*>(readback->map());
        REQUIRE(words);
        REQUIRE(readback->invalidateMappedRange());
        std::size_t wrong = 0;
        for (std::uint32_t index = 0; index < kWords; ++index)
            wrong += words[index] != 100 + index;
        readback->unmap();
        CHECK(wrong == 0);

        UNSCOPED_INFO("values stay monotonic over many pooled signals");
        std::uint64_t last = 2;
        for (int round = 0; round < 8; ++round)
        {
            const auto next = timeline.Signal();
            REQUIRE(next.status == RenderSubmitStatus::SUBMITTED);
            REQUIRE(next.value == last + 1);
            last = next.value;
        }
        REQUIRE(neutral.Wait(last, Soon(30s)) == last);
        REQUIRE(neutral.Completed() == last);

        UNSCOPED_INFO("a wait on an unsubmitted value ends at its deadline with the current value");
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(neutral.Wait(last + 5, Soon()) == last);
        REQUIRE(std::chrono::steady_clock::now() - start >= 20ms);

        UNSCOPED_INFO("a wait wakes when another thread submits the value");
        std::uint64_t submittedValue = 0;
        std::thread   submit(
            [&]
            {
                std::this_thread::sleep_for(20ms);
                submittedValue = timeline.Signal().value;
            });
        const auto waited = neutral.Wait(last + 1, Soon(30s));
        submit.join();
        REQUIRE(submittedValue == last + 1);
        REQUIRE(waited == last + 1);
    }
}

#endif
