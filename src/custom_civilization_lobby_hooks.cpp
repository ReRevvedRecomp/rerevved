#include "custom_civilization_lobby.h"

#include "ai_civilizations.h"
#include "custom_civilization_probe.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace lobby      = rerevved::custom_civilization_lobby;
namespace probe      = rerevved::custom_civilization_probe;
namespace definition = rerevved::custom_civilization;

namespace
{

constexpr uint32_t kRowCivilizationSlot  = 148;
constexpr uint32_t kStringPointerOffset  = 0;
constexpr size_t   kSlots                = definition::kMaxCustomCivilizations;
constexpr uint32_t kUnknownStringAddress = 0;

// sub_82D7ED10 saves its caller's return address at 152(r1).
constexpr uint32_t kSavedReturnOffset = 152;
constexpr uint32_t kSetupLocalReturn  = 0x82D21F10;

rex::memory::Memory* guestMemory()
{
    return REX_KERNEL_STATE() ? REX_KERNEL_MEMORY() : nullptr;
}

struct GuestString
{
    std::string text;
    uint32_t    address = kUnknownStringAddress;
};

struct GuestStrings
{
    std::mutex                      lock;
    std::array<GuestString, kSlots> rows;
    std::array<GuestString, kSlots> bonuses;
};

GuestStrings& strings()
{
    static GuestStrings storage;
    return storage;
}

uint32_t guestString(rex::memory::Memory& memory, GuestString& entry, const std::string& text)
{
    if (entry.address != kUnknownStringAddress && entry.text == text)
    {
        return entry.address;
    }
    const uint32_t address = memory.SystemHeapAlloc(lobby::GuestStringSize(text.size()));
    if (address == kUnknownStringAddress)
    {
        return kUnknownStringAddress;
    }
    const std::vector<uint8_t> image = lobby::GuestStringImage(address, text);
    std::memcpy(memory.TranslateVirtual<uint8_t*>(address), image.data(), image.size());
    entry.text    = text;
    entry.address = address;
    return address;
}

// Rewrites in place, where the guest reads it; warns once per field.
void guardMessageField(PPCRegister& message, uint32_t offset, std::atomic<bool>& reported, const char* name)
{
    auto* memory = guestMemory();
    if (!memory || message.u32 == 0)
    {
        return;
    }
    auto*         field    = memory->TranslateVirtual<uint8_t*>(message.u32 + offset);
    const auto    received = static_cast<int32_t>(rex::memory::load_and_swap<uint32_t>(field));
    const int32_t accepted = lobby::AcceptedPeerChoice(received, definition::LoadedCount());
    if (accepted == received)
    {
        return;
    }
    rex::memory::store_and_swap<uint32_t>(field, static_cast<uint32_t>(accepted));
    if (!reported.exchange(true, std::memory_order_relaxed))
    {
        REXLOG_WARN("Custom civilization: a peer's {} choice {} is not available here and became Random", name, received);
    }
}

} // namespace

void CivLobbyRowText(PPCRegister& stackPointer, PPCRegister& cell)
{
    auto* memory = probe::Enabled() ? guestMemory() : nullptr;
    if (!memory)
    {
        return;
    }
    const auto  civilization = static_cast<int32_t>(rex::memory::load_and_swap<uint32_t>(
        memory->TranslateVirtual<const uint8_t*>(stackPointer.u32 + kRowCivilizationSlot)));
    const auto* custom       = probe::IsCustomCivilization(civilization) ? definition::Find(civilization) : nullptr;
    if (!custom)
    {
        return;
    }
    const auto             slot = static_cast<size_t>(civilization - probe::kFirstCustomCivilization);
    const std::scoped_lock guard(strings().lock);
    if (const uint32_t address = guestString(*memory, strings().rows[slot], lobby::RowText(*custom)))
    {
        cell.u64 = address + lobby::kStringCellOffset;
    }
}

