#include "gpu/guest_d3d/hook_stop_scope.h"
#include "gpu/guest_d3d/original_census.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <thread>

using rerevved::gpu::guest_d3d::CloseGate;
using rerevved::gpu::guest_d3d::DeviceSectionOwnedOrUnknown;
using rerevved::gpu::guest_d3d::FrameStopScope;
using rerevved::gpu::guest_d3d::HookFamily;
using rerevved::gpu::guest_d3d::HookStopHold;
using rerevved::gpu::guest_d3d::NoteThreadBody;

namespace
{

// Runs `body` on its own thread and fails instead of hanging. The thread owns its callable and
// promise, so a detached thread after a timeout references nothing that went out of scope.
template <typename Body>
void runOnThread(Body body)
{
    auto        done     = std::make_shared<std::promise<void>>();
    auto        finished = done->get_future();
    std::thread thread(
        [done, body = std::move(body)]() mutable
        {
            body();
            done->set_value();
        });
    const bool completed = finished.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    if (completed)
        thread.join();
    else
        thread.detach();
    REQUIRE(completed);
}

// A thread that runs `body`, reports it is ready, waits for finish() and then ends. Every wait
// is bounded. A body that stalls before its latch is detached after one bounded wait, so a failed
// run reports instead of hanging; the thread owns its state.
class Owner
{
public:
    template <typename Body>
    void start(Body body)
    {
        thread = std::thread(
            [state = state, body = std::move(body)]() mutable
            {
                state->ok = body();
                state->ready.set_value();
                state->go.wait_for(std::chrono::seconds(10));
            });
    }

    bool waitReady()
    {
        ready = ready || readyFuture.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        return ready;
    }

    void finish()
    {
        release();
        reap();
    }

    bool result() const
    {
        return state->ok;
    }

    ~Owner()
    {
        release();
        reap();
    }

private:
    struct State
    {
        std::promise<void>       ready;
        std::promise<void>       goPromise;
        std::shared_future<void> go = goPromise.get_future().share();
        bool                     ok = false;
    };

    void release()
    {
        if (!released.exchange(true))
            state->goPromise.set_value();
    }

    void reap()
    {
        if (!thread.joinable())
            return;
        if (waitReady())
            thread.join();
        else
            thread.detach();
    }

    std::shared_ptr<State> state       = std::make_shared<State>();
    std::future<void>      readyFuture = state->ready.get_future();
    std::atomic<bool>      released{ false };
    bool                   ready = false;
    std::thread            thread;
};

// Marks the close committed for one test and restores the process-wide state after it.
struct CommittedClose
{
    CommittedClose()
    {
        rerevved::close_deadline::committed.store(true);
        CloseGate::ResetForTest();
    }

    ~CommittedClose()
    {
        rerevved::close_deadline::committed.store(false);
        CloseGate::ResetForTest();
    }
};

struct Calls
{
    int owns = 0;
    int park = 0;
};

// The gate with the SDK's "would park now" answer fixed to true.
template <typename Owns, typename Park>
bool parkAt(Owns&& owns, Park&& park)
{
    return CloseGate::ParkAtBoundary(owns, []
                                     {
                                         return true;
                                     },
                                     park);
}

} // namespace

TEST_CASE("frame stop scope enter and release are idempotent", "[ctest][hook-stop]")
{
    runOnThread(
        []
        {
            REQUIRE_FALSE(FrameStopScope::Held());
            FrameStopScope::Enter();
            FrameStopScope::Enter();
            REQUIRE(FrameStopScope::Held());
            FrameStopScope::Release();
            REQUIRE_FALSE(FrameStopScope::Held());
            FrameStopScope::Release();
            REQUIRE_FALSE(FrameStopScope::Held());
        });
}

TEST_CASE("frame stop scope belongs to its thread", "[ctest][hook-stop]")
{
    Owner owner;
    owner.start(
        []
        {
            FrameStopScope::Enter();
            return FrameStopScope::Held();
        });
    REQUIRE(owner.waitReady());
    // A release on another thread touches only that thread's own slot.
    runOnThread(
        []
        {
            FrameStopScope::Release();
            REQUIRE_FALSE(FrameStopScope::Held());
        });
    owner.finish();
    REQUIRE(owner.result());
}

