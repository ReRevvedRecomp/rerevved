#include "unit_stealth_rules.h"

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

} // namespace

void ApplyUnitStealthVisibility(PPCRegister& maskAddress)
{
    if (!rerevved::unit_stealth::IsEnabled())
    {
        return;
    }
    GuestWorld world;
    rerevved::unit_stealth::ApplyVisibilityMask(world, maskAddress.u32);
}

bool HideUnitStealthCursorTarget(PPCRegister& x, PPCRegister& y, PPCRegister& cursorPlayer)
{
    if (!rerevved::unit_stealth::IsEnabled())
    {
        return false;
    }
    GuestWorld world;
    return rerevved::unit_stealth::HidesTileFromCursor(world, x.s32, y.s32, cursorPlayer.s32);
}
