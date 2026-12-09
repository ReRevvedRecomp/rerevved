#include "naval_city_attack_rules.h"
#include "shore_ship_attack_rules.h"

#include <cstring>

#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

class GuestWorld final : public rerevved::naval_city_attack::World
{
public:
    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        const auto* bytes = Range(address, size, false);
        if (!bytes)
        {
            return false;
        }
        std::memcpy(out, bytes, size);
        return true;
    }

    bool Writable(uint32_t address, uint32_t size) override
    {
        return Range(address, size, true) != nullptr;
    }

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        auto* bytes = Range(address, size, true);
        if (!bytes)
        {
            return false;
        }
        std::memcpy(bytes, data, size);
        return true;
    }

private:
    static uint8_t* Range(uint32_t address, uint32_t size, bool write)
    {
        if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
        {
            return nullptr;
        }
        auto* memory = REX_KERNEL_MEMORY();
        if (!memory)
        {
            return nullptr;
        }
        auto* heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(address + size - 1) != heap)
        {
            return nullptr;
        }
        const auto access   = static_cast<uint32_t>(heap->QueryRangeAccess(address, address + size - 1));
        const auto required = static_cast<uint32_t>(write ? rex::memory::PageAccess::kReadWrite : rex::memory::PageAccess::kReadOnly);
        return (access & required) == required ? memory->TranslateVirtual<uint8_t*>(address) : nullptr;
    }
};

bool overrideGate(PPCRegister& result, uint32_t unitOffset, int32_t x, int32_t y)
{
    if (result.s32 != 0)
    {
        return false;
    }
    const bool navalOn = rerevved::naval_city_attack::IsEnabled();
    const bool shoreOn = rerevved::shore_ship_attack::IsEnabled();
    if (!navalOn && !shoreOn)
    {
        return false;
    }
    GuestWorld world;
    if (!(navalOn && rerevved::naval_city_attack::GateResult(world, unitOffset, x, y, 0) == 1) &&
        !(shoreOn && rerevved::shore_ship_attack::GateResult(world, unitOffset, x, y, 0) == 1))
    {
        return false;
    }
    result.s64 = 1;
    return true;
}

} // namespace

void ApplyNavalCityAttackSelectedGate(PPCRegister& result, PPCRegister& unitOffset, PPCRegister& x, PPCRegister& y)
{
    if (overrideGate(result, unitOffset.u32, x.s32, y.s32))
    {
        rerevved::naval_city_attack::NoteGateForced(unitOffset.u32);
    }
    else
    {
        rerevved::naval_city_attack::ClearGateForced();
    }
}

void ApplyNavalCityAttackAiGate(PPCRegister& result, PPCRegister& unitOffset, PPCRegister& x, PPCRegister& y)
{
    overrideGate(result, unitOffset.u32, x.s32, y.s32);
}

void ApplyNavalCityAttackCursorGate(PPCRegister& result, PPCRegister& player, PPCRegister& slot, PPCRegister& x, PPCRegister& y)
{
    overrideGate(result, rerevved::naval_city_attack::UnitOffset(player.s32, slot.s32), x.s32, y.s32);
}

void ApplyNavalCityAttackSupport(PPCRegister& stack, PPCRegister& attackerSupport)
{
    if (!rerevved::naval_city_attack::IsEnabled())
    {
        return;
    }
    GuestWorld world;
    if (rerevved::naval_city_attack::FrameStrengthApplies(world, stack.u32))
    {
        attackerSupport.s64 = rerevved::naval_city_attack::AttackerSupport(true, attackerSupport.s32);
    }
}

bool SkipNavalCityAttackCoreHalving(PPCRegister& stack)
{
    if (!rerevved::naval_city_attack::IsEnabled())
    {
        return false;
    }
    GuestWorld world;
    return rerevved::naval_city_attack::FrameStrengthApplies(world, stack.u32);
}

bool RefuseNavalCityAttackMove(PPCRegister& command, PPCRegister& player, PPCRegister& slot)
{
    GuestWorld world;
    return rerevved::naval_city_attack::RefuseForcedMove(world, command.u32, player.s32, slot.s32);
}

namespace
{

thread_local uint32_t attackCheckAttacker = UINT32_MAX;

} // namespace

void NoteShoreShipAttackChecker(PPCRegister& player, PPCRegister& slot)
{
    attackCheckAttacker = rerevved::naval_city_attack::UnitOffset(player.s32, slot.s32);
}

bool AllowShoreShipAttackTarget(PPCRegister& defenderOffset)
{
    if (!rerevved::shore_ship_attack::IsEnabled())
    {
        return false;
    }
    GuestWorld world;
    return rerevved::shore_ship_attack::AllowsShipTarget(world, attackCheckAttacker, defenderOffset.u32);
}

void ClearShoreShipAttackSupport(PPCRegister& stack, PPCRegister& attackerSupport, PPCRegister& defenderSupport)
{
    if (!rerevved::shore_ship_attack::IsEnabled())
    {
        return;
    }
    GuestWorld world;
    if (rerevved::shore_ship_attack::FrameHalvesAttacker(world, stack.u32))
    {
        attackerSupport.s64 = 0;
        defenderSupport.s64 = 0;
    }
}

void HalveShoreShipAttacker(PPCRegister& stack, PPCRegister& weighted)
{
    if (!rerevved::shore_ship_attack::IsEnabled())
    {
        return;
    }
    GuestWorld world;
    if (rerevved::shore_ship_attack::FrameHalvesAttacker(world, stack.u32))
    {
        weighted.s64 = rerevved::shore_ship_attack::HalveWeightedAttack(weighted.s32);
        rerevved::shore_ship_attack::AppendHalvingLine(world, stack.u32);
    }
}

bool SkipShoreShipAttackAdvance(PPCRegister& stack, PPCRegister& attackerOffset)
{
    if (!rerevved::shore_ship_attack::IsEnabled())
    {
        return false;
    }
    GuestWorld world;
    return rerevved::shore_ship_attack::SkipAdvance(world, stack.u32, attackerOffset.u32);
}
