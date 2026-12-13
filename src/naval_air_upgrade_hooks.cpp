#include "naval_air_upgrade_rules.h"

#include "ai_civilizations.h"
#include "guest_unit_creator.h"
#include "map_packs.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

using namespace rerevved::naval_air_upgrade;

REX_EXTERN(__imp__sub_82DECB20);
REX_EXTERN(__imp__sub_82C7C2E8);
REX_EXTERN(__imp__sub_82C7B9A8);

namespace
{

constexpr uint32_t kAttackTextOffset   = 336;
constexpr uint32_t kDefenseTextOffset  = 592;
constexpr size_t   kCombatTextCapacity = 256;
constexpr size_t   kCombatTextReserve  = 96;

class GuestWorld final : public World
{
public:
    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
        {
            return false;
        }
        auto* memory = REX_KERNEL_MEMORY();
        if (!memory)
        {
            return false;
        }
        auto* heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(address + size - 1) != heap ||
            heap->QueryRangeAccess(address, address + size - 1) == rex::memory::PageAccess::kNoAccess)
        {
            return false;
        }
        std::memcpy(out, memory->TranslateVirtual<const uint8_t*>(address), size);
        return true;
    }

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
        {
            return false;
        }
        auto* memory = REX_KERNEL_MEMORY();
        if (!memory)
        {
            return false;
        }
        auto* heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(address + size - 1) != heap ||
            (static_cast<uint32_t>(heap->QueryRangeAccess(address, address + size - 1)) & static_cast<uint32_t>(rex::memory::PageAccess::kReadWrite)) !=
                static_cast<uint32_t>(rex::memory::PageAccess::kReadWrite))
        {
            return false;
        }
        std::memcpy(memory->TranslateVirtual<uint8_t*>(address), data, size);
        return true;
    }
};

uint32_t beU32(const uint8_t* bytes)
{
    return (uint32_t{ bytes[0] } << 24) | (uint32_t{ bytes[1] } << 16) | (uint32_t{ bytes[2] } << 8) | bytes[3];
}

bool readU32(World& world, uint32_t address, uint32_t& value)
{
    uint8_t bytes[4]{};
    if (!world.Read(address, bytes, sizeof(bytes)))
    {
        return false;
    }
    value = beU32(bytes);
    return true;
}

bool publishInto(uint32_t& buffer, uint32_t capacity, const char* text, PPCRegister& out)
{
    const size_t length = std::strlen(text);
    auto*        memory = REX_KERNEL_MEMORY();
    if (length >= capacity || !memory)
    {
        return false;
    }
    if (!buffer)
    {
        buffer = memory->SystemHeapAlloc(capacity);
        if (!buffer)
        {
            return false;
        }
    }
    std::memcpy(memory->TranslateVirtual<char*>(buffer), text, length + 1);
    out.u64 = buffer;
    return true;
}

struct PendingCardIcon
{
    uint32_t    ordinal;
    uint32_t    position;
    std::string key;
};

// The panel pass and the load that follows it run on one thread inside sub_82DECB20.
thread_local std::vector<PendingCardIcon> pendingCardIcons;
constexpr size_t                          kMaxPendingCardIcons = 64;
constexpr uint32_t                        kCardLabelList       = 180;
constexpr uint32_t                        kCardIconDepth       = 1000;
constexpr uint32_t                        kCardCallFrame       = 0x80;
constexpr uint32_t                        kCardTextCapacity    = 160;

// The callee spills its variable arguments into the private frame.
uint32_t callCard(PPCContext& caller, uint8_t* base, PPCFunc* function, uint32_t owner, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, double f1)
{
    PPCContext call = caller;
    call.r1.u64     = caller.r1.u32 - kCardCallFrame;
    call.r3.u64     = owner;
    call.r4.u64     = r4;
    call.r5.u64     = r5;
    call.r6.u64     = r6;
    call.r7.u64     = r7;
    call.f1.f64     = f1;
    function(call, base);
    caller.fpscr = call.fpscr;
    return call.r3.u32;
}

