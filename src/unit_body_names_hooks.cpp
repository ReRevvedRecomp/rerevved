#include "crossbow_archer_unit.h"
#include "map_packs.h"
#include "unit_body_names.h"

#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

constexpr uint32_t kPlayerCivilizations = 0x830ECD28;
constexpr int32_t  kPlayerCount         = 8;
constexpr uint32_t kLengthHeader        = sizeof(uint32_t);

bool isGuestReadableRange(uint32_t address, uint32_t extent)
{
    if (address > UINT32_MAX - extent || address < 0x10000 ||
        address + extent - 1 >= 0xFFFFF000)
    {
        return false;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return false;
    }
    auto* heap = memory->LookupHeap(address);
    return heap && memory->LookupHeap(address + extent - 1) == heap &&
           heap->QueryRangeAccess(address, address + extent - 1) !=
               rex::memory::PageAccess::kNoAccess;
}

bool tryReadCivilization(int32_t player, CivilizationId& civilization)
{
    if (player < 0 || player >= kPlayerCount)
    {
        return false;
    }
    const uint32_t address =
        kPlayerCivilizations + static_cast<uint32_t>(player) * sizeof(uint32_t);
    if (!isGuestReadableRange(address, sizeof(uint32_t)))
    {
        return false;
    }
    const auto* source =
        REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(address);
    const uint32_t value = (uint32_t{ source[0] } << 24) |
                           (uint32_t{ source[1] } << 16) |
                           (uint32_t{ source[2] } << 8) | uint32_t{ source[3] };
    if (value >= CIVILIZATION_COUNT)
    {
        return false;
    }
    civilization = static_cast<CivilizationId>(value);
    return true;
}

// One guest copy per distinct name outlives the call, so a later rule never rewrites a string the
// game may hold. It carries the length word the game keeps below its text.
uint32_t guestName(const std::string& name)
{
    static std::mutex                      mutex;
    static std::map<std::string, uint32_t> copies;

    std::lock_guard lock(mutex);
    if (const auto found = copies.find(name); found != copies.end())
    {
        return found->second;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return 0;
    }
    const uint32_t length = static_cast<uint32_t>(name.size());
    const uint32_t buffer = memory->SystemHeapAlloc(kLengthHeader + length + 1);
    if (buffer == 0)
    {
        return 0;
    }
    auto* header = memory->TranslateVirtual<uint8_t*>(buffer);
    header[0]    = static_cast<uint8_t>(length >> 24);
    header[1]    = static_cast<uint8_t>(length >> 16);
    header[2]    = static_cast<uint8_t>(length >> 8);
    header[3]    = static_cast<uint8_t>(length);
    auto* text   = memory->TranslateVirtual<char*>(buffer + kLengthHeader);
    std::memcpy(text, name.data(), name.size());
    text[name.size()] = '\0';
    copies.emplace(name, buffer + kLengthHeader);
    return buffer + kLengthHeader;
}

} // namespace

void ApplyUnitBodyName(PPCRegister& record, PPCRegister& name)
{
    if ((rerevved::unit_body_names::RuleCount() == 0 && rerevved::crossbow_archer_unit::RuleCount() == 0) ||
        !isGuestReadableRange(record.u32, 2))
    {
        return;
    }
    const auto* bytes =
        REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(record.u32);
    CivilizationId civilization = CIVILIZATION_UNKNOWN;
    if (!tryReadCivilization(static_cast<int8_t>(bytes[0]), civilization))
    {
        return;
    }
    const auto selected = rerevved::unit_body_names::SelectBodyName(
        civilization, static_cast<int8_t>(bytes[1]));
    if (selected.empty())
    {
        return;
    }
    // A mod enabled after startup has no registered archive yet, and an absent manifest loads a Legion.
    if (!rerevved::map_packs::IsModContentEntry(selected))
    {
        static bool refused = false;
        if (!refused)
        {
            refused = true;
            REXLOG_WARN("Unit body name: {} is in no mod archive registered at startup; the unit keeps its body", selected);
        }
        return;
    }
    const uint32_t guest = guestName(selected);
    if (guest == 0)
    {
        return;
    }
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        REXLOG_INFO("Unit body name: a mod rule loads {}", selected);
    }
    name.u64 = guest;
}
