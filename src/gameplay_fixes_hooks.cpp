#include "ai_civilizations.h"
#include "custom_achievements.h"
#include "gameplay_fixes.h"
#include "gameplay_session_settings.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DECLARE(bool, spaceship_scenes);

namespace
{

bool readGuestU32(uint32_t address, uint32_t& value)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || address < 0x10000 || address > 0xFFFFF000u)
    {
        return false;
    }
    const auto* p = memory->TranslateVirtual<const uint8_t*>(address);
    value         = uint32_t{ p[0] } << 24 | uint32_t{ p[1] } << 16 | uint32_t{ p[2] } << 8 | uint32_t{ p[3] };
    return true;
}

bool readGuestU8(uint32_t address, uint8_t& value)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || address < 0x10000 || address > 0xFFFFF000u)
    {
        return false;
    }
    auto* heap = memory->LookupHeap(address);
    if (!heap || heap->QueryRangeAccess(address, address) == rex::memory::PageAccess::kNoAccess)
    {
        return false;
    }
    value = *memory->TranslateVirtual<const uint8_t*>(address);
    return true;
}

std::atomic<bool> catchUpLogged{ false };

void logCatchUpOnce(uint32_t humans)
{
    if (!catchUpLogged.exchange(true, std::memory_order_relaxed))
    {
        REXLOG_INFO("Network catch-up: human_mask=0x{:08X} excludes humans, rank ignored", humans);
    }
}

constexpr uint32_t kResearchLogCap        = 64;
constexpr uint32_t kResearchSummaryPeriod = 256;
constexpr int32_t  kAlphabetTechnology    = 1;

std::atomic<uint32_t> researchLogged{ 0 };
std::atomic<uint32_t> researchSuppressed{ 0 };
std::atomic<int64_t>  researchLastKey{ -1 };

std::atomic<int64_t> dominationLastKey{ -1 };

constexpr int32_t kDominationPlayerSlots = 8;

std::array<std::atomic<int64_t>, kDominationPlayerSlots> dominationCapitalsLastKey{ { -1, -1, -1, -1, -1, -1, -1, -1 } };

// Calendar globals read by the native deadline code.
constexpr uint32_t kScenario    = 0x8312B8D4;
constexpr uint32_t kStartTurn   = 0x8312B8D8;
constexpr uint32_t kCurrentTurn = 0x8312B8DC;
constexpr uint32_t kCurrentYear = 0x8312B8E0;

int32_t calendarWord(uint32_t address)
{
    uint32_t value = 0;
    readGuestU32(address, value);
    return static_cast<int32_t>(value);
}

// One bit per player/opponent pair, so each admission logs once per process.
std::atomic<uint64_t> nuclearPairsLogged{ 0 };

std::atomic<int32_t>  spaceshipTag{ -1 };
std::atomic<uint32_t> spaceshipFrames{ 0 };
std::atomic<bool>     spaceshipFallbackLogged{ false };

bool tagsActor(PPCRegister& owner, PPCRegister& slot)
{
    return rerevved::gameplay_fixes::MatchesSpaceshipTag(spaceshipTag.load(std::memory_order_relaxed), owner.s32, slot.s32);
}

bool ordinaryAiPlayer(int32_t player)
{
    namespace ai   = rerevved::ai_civilizations;
    uint32_t count = 0, barbarian = 0, humans = 0;
    return readGuestU32(ai::kPlayerCountGlobal, count) && readGuestU32(ai::kBarbarianPlayerGlobal, barbarian) &&
           readGuestU32(ai::kHumanMaskGlobal, humans) &&
           ai::IsOrdinaryAi(static_cast<int32_t>(count), static_cast<int32_t>(barbarian), humans, player);
}

} // namespace

// Before the population hurdle at 0x82D0A158. Earlier native gates require an
// owned populated city without the building and a score above the current best.
bool AdmitFirstDiscoveryTempleCity(PPCRegister& buildingIndex)
{
    return rerevved::gameplay_fixes::BypassTemplePopulationThreshold(buildingIndex.s32);
}

// Before the join branch at 0x82D09BD0 (bne to the next building at 0x82D0A2E4).
// r9 is the acquiring technology and r18 the normalized building index. The
// native loop skips the building before scoring, delivery or recipient save.
bool SuppressLiteracyCourthouseReward(PPCRegister& technology, PPCRegister& buildingIndex)
{
    return rerevved::gameplay_fixes::SuppressLiteracyCourthouseReward(technology.s32, buildingIndex.s32);
}