// A unit the movie has not attached leaves the calls without effect.
void loadCardIcons(PPCContext& ctx, uint8_t* base, uint32_t owner, const std::vector<PendingCardIcon>& icons)
{
    thread_local uint32_t buffer = 0;
    auto*                 memory = REX_KERNEL_MEMORY();
    GuestWorld            world;
    uint8_t               probe = 0;
    if (!memory || ctx.r1.u32 < 0x10000 + kCardCallFrame || !world.Read(ctx.r1.u32 - kCardCallFrame, &probe, 1))
    {
        return;
    }
    if (!buffer)
    {
        buffer = memory->SystemHeapAlloc(4 * kCardTextCapacity);
        if (!buffer)
        {
            return;
        }
    }
    // Xenon stwu frames use a big-endian 32-bit back chain.
    const uint8_t backChain[] = { static_cast<uint8_t>(ctx.r1.u32 >> 24), static_cast<uint8_t>(ctx.r1.u32 >> 16), static_cast<uint8_t>(ctx.r1.u32 >> 8), static_cast<uint8_t>(ctx.r1.u32) };
    if (!world.Write(ctx.r1.u32 - kCardCallFrame, backChain, sizeof(backChain)))
    {
        return;
    }
    const auto put = [&](uint32_t slot, const std::string& text)
    {
        const uint32_t address = buffer + slot * kCardTextCapacity;
        const size_t   length  = std::min<size_t>(text.size(), kCardTextCapacity - 1);
        auto*          out     = memory->TranslateVirtual<char*>(address);
        std::memcpy(out, text.data(), length);
        out[length] = 0;
        return address;
    };
    uint32_t created = 0;
    for (const auto& icon : icons)
    {
        CardIconPlacement placement{};
        if (!PlaceCardIcon(icon.position, placement))
        {
            continue;
        }
        const std::string panel = "this.unitPanel.unitGroup.unit" + std::to_string(icon.ordinal) + ".upgradePanel";
        const std::string name  = "packageIcon" + std::to_string(icon.position);
        const std::string clip  = panel + "." + name;
        created += callCard(ctx, base, __imp__sub_82C7C2E8, owner, put(0, panel + ".createEmptyMovieClip"), put(1, "%s, %d"), put(2, name), kCardIconDepth + icon.position, 0.0) & 1;
        callCard(ctx, base, __imp__sub_82C7C2E8, owner, put(0, clip + ".loadMovie"), put(1, "%s"), put(2, "ObjectIcons\\UPGRADE_" + icon.key + ".dds"), 0, 0.0);
        callCard(ctx, base, __imp__sub_82C7B9A8, owner, put(0, clip + "._x"), 0, 0, 0, placement.x);
        callCard(ctx, base, __imp__sub_82C7B9A8, owner, put(0, clip + "._y"), 0, 0, 0, placement.y);
        callCard(ctx, base, __imp__sub_82C7B9A8, owner, put(0, clip + "._xscale"), 0, 0, 0, placement.scale);
        callCard(ctx, base, __imp__sub_82C7B9A8, owner, put(0, clip + "._yscale"), 0, 0, 0, placement.scale);
    }
    REXLOG_INFO("Naval and air upgrade card icons: {} requested, {} clip calls accepted", icons.size(), created);
}

thread_local int32_t namedClass = -1;

// The native text and label code copies the string at once, so one buffer per thread is reused.
bool publishText(const char* text, PPCRegister& out)
{
    thread_local uint32_t buffer = 0;
    return publishInto(buffer, kDescriptionCapacity, text, out);
}

// The key gets its own buffer so it never overwrites a replacement text another hook
// published on this thread.
bool publishIconKey(const char* key, PPCRegister& out)
{
    thread_local uint32_t buffer = 0;
    return publishInto(buffer, kIconKeyCapacity, key, out);
}

bool publishPackageIcon(const Rule& rule, PPCRegister& out)
{
    const std::string entry = std::string("upgrade_") + rule.iconKey + ".dds";
    if (!rerevved::map_packs::IsModContentEntry(entry))
    {
        static std::mutex            mutex;
        static std::set<std::string> warned;
        const std::lock_guard        lock(mutex);
        if (warned.emplace(rule.iconKey).second)
        {
            REXLOG_WARN("Naval and air upgrade icon: content/dlc.fpk entry {} is not registered; the option shows no icon until the archive is loaded at startup", entry);
        }
        return false;
    }
    return publishIconKey(rule.iconKey, out);
}

