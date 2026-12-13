#include "city_founding_unit_hooks.h"
#include "city_founding_unit_rules.h"
#include "custom_achievement_event_hooks.h"
#include "guest_unit_creator.h"

#include <cstring>

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

class GuestWorld final : public rerevved::city_founding_unit::World
{
public:
    GuestWorld(PPCRegister stack, PPCRegister threadPointer, PPCFPSCRRegister fpscr)
    : stack_(stack)
    , threadPointer_(threadPointer)
    , fpscr_(fpscr)
    {
    }

    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        if (!rerevved::guest_unit::Accessible(address, size, false))
        {
            return false;
        }
        std::memcpy(out, REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(address), size);
        return true;
    }

    bool Write(uint32_t address, const void* bytes, uint32_t size) override
    {
        if (!rerevved::guest_unit::Accessible(address, size, true))
        {
            return false;
        }
        std::memcpy(REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(address), bytes, size);
        return true;
    }

    int32_t Create(int32_t owner, int32_t type, int32_t x, int32_t y) override
    {
        return rerevved::guest_unit::Create(stack_, threadPointer_, fpscr_, 0x82D1A314, owner, type, x, y);
    }

private:
    PPCRegister      stack_;
    PPCRegister      threadPointer_;
    PPCFPSCRRegister fpscr_;
};

} // namespace

void ApplyCityFoundingUnit(PPCRegister& stack, PPCRegister& citySlot, PPCRegister& owner, PPCRegister& threadPointer, PPCFPSCRRegister& fpscr)
{
    ObserveCustomAchievementCityFounded(stack, citySlot, owner, threadPointer, fpscr);
    try
    {
        GuestWorld world(stack, threadPointer, fpscr);
        const auto result = rerevved::city_founding_unit::Apply(world, { stack.u32, citySlot.s32, owner.s32 });
        if (result.creatorCalled && !result.loyaltyWritten)
        {
            REXLOG_WARN("City founding unit: grant failed city={} owner={} creator_result={} retained_unit={}; no retry",
                        citySlot.s32,
                        owner.s32,
                        result.unitSlot,
                        result.retainedUnit);
        }
    }
    catch (...)
    {
        REXLOG_WARN("City founding unit: grant interrupted city={} owner={}; no retry", citySlot.s32, owner.s32);
    }
}