// Before the resolver-equality branch at 0x82D0A254. r15 is the saved recipient
// city, r16 the city table (owner byte at record+0) and r29 the acquiring player.
// Jumping to 0x82D0A280 is the native mismatch path: no caption format call, with
// the owner classifier and frame+0xA4 left to the guest.
bool SuppressStaleFirstDiscoveryCaption(PPCRegister& savedCity, PPCRegister& cityTable, PPCRegister& acquirer)
{
    namespace gf = rerevved::gameplay_fixes;
    if (savedCity.s32 < 0 || savedCity.s32 >= gf::kFirstDiscoveryCityCount)
    {
        return true;
    }
    uint8_t        owner   = 0;
    const uint32_t address = cityTable.u32 + static_cast<uint32_t>(savedCity.s32) * gf::kFirstDiscoveryCityStride;
    if (!readGuestU8(address, owner))
    {
        return true;
    }
    return gf::SuppressStaleFirstDiscoveryCaption(savedCity.s32, static_cast<int8_t>(owner), acquirer.s32);
}

// At 0x82D09588 the native first-ownership/phase flag is already established.
// Skip only its source-6 clear. Never manufacture a discovery flag.
bool PreserveEgyptianIrrigationReward(
    PPCRegister& player, PPCRegister& technology, PPCRegister& source, PPCRegister& phase)
{
    if (player.s32 < 0 || player.s32 >= 8 || technology.s32 != 11 || source.s32 != 6 ||
        (phase.s32 != 1 && phase.s32 != 2))
    {
        return false;
    }
    constexpr uint32_t kCivilizations = 0x830ECD28;
    uint32_t           civilization   = 0;
    auto*              memory         = REX_KERNEL_MEMORY();
    const uint32_t     address        = kCivilizations + player.u32 * 4;
    auto*              heap           = memory ? memory->LookupHeap(address) : nullptr;
    if (!heap || heap->QueryRangeAccess(address, address + 3) == rex::memory::PageAccess::kNoAccess ||
        !readGuestU32(address, civilization))
    {
        return false;
    }
    return rerevved::gameplay_fixes::PreserveEgyptianIrrigationDiscovery(
        technology.s32, source.s32, phase.s32, static_cast<int32_t>(civilization));
}

// Before destination indexing at 0x82CF7090 and 0x82CF7274. -1 has no
// destination slot. Configured failure tails preserve native bookkeeping.
bool SkipFailedSpyUnitCreation(PPCRegister& returnedSlot)
{
    return returnedSlot.s32 == -1;
}

// Before add r24,r11,r10 at 0x82CED34C; r10 = r18 + 4 begins the nonlocal research
// scoring loop at ordinal 1. r11 is the per-player list offset (player * 400),
// r26 the retained count N+1.
void FixAiResearchScanStart(PPCRegister& r10, PPCRegister& r11, PPCRegister& r18, PPCRegister& r26)
{
    r10.u64 = rerevved::gameplay_fixes::AiResearchScanStart(r18.u32);

    const uint32_t count = rerevved::gameplay_fixes::AiResearchScanCount(r26.s32);
    uint32_t       first = 0;
    if (!readGuestU32(r11.u32 + r18.u32, first))
    {
        return;
    }
    const int64_t key = static_cast<int64_t>(count) << 32 | first;
    if (researchLastKey.exchange(key, std::memory_order_relaxed) == key)
    {
        return;
    }
    if (researchLogged.load(std::memory_order_relaxed) >= kResearchLogCap)
    {
        const uint32_t suppressed = researchSuppressed.fetch_add(1, std::memory_order_relaxed) + 1;
        if (suppressed % kResearchSummaryPeriod != 0)
        {
            return;
        }
        REXLOG_DEBUG("GameplayFix: research scan suppressed={}", suppressed);
        return;
    }
    researchLogged.fetch_add(1, std::memory_order_relaxed);
    REXLOG_DEBUG(
        "GameplayFix: research scan base={:08X} count={} first={} alphabet={}",
        r11.u32 + r18.u32,
        count,
        static_cast<int32_t>(first),
        static_cast<int32_t>(first) == kAlphabetTechnology ? 1 : 0);
}

// Before cmpwi cr6,r31,0 at 0x82D2A084: admit any launch dialog result but -1.
bool AdmitSpaceshipArrivalYear(PPCRegister& r31)
{
    const int32_t result   = r31.s32;
    const bool    admitted = rerevved::gameplay_fixes::AdmitsSpaceshipArrivalYear(result);
    REXLOG_INFO(
        "GameplayFix: spaceship launch year={} admitted={} old={}",
        result,
        admitted ? 1 : 0,
        result > 0 ? 1 : 0);
    return admitted;
}

