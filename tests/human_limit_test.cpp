#include "human_limit.h"

#include "human_limit_hooks.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <filesystem>

#include <rex/cvar.h>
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
    REQUIRE(rex::cvar::Query<int32_t>("max_players") == 4);
    PPCRegister setup{};
    setup.u32 = kSession;
    for (uint32_t cap = 4; cap <= 7; ++cap)
    {
        REQUIRE(rex::cvar::SetFlagByName("max_players", std::to_string(cap)));
        CHECK(expand(6, 3, limit));
        CHECK(limit.u64 == cap);
        CHECK(expand(4, 3, limit));
        CHECK(limit.u64 == cap);
        rex::memory::store_and_swap<uint32_t>(object + kPrivateSlotsOffset, 6);
        REQUIRE(SetAdvertisedHumanLimit(limit, setup));
        CHECK(limit.u64 == cap);
        CHECK(rex::memory::load_and_swap<uint32_t>(object + kPrivateSlotsOffset) == cap - 1);
    }
    REQUIRE(rex::cvar::SetFlagByName("max_players", "4"));
    for (uint32_t cap = 4; cap <= 7; ++cap)
    {
        const rex::live_invite::SessionStatus guest{ .active = true, .host = false, .max_members = cap };
        CHECK(SessionLimit(4, guest, true) == cap);
        CHECK(SessionLimit(4, guest, false) == cap);
        CHECK(SessionLimit(6, guest, true) == 7);
    }
    CHECK(SessionLimit(4, { .active = true, .max_members = 0 }, true) == 7);
    CHECK(SessionLimit(4, { .active = true, .max_members = 8 }, true) == 7);
    const rex::live_invite::SessionStatus host{ .active = true, .host = true, .max_members = 4 };
    REQUIRE(rex::cvar::SetFlagByName("max_players", "7"));
    CHECK(SessionLimit(4, host, true) == 4);
    CHECK(SessionLimit(4, host, false) == 4);
    CHECK(SessionLimit(6, host, false) == 4);
    REQUIRE(rex::cvar::SetFlagByName("max_players", "4"));
    rex::memory::store_and_swap<uint32_t>(object + kPrivateSlotsOffset, 1);
    REQUIRE(SetAdvertisedHumanLimit(limit, setup));
    CHECK(rex::memory::load_and_swap<uint32_t>(object + kPrivateSlotsOffset) == 1);
    // No session yet. The saved four-player preference must not undersize
    // a joining screen. Changing it cannot resize the open screen either.
    REQUIRE(BeginLobbyRows(limit, setup));
    CHECK(limit.u64 == 7);
    REQUIRE(rex::cvar::SetFlagByName("max_players", "5"));
    REQUIRE(UseLobbyRows(limit, setup));
    CHECK(limit.u64 == 7);
    REQUIRE(rex::cvar::SetFlagByName("max_players", "4"));

    // False leaves the register for the native `li rX,4`.
    CHECK_FALSE(expand(5, 3, limit));
    CHECK_FALSE(BeginLobbyRows(limit, setup));
    CHECK_FALSE(UseLobbyRows(limit, setup));
    CHECK_FALSE(SetAdvertisedHumanLimit(limit, setup));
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
