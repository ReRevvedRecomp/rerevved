// The published resource registry read without its lock (guest_resource_mirrors_published_copy) and, hidden,
// hook_shell_bench: the locked and the lock-free read alternated in blocks, the order flipping every pair
// (REREVVED_HOOK_BENCH_PAIRS, 15), with the median ns per call.
#include "gpu/guest_d3d/resource_mirror_registry.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace rerevved::gpu::guest_d3d;

TEST_CASE("guest_resource_mirrors_published_copy", "[ctest][guest-resource-mirrors][timeout-60]")
{
    struct Withdrawn
    {
        ~Withdrawn()
        {
            PublishGuestResourceMirrors(nullptr);
        }
    } withdrawn;

    REQUIRE(PublishedGuestResourceMirrors() == nullptr);

    auto first = std::make_shared<GuestResourceMirrors>(GuestResourceMirrors::Config{});
    PublishGuestResourceMirrors(first);
    REQUIRE((PublishedGuestResourceMirrors() == first && PublishedGuestResourceMirrors() == first && PublishedGuestResourceMirrorsLocked() == first));
    REQUIRE(guestResourceMirrorsEnabled.load());

    UNSCOPED_INFO("a new publication replaces the thread's copy");
    auto second = std::make_shared<GuestResourceMirrors>(GuestResourceMirrors::Config{});
    PublishGuestResourceMirrors(second);
    REQUIRE((PublishedGuestResourceMirrors() == second && PublishedGuestResourceMirrorsLocked() == second));

    UNSCOPED_INFO("a withdrawal answers null");
    PublishGuestResourceMirrors(nullptr);
    REQUIRE((PublishedGuestResourceMirrors() == nullptr && !guestResourceMirrorsEnabled.load()));

    UNSCOPED_INFO("a registry its owner drops without withdrawing it answers null and turns the hooks off, as the locked read does");
    PublishGuestResourceMirrors(first);
    REQUIRE((PublishedGuestResourceMirrors() == first && guestResourceMirrorsEnabled.load()));
    first.reset();
    REQUIRE((PublishedGuestResourceMirrors() == nullptr && !guestResourceMirrorsEnabled.load() && PublishedGuestResourceMirrorsLocked() == nullptr));
}

namespace
{

std::size_t benchPairs()
{
    const char* text = std::getenv("REREVVED_HOOK_BENCH_PAIRS");
    return text ? std::clamp<std::size_t>(std::stoul(text), 3, 101) : std::size_t{ 15 };
}

double median(std::vector<double> values)
{
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

// Runs `oldCall` and `newCall` `calls` times each per block, alternating, the order flipping every pair, and prints the
// medians of ns per call and their difference.
template <typename Old, typename New>
void alternate(const char* name, std::size_t calls, double perSwap, Old&& oldCall, New&& newCall)
{
    const auto pairs = benchPairs();
    const auto block = [&](auto& call)
    {
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            call();
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / double(calls);
    };
    (void)block(oldCall);
    (void)block(newCall);
    std::vector<double> before, after;
    for (std::size_t i = 0; i < pairs; ++i)
        for (const bool newFirst : { (i & 1) != 0, (i & 1) == 0 })
            (newFirst ? after : before).push_back(newFirst ? block(newCall) : block(oldCall));
    const double drop = median(before) - median(after);
    std::cout << std::format("BENCH {} pairs={} calls_per_block={} old_ns={:.2f} new_ns={:.2f} drop_ns={:.2f} ms_per_heavy_swap={:.4f} (at {} calls)\n", name, pairs, calls, median(before), median(after), drop, drop * perSwap / 1e6, perSwap);
    for (std::size_t i = 0; i < pairs; ++i)
        std::cout << std::format("BENCH {} pair {} old={:.2f} new={:.2f}\n", name, i, before[i], after[i]);
}

} // namespace

TEST_CASE("hook_shell_bench", "[.][renderer-research][hook-shell-bench][timeout-900]")
{
    // M: the registry read of each resource hook, 5,491 resource calls per heavy swap; the answer is held and dropped as
    // ObserveGuestResourceCall holds it.
    {
        auto mirrors = std::make_shared<GuestResourceMirrors>(GuestResourceMirrors::Config{});
        PublishGuestResourceMirrors(mirrors);
        std::uintptr_t sink = 0;
        alternate(
            "published_mirrors", 5491, 5491.0, [&]
            {
                const auto held = PublishedGuestResourceMirrorsLocked();
                sink += reinterpret_cast<std::uintptr_t>(held.get());
            },
            [&]
            {
                const auto held = PublishedGuestResourceMirrors();
                sink += reinterpret_cast<std::uintptr_t>(held.get());
            });
        PublishGuestResourceMirrors(nullptr);
        REQUIRE(sink != 0);
    }
}
