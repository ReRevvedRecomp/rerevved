#include "human_limit_hooks.h"

#include "human_limit.h"

#include <atomic>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/live_invite.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_INT32(max_players, 4, "ReRevved", "Maximum human players in the next free-for-all lobby you host")
    .range(4, 7);

namespace
{
namespace human = rerevved::human_limit;
std::atomic<uint32_t> lobbyRows{ human::kFreeForAllLimit };

enum class Site
{
    Session,
    Advertisement,
    FirstRow,
    Row,
};

// The session register is still live where the guest overwrites the
// type register. True skips the native li and uses our result instead.
bool setLimit(PPCRegister& limit, PPCRegister& session, Site site)
{
    if (session.u32 == 0)
        return false;
    auto*      object = REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(session.u32);
    const auto mode   = rex::memory::load_and_swap<uint32_t>(object + human::kModeOffset);
    const auto type   = rex::memory::load_and_swap<uint32_t>(object + human::kGameTypeOffset);
    if (human::HumanLimit(mode, type) != human::kFreeForAllLimit)
        return false;

    if (site == Site::Row)
    {
        limit.u64 = human::LobbyRows();
        return true;
    }

    const uint32_t count = human::SessionLimit(mode, rex::live_invite::CurrentSession(), site == Site::FirstRow);
    if (site == Site::FirstRow)
        lobbyRows.store(count, std::memory_order_relaxed);
    if (site == Site::Advertisement && mode == human::kFirstOnlineMode)
    {
        // The host may have lowered Max Players after choosing private slots.
        // The next guest instruction sequence subtracts them from this total.
        auto* slots = object + human::kPrivateSlotsOffset;
        if (rex::memory::load_and_swap<uint32_t>(slots) >= count)
            rex::memory::store_and_swap<uint32_t>(slots, count - 1);
    }
    limit.u64 = count;
    return true;
}

} // namespace

uint32_t rerevved::human_limit::SessionLimit(uint32_t mode, const rex::live_invite::SessionStatus& current, bool firstRow)
{
    // The host sets the advertised count before creation. A screen that
    // opens before session data exists must have room for every ordinal.
    if (!current.active)
        return firstRow ? kFreeForAllLimit : static_cast<uint32_t>(rex::cvar::Query<int32_t>("max_players"));

    // Only Player Match joins get the directory's slot counts. A direct LAN
    // join's local create parameters cannot bound the host's player ordinals.
    if ((!current.host && mode != kFirstOnlineMode) || current.max_members < kNativeLimit || current.max_members > kFreeForAllLimit)
        return kFreeForAllLimit;
    return current.max_members;
}

uint32_t rerevved::human_limit::LobbyRows()
{
    return lobbyRows.load(std::memory_order_relaxed);
}

bool ExpandHumanLimit(PPCRegister& limit, PPCRegister& session)
{
    return setLimit(limit, session, Site::Session);
}

bool SetAdvertisedHumanLimit(PPCRegister& limit, PPCRegister& session)
{
    return setLimit(limit, session, Site::Advertisement);
}

bool BeginLobbyRows(PPCRegister& limit, PPCRegister& session)
{
    return setLimit(limit, session, Site::FirstRow);
}

bool UseLobbyRows(PPCRegister& limit, PPCRegister& session)
{
    return setLimit(limit, session, Site::Row);
}