void addCombatPercent(PPCRegister& nativeResult, int32_t effect, PPCRegister& holderPlayer, PPCRegister& holderSlot, PPCRegister& opponentPlayer, PPCRegister& opponentSlot, uint64_t textAddress)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld    world;
    std::string   lines;
    const int32_t percent = CombatPercent(world, snapshot, effect, holderPlayer.s32, holderSlot.s32, opponentPlayer.s32, opponentSlot.s32, &lines);
    if (percent != 0)
    {
        nativeResult.s64 = AddCombatPercent(nativeResult.s32, percent);
    }
    char text[kCombatTextCapacity]{};
    if (lines.empty() || textAddress > UINT32_MAX - sizeof(text) || !world.Read(static_cast<uint32_t>(textAddress), text, sizeof(text)))
    {
        return;
    }
    const size_t used = strnlen(text, sizeof(text));
    if (used == sizeof(text))
    {
        return;
    }
    // The resolver appends its own lines after this without a bound, so the tail of the
    // list stays free for them. Each line is taken or left whole.
    std::string kept;
    for (size_t start = 0; start < lines.size();)
    {
        const size_t next = lines.find('\n', start) + 1;
        if (used + kept.size() + (next - start) <= sizeof(text) - kCombatTextReserve)
        {
            kept.append(lines, start, next - start);
        }
        start = next;
    }
    if (!kept.empty())
    {
        world.Write(static_cast<uint32_t>(textAddress + used), kept.c_str(), static_cast<uint32_t>(kept.size() + 1));
    }
}

// The result handler sub_82CD7A60 runs inside one command dispatch on one thread: the
// defender kill records the claim and the dispatcher's return from the handler consumes it.
// A handler can dispatch another battle before it returns, so claims are kept per frame.
struct PendingCapture
{
    uint32_t     handlerFrame;
    CaptureClaim claim;
};

thread_local std::array<PendingCapture, 4> pendingCaptures{};
thread_local size_t                        pendingCaptureCount = 0;
constexpr uint32_t                         kResultHandlerFrame = 784;

// The guest stack grows down: a claim at or below `frame` belongs to a handler that returned.
void dropCapturesBelow(uint32_t frame)
{
    while (pendingCaptureCount > 0 && pendingCaptures[pendingCaptureCount - 1].handlerFrame <= frame)
    {
        --pendingCaptureCount;
    }
}

constexpr uint32_t kCaptureReturn = 0x82CDFAF0;

void scaleSupportNumerator(PPCRegister& numerator, PPCRegister& player, PPCRegister& slot)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld world;
    numerator.s64 = SupportNumerator(world, snapshot, player.s32, slot.s32, numerator.s32);
}

void grantAutomaticUpgrade(PPCRegister& eligible, PPCRegister& unitOffset)
{
    const auto* snapshot = Active();
    if (eligible.s32 == 0 || !snapshot)
    {
        return;
    }
    GuestWorld world;
    uint32_t   humans = 0;
    uint32_t   turn   = 0;
    if (readU32(world, rerevved::ai_civilizations::kHumanMaskGlobal, humans) && readU32(world, kTurnWord, turn))
    {
        GrantAutomaticUpgrade(world, snapshot, unitOffset.u32, humans, turn);
    }
}

} // namespace

bool ExhaustNavalAirUpgradeEligibility(PPCRegister& unitOffset)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return false;
    }
    GuestWorld world;
    return UpgradesExhausted(world, snapshot, unitOffset.u32);
}

void ApplyNavalAirUpgradeEligibilityGate(PPCRegister& flags, PPCRegister& type)
{
    flags.u64 = UpgradeGateFlags(Active(), type.s32, flags.u32);
}

void ApplyNavalAirUpgradeAttackerArmText(PPCRegister& flags, PPCRegister& unitOffset)
{
    if (const auto* snapshot = Active())
    {
        GuestWorld world;
        flags.u64 = UnitGateFlags(world, snapshot, unitOffset.u32, flags.u32);
    }
}

void ApplyNavalAirUpgradeDefenderArmText(PPCRegister& flags, PPCRegister& unitOffset)
{
    if (const auto* snapshot = Active())
    {
        GuestWorld world;
        flags.u64 = UnitGateFlags(world, snapshot, unitOffset.u32, flags.u32);
    }
}

