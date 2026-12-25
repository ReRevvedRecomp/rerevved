#include "civilization_bonus_rules.h"
#include "custom_civilization_probe.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(__imp__sub_82E6A3E0);
REX_EXTERN(__imp__sub_82E6A430);

namespace probe = rerevved::custom_civilization_probe;
namespace bonus = rerevved::civilization_bonus;

namespace
{

constexpr uint32_t kCityBase          = 0x8314FE28; // Signed owner byte first.
constexpr uint32_t kCityStride        = 188;
constexpr uint32_t kCitySlots         = 128;
constexpr uint32_t kCityBuildings     = 0x10; // Building bits.
constexpr uint32_t kCityEraBuildings  = 0x14; // Building bits per era, four words.
constexpr uint32_t kCityLastBuilding  = 0x3A; // Building record, halfword.
constexpr uint32_t kCityBuildingList  = 0x86; // Building indices in entries 1 through 28.
constexpr uint32_t kBuildingListLast  = 28;
constexpr uint32_t kTechnologyOwners  = 0x830EDC48; // One player mask word per technology.
constexpr uint32_t kGrantSelector     = 0x82CEF4E8; // (17, player, -1), nonzero blocks an era grant.
constexpr uint64_t kGrantSelectorKind = 17;
constexpr uint32_t kTechnologyAcquire = 0x82D09208; // (player, technology, context, reason, flags).
constexpr uint64_t kEraGrantReason    = 6;
constexpr uint64_t kStateFanOut       = 1;
constexpr uint32_t kCityRefresh       = 0x82D00C78; // (city slot), called by the retail capital grants.

struct Player
{
    int32_t civilization = -1;
    int32_t era          = 0;
    size_t  slot         = 0;
};

bool readPlayer(int32_t player, Player& out)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || player < 0 || static_cast<uint32_t>(player) >= probe::kPlayerSlots)
    {
        return false;
    }
    const uint32_t offset = static_cast<uint32_t>(player) * 4;
    out.civilization      = static_cast<int32_t>(rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(probe::kPlayerCivilizationArray + offset)));
    out.era               = static_cast<int32_t>(rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(probe::kPlayerEraArray + offset)));
    if (!rerevved::custom_civilization::Find(out.civilization))
    {
        return false;
    }
    out.slot = static_cast<size_t>(out.civilization - probe::kFirstCustomCivilization);
    return true;
}

void logOnce(std::atomic<bool>& seen, const char* what)
{
    if (!seen.exchange(true, std::memory_order_relaxed))
    {
        REXLOG_INFO("Custom civilization probe: {}", what);
    }
}

// Guest calls run only on the bound guest thread whose context holds the
// hooked register; ExecuteTrap restores that context.
rex::runtime::FunctionDispatcher* guestCalls(rex::runtime::ThreadState*& thread, const PPCRegister& hooked, const PPCRegister PPCContext::* slot)
{
    thread = rex::runtime::ThreadState::Get();
    if (!thread || &(thread->context()->*slot) != &hooked)
    {
        return nullptr;
    }
    auto* kernel = REX_KERNEL_STATE();
    return kernel ? kernel->function_dispatcher() : nullptr;
}

thread_local bool t_granting = false;

constexpr uint32_t kTemplateLimit = 128;

// sub_82E6A3E0 and sub_82E6A430 take r4 = template, r5 onward = token numbers.
// A probe ability token becomes literal text and later numbers move down one.
void substituteAbilityText(PPCContext& ctx, uint8_t* base)
{
    const int64_t index = ctx.r5.s64 - probe::kProbeAbilityBase;
    if (index < 0 || index >= probe::kProbeAbilityEnd - probe::kProbeAbilityBase || ctx.r4.u32 == 0 || !probe::Enabled())
    {
        return;
    }
    const char* text   = reinterpret_cast<const char*>(base + ctx.r4.u32);
    size_t      length = 0;
    while (length < kTemplateLimit && text[length] != 0)
    {
        ++length;
    }
    const std::string replaced = probe::ProbeAbilityTemplate(std::string_view(text, length), ctx.r5.s32);
    if (replaced.empty() || length == kTemplateLimit || replaced.size() >= kTemplateLimit)
    {
        return;
    }
    // The callee copies the template before it returns.
    thread_local uint32_t buffer = 0;
    if (buffer == 0)
    {
        buffer = REX_KERNEL_MEMORY()->SystemHeapAlloc(kTemplateLimit);
        if (buffer == 0)
        {
            return;
        }
    }
    std::memcpy(base + buffer, replaced.c_str(), replaced.size() + 1);
    ctx.r4.u64 = buffer;
    ctx.r5     = ctx.r6;
    ctx.r6     = ctx.r7;
    ctx.r7     = ctx.r8;
    ctx.r8     = ctx.r9;
    ctx.r9     = ctx.r10;
}

