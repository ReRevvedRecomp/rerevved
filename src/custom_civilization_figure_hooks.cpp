#include "custom_civilization_figure.h"

#include "custom_civilization_lobby.h"
#include "custom_civilization_probe.h"
#include "map_packs.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(__imp__sub_82DA70D8);
REX_EXTERN(sub_821B2AD8);

namespace figure     = rerevved::custom_civilization_figure;
namespace lobby      = rerevved::custom_civilization_lobby;
namespace probe      = rerevved::custom_civilization_probe;
namespace definition = rerevved::custom_civilization;
namespace map_packs  = rerevved::map_packs;

namespace
{

constexpr size_t kSlots = definition::kMaxCustomCivilizations;
// Above 15, so sub_82CF8868 leaves the stem alone, and no custom ID.
constexpr int32_t kNoStem = probe::kFirstUnrecordedCivilization;
// Longer than any stem; the caller of sub_82DA70D8 holds the stem as a string.
constexpr size_t kStemReadLimit = 64;

rex::memory::Memory* guestMemory()
{
    return REX_KERNEL_STATE() ? REX_KERNEL_MEMORY() : nullptr;
}

struct Strings
{
    std::mutex                                        lock;
    std::map<std::string, uint32_t, std::less<>>      addresses;
    std::array<const definition::Definition*, kSlots> logged{};
};

Strings& strings()
{
    static Strings storage;
    return storage;
}

// Process-lifetime guest string block; the characters are at kStringCharsOffset.
uint32_t guestString(rex::memory::Memory& memory, std::string_view text)
{
    Strings&               state = strings();
    const std::scoped_lock guard(state.lock);
    if (const auto found = state.addresses.find(text); found != state.addresses.end())
    {
        return found->second;
    }
    const uint32_t address = memory.SystemHeapAlloc(lobby::GuestStringSize(text.size()));
    if (address == 0)
    {
        return 0;
    }
    const std::vector<uint8_t> image = lobby::GuestStringImage(address, text);
    std::memcpy(memory.TranslateVirtual<uint8_t*>(address), image.data(), image.size());
    state.addresses.emplace(std::string(text), address);
    return address;
}

void logChoice(size_t slot, const definition::Definition& custom, std::string_view applied)
{
    Strings&               state = strings();
    const std::scoped_lock guard(state.lock);
    if (state.logged[slot] == &custom)
    {
        return;
    }
    state.logged[slot] = &custom;
    const int32_t id   = probe::SlotCivilization(slot);
    if (!applied.empty())
    {
        REXLOG_INFO("Custom civilization: civilization {} shows the leader figure {}", id, figure::Manifest(applied));
    }
    else if (custom.leaderFigure.empty())
    {
        REXLOG_INFO("Custom civilization: civilization {} shows the stand-in leader", id);
    }
    else
    {
        REXLOG_WARN("Custom civilization: civilization {} shows the stand-in leader, no mod archive holds {}", id, figure::Manifest(custom.leaderFigure));
    }
}

// The figure of a custom civilization; empty for any other ID and for the stand-in.
std::string_view appliedFigure(int32_t civilization)
{
    const auto* custom = probe::IsCustomCivilization(civilization) ? definition::Find(civilization) : nullptr;
    if (!custom)
    {
        return {};
    }
    const std::string_view applied = figure::AppliedFigure(*custom, map_packs::IsModContentEntry);
    logChoice(static_cast<size_t>(civilization - probe::kFirstCustomCivilization), *custom, applied);
    return applied;
}

} // namespace

// sub_82CF8868 assigns no stem above 15, and both callers pass a stack string
// that holds the shared empty rep, so the cell can point at a never-freed
// block. Its later space removal rewrites the same bytes.
void CivProbeLeaderStem(PPCRegister& civilization, PPCRegister& stem)
{
    const std::string_view applied = appliedFigure(civilization.s32);
    auto*                  memory  = applied.empty() || stem.u32 == 0 ? nullptr : guestMemory();
    if (!memory)
    {
        return;
    }
    const uint32_t address = guestString(*memory, applied);
    if (address == 0)
    {
        return;
    }
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(stem.u32), address + lobby::kStringCharsOffset);
    civilization.s64 = kNoStem;
}

// r3 = pointer to the stem string, r4 = the manifest string. The retail chain
// runs first, so every other stem keeps its result. The guest assign copies the
// manifest: a caller may reuse the string, and sub_82DA7E78 clears it in place.
REX_HOOK_RAW(sub_82DA70D8)
{
    const uint32_t stemCell = ctx.r3.u32;
    const uint32_t manifest = ctx.r4.u32;
    __imp__sub_82DA70D8(ctx, base);
    auto* memory = definition::LoadedCount() != 0 ? guestMemory() : nullptr;
    if (!memory || stemCell == 0 || manifest == 0)
    {
        return;
    }
    std::array<std::string_view, kSlots> figures;
    size_t                               count = 0;
    for (size_t slot = 0; slot < definition::LoadedCount() && count < kSlots; ++slot)
    {
        if (const std::string_view applied = appliedFigure(probe::SlotCivilization(slot)); !applied.empty())
        {
            figures[count++] = applied;
        }
    }
    const uint32_t chars = rex::memory::load_and_swap<uint32_t>(base + stemCell);
    if (count == 0 || chars == 0)
    {
        return;
    }
    const char* text = reinterpret_cast<const char*>(base + chars);
    const auto  name = figure::ManifestForStem(std::string_view(text, std::find(text, text + kStemReadLimit, '\0') - text), std::span<const std::string_view>(figures.data(), count));
    if (!name)
    {
        return;
    }
    const uint32_t address = guestString(*memory, *name);
    if (address == 0)
    {
        return;
    }
    PPCContext call = ctx;
    call.r3.u64     = manifest;
    call.r4.u64     = address + lobby::kStringCharsOffset;
    sub_821B2AD8(call, base);
}