bool CivLobbyDescription(PPCRegister& civilization, PPCRegister& output)
{
    auto* memory = probe::Enabled() ? guestMemory() : nullptr;
    if (!memory || output.u32 == 0)
    {
        return false;
    }
    const int32_t id     = civilization.s32;
    const auto*   custom = probe::IsCustomCivilization(id) ? definition::Find(id) : nullptr;
    if (!custom)
    {
        return false;
    }
    const auto             slot = static_cast<size_t>(id - probe::kFirstCustomCivilization);
    const std::scoped_lock guard(strings().lock);
    const uint32_t         address = guestString(*memory, strings().bonuses[slot], custom->startingBonus);
    if (address == kUnknownStringAddress)
    {
        return false;
    }
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(output.u32) + kStringPointerOffset,
                                          address + lobby::kStringCharsOffset);
    return true;
}

// The array setter and the setup map store both read +52, so replace it first.
void CivLobbyGuardChoice(PPCRegister& message)
{
    static std::atomic<bool> reported{ false };
    constexpr uint32_t       kChoiceOffset = 52;
    guardMessageField(message, kChoiceOffset, reported, "lobby");
}

void CivLobbyGuardSetupChoice(PPCRegister& message)
{
    static std::atomic<bool> reported{ false };
    constexpr uint32_t       kCivilizationOffset = 56;
    guardMessageField(message, kCivilizationOffset, reported, "setup");
}

void CivLobbySetup()
{
    CivProbeAssignHuman();
    auto* memory = probe::Enabled() ? guestMemory() : nullptr;
    if (!memory)
    {
        return;
    }
    const auto word = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<const uint8_t*>(address));
    };
    std::array<int32_t, probe::kPlayerSlots> slots{};
    for (uint32_t player = 0; player < probe::kPlayerSlots; ++player)
    {
        slots[player] = static_cast<int32_t>(word(probe::kPlayerCivilizationArray + player * 4));
    }
    const lobby::GameStart start{
        *memory->TranslateVirtual<const uint8_t*>(rerevved::ai_civilizations::kNetworkGameByte) != 0,
        word(rerevved::ai_civilizations::kHumanMaskGlobal),
        definition::LoadedCount(),
        slots,
    };
    std::array<int32_t, kSlots> held{};
    const size_t                count = lobby::HeldCustomCivilizations(start, held);
    for (size_t i = 0; i < count; ++i)
    {
        if (const auto* custom = definition::Find(held[i]))
        {
            rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(probe::kTeamColourTable + 4 * static_cast<uint32_t>(held[i])), custom->colour);
            REXLOG_INFO("Custom civilization probe: network game set the colour of civilization {}", held[i]);
        }
    }
}

// Only the setup call for the local player changes the pick.
void CivLobbyRandomChoice(PPCRegister& stackPointer, PPCRegister& pick, PPCRegister& player, PPCRegister& poolBegin, PPCRegister& poolCount, PPCRegister& draw)
{
    auto*        memory = probe::Enabled() ? guestMemory() : nullptr;
    const size_t loaded = definition::LoadedCount();
    if (!memory || loaded == 0 || poolBegin.u32 == 0 || poolCount.u32 == 0 || poolCount.u32 > probe::kRandomVectorLimit)
    {
        return;
    }
    const auto word = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<const uint8_t*>(address));
    };
    if (word(stackPointer.u32 + kSavedReturnOffset) != kSetupLocalReturn)
    {
        return;
    }
    std::array<int32_t, probe::kRandomVectorLimit> pool{};
    for (uint32_t i = 0; i < poolCount.u32; ++i)
    {
        pool[i] = static_cast<int32_t>(word(poolBegin.u32 + i * 4));
    }
    const auto half = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint16_t>(memory->TranslateVirtual<const uint8_t*>(address));
    };
    const lobby::RandomDraw random{
        *memory->TranslateVirtual<const uint8_t*>(rerevved::ai_civilizations::kNetworkGameByte) != 0,
        half(probe::kScenarioHalfwordA) != 0 || half(probe::kScenarioHalfwordB) != 0,
        loaded,
        player.u32,
        std::span<const int32_t>(pool.data(), poolCount.u32),
        draw.f64,
    };
    const auto chosen = lobby::ResolveRandom(random);
    if (!chosen)
    {
        return;
    }
    pick.s64 = *chosen;
    REXLOG_INFO("Custom civilization probe: lobby Random for player {} took civilization {}", player.u32, *chosen);
}