// AI arm 0x82CBF570: bypass beq cr6,0x82CBF670 at 0x82CBF668 to 0x82CBF66C.
// r14 is the acting player, r11 the opponent, r5 reverse history masked to 0x20.
// Jumping keeps the opponent; every other native gate still applies.
bool AdmitAiNuclearOpponent(PPCRegister& player, PPCRegister& opponent, PPCRegister& history)
{
    const bool admitted = rerevved::gameplay_fixes::AdmitAiNuclearOpponent(
        history.u32 == 0 && ordinaryAiPlayer(player.s32), history.u32);
    if (admitted && player.u32 < 8 && opponent.u32 < 8)
    {
        const uint64_t bit = uint64_t{ 1 } << (8 * player.u32 + opponent.u32);
        if ((nuclearPairsLogged.fetch_or(bit, std::memory_order_relaxed) & bit) == 0)
        {
            REXLOG_DEBUG("GameplayFix: AI nuclear opponent player={} opponent={}", player.s32, opponent.s32);
        }
    }
    return admitted;
}

bool SkipUnlimitedTurnDeadline()
{
    return rerevved::gameplay_fixes::TurnLimitForGame() == rerevved::gameplay_fixes::kTurnLimitUnlimited;
}

bool SkipTurnLimitWarning()
{
    namespace gf        = rerevved::gameplay_fixes;
    const int32_t limit = gf::TurnLimitForGame();
    return gf::ExtendsTurnLimit(limit) &&
           !gf::TurnLimitWarningDue(limit, calendarWord(kScenario), calendarWord(kStartTurn), calendarWord(kCurrentTurn));
}

// Bypasses the year 2090 and elapsed 195 tests; scenario tests still apply.
bool AdmitExtendedTurnLimitWarning()
{
    return rerevved::gameplay_fixes::ExtendsTurnLimit(rerevved::gameplay_fixes::TurnLimitForGame());
}

// From the extended cap on, the native 2100 test, rank gate and scenario 200-turn test apply.
bool SkipExtendedTurnLimitDeadline()
{
    namespace gf        = rerevved::gameplay_fixes;
    const int32_t limit = gf::TurnLimitForGame();
    return gf::ExtendsTurnLimit(limit) && gf::BeforeTurnLimitYear(limit, calendarWord(kCurrentYear));
}

// r31 is scenario Q: Q+0x1C is STARTERA, Q+0x3E STARTYEAR (setup reads it after grants).
// Only new-game scenario -1 takes the frozen era.
void ApplyStartingEra(PPCRegister& r31)
{
    namespace gf = rerevved::gameplay_fixes;
    if (!rerevved::gameplay_session::SetupActive())
    {
        return;
    }
    const int32_t era   = gf::StartingEraForGame();
    auto*         field = REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(r31.u32 + 0x1C);
    if (gf::AppliesStartingEra(era, calendarWord(kScenario)))
    {
        field[0]            = static_cast<uint8_t>(era >> 8);
        field[1]            = static_cast<uint8_t>(era);
        const int32_t year  = gf::StartingEraYear(era);
        auto*         start = REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(r31.u32 + 0x3E);
        start[0]            = static_cast<uint8_t>(year >> 8);
        start[1]            = static_cast<uint8_t>(year);
    }
    // Scenarios such as Beta Centauri specify their own later era.
    if (((field[0] << 8) | field[1]) != gf::kStartingEraNative)
    {
        rerevved::custom_achievements::RecordStartingEraApplied();
    }
}

// r11 holds the literal 2 and is dead after the store.
void ApplyMultiplayerAiDifficulty(PPCRegister& r11)
{
    if (rerevved::gameplay_session::SetupActive())
    {
        r11.s64 = rerevved::gameplay_fixes::MultiplayerAiDifficultyForGame();
    }
}

// 0x82D1FC50 compares the local player in r11 with the saved incoming player in r27; equality skips both catch-up updates.
void ShareCatchUpExclusion(PPCRegister& r27, PPCRegister& r11)
{
    uint32_t humans = 0;
    if (rerevved::gameplay_session::NetworkGameActive() && readGuestU32(rerevved::ai_civilizations::kHumanMaskGlobal, humans))
    {
        logCatchUpOnce(humans);
        r11.s64 = rerevved::gameplay_fixes::CatchUpExcludedPlayer(r27.s32, humans);
    }
}