void ApplyNavalAirUpgradeAttackerPopupGate(PPCRegister& flags, PPCRegister& unitOffset)
{
    if (const auto* snapshot = Active())
    {
        GuestWorld world;
        flags.u64 = UnitGateFlags(world, snapshot, unitOffset.u32, flags.u32);
    }
}

void ApplyNavalAirUpgradeDefenderPopupGate(PPCRegister& flags, PPCRegister& unitOffset)
{
    if (const auto* snapshot = Active())
    {
        GuestWorld world;
        flags.u64 = UnitGateFlags(world, snapshot, unitOffset.u32, flags.u32);
    }
}

void PickNavalAirUpgradeCandidate(PPCRegister& index, PPCRegister& player, PPCRegister& slot, PPCRegister& tries, PPCRegister& held)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld world;
    NoteShownClass(UnitClassOf(world, snapshot, player.s32, slot.s32));
    if (NothingLeftToOffer(world, snapshot, player.s32, slot.s32, held.u32))
    {
        tries.s64 = kPromptTryLimit;
    }
    int32_t picked = 0;
    if (PickCandidate(world, snapshot, player.s32, slot.s32, tries.s32, picked))
    {
        index.s64 = picked;
    }
}

bool ExtendNavalAirUpgradeList(PPCRegister& index, PPCRegister& mask, PPCRegister& player, PPCRegister& slot)
{
    if (index.s32 < kFirstIndex)
    {
        return false;
    }
    const auto* snapshot = Active();
    uint32_t    offset   = 0;
    if (!snapshot || !UnitOffset(player.s32, slot.s32, offset))
    {
        return false;
    }
    GuestWorld world;
    const auto unitClass = UnitClassOf(world, snapshot, player.s32, slot.s32);
    if (unitClass < 0)
    {
        return false;
    }
    NoteShownClass(unitClass);
    const int32_t next = NextHeldIndex(world, snapshot, offset, index.s32);
    if (next < 0)
    {
        return false;
    }
    index.s64 = next;
    mask.u64  = uint64_t{ 1 } << next;
    return true;
}

void ClearNavalAirUpgradePrompt(PPCRegister&)
{
    ClearShownClass();
}

void ApplyNavalAirUpgradeText(PPCRegister& text, PPCRegister& descriptor, PPCRegister& cursor)
{
    const int32_t unitClass = namedClass >= 0 ? namedClass : ShownClass();
    namedClass              = -1;
    if (unitClass < 0)
    {
        return;
    }
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld world;
    uint32_t   argument = 0;
    if (!readU32(world, cursor.u32 - 4, argument))
    {
        return;
    }
    const int32_t index = static_cast<int32_t>(argument);
    if (index < kFirstIndex || index >= kFirstIndex + static_cast<int32_t>(kSlotCount))
    {
        return;
    }
    const Rule* rule        = snapshot->Find(unitClass, index - kFirstIndex);
    uint32_t    namePointer = 0;
    char        token[16]{};
    if (!rule || !readU32(world, descriptor.u32 + 8, namePointer) || !world.Read(namePointer, token, sizeof(token)))
    {
        return;
    }
    const void* end = std::memchr(token, '\0', sizeof(token));
    if (!end)
    {
        return;
    }
    const char* replacement = UpgradeText(*rule, ParseTextToken(token, static_cast<size_t>(static_cast<const char*>(end) - token)));
    if (replacement)
    {
        publishText(replacement, text);
    }
}

bool NameNavalAirUpgradeUnit(PPCRegister& index, PPCRegister& unitOffset)
{
    if (index.u32 < static_cast<uint32_t>(kFirstIndex))
    {
        return false;
    }
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return false;
    }
    GuestWorld world;
    for (int32_t held = static_cast<int32_t>(index.u32); held < kFirstIndex + static_cast<int32_t>(kSlotCount); ++held)
    {
        if (const Rule* rule = HeldRule(world, snapshot, unitOffset.u32, held))
        {
            namedClass = rule->unitClass;
            index.u64  = static_cast<uint32_t>(held);
            return true;
        }
    }
    return false;
}

