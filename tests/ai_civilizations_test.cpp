#include "ai_civilizations.h"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string_view>

namespace
{

using namespace rerevved::ai_civilizations;

void testRemovableMask()
{
    UNSCOPED_INFO("the default keeps every AI");
    CHECK(RemovableMask(6, 5, 0x01, 4) == 0);
    UNSCOPED_INFO("one human with two AI keeps slots 1 and 2");
    CHECK(RemovableMask(6, 5, 0x01, 2) == 0x18);
    UNSCOPED_INFO("one human with one AI keeps slot 1");
    CHECK(RemovableMask(6, 5, 0x01, 1) == 0x1C);
    UNSCOPED_INFO("one human keeps one AI at zero");
    CHECK(RemovableMask(6, 5, 0x01, 0) == 0x1C);
    UNSCOPED_INFO("a lone human at slot 2 keeps slot 0");
    CHECK(RemovableMask(6, 5, 0x04, 0) == 0x1A);
    UNSCOPED_INFO("two humans with no AI keep only their slots");
    CHECK(RemovableMask(6, 5, 0x05, 0) == 0x1A);
    UNSCOPED_INFO("two humans with one AI keep the lowest AI slot");
    CHECK(RemovableMask(6, 5, 0x05, 1) == 0x18);
    UNSCOPED_INFO("all civilizations human removes none");
    CHECK(RemovableMask(6, 5, 0x1F, 0) == 0);
    UNSCOPED_INFO("the barbarian bit is neither human nor removed");
    CHECK(RemovableMask(6, 5, 0x23, 0) == 0x1C);
    UNSCOPED_INFO("only the barbarian bit leaves the game unchanged");
    CHECK(RemovableMask(6, 5, 0x20, 0) == 0);
    UNSCOPED_INFO("no human leaves the game unchanged");
    CHECK(RemovableMask(6, 5, 0, 0) == 0);
    UNSCOPED_INFO("a negative limit counts as zero");
    CHECK(RemovableMask(6, 5, 0x03, -1) == 0x1C);
    UNSCOPED_INFO("the two-slot layout is unchanged");
    CHECK(RemovableMask(2, -1, 0x01, 0) == 0);
    UNSCOPED_INFO("another barbarian slot is unchanged");
    CHECK(RemovableMask(6, 4, 0x01, 0) == 0);
}

void testMultiplayerAiLayout()
{
    constexpr auto one = MultiplayerAiLayout(1, 6, 0);
    static_assert(one.ai == 6 && one.count == 8 && one.barbarian == 7);
    constexpr auto two = MultiplayerAiLayout(2, 5, 1);
    static_assert(two.ai == 5 && two.count == 8 && two.barbarian == 7);
    constexpr auto four = MultiplayerAiLayout(4, 6, 3);
    static_assert(four.ai == 3 && four.count == 8 && four.barbarian == 7);
    constexpr auto native = MultiplayerAiLayout(2, 3, 1);
    static_assert(native.ai == 3 && native.count == 6 && native.barbarian == 5);
    constexpr auto sparse = MultiplayerAiLayout(2, 0, 6);
    static_assert(sparse.ai == 0 && sparse.count == 8 && sparse.barbarian == 7);
    CHECK(one.ai == 6);

    // Humans at ordinals 5 and 6 raise the count past the stock six slots.
    constexpr auto five = MultiplayerAiLayout(5, 0, 4);
    static_assert(five.ai == 0 && five.count == 6 && five.barbarian == 5);
    constexpr auto fiveTwo = MultiplayerAiLayout(5, 2, 4);
    static_assert(fiveTwo.ai == 2 && fiveTwo.count == 8 && fiveTwo.barbarian == 7);
    constexpr auto six = MultiplayerAiLayout(6, 0, 5);
    static_assert(six.ai == 0 && six.count == 7 && six.barbarian == 6);
    constexpr auto sixThree = MultiplayerAiLayout(6, 3, 5);
    static_assert(sixThree.ai == 1 && sixThree.count == 8 && sixThree.barbarian == 7);
    constexpr auto seven = MultiplayerAiLayout(7, 0, 6);
    static_assert(seven.ai == 0 && seven.count == 8 && seven.barbarian == 7);
    constexpr auto sevenFour = MultiplayerAiLayout(7, 4, 6);
    static_assert(sevenFour.ai == 0 && sevenFour.count == 8 && sevenFour.barbarian == 7);
    constexpr auto highFive = MultiplayerAiLayout(5, 0, 5);
    static_assert(highFive.ai == 0 && highFive.count == 7 && highFive.barbarian == 6);
    CHECK(seven.count == 8);
}

void testHumanOrdinals()
{
    UNSCOPED_INFO("the retail mask covers five civilizations, a network game seven");
    CHECK(kCivilizationSlots == 0x1F);
    CHECK(kNetworkCivilizationSlots == 0x7F);
    UNSCOPED_INFO("the mask scan covers ordinals 0..6 for counts 1..6 and leaves others");
    CHECK(HumanScanCount(0) == 0);
    for (const uint32_t count : { 1u, 2u, 5u, 6u })
    {
        CHECK(HumanScanCount(count) == 7);
    }
    CHECK(HumanScanCount(7) == 7);
    CHECK(HumanScanCount(8) == 8);
}

void testMatchesLaterHuman()
{
    using Table                = std::array<uint32_t, 8>;
    constexpr uint32_t humans  = 0x5F; // ordinals 0..4 and 6
    constexpr Table    shared  = { 0, 1, 2, 3, 4, 9, 9, 0xFFFFFFFF };
    constexpr Table    unused  = { 0, 1, 2, 3, 4, 8, 9, 0xFFFFFFFF };
    constexpr Table    earlier = { 0, 1, 2, 3, 8, 8, 9, 0xFFFFFFFF };
    UNSCOPED_INFO("an AI holding a higher human's civilization redraws");
    CHECK(MatchesLaterHuman(shared, humans, 8, 5) == true);
    UNSCOPED_INFO("an unused civilization stays");
    CHECK(MatchesLaterHuman(unused, humans, 8, 5) == false);
    UNSCOPED_INFO("a match with an earlier human is left to the native scan");
    CHECK(MatchesLaterHuman(earlier, humans, 8, 5) == false);
    UNSCOPED_INFO("a match with a later ordinal that is not human stays");
    CHECK(MatchesLaterHuman(shared, 0x1F, 8, 5) == false);
    UNSCOPED_INFO("ordinal 7 and out-of-range ordinals never match");
    CHECK(MatchesLaterHuman(shared, 0xFF, 8, 7) == false);
    CHECK(MatchesLaterHuman(shared, 0xFF, 8, 8) == false);
    CHECK(MatchesLaterHuman(shared, 0xFF, 8, -1) == false);
    UNSCOPED_INFO("only ordinals below the player count are compared");
    CHECK(MatchesLaterHuman(shared, humans, 6, 5) == false);
    CHECK(MatchesLaterHuman(shared, humans, 7, 5) == true);
    CHECK(MatchesLaterHuman(shared, humans, 9, 5) == true);
    CHECK(MatchesLaterHuman(shared, humans, 0, 5) == false);
    CHECK(MatchesLaterHuman(shared, humans, 5, 5) == false);
    CHECK(MatchesLaterHuman(shared, humans, 6, 4) == false);
    UNSCOPED_INFO("a single human at ordinal 0 never matches");
    constexpr Table single = { 0, 1, 1, 2, 3, 4, 5, 6 };
    for (int32_t ordinal = 0; ordinal < 8; ++ordinal)
    {
        CHECK(MatchesLaterHuman(single, 1, 8, ordinal) == false);
    }
    UNSCOPED_INFO("a human bit above the eight table entries is never read");
    static_assert(!MatchesLaterHuman(shared, 0x100, 9, 5));

    UNSCOPED_INFO("an unrestricted draw repeats on a later human match");
    CHECK(RedrawsForLaterHuman(shared, humans, 8, 5, 0, 0) == true);
    CHECK(RedrawsForLaterHuman(unused, humans, 8, 5, 0, 0) == false);
    UNSCOPED_INFO("either restriction halfword keeps the native draw");
    CHECK(RedrawsForLaterHuman(shared, humans, 8, 5, 1, 0) == false);
    CHECK(RedrawsForLaterHuman(shared, humans, 8, 5, 0, 1) == false);
    CHECK(RedrawsForLaterHuman(shared, humans, 8, 5, 0x8000, 0x8000) == false);
}

void testUnitRecords()
{
    UNSCOPED_INFO("first record");
    CHECK(UnitRecord(0, 0) == 0x830F2BF0);
    UNSCOPED_INFO("player stride");
    CHECK(UnitRecord(1, 0) == 0x830F2BF0 + 0x5400);
    UNSCOPED_INFO("unit stride");
    CHECK(UnitRecord(2, 3) == 0x830F2BF0 + 2 * 0x5400 + 3 * 0x54);

    UNSCOPED_INFO("owned unit is live");
    CHECK(IsLiveUnit(1, 0));
    UNSCOPED_INFO("other flags keep a unit live");
    CHECK(IsLiveUnit(0, 0x7FFFFFFF));
    UNSCOPED_INFO("free record is not live");
    CHECK(!IsLiveUnit(0xFF, 0));
    UNSCOPED_INFO("killed unit is not live");
    CHECK(!IsLiveUnit(1, 0x80000000));
}

void testExpandedLayouts()
{
    CHECK(CivilizationMask(6, 5) == 0x1F);
    CHECK(CivilizationMask(7, 6) == 0x3F);
    CHECK(CivilizationMask(8, 7) == 0x7F);
    CHECK(CivilizationMask(9, 8) == 0);
    CHECK(CivilizationMask(8, 6) == 0);
    CHECK(RemovableMask(7, 6, 1, 5) == 0);
    CHECK(RemovableMask(8, 7, 1, 6) == 0);
    CHECK(RemovableMask(7, 6, 1, 4) == 0x20);
    CHECK(RemovableMask(8, 7, 1, 5) == 0x40);
    CHECK(RemovableMask(8, 7, 1, 4) == 0x60);
    CHECK(RemovableMask(8, 7, 0x41, 0) == 0x3E);
    CHECK(RemovableMask(8, 7, 0x81, 0) == 0x7C);
    CHECK(IsOrdinaryAi(7, 6, 1, 5));
    CHECK(IsOrdinaryAi(8, 7, 1, 6));
    CHECK_FALSE(IsOrdinaryAi(6, 5, 1, 5));
    CHECK_FALSE(IsOrdinaryAi(7, 6, 1, 6));
    CHECK_FALSE(IsOrdinaryAi(8, 7, 1, 7));
    CHECK_FALSE(IsOrdinaryAi(8, 7, 0x41, 6));
    CHECK_FALSE(IsOrdinaryAi(8, 7, 0x81, 6));
    CHECK_FALSE(IsOrdinaryAi(8, 7, 0, 6));
    CHECK_FALSE(IsOrdinaryAi(9, 8, 1, 6));
}

void testDigest()
{
    KillDigest empty;
    UNSCOPED_INFO("empty digest is the FNV-1a basis");
    CHECK((empty.Count() == 0 && empty.Value() == 2166136261u));

    KillDigest first;
    first.Add(1, 0, 0);
    first.Add(2, 0, 0);
    KillDigest second;
    second.Add(2, 0, 0);
    second.Add(1, 0, 0);
    UNSCOPED_INFO("count follows the kills");
    CHECK(first.Count() == 2);
    UNSCOPED_INFO("order changes the digest");
    CHECK(first.Value() != second.Value());

    KillDigest same;
    same.Add(1, 0, 0);
    same.Add(2, 0, 0);
    UNSCOPED_INFO("identical lists match");
    CHECK(first.Value() == same.Value());
}

} // namespace

TEST_CASE("ai_civilizations", "[ctest][ai-civilizations]")
{
    testRemovableMask();
    testExpandedLayouts();
    testMultiplayerAiLayout();
    testHumanOrdinals();
    testMatchesLaterHuman();
    testUnitRecords();
    testDigest();
}