// Network games ignore rank: 0x82D1FCE8 compares the AI's rank r6 with the local player's r7
// (difficulty 3), and a nonzero local rank r10 at 0x82D1FD70 selects divisor 4 (difficulty 4).
void IgnoreCatchUpRank(PPCRegister& rank)
{
    if (rerevved::gameplay_session::NetworkGameActive())
    {
        rank.s64 = std::numeric_limits<int32_t>::min();
    }
}

void IgnoreCatchUpDivisorRank(PPCRegister& rank)
{
    if (rerevved::gameplay_session::NetworkGameActive())
    {
        rank.u64 = 0;
    }
}

// The local player differs per peer; the picker does not.
void UseArtifactPickerForContacts(PPCRegister& r3, PPCRegister& r15)
{
    if (rerevved::gameplay_session::NetworkGameActive())
    {
        r3.s64 = r15.s32;
    }
}

void SkipLocalScoreDraw(PPCRegister& score)
{
    if (rerevved::gameplay_session::NetworkGameActive())
    {
        score.s64 = std::numeric_limits<int32_t>::min();
    }
}

namespace
{

rerevved::gameplay_fixes::LeaderSlots leaderSlots;
thread_local uint32_t                 leaderManager     = 0;
thread_local int32_t                  loadingLeaderSlot = -1;

// Retail maps only ordinals 0..4; its barbarian word is 5.
bool expandedLeaderLayout()
{
    uint32_t barbarian = 0;
    return readGuestU32(rerevved::ai_civilizations::kBarbarianPlayerGlobal, barbarian) &&
           static_cast<int32_t>(barbarian) > rerevved::gameplay_fixes::kLeaderSlotBase;
}

int32_t leaderSlotOrdinal(int32_t slot)
{
    return expandedLeaderLayout() ? rerevved::gameplay_fixes::LeaderSlotOrdinal(leaderSlots, slot)
                                  : slot - rerevved::gameplay_fixes::kLeaderSlotBase;
}

int32_t guestWord(uint32_t address)
{
    uint32_t value = 0;
    readGuestU32(address, value);
    return static_cast<int32_t>(value);
}

struct Layout
{
    int32_t count;
    int32_t barbarian;
};

// Two-player and retail layouts keep the native 6 and 5.
Layout endingLayout()
{
    const int32_t count     = guestWord(rerevved::ai_civilizations::kPlayerCountGlobal);
    const int32_t barbarian = guestWord(rerevved::ai_civilizations::kBarbarianPlayerGlobal);
    return rerevved::gameplay_fixes::ExpandedLayout(count, barbarian) ? Layout{ count, barbarian } : Layout{ 6, 5 };
}

void setSignedCompare(PPCCRRegister& cr, int32_t left, int32_t right)
{
    cr.lt = left < right;
    cr.gt = left > right;
    cr.eq = left == right;
}

void setUnsignedCompare(PPCCRRegister& cr, uint32_t left, uint32_t right)
{
    cr.lt = left < right;
    cr.gt = left > right;
    cr.eq = left == right;
}

int32_t rankedCivilizations()
{
    const Layout layout = endingLayout();
    return rerevved::gameplay_fixes::RankedCivilizationCount(layout.count, layout.barbarian, rerevved::gameplay_fixes::WhosWinningRowsServed());
}

bool continueRanking(uint32_t index, uint32_t stride)
{
    const int32_t ranked = rankedCivilizations();
    return ranked > rerevved::gameplay_fixes::kRetailRankedCivilizations && index < stride * static_cast<uint32_t>(ranked);
}

} // namespace

void CaptureLeaderManager(PPCRegister& manager)
{
    leaderManager = manager.u32;
}

bool AssignOpponentLeaderSlot(PPCRegister& slot, PPCRegister& ordinal, PPCRegister& barbarian)
{
    if (barbarian.s32 <= rerevved::gameplay_fixes::kLeaderSlotBase)
    {
        leaderSlots = {};
        return false;
    }
    uint32_t resident = std::numeric_limits<uint32_t>::max();
    readGuestU32(leaderManager + 0x120, resident);
    slot.s64 = rerevved::gameplay_fixes::AssignLeaderSlot(leaderSlots, ordinal.s32, static_cast<int32_t>(resident));
    return true;
}

void EnterLeaderModelLookup(PPCRegister& slot)
{
    loadingLeaderSlot = slot.s32;
}

void LeaveLeaderModelLookup()
{
    loadingLeaderSlot = -1;
}

// Preload and the Gibbon screens call the same lookup with retail slots.
void UseLeaderSlotCivilization(PPCRegister& offset, PPCRegister& slot)
{
    if (slot.s32 == loadingLeaderSlot)
    {
        offset.s64 = 4 * leaderSlotOrdinal(slot.s32);
    }
}

