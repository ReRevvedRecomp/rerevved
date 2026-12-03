#include "backfill_government.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>

namespace bg = rerevved::backfill_government;

// Retail S16[0x82F7731C + 2 * g]; rows 0 and 1 have no technology.
constexpr bg::GovernmentTechnologies kRetail = { -1, -1, 18, 32, 15, 9, 19 };

TEST_CASE("backfill_government_records_only_human_government_technologies", "[ctest][backfill-government]")
{
    CHECK(bg::GovernmentForTechnology(kRetail, 9) == 5);
    CHECK(bg::GovernmentForTechnology(kRetail, 18) == 2);
    CHECK(bg::GovernmentForTechnology(kRetail, 19) == 6);
    CHECK(bg::GovernmentForTechnology(kRetail, -1) == bg::kNoGovernment);
    CHECK(bg::GovernmentForTechnology(kRetail, 0) == bg::kNoGovernment);
    CHECK(bg::GovernmentForTechnology(kRetail, 10) == bg::kNoGovernment);

    constexpr uint32_t humans = 1u << 0 | 1u << 3;
    CHECK(bg::ShouldRecord(kRetail, humans, 3, 15));
    CHECK_FALSE(bg::ShouldRecord(kRetail, humans, 1, 15));
    CHECK_FALSE(bg::ShouldRecord(kRetail, humans, 0, 10));
    CHECK_FALSE(bg::ShouldRecord(kRetail, 0xFFFFFFFFu, 8, 15));
    CHECK_FALSE(bg::ShouldRecord(kRetail, 0xFFFFFFFFu, -1, 15));
}

// Ownership query 0x82CEF6A8 tests (1 << player) in the technology's word.
TEST_CASE("backfill_government_reads_the_player_ownership_bit", "[ctest][backfill-government]")
{
    CHECK(bg::Owns(1u << 5, 5));
    CHECK_FALSE(bg::Owns(1u << 5, 4));
    CHECK_FALSE(bg::Owns(0xFFFFFFFFu, 8));
}