bool applyTerrainYield(const PPCRegister& terrain, const PPCRegister& player, int32_t component, PPCRegister& yield)
{
    Player owner;
    if (!readPlayer(player.s32, owner))
    {
        return false;
    }
    const int32_t value = bonus::Current(owner.slot)->TerrainYield(owner.era, terrain.s32, component, yield.s32);
    if (value == yield.s32)
    {
        return false;
    }
    yield.s64 = value;
    return true;
}

} // namespace

void CivProbeTerrainProduction(PPCRegister& terrain, PPCRegister& player, PPCRegister& production)
{
    static std::atomic<bool> seen{ false };
    if (applyTerrainYield(terrain, player, bonus::kComponentProduction, production))
    {
        logOnce(seen, "A tile gave extra production");
    }
}

void CivProbeTerrainFood(PPCRegister& terrain, PPCRegister& player, PPCRegister& food)
{
    static std::atomic<bool> seen{ false };
    if (applyTerrainYield(terrain, player, bonus::kComponentFood, food))
    {
        logOnce(seen, "A tile gave extra food");
    }
}

void CivProbeBuildingCost(PPCRegister& building, PPCRegister& cityOffset, PPCRegister& cityBase, PPCRegister& cost)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || cityBase.u32 != kCityBase || cityOffset.u32 % kCityStride != 0 || cityOffset.u32 / kCityStride >= kCitySlots)
    {
        return;
    }
    Player owner;
    if (!readPlayer(static_cast<int8_t>(*memory->TranslateVirtual<uint8_t*>(kCityBase + cityOffset.u32)), owner))
    {
        return;
    }
    const int32_t value = bonus::Current(owner.slot)->BuildingCost(owner.era, building.s32, cost.s32);
    if (value != cost.s32)
    {
        static std::atomic<bool> seen{ false };
        cost.s64 = value;
        logOnce(seen, "A building cost was reduced");
    }
}

void CivProbeUnitDefense(PPCRegister& player, PPCRegister& unitType, PPCRegister& defense)
{
    Player owner;
    if (!readPlayer(player.s32, owner))
    {
        return;
    }
    const int32_t value = bonus::Current(owner.slot)->UnitScalar(owner.era, unitType.s32, bonus::kPropertyDefense, defense.s32);
    if (value != defense.s32)
    {
        static std::atomic<bool> seen{ false };
        defense.s64 = value;
        logOnce(seen, "A unit defended with extra strength");
    }
}

// Later code only adds to r27 and the type 8 path overwrites r29, so the sum is
// raised here, not at a return.
void CivProbeUnitAttack(PPCRegister& player, PPCRegister& unitType, PPCRegister& attack)
{
    Player owner;
    if (!readPlayer(player.s32, owner))
    {
        return;
    }
    const int32_t value = bonus::Current(owner.slot)->UnitScalar(owner.era, unitType.s32, bonus::kPropertyAttack, attack.s32);
    if (value != attack.s32)
    {
        static std::atomic<bool> seen{ false };
        attack.s64 = value;
        logOnce(seen, "A unit attacked with extra strength");
    }
}