bool ApplyNavalAirUpgradeIcon(PPCRegister& index, PPCRegister& key)
{
    if (index.u32 < static_cast<uint32_t>(kFirstIndex) || index.u32 >= static_cast<uint32_t>(kFirstIndex) + kSlotCount)
    {
        return false;
    }
    const int32_t unitClass = ShownClass();
    const auto*   snapshot  = unitClass < 0 ? nullptr : Active();
    const Rule*   rule      = snapshot ? snapshot->Find(unitClass, static_cast<int32_t>(index.u32) - kFirstIndex) : nullptr;
    if (!rule)
    {
        return false;
    }
    if (rule->icon == kIconPackage)
    {
        return publishPackageIcon(*rule, key);
    }
    const uint32_t address = IconKeyAddress(rule->icon);
    if (!address)
    {
        return false;
    }
    key.u64 = address;
    return true;
}

bool ExtendNavalAirUpgradePanel(PPCRegister& index, PPCRegister& unitOffset)
{
    if (index.u32 < static_cast<uint32_t>(kFirstIndex))
    {
        return false;
    }
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return false;
    }
    GuestWorld    world;
    const int32_t next = NextHeldIndex(world, snapshot, unitOffset.u32, static_cast<int32_t>(index.u32));
    if (next < 0)
    {
        return false;
    }
    index.u64 = static_cast<uint32_t>(next);
    return true;
}

bool LabelNavalAirUpgradePanel(PPCRegister& index, PPCRegister& unitOffset, PPCRegister& label, PPCRegister& ordinal, PPCRegister& stack)
{
    if (index.u32 < static_cast<uint32_t>(kFirstIndex))
    {
        return false;
    }
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return false;
    }
    GuestWorld  world;
    const Rule* rule = HeldRule(world, snapshot, unitOffset.u32, static_cast<int32_t>(index.u32));
    if (!rule)
    {
        return false;
    }
    if (rule->icon == kIconPackage)
    {
        // The card movie has no symbol for a package key, so the label draws nothing;
        // the icon file is loaded into the card after the movie has built the unit.
        if (!publishPackageIcon(*rule, label))
        {
            return false;
        }
        uint32_t begin = 0;
        uint32_t end   = 0;
        if (readU32(world, stack.u32 + kCardLabelList + 4, begin) && readU32(world, stack.u32 + kCardLabelList + 8, end) && end >= begin &&
            pendingCardIcons.size() < kMaxPendingCardIcons)
        {
            pendingCardIcons.push_back({ ordinal.u32, (end - begin) / 4, rule->iconKey });
        }
        return true;
    }
    const uint32_t address = IconKeyAddress(rule->icon);
    if (!address)
    {
        return false;
    }
    label.u64 = address;
    return true;
}

void ApplyNavalAirUpgradeAttackPercent(PPCRegister& result, PPCRegister& attackerPlayer, PPCRegister& attackerSlot, PPCRegister& defenderPlayer, PPCRegister& defenderSlot, PPCRegister& stack)
{
    addCombatPercent(result, kEffectAttackPercent, attackerPlayer, attackerSlot, defenderPlayer, defenderSlot, uint64_t{ stack.u32 } + kAttackTextOffset);
}

void ApplyNavalAirUpgradeDefensePercent(PPCRegister& result, PPCRegister& defenderPlayer, PPCRegister& defenderSlot, PPCRegister& attackerPlayer, PPCRegister& attackerSlot, PPCRegister& stack)
{
    addCombatPercent(result, kEffectDefensePercent, defenderPlayer, defenderSlot, attackerPlayer, attackerSlot, uint64_t{ stack.u32 } + kDefenseTextOffset);
}

void ApplyNavalAirUpgradeAttackerSupport(PPCRegister& numerator, PPCRegister& player, PPCRegister& slot)
{
    scaleSupportNumerator(numerator, player, slot);
}

void ApplyNavalAirUpgradeDefenderSupport(PPCRegister& numerator, PPCRegister& player, PPCRegister& slot)
{
    scaleSupportNumerator(numerator, player, slot);
}

void ApplyNavalAirUpgradeGrantMovement(PPCRegister& unitOffset, PPCRegister& index)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld world;
    ApplyMovementBonus(world, snapshot, unitOffset.u32, index.s32);
}

void ApplyNavalAirUpgradeRefillMovement(PPCRegister& unitOffset)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld world;
    ApplyMovementBonus(world, snapshot, unitOffset.u32, -1);
}