void UseLeaderSlotMood(PPCRegister& local, PPCRegister& cell, PPCRegister& slot)
{
    cell.s64 = 8 * local.s32 + leaderSlotOrdinal(slot.s32);
}

// The movie keeps a five-row floor; larger games list every civilization.
void ShowEveryWinLoseRow(PPCRegister& rows, PPCRegister& screen)
{
    uint32_t begin = 0, end = 0;
    if (endingLayout().count > 6 && readGuestU32(screen.u32 + 0x434, begin) && readGuestU32(screen.u32 + 0x438, end) && begin != 0 && end > begin)
    {
        rows.s64 = std::max<int32_t>(rows.s32, static_cast<int32_t>((end - begin) / 12));
    }
}

void UseHistographPlayerCount(PPCRegister& players)
{
    players.f64 = endingLayout().count;
}

void MatchHistographBarbarian(PPCRegister& slot, PPCCRRegister& cr6)
{
    setSignedCompare(cr6, slot.s32, endingLayout().barbarian);
}

void BoundHistographPlayers(PPCRegister& slot, PPCCRRegister& cr6)
{
    setSignedCompare(cr6, slot.s32, endingLayout().count);
}

bool SumHistographSample(PPCRegister& total, PPCRegister& sample)
{
    const Layout layout = endingLayout();
    if (layout.count <= 6)
    {
        return false;
    }
    constexpr uint32_t                                                  kHistory = 0x830E9940;
    constexpr uint32_t                                                  kStride  = 0x20;
    std::array<int16_t, 2 * rerevved::gameplay_fixes::kHistographSlots> halves{};
    for (uint32_t i = 0; i < halves.size() / 2; ++i)
    {
        uint32_t word = 0;
        if (!readGuestU32(kHistory + kStride * sample.u32 + 4 * i, word))
        {
            return false;
        }
        halves[2 * i]     = static_cast<int16_t>(word >> 16);
        halves[2 * i + 1] = static_cast<int16_t>(word);
    }
    total.s64 = rerevved::gameplay_fixes::HistographTotal(halves, layout.count, layout.barbarian);
    return true;
}

// The Who's Winning fill sizes every rank vector with the literal 5; these hooks
// swap in the ranked count and leave retail layouts native.
void UseRankedCivilizationCount(PPCRegister& count)
{
    if (const int32_t ranked = rankedCivilizations(); ranked > rerevved::gameplay_fixes::kRetailRankedCivilizations)
    {
        count.s64 = ranked;
    }
}

void UseRankedBarCount(PPCRegister& bars)
{
    if (const int32_t ranked = rankedCivilizations(); ranked > rerevved::gameplay_fixes::kRetailRankedCivilizations)
    {
        bars.f64 = ranked;
    }
}

void BoundRankedCivilizations(PPCRegister& size, PPCCRRegister& cr6)
{
    if (const int32_t ranked = rankedCivilizations(); ranked > rerevved::gameplay_fixes::kRetailRankedCivilizations)
    {
        setUnsignedCompare(cr6, size.u32, static_cast<uint32_t>(ranked));
    }
}

void AppendRankedCivilizations(PPCRegister& count)
{
    count.s64 += rankedCivilizations() - rerevved::gameplay_fixes::kRetailRankedCivilizations;
}

void EndRankedCivilizations(PPCRegister& end)
{
    end.s64 += 8 * (rankedCivilizations() - rerevved::gameplay_fixes::kRetailRankedCivilizations);
}

// Loop indices count words (4 per civilization) or pair entries (8 per civilization).
bool ContinueRankedWords(PPCRegister& index)
{
    return continueRanking(index.u32, 4);
}

bool ContinueRankedPairs(PPCRegister& index)
{
    return continueRanking(index.u32, 8);
}

bool ContinueRankedCivilizations(PPCRegister& index)
{
    return continueRanking(index.u32, 1);
}

// Network games keep the native scenes, so every peer runs the same presentation.
void TagSpaceshipActor(PPCRegister& owner, PPCRegister& slot)
{
    namespace gf    = rerevved::gameplay_fixes;
    const bool skip = !rerevved::gameplay_session::NetworkGameActive() && !REXCVAR_GET(spaceship_scenes);
    if (!skip)
    {
        return;
    }
    const int32_t index = gf::SpaceshipActorIndex(owner.s32, slot.s32);
    spaceshipTag.store(index, std::memory_order_relaxed);
    spaceshipFrames.store(0, std::memory_order_relaxed);
    spaceshipFallbackLogged.store(false, std::memory_order_relaxed);
    REXLOG_DEBUG("[spaceship] tag owner={} slot={} index={}", owner.s32, slot.s32, index);
}