void CivProbeGrantTechnologies(PPCRegister& player, PPCRegister& contextBase, PPCRegister& contextIndex)
{
    auto*  memory = REX_KERNEL_MEMORY();
    Player owner;
    if (t_granting || !memory || !readPlayer(player.s32, owner))
    {
        return;
    }
    const auto live = bonus::Current(owner.slot);
    for (const auto& entry : live->technologies)
    {
        if (!bonus::EraReaches(owner.era, entry.unlockEra))
        {
            continue;
        }
        const uint32_t owners = rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(kTechnologyOwners + static_cast<uint32_t>(entry.target) * 4));
        if ((owners >> player.u32) & 1u)
        {
            continue;
        }
        rex::runtime::ThreadState* thread     = nullptr;
        auto*                      dispatcher = guestCalls(thread, player, &PPCContext::r26);
        if (!dispatcher)
        {
            return;
        }
        const uint64_t who     = static_cast<uint64_t>(player.u32);
        const uint64_t context = rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(contextBase.u32 + contextIndex.u32));
        t_granting             = true;
        uint64_t selector[]    = { kGrantSelectorKind, who, 0xFFFFFFFFull };
        if (dispatcher->ExecuteTrap(thread, kGrantSelector, selector, 3) == 0)
        {
            uint64_t acquisition[] = { who, static_cast<uint64_t>(entry.target), context, kEraGrantReason, kStateFanOut };
            dispatcher->ExecuteTrap(thread, kTechnologyAcquire, acquisition, 5);
            REXLOG_INFO("Custom civilization probe: player {} gained technology {}", player.u32, entry.target);
        }
        t_granting = false;
    }
}

// Mirrors the Cathedral and Courthouse grants. A rule admits only a building
// index below 32, the city bit word.
void CivProbeStartingBuildings(PPCRegister& citySlot, PPCRegister& cityBase, PPCRegister& cityOffset, PPCRegister& ownerPlayer)
{
    auto*  memory = REX_KERNEL_MEMORY();
    Player owner;
    if (t_granting || !memory || cityBase.u32 != kCityBase || citySlot.u32 >= kCitySlots || cityOffset.u32 != citySlot.u32 * kCityStride ||
        !readPlayer(ownerPlayer.s32, owner))
    {
        return;
    }
    const auto live      = bonus::Current(owner.slot);
    const auto buildings = std::span<const int32_t>(live->startingBuildings);
    if (buildings.empty())
    {
        return;
    }
    rex::runtime::ThreadState* thread     = nullptr;
    auto*                      dispatcher = guestCalls(thread, citySlot, &PPCContext::r16);
    if (!dispatcher)
    {
        return;
    }
    auto*      city = memory->TranslateVirtual<uint8_t*>(kCityBase + cityOffset.u32);
    const auto set  = [city](uint32_t offset, uint32_t bit)
    {
        rex::memory::store_and_swap<uint32_t>(city + offset, rex::memory::load_and_swap<uint32_t>(city + offset) | bit);
    };
    uint32_t bits = 0;
    for (const int32_t building : buildings)
    {
        bits |= 1u << building;
    }
    const uint32_t era = static_cast<uint32_t>(std::clamp(owner.era, probe::kEraAncient, probe::kEraModern));
    set(kCityBuildings, bits);
    set(kCityEraBuildings + era * 4, bits);

    t_granting      = true;
    uint64_t slot[] = { citySlot.u32 };
    dispatcher->ExecuteTrap(thread, kCityRefresh, slot, 1);
    t_granting = false;

    for (const int32_t building : buildings)
    {
        rex::memory::store_and_swap<uint16_t>(city + kCityLastBuilding, static_cast<uint16_t>(probe::kBuildingRecordBase + building));
        for (uint32_t entry = 1; entry <= kBuildingListLast; ++entry)
        {
            const auto listed = static_cast<int8_t>(city[kCityBuildingList + entry]);
            if (listed == building)
            {
                break;
            }
            if (listed == 0)
            {
                city[kCityBuildingList + entry] = static_cast<uint8_t>(building);
                break;
            }
        }
    }
    REXLOG_INFO("Custom civilization probe: city {} of player {} founded with {} starting building(s)", citySlot.u32, ownerPlayer.s32, buildings.size());
}

REX_HOOK_RAW(sub_82E6A3E0)
{
    substituteAbilityText(ctx, base);
    __imp__sub_82E6A3E0(ctx, base);
}

REX_HOOK_RAW(sub_82E6A430)
{
    substituteAbilityText(ctx, base);
    __imp__sub_82E6A430(ctx, base);
}