TEST_CASE("frame stop scope does not leak across thread exit", "[ctest][hook-stop]")
{
    // A thread that ends while holding its scope never releases it by hand; its thread-local
    // slot destroys the deferral. The next thread starts clear.
    runOnThread([]
                {
                    FrameStopScope::Enter();
                });
    runOnThread([]
                {
                    REQUIRE_FALSE(FrameStopScope::Held());
                });
}

TEST_CASE("a section keeps the frame scope until it ends", "[ctest][hook-stop]")
{
    runOnThread(
        []
        {
            // A release inside the worker's section releases nothing.
            FrameStopScope::EnterSection();
            REQUIRE(FrameStopScope::InSection());
            FrameStopScope::Release();
            REQUIRE(FrameStopScope::Held());
            FrameStopScope::LeaveSection();
            REQUIRE_FALSE(FrameStopScope::Held());
            REQUIRE_FALSE(FrameStopScope::InSection());
            // Outside a section a release works again.
            FrameStopScope::Enter();
            FrameStopScope::Release();
            REQUIRE_FALSE(FrameStopScope::Held());
        });
}

TEST_CASE("a section belongs to its thread", "[ctest][hook-stop]")
{
    Owner owner;
    owner.start(
        []
        {
            FrameStopScope::EnterSection();
            return FrameStopScope::InSection();
        });
    REQUIRE(owner.waitReady());
    auto otherSawSection = std::make_shared<std::atomic<bool>>(true);
    runOnThread([otherSawSection]
                {
                    *otherSawSection = FrameStopScope::InSection();
                });
    owner.finish();
    REQUIRE(owner.result());
    REQUIRE_FALSE(otherSawSection->load());
}

TEST_CASE("a hook's stop hold starts no frame scope", "[ctest][hook-stop]")
{
    runOnThread(
        []
        {
            {
                const HookStopHold hold(HookFamily::Route);
                REQUIRE_FALSE(FrameStopScope::Held());
            }
            const HookStopHold worker(HookFamily::WorkerBody);
            REQUIRE_FALSE(FrameStopScope::Held());
        });
}

TEST_CASE("the gate does nothing before the close is committed", "[ctest][hook-stop]")
{
    rerevved::close_deadline::committed.store(false);
    CloseGate::ResetForTest();
    runOnThread(
        []
        {
            Calls      calls;
            const bool parked = parkAt(
                [&]
                {
                    ++calls.owns;
                    return false;
                },
                [&]
                {
                    ++calls.park;
                    return true;
                });
            REQUIRE_FALSE(parked);
            REQUIRE(calls.owns == 0);
            REQUIRE(calls.park == 0);
        });
    REQUIRE_FALSE(CloseGate::ProducerParked());
}

TEST_CASE("a committed close parks a thread at its boundary", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    runOnThread(
        []
        {
            Calls      calls;
            const bool parked = parkAt(
                [&]
                {
                    ++calls.owns;
                    return false;
                },
                [&]
                {
                    ++calls.park;
                    return true;
                });
            REQUIRE(parked);
            REQUIRE(calls.owns == 1);
            REQUIRE(calls.park == 1);
        });
    REQUIRE(CloseGate::ProducerParked());
}

TEST_CASE("the gate clears its mark when the park did not happen", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    runOnThread(
        []
        {
            // The SDK declines under a deferral and on a non-guest thread.
            const bool parked = parkAt([]
                                       {
                                           return false;
                                       },
                                       []
                                       {
                                           return false;
                                       });
            REQUIRE_FALSE(parked);
        });
    REQUIRE_FALSE(CloseGate::ProducerParked());
}

TEST_CASE("the gate never parks a thread that owns the device section", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    runOnThread(
        []
        {
            Calls      calls;
            const bool parked = parkAt(
                [&]
                {
                    ++calls.owns;
                    return true;
                },
                [&]
                {
                    ++calls.park;
                    return true;
                });
            REQUIRE_FALSE(parked);
            REQUIRE(calls.owns == 1);
            REQUIRE(calls.park == 0);
        });
    REQUIRE_FALSE(CloseGate::ProducerParked());
}

TEST_CASE("the gate never parks a thread holding the worker's frame scope", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    runOnThread(
        []
        {
            Calls      calls;
            const auto park = [&]
            {
                ++calls.park;
                return true;
            };
            FrameStopScope::Enter();
            REQUIRE_FALSE(parkAt([]
                                 {
                                     return false;
                                 },
                                 park));
            FrameStopScope::Release();
            FrameStopScope::EnterSection();
            REQUIRE_FALSE(parkAt([]
                                 {
                                     return false;
                                 },
                                 park));
            FrameStopScope::LeaveSection();
            REQUIRE(calls.park == 0);
            // Both ended: the thread is a producer again.
            REQUIRE(parkAt([]
                           {
                               return false;
                           },
                           park));
            REQUIRE(calls.park == 1);
        });
}

