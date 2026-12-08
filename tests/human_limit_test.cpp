#include "human_limit.h"

#include "human_limit_hooks.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <filesystem>

#include <rex/kernel/init.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

namespace
{

using namespace rerevved::human_limit;

constexpr uint32_t kSession = 0x83140100;

} // namespace

TEST_CASE("human_limit", "[ctest][human-limit]")
{
    UNSCOPED_INFO("offline modes hold one human");
    for (const uint32_t type : { 1u, 2u, 3u, 4u })
    {
        for (const uint32_t mode : { 0u, 1u, 2u, 3u, 7u })
        {
            CHECK(HumanLimit(mode, type) == 1);
        }
    }

    UNSCOPED_INFO("head-to-head holds two humans online");
    for (const uint32_t mode : { 4u, 5u, 6u })
    {
        CHECK(HumanLimit(mode, 1) == 2);
    }

    UNSCOPED_INFO("free-for-all holds seven humans in modes 4 and 6");
    CHECK(HumanLimit(4, 3) == 7);
    CHECK(HumanLimit(6, 3) == 7);

    UNSCOPED_INFO("mode 5 keeps the native limit");
    CHECK(HumanLimit(5, 3) == 4);

    UNSCOPED_INFO("team and scenario games keep the native limit");
    for (const uint32_t type : { 2u, 4u })
    {
        for (const uint32_t mode : { 4u, 5u, 6u })
        {
            CHECK(HumanLimit(mode, type) == 4);
        }
    }
}

TEST_CASE("human_limit_hook_reads_the_session_object", "[ctest][human-limit]")
{
    rex::Runtime runtime{ std::filesystem::path{} };
    REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == 0);
    constexpr uint32_t allocation = rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
    constexpr uint32_t writable   = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
    auto*              heap       = runtime.memory()->LookupHeap(0x83140000);
    REQUIRE((heap && heap->AllocFixed(0x83140000, 0x10000, 0x10000, allocation, writable)));
    uint8_t* object = runtime.memory()->virtual_membase() + kSession;
    auto     expand = [&](uint32_t mode, uint32_t type, PPCRegister& limit)
    {
        rex::memory::store_and_swap<uint32_t>(object + kModeOffset, mode);
        rex::memory::store_and_swap<uint32_t>(object + kGameTypeOffset, type);
        // The native code leaves 2 in the register before its `li rX,4`.
        limit.u64 = 2;
        PPCRegister session{};
        session.u64 = 0xAABBCCDD00000000ull | kSession;
        return ExpandHumanLimit(limit, session);
    };

    PPCRegister limit{};
    CHECK(expand(4, 3, limit));
    CHECK(limit.u64 == 7);
    CHECK(expand(6, 3, limit));
    CHECK(limit.u64 == 7);

    // False leaves the register for the native `li rX,4`.
    CHECK_FALSE(expand(5, 3, limit));
    CHECK(limit.u64 == 2);
    CHECK_FALSE(expand(4, 2, limit));
    CHECK(limit.u64 == 2);
    CHECK_FALSE(expand(6, 4, limit));
    CHECK(limit.u64 == 2);
    // A byte-swapped type 3 is not free-for-all.
    CHECK_FALSE(expand(4, 0x03000000, limit));
    CHECK(limit.u64 == 2);

    PPCRegister none{};
    limit.u64 = 2;
    CHECK_FALSE(ExpandHumanLimit(limit, none));
    CHECK(limit.u64 == 2);
}
