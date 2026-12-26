#include "custom_civilization_probe.h"

#include <cstdint>
#include <cstring>
#include <string_view>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(__imp__sub_82CEF160);
REX_EXTERN(sub_821B2AD8);

namespace probe = rerevved::custom_civilization_probe;

namespace
{

// Assigns through the guest string assign sub_821B2AD8, which copies the text.
bool writeNameRecord(PPCContext& ctx, uint8_t* base, uint32_t tablePointer, uint32_t record, std::string_view name, uint32_t plural, uint32_t scratch)
{
    const uint32_t table = rex::memory::load_and_swap<uint32_t>(base + tablePointer);
    if (table == 0 || name.size() >= probe::kNameBufferSize ||
        rex::memory::load_and_swap<uint32_t>(base + table - 4) <= record)
    {
        return false;
    }
    std::memcpy(base + scratch, name.data(), name.size());
    base[scratch + name.size()] = 0;
    const uint32_t entry        = table + record * probe::kNameRecordSize;
    rex::memory::store_and_swap<uint32_t>(base + entry, 0);
    rex::memory::store_and_swap<uint32_t>(base + entry + 4, plural);
    PPCContext call = ctx;
    call.r3.u64     = entry + 8;
    call.r4.u64     = scratch;
    sub_821B2AD8(call, base);
    return true;
}

// Keeps the gender and plurality the loader read for the record.
bool replaceUnitName(PPCContext& ctx, uint8_t* base, uint32_t record, std::string_view name, uint32_t scratch)
{
    const uint32_t table = rex::memory::load_and_swap<uint32_t>(base + probe::kUnitTypeNamesPointer);
    if (table == 0 || rex::memory::load_and_swap<uint32_t>(base + table - 4) <= record)
    {
        return false;
    }
    const uint32_t entry  = table + record * probe::kNameRecordSize;
    const uint32_t gender = rex::memory::load_and_swap<uint32_t>(base + entry);
    const uint32_t plural = rex::memory::load_and_swap<uint32_t>(base + entry + 4);
    if (!writeNameRecord(ctx, base, probe::kUnitTypeNamesPointer, record, name, plural, scratch))
    {
        return false;
    }
    rex::memory::store_and_swap<uint32_t>(base + entry, gender);
    return true;
}

} // namespace

void probe::ApplyCivilizationNames(PPCContext& ctx, uint8_t* base)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!probe::Enabled() || !memory)
    {
        return;
    }
    static uint32_t scratch = 0;
    if (scratch == 0)
    {
        scratch = memory->SystemHeapAlloc(probe::kNameBufferSize);
    }
    if (scratch == 0)
    {
        return;
    }
    for (size_t slot = 0; slot < rerevved::custom_civilization::LoadedCount(); ++slot)
    {
        const int32_t id         = probe::SlotCivilization(slot);
        const auto*   definition = rerevved::custom_civilization::Find(id);
        if (!definition)
        {
            continue;
        }
        const auto civilization = static_cast<uint32_t>(id);
        bool       written      = writeNameRecord(ctx, base, probe::kCivNamesPointer, civilization, definition->civilization, 1, scratch);
        written &= writeNameRecord(ctx, base, probe::kRulerNamesPointer, civilization, definition->leader, 0, scratch);
        for (uint32_t city = 0; city < probe::kCitiesPerCiv; ++city)
        {
            written &= writeNameRecord(ctx, base, probe::kCityNamesPointer, civilization * probe::kCitiesPerCiv + city, definition->cities[city], 0, scratch);
        }
        // Veteran units take a place name; the first cities serve.
        for (uint32_t name = 0; name < probe::kUnitNamesPerCiv; ++name)
        {
            written &= writeNameRecord(ctx, base, probe::kUnitNamesPointer, civilization * probe::kUnitNamesPerCiv + name, definition->cities[name], 0, scratch);
        }
        REXLOG_INFO("Custom civilization probe: names for civilization {} {}", id, written ? "written" : "incomplete");
    }
    const int32_t owner = probe::UniqueUnitOwner();
    for (size_t slot = 0; slot < rerevved::custom_civilization::LoadedCount(); ++slot)
    {
        const int32_t id         = probe::SlotCivilization(slot);
        const auto*   definition = rerevved::custom_civilization::Find(id);
        if (!definition || !definition->uniqueUnit)
        {
            continue;
        }
        if (id != owner)
        {
            REXLOG_WARN("Custom civilization probe: civilization {} keeps the base unit name; civilization {} holds the unique unit name", id, owner);
            continue;
        }
        const auto& unit    = *definition->uniqueUnit;
        bool        written = replaceUnitName(ctx, base, probe::kUniqueUnitNameRecord, unit.name, scratch);
        written &= replaceUnitName(ctx, base, probe::kUniqueUnitNameRecord + probe::kArmyNameOffset, unit.army, scratch);
        REXLOG_INFO("Custom civilization probe: unique unit {} for civilization {} {}", unit.name, id, written ? "written" : "incomplete");
    }
}

// r3 is the base UnitType and r4 the player; the result is a name record.
REX_HOOK_RAW(sub_82CEF160)
{
    const int32_t unitType = ctx.r3.s32;
    const int32_t player   = ctx.r4.s32;
    __imp__sub_82CEF160(ctx, base);
    if (!probe::Enabled() || ctx.r3.s32 != unitType || player < 0 || player >= static_cast<int32_t>(probe::kPlayerSlots))
    {
        return;
    }
    const auto civilization = static_cast<int32_t>(rex::memory::load_and_swap<uint32_t>(base + probe::kPlayerCivilizationArray + player * 4));
    if (const auto record = probe::UniqueUnitNameRecord(civilization, unitType))
    {
        ctx.r3.u64 = *record;
    }
}
