#pragma once

#include <rex/live_invite.h>
#include <rex/ppc.h>

namespace rerevved::human_limit
{

uint32_t SessionLimit(uint32_t mode, const rex::live_invite::SessionStatus& current, bool firstRow);

} // namespace rerevved::human_limit

bool ExpandHumanLimit(PPCRegister& limit, PPCRegister& session);
bool SetAdvertisedHumanLimit(PPCRegister& limit, PPCRegister& session);
bool BeginLobbyRows(PPCRegister& limit, PPCRegister& session);
bool UseLobbyRows(PPCRegister& limit, PPCRegister& session);
