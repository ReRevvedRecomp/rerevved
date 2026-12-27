#include "gpu/d3d12/native_gpu_timeline.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

using namespace rerevved::gpu;
using namespace std::chrono_literals;

namespace
{

// A timeline a test advances by hand; Wait polls as a plain implementation would.
class FakeTimeline final : public NativeGpuTimeline
{
public:
    std::atomic<std::uint64_t> value{ 0 };

    std::uint64_t Completed() const override
    {
        return value.load();
    }

    std::uint64_t Wait(std::uint64_t target, std::chrono::steady_clock::time_point deadline) const override
    {
        for (;;)
        {
            const auto completed = value.load();
            if (completed >= target || completed == kNativeGpuTimelineLost || std::chrono::steady_clock::now() >= deadline)
                return completed;
            std::this_thread::sleep_for(1ms);
        }
    }
};

} // namespace

TEST_CASE("native_gpu_timeline", "[ctest][native-gpu-timeline][timeout-60]")
{
    FakeTimeline       fake;
    NativeGpuTimeline& timeline = fake;
    const auto         soon     = []
    {
        return std::chrono::steady_clock::now() + 20ms;
    };

    {
        UNSCOPED_INFO("a timeline starts at zero and reports each completed value in order");
        REQUIRE(timeline.Completed() == 0);
        fake.value = 3;
        REQUIRE(timeline.Completed() == 3);
        fake.value = 7;
        REQUIRE(timeline.Completed() == 7);
    }
    {
        UNSCOPED_INFO("a wait on a reached value returns it without waiting for the deadline");
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(timeline.Wait(5, start + 10s) == 7);
        REQUIRE(std::chrono::steady_clock::now() - start < 5s);
    }
    {
        UNSCOPED_INFO("a wait on an unreached value ends at its deadline with the current value");
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(timeline.Wait(9, soon()) == 7);
        REQUIRE(std::chrono::steady_clock::now() - start >= 20ms);
    }
    {
        UNSCOPED_INFO("a wait wakes when the value is reached before the deadline");
        std::thread signal(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                fake.value = 9;
            });
        const auto waited = timeline.Wait(9, std::chrono::steady_clock::now() + 10s);
        signal.join();
        REQUIRE(waited == 9);
    }
    {
        UNSCOPED_INFO("device loss ends a pending wait with the lost sentinel");
        std::thread lose(
            [&]
            {
                std::this_thread::sleep_for(10ms);
                fake.value = kNativeGpuTimelineLost;
            });
        const auto waited = timeline.Wait(100, std::chrono::steady_clock::now() + 10s);
        lose.join();
        REQUIRE(waited == kNativeGpuTimelineLost);
        REQUIRE(timeline.Completed() == kNativeGpuTimelineLost);
    }
}
