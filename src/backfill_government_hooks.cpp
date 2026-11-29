// Behavior and limits: docs/rexglue-runtime.md, Gameplay Backfilled Government Offers.

#include "backfill_government_hooks.h"
#include "ai_civilizations.h"
#include "backfill_government.h"
#include "gotw_hooks.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>
#include <rex/system/xmemory.h>

namespace
{

namespace bg = rerevved::backfill_government;

constexpr uint32_t kGovernmentTechnologies = 0x82F7731C;
constexpr uint32_t kOwnershipWords         = 0x830EDC48;
constexpr uint32_t kPlayerCity             = 0x830ECCE8; // Context the native free-technology presentation passes.
constexpr uint32_t kAcquire                = 0x82D09208; // (player, technology, context, source, phase).

std::array<std::atomic<uint64_t>, bg::kPlayers> pending{};

thread_local bool offering = false;

uint8_t* guest(uint32_t address)
{
    return REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(address);
}

uint32_t word(uint32_t address)
{
    return rex::memory::load_and_swap<uint32_t>(guest(address));
}

bg::GovernmentTechnologies governmentTechnologies()
{
    bg::GovernmentTechnologies table{};
    for (int32_t government = 0; government < bg::kGovernments; ++government)
    {
        table[static_cast<std::size_t>(government)] =
            rex::memory::load_and_swap<int16_t>(guest(kGovernmentTechnologies + 2 * static_cast<uint32_t>(government)));
    }
    return table;
}

} // namespace

void ResetBackfillGovernmentOffers() noexcept
{
    for (auto& mask : pending)
    {
        mask.store(0, std::memory_order_relaxed);
    }
}

void RecordBackfillGovernment(PPCRegister& player, PPCRegister& technology)
try
{
    if (!rerevved::gotw::CurrentSetupIsNotGameOfTheWeek() ||
        !bg::ShouldRecord(governmentTechnologies(), word(rerevved::ai_civilizations::kHumanMaskGlobal), player.s32, technology.s32))
    {
        return;
    }
    pending[static_cast<std::size_t>(player.s32)].fetch_or(bg::TechnologyBit(technology.s32), std::memory_order_relaxed);
    REXLOG_INFO("Backfill government offer: queued player={} technology={}", player.s32, technology.s32);
}
catch (...)
{
    // No exception may escape a guest boundary.
}

void OfferBackfillGovernments(PPCRegister& player)
try
{
    if (offering || !bg::IsPlayer(player.s32) || pending[static_cast<std::size_t>(player.s32)].load(std::memory_order_relaxed) == 0)
    {
        return;
    }

    // The interrupted register proves a bound guest thread; ExecuteTrap restores its state.
    auto* thread = rex::runtime::ThreadState::Get();
    if (!thread || &thread->context()->r22 != &player)
    {
        return;
    }
    auto* kernel     = REX_KERNEL_STATE();
    auto* dispatcher = kernel ? kernel->function_dispatcher() : nullptr;
    if (!dispatcher)
    {
        return;
    }

    const uint64_t mask = pending[static_cast<std::size_t>(player.s32)].exchange(0, std::memory_order_relaxed);

    struct Guard
    {
        Guard()
        {
            offering = true;
        }

        ~Guard()
        {
            offering = false;
        }
    } guard;

    const int32_t  who     = player.s32;
    const uint64_t context = word(kPlayerCity + 4 * static_cast<uint32_t>(who));
    for (int32_t technology = 0; technology < bg::kTechnologies; ++technology)
    {
        if ((mask & bg::TechnologyBit(technology)) == 0 ||
            !bg::Owns(word(kOwnershipWords + 4 * static_cast<uint32_t>(technology)), who))
        {
            continue;
        }
        uint64_t arguments[] = { static_cast<uint64_t>(who), static_cast<uint64_t>(technology), context, bg::kBackfillSource, bg::kPresentPhase };
        dispatcher->ExecuteTrap(thread, kAcquire, arguments, 5);
        REXLOG_INFO("Backfill government offer: presented player={} technology={}", who, technology);
    }
}
catch (...)
{
    // No exception may escape a guest boundary.
}
