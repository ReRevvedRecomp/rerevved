#include "guest_unit_creator.h"

#include <cstring>

#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(sub_82D11750);

namespace rerevved::guest_unit
{

bool Accessible(uint32_t address, uint32_t size, bool write)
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
    if (!heap || memory->LookupHeap(address + size - 1) != heap)
    {
        return false;
    }
    const auto access = heap->QueryRangeAccess(address, address + size - 1);
    return write ? (access == rex::memory::PageAccess::kReadWrite || access == rex::memory::PageAccess::kExecuteReadWrite) : access != rex::memory::PageAccess::kNoAccess;
}

int32_t Create(PPCRegister stack, PPCRegister threadPointer, PPCFPSCRRegister fpscr, uint32_t returnAddress, int32_t owner, int32_t type, int32_t x, int32_t y)
{
    // A private ABI linkage/home area keeps creator argument spills below
    // the live caller frame. All continuation registers stay untouched.
    if (stack.u32 < 0x10070 || !Accessible(stack.u32 - 0x70, 0x70, true))
    {
        return -1;
    }
    PPCContext call{};
    call.r1.u64 = stack.u32 - 0x70;
    call.r13    = threadPointer;
    call.fpscr  = fpscr;
    call.lr     = returnAddress;
    call.r3.s64 = owner;
    call.r4.s64 = type;
    call.r5.s64 = x;
    call.r6.s64 = y;
    // Xenon stwu frames use a big-endian 32-bit back chain.
    const uint8_t backChain[] = { static_cast<uint8_t>(stack.u32 >> 24), static_cast<uint8_t>(stack.u32 >> 16), static_cast<uint8_t>(stack.u32 >> 8), static_cast<uint8_t>(stack.u32) };
    std::memcpy(REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(call.r1.u32), backChain, sizeof(backChain));

    struct HostFloatScope
    {
        uint32_t saved = PPCFPSCRRegister::Platform::getcsr();

        ~HostFloatScope()
        {
            PPCFPSCRRegister::Platform::setcsr(saved);
        }
    } floatScope;

    sub_82D11750(call, REX_KERNEL_MEMORY()->virtual_membase());
    return call.r3.s32;
}

} // namespace rerevved::guest_unit
