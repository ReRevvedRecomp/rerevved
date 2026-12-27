#pragma once

#include <cstdint>

namespace rerevved::human_limit
{

// The guest global holding the session object pointer, and its fields: online
// mode at +4 and game type at +0x118.
constexpr uint32_t kSessionGlobal      = 0x8314EFC8;
constexpr uint32_t kModeOffset         = 0x04;
constexpr uint32_t kGameTypeOffset     = 0x118;
constexpr uint32_t kPrivateSlotsOffset = 0x120;

constexpr uint32_t kHeadToHeadType = 1;
constexpr uint32_t kFreeForAllType = 3;

// Modes 4..6 are online; mode 5 keeps the native limit.
constexpr uint32_t kFirstOnlineMode = 4;
constexpr uint32_t kLastOnlineMode  = 6;
constexpr uint32_t kRankedMode      = 5;

constexpr uint32_t kOfflineLimit    = 1;
constexpr uint32_t kHeadToHeadLimit = 2;
constexpr uint32_t kNativeLimit     = 4;
constexpr uint32_t kFreeForAllLimit = 7;

constexpr uint32_t HumanLimit(uint32_t mode, uint32_t gameType)
{
    if (mode < kFirstOnlineMode || mode > kLastOnlineMode)
    {
        return kOfflineLimit;
    }
    if (gameType == kHeadToHeadType)
    {
        return kHeadToHeadLimit;
    }
    return gameType == kFreeForAllType && mode != kRankedMode ? kFreeForAllLimit : kNativeLimit;
}

uint32_t LobbyRows();

} // namespace rerevved::human_limit
