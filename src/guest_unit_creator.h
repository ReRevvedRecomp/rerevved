#pragma once

#include <cstdint>

#include <rex/ppc.h>

namespace rerevved::guest_unit
{

bool Accessible(uint32_t address, uint32_t size, bool write);

// Calls the native unit creator 0x82D11750(owner, type, x, y) on a private frame below `stack`,
// leaving every continuation register of the caller untouched. -1 when it cannot run or fails.
int32_t Create(PPCRegister stack, PPCRegister threadPointer, PPCFPSCRRegister fpscr, uint32_t returnAddress, int32_t owner, int32_t type, int32_t x, int32_t y);

} // namespace rerevved::guest_unit