void UntagSpaceshipActor(PPCRegister& owner, PPCRegister& slot)
{
    if (tagsActor(owner, slot))
    {
        REXLOG_DEBUG(
            "[spaceship] untag owner={} slot={} suppressed_frames={}",
            owner.s32,
            slot.s32,
            spaceshipFrames.load(std::memory_order_relaxed));
        spaceshipTag.store(-1, std::memory_order_relaxed);
    }
}

bool SkipSpaceshipFirstStore(PPCRegister& owner, PPCRegister& slot)
{
    if (!tagsActor(owner, slot))
    {
        return false;
    }
    if (spaceshipFrames.fetch_add(1, std::memory_order_relaxed) == 0)
    {
        REXLOG_DEBUG("[spaceship] suppressing focus stores owner={} slot={} index={}", owner.s32, slot.s32, spaceshipTag.load(std::memory_order_relaxed));
    }
    return true;
}

bool SkipSpaceshipFocusStore(PPCRegister& owner, PPCRegister& slot)
{
    return tagsActor(owner, slot);
}

// r11 is the previous time; r25, r21, r24 and r23 already hold the finish state at the target.
bool FinishSpaceshipEarly(PPCRegister& owner, PPCRegister& slot, PPCRegister& previousTime)
{
    if (!tagsActor(owner, slot))
    {
        return false;
    }
    const bool finish = rerevved::gameplay_fixes::FinishesSpaceshipEarly(previousTime.s32);
    if (finish)
    {
        REXLOG_DEBUG("[spaceship] finish redirect previous_time={} frames={}", previousTime.s32, spaceshipFrames.load(std::memory_order_relaxed));
    }
    else if (!spaceshipFallbackLogged.exchange(true, std::memory_order_relaxed))
    {
        REXLOG_DEBUG("[spaceship] finish native fallback previous_time={} frames={}", previousTime.s32, spaceshipFrames.load(std::memory_order_relaxed));
    }
    return finish;
}

namespace
{

std::atomic<bool>                                   unitMovementLogged{ false };
std::atomic<rerevved::gameplay_fixes::UnitMovement> unitMovementSetting{ rerevved::gameplay_fixes::UnitMovement::Normal };
std::once_flag                                      unitMovementWatch;

// Cache the setting via change callback: the updater runs per unit per frame.
rerevved::gameplay_fixes::UnitMovement unitMovementSettingValue()
{
    namespace gf = rerevved::gameplay_fixes;
    std::call_once(unitMovementWatch, []
                   {
                       rex::cvar::RegisterChangeCallback("unit_movement", [](std::string_view, std::string_view value)
                                                         {
                                                             unitMovementSetting.store(gf::ParseUnitMovement(value), std::memory_order_relaxed);
                                                         });
                       unitMovementSetting.store(gf::ParseUnitMovement(rex::cvar::Query<std::string>("unit_movement")), std::memory_order_relaxed);
                   });
    return unitMovementSetting.load(std::memory_order_relaxed);
}

// Network games keep native movement, so every peer moves alike.
// Unit type is byte 1 of the 84-byte record at [r1+112] + r24.
rerevved::gameplay_fixes::UnitMovement unitMovementFor(PPCRegister& sp, PPCRegister& recordOffset)
{
    namespace gf     = rerevved::gameplay_fixes;
    uint32_t table   = 0;
    uint8_t  type    = 0;
    uint8_t  network = 0;
    if (!readGuestU8(rerevved::ai_civilizations::kNetworkGameByte, network) || network != 0)
    {
        return gf::UnitMovement::Normal;
    }
    const auto mode = unitMovementSettingValue();
    if (mode == gf::UnitMovement::Normal ||
        !readGuestU32(sp.u32 + 112, table) ||
        !readGuestU8(table + recordOffset.u32 + 1, type) || !gf::AcceleratesMovingUnit(static_cast<int8_t>(type)))
    {
        return gf::UnitMovement::Normal;
    }
    if (!unitMovementLogged.exchange(true, std::memory_order_relaxed))
    {
        REXLOG_INFO("UnitMovement: {} applies", mode == gf::UnitMovement::Fast ? "fast" : "instant");
    }
    return mode;
}

} // namespace