void ApplyNavalAirUpgradeDefenderChoice(PPCRegister& modifier, PPCRegister& player, PPCRegister& slot, PPCRegister& attackerType)
{
    const auto* snapshot = Active();
    if (!snapshot)
    {
        return;
    }
    GuestWorld    world;
    const int32_t percent = DefensePercentAgainstType(world, snapshot, player.s32, slot.s32, attackerType.s32);
    if (percent != 0)
    {
        modifier.s64 = AddDefenderChoicePercent(modifier.s32, percent);
    }
}

void NoteNavalAirUpgradeCapture(PPCRegister& stack, PPCRegister& defenderPlayer, PPCRegister& defenderSlot, PPCRegister& attackerOffset)
{
    dropCapturesBelow(stack.u32);
    const auto* snapshot       = Active();
    int32_t     attackerPlayer = 0;
    int32_t     attackerSlot   = 0;
    if (!snapshot || !UnitIndex(attackerOffset.u32, attackerPlayer, attackerSlot))
    {
        return;
    }
    GuestWorld   world;
    CaptureClaim claim{};
    if (pendingCaptureCount < pendingCaptures.size() &&
        DecideCapture(world, snapshot, attackerPlayer, attackerSlot, defenderPlayer.s32, defenderSlot.s32, claim))
    {
        pendingCaptures[pendingCaptureCount++] = { stack.u32, claim };
    }
}

void ApplyNavalAirUpgradeCapture(PPCRegister& stack, PPCRegister& threadPointer, PPCFPSCRRegister& fpscr)
{
    if (pendingCaptureCount == 0 || stack.u32 < kResultHandlerFrame)
    {
        return;
    }
    const uint32_t handlerFrame = stack.u32 - kResultHandlerFrame;
    PendingCapture pending{};
    bool           found = false;
    for (size_t index = 0; index < pendingCaptureCount; ++index)
    {
        if (pendingCaptures[index].handlerFrame == handlerFrame)
        {
            pending = pendingCaptures[index];
            found   = true;
        }
    }
    dropCapturesBelow(handlerFrame);
    if (!found)
    {
        return;
    }
    const CaptureClaim& claim = pending.claim;
    try
    {
        GuestWorld world;
        int32_t    x = 0;
        int32_t    y = 0;
        if (!ClaimStands(world, claim, x, y))
        {
            return;
        }
        // A negated type takes the creator's direct arm; a ship type otherwise goes through the
        // port placement, which picks a neighboring tile and can add a Militia.
        const int32_t slot = rerevved::guest_unit::Create(stack, threadPointer, fpscr, kCaptureReturn, claim.attackerPlayer, -claim.defenderType, x, y);
        if (slot >= 0 && CreatedUnitMatches(world, claim.attackerPlayer, claim.defenderType, slot, x, y))
        {
            REXLOG_INFO("Naval and air upgrade capture: player={} ship={} took type={} from player={} at ({}, {}) as slot={}", claim.attackerPlayer, claim.attackerSlot, claim.defenderType, claim.defenderPlayer, x, y, slot);
        }
        else
        {
            REXLOG_WARN("Naval and air upgrade capture: failed player={} ship={} type={} at ({}, {}) creator_result={}; no retry", claim.attackerPlayer, claim.attackerSlot, claim.defenderType, x, y, slot);
        }
    }
    catch (...)
    {
        REXLOG_WARN("Naval and air upgrade capture: interrupted player={} ship={} type={}; no retry", claim.attackerPlayer, claim.attackerSlot, claim.defenderType);
    }
}

void GrantNavalAirUpgradeFirstRank(PPCRegister& eligible, PPCRegister& unitOffset)
{
    grantAutomaticUpgrade(eligible, unitOffset);
}

void GrantNavalAirUpgradeSecondRank(PPCRegister& eligible, PPCRegister& unitOffset)
{
    grantAutomaticUpgrade(eligible, unitOffset);
}

// The load event runs the panel pass, then the card movie attaches the units; icons load after.
REX_HOOK_RAW(sub_82DECB20)
{
    pendingCardIcons.clear();
    const uint32_t owner = ctx.r3.u32;
    __imp__sub_82DECB20(ctx, base);
    if (pendingCardIcons.empty())
    {
        return;
    }
    const std::vector<PendingCardIcon> icons = std::move(pendingCardIcons);
    pendingCardIcons.clear();
    loadCardIcons(ctx, base, owner, icons);
}
