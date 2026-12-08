#include "human_limit_hooks.h"

#include "human_limit.h"

#include <cstdint>

#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

// Runs on a native `li limit,4`. The session register is the object the
// preceding `lwz rN,280(session)` read, and stays live where the native
// code overwrites its own value register. Returning true skips the native li.
bool ExpandHumanLimit(PPCRegister& limit, PPCRegister& session)
{
    namespace human = rerevved::human_limit;
    if (session.u32 == 0)
    {
        return false;
    }
    const auto* object = REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(session.u32);
    const auto  mode   = rex::memory::load_and_swap<uint32_t>(object + human::kModeOffset);
    const auto  type   = rex::memory::load_and_swap<uint32_t>(object + human::kGameTypeOffset);
    if (human::HumanLimit(mode, type) != human::kFreeForAllLimit)
    {
        return false;
    }
    limit.u64 = human::kFreeForAllLimit;
    return true;
}