void ScaleUnitMovementQuantum(PPCRegister& sp, PPCRegister& recordOffset, PPCRegister& quantum)
{
    namespace gf = rerevved::gameplay_fixes;
    if (unitMovementFor(sp, recordOffset) == gf::UnitMovement::Fast)
    {
        quantum.u64 = static_cast<uint32_t>(gf::ScaleMovementQuantum(quantum.s32));
    }
}

bool SnapUnitMovement(PPCRegister& sp, PPCRegister& recordOffset)
{
    return unitMovementFor(sp, recordOffset) == rerevved::gameplay_fixes::UnitMovement::Instant;
}

// Before cmpwi cr6,r9,10 at 0x82D11264; r9 is the elapsed turn count and is
// dead after the compare.
void ApplyDominationMinimumTurns(PPCRegister& r9)
{
    const auto    host     = rerevved::gameplay_session::ForNetworkGame();
    const int32_t restored = rerevved::gameplay_fixes::RestoredDominationMinimum();
    const int32_t minimum  = host && rerevved::gameplay_fixes::ShortenedMinimumAllowed() ? host->dominationMinimumTurns
                             : restored                                                  ? restored
                             : rerevved::gameplay_session::NetworkGameActive()           ? rerevved::gameplay_fixes::kNativeDominationMinimumTurns
                                                                                         : rerevved::gameplay_fixes::DominationMinimumTurns(
                                                                                               rex::cvar::Query<std::string>("domination_min_turns"), rerevved::gameplay_fixes::ShortenedMinimumAllowed());
    const int32_t elapsed  = r9.s32;
    r9.s32                 = rerevved::gameplay_fixes::RebaseDominationElapsed(elapsed, minimum);

    const int32_t native        = rerevved::gameplay_fixes::kNativeDominationMinimumTurns;
    const bool    nativeAllowed = elapsed >= native;
    const bool    allowed       = r9.s32 >= native;
    if (minimum != native || allowed != nativeAllowed)
    {
        const int64_t key = static_cast<int64_t>(elapsed) << 32 | static_cast<uint32_t>(minimum);
        if (dominationLastKey.exchange(key, std::memory_order_relaxed) != key)
        {
            REXLOG_INFO(
                "GameplayFix: domination elapsed={} minimum={} native_allowed={} allowed={}",
                elapsed,
                minimum,
                nativeAllowed ? 1 : 0,
                allowed ? 1 : 0);
        }
    }
}

// Before cmpw cr6,r9,r11 at 0x82D11250. r27 is the player, r9 the owned original
// capitals, r10 the scenario QUICKWIN value and r11 the required count (total minus
// r10). Logs without changing registers.
void LogDominationCapitals(PPCRegister& r27, PPCRegister& r9, PPCRegister& r10, PPCRegister& r11)
{
    const int32_t player = r27.s32;
    if (player < 0 || player >= kDominationPlayerSlots)
    {
        return;
    }
    const int32_t owned    = r9.s32;
    const int32_t required = r11.s32;
    const int32_t total    = required + r10.s32;
    const int64_t key      = static_cast<int64_t>(static_cast<uint16_t>(owned)) << 32 |
                             static_cast<int64_t>(static_cast<uint16_t>(required)) << 16 | static_cast<uint16_t>(total);
    if (dominationCapitalsLastKey[player].exchange(key, std::memory_order_relaxed) != key)
    {
        REXLOG_DEBUG(
            "GameplayFix: domination capitals player={} owned={} required={} total={}", player, owned, required, total);
    }
}

REX_EXTERN(__imp__sub_82CF0CB0);

// ActiveCivilizationBonusLookup: r3 bonus ID, r4 player, r5 cumulative mode. It
// returns the active flag in r3. The native lookup runs once and only r3 may
// change after it, so its table and the Unique Era Ability cell hook stay in force.
REX_HOOK_RAW(sub_82CF0CB0)
{
    const int32_t  ability        = ctx.r3.s32;
    const int32_t  mode           = ctx.r5.s32;
    const uint64_t returnAddress  = ctx.lr;
    const uint32_t growthBaseline = ctx.r31.u32;
    __imp__sub_82CF0CB0(ctx, base);
    if (rerevved::gameplay_fixes::SuppressBonusLookupResult(ability, mode, returnAddress, growthBaseline))
    {
        ctx.r3.u64 = 0;
    }
}