TEST_CASE("only the replay worker body marks its thread a consumer", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    for (const std::uint32_t address : { 0x826A4638U, 0x826A4630U, 0x826A4150U, 0x826ABB90U })
    {
        runOnThread(
            [address]
            {
                NoteThreadBody(address);
                REQUIRE_FALSE(CloseGate::ConsumerThread());
            });
    }
    // The worker never parks through the gate, wherever it calls the swap owner.
    runOnThread(
        []
        {
            NoteThreadBody(0x826ABEA8);
            REQUIRE(CloseGate::ConsumerThread());
            Calls calls;
            REQUIRE_FALSE(parkAt(
                []
                {
                    return false;
                },
                [&]
                {
                    ++calls.park;
                    return true;
                }));
            REQUIRE(calls.park == 0);
        });
    REQUIRE_FALSE(CloseGate::ProducerParked());
}

TEST_CASE("a consumer mark belongs to its thread", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    Owner                owner;
    owner.start(
        []
        {
            CloseGate::MarkConsumerThread();
            return CloseGate::ConsumerThread();
        });
    REQUIRE(owner.waitReady());
    runOnThread(
        []
        {
            REQUIRE_FALSE(CloseGate::ConsumerThread());
            REQUIRE(parkAt([]
                           {
                               return false;
                           },
                           []
                           {
                               return true;
                           }));
        });
    owner.finish();
    REQUIRE(owner.result());
}

TEST_CASE("the gate publishes its mark only when the SDK would park", "[ctest][hook-stop]")
{
    const CommittedClose committed;
    runOnThread(
        []
        {
            Calls      calls;
            const bool parked = CloseGate::ParkAtBoundary(
                []
                {
                    return false;
                },
                []
                {
                    return false;
                },
                [&]
                {
                    ++calls.park;
                    return true;
                });
            REQUIRE_FALSE(parked);
            REQUIRE(calls.park == 0);
        });
    // Declined before the mark, so the UI never saw a park that did not happen.
    REQUIRE_FALSE(CloseGate::ProducerParked());
}

TEST_CASE("an unknown device section is never parked in", "[ctest][hook-stop]")
{
    const auto readNothing = [](std::uint32_t, std::uint32_t&)
    {
        return false;
    };
    const auto words = [](std::uint32_t recursion, std::uint32_t owner)
    {
        return [recursion, owner](std::uint32_t address, std::uint32_t& value)
        {
            // Section at 0x10000 + 0x3A60: recursion at +0x14, owner at +0x18.
            if (address == 0x10000 + 0x3A60 + 0x14)
                value = recursion;
            else if (address == 0x10000 + 0x3A60 + 0x18)
                value = owner;
            else
                return false;
            return true;
        };
    };
    const std::optional<std::uint32_t> self = 0x7000;
    // No device, no thread, an unreadable section: unknown reads as owned.
    REQUIRE(DeviceSectionOwnedOrUnknown(0, self, words(0, 0)));
    REQUIRE(DeviceSectionOwnedOrUnknown(0x10000, std::nullopt, words(0, 0)));
    REQUIRE(DeviceSectionOwnedOrUnknown(0x10000, self, readNothing));
    // A readable section decides: free, held by another thread, held by this one.
    REQUIRE_FALSE(DeviceSectionOwnedOrUnknown(0x10000, self, words(0, 0)));
    REQUIRE_FALSE(DeviceSectionOwnedOrUnknown(0x10000, self, words(1, 0x8000)));
    REQUIRE(DeviceSectionOwnedOrUnknown(0x10000, self, words(2, 0x7000)));
    // An unknown device keeps the gate from parking.
    const CommittedClose committed;
    runOnThread(
        []
        {
            Calls calls;
            REQUIRE_FALSE(parkAt(
                []
                {
                    return DeviceSectionOwnedOrUnknown(0, std::optional<std::uint32_t>(1), [](std::uint32_t, std::uint32_t&)
                                                       {
                                                           return false;
                                                       });
                },
                [&]
                {
                    ++calls.park;
                    return true;
                }));
            REQUIRE(calls.park == 0);
        });
}