namespace
{

constexpr uint32_t kUnitTable      = 0x830F2BF0;
constexpr uint32_t kUnitStride     = 84;
constexpr uint32_t kActivePlayer   = 0x8312B8E8;
constexpr uint32_t kSelectedSlot   = 0x8312B8EC;
constexpr uint32_t kMapAPressEvent = 1034;
constexpr uint16_t kPadButtonA     = 0x1000;

// Both hooks run on the guest main thread.
uint32_t mapAPressEdges     = 0;
uint32_t deliveredMapAPress = 0;

bool readGuestU16(uint32_t address, uint16_t& value)
{
    uint8_t high = 0;
    uint8_t low  = 0;
    if (!readGuestU8(address, high) || !readGuestU8(address + 1, low))
    {
        return false;
    }
    value = static_cast<uint16_t>(high << 8 | low);
    return true;
}

bool selectedUnitHasRoute()
{
    uint32_t player = 0;
    uint32_t slot   = 0;
    uint16_t destX  = 0;
    if (!readGuestU32(kActivePlayer, player) || !readGuestU32(kSelectedSlot, slot) || player >= 8 || slot >= 256)
    {
        return false;
    }
    return readGuestU16(kUnitTable + kUnitStride * (player * 256 + slot) + 0x22, destX) && destX != 0xFFFF;
}

} // namespace

void CountMapAPress(PPCRegister& pad)
{
    uint16_t buttons = 0;
    if (readGuestU16(pad.u32 + 84, buttons) && (buttons & kPadButtonA))
    {
        ++mapAPressEdges;
    }
}

void DropRepeatedMapAPress(PPCRegister& event)
{
    if (event.u32 != kMapAPressEvent)
    {
        return;
    }
    if (!rerevved::gameplay_fixes::AdmitsMapAPress(mapAPressEdges, deliveredMapAPress, selectedUnitHasRoute()))
    {
        REXLOG_DEBUG("MapInput: dropped a repeated A press during a route");
        // The native no-event value.
        event.u64 = 0;
        return;
    }
    deliveredMapAPress = mapAPressEdges;
}

REX_EXTERN(__imp__sub_82E25EA8);
REX_EXTERN(__imp__sub_82E25860);

namespace
{

// Wonder table rows are 8 bytes: owner (-1 while unbuilt), then city index.
constexpr uint32_t kWonderTable = 0x830E5148;
// City view: city index, then begin and end of its wonder entry pointers. Each
// entry holds its normalized wonder at +8.
constexpr uint32_t kCityViewCity        = 0x70;
constexpr uint32_t kCityViewEntryBegin  = 0x6A8;
constexpr uint32_t kCityViewEntryEnd    = 0x6AC;
constexpr uint32_t kWonderEntryWonder   = 8;
constexpr uint32_t kWonderEntryScanCap  = 64;
constexpr auto     kGreatWallWonderWord = static_cast<uint32_t>(rerevved::gameplay_fixes::kGreatWallWonder);

// Any unreadable word or a list longer than the cap leaves the view native.
bool cityViewLacksGreatWallEntry(uint32_t view)
{
    const uint32_t row   = kWonderTable + 8 * kGreatWallWonderWord;
    uint32_t       owner = 0, city = 0, viewCity = 0, begin = 0, end = 0;
    if (!readGuestU32(row, owner) || !readGuestU32(row + 4, city) || !readGuestU32(view + kCityViewCity, viewCity) ||
        !readGuestU32(view + kCityViewEntryBegin, begin) || !readGuestU32(view + kCityViewEntryEnd, end))
    {
        return false;
    }
    bool hasEntry = false;
    if (begin != 0)
    {
        if (end < begin || (end - begin) / 4 > kWonderEntryScanCap)
        {
            return false;
        }
        for (uint32_t slot = begin; slot < end && !hasEntry; slot += 4)
        {
            uint32_t entry = 0, wonder = 0;
            if (!readGuestU32(slot, entry) || !readGuestU32(entry + kWonderEntryWonder, wonder))
            {
                return false;
            }
            hasEntry = wonder == kGreatWallWonderWord;
        }
    }
    return rerevved::gameplay_fixes::NeedsGreatWallEntry(
        static_cast<int32_t>(owner), static_cast<int32_t>(city), static_cast<int32_t>(viewCity), hasEntry);
}

} // namespace

// The entry creator runs after the refresh, on a view that is laid out.
REX_HOOK_RAW(sub_82E25EA8)
{
    const uint64_t view = ctx.r3.u64;
    __imp__sub_82E25EA8(ctx, base);
    if (cityViewLacksGreatWallEntry(static_cast<uint32_t>(view)))
    {
        PPCContext call = ctx;
        call.r3.u64     = view;
        call.r4.u64     = kGreatWallWonderWord;
        __imp__sub_82E25860(call, base);
        ctx.fpscr = call.fpscr;
        REXLOG_INFO("GameplayFix: created the Great Wall entry of a city view");
    }
}
