#include "crossbow_archer_unit.h"
#include "custom_civilization_probe.h"
#include "map_packs.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(__imp__sub_82CFD210);
REX_EXTERN(__imp__sub_821B2AD8);

namespace
{

namespace cb = rerevved::crossbow_archer_unit;

constexpr uint32_t kPlayerCivilizations = 0x830ECD28;
constexpr int32_t  kPlayerCount         = 8;
constexpr uint32_t kMaximumNameBytes    = 96;

uint8_t* guestRange(uint32_t address, uint32_t size, bool write)
{
    if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
    {
        return nullptr;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return nullptr;
    }
    auto* heap = memory->LookupHeap(address);
    if (!heap || memory->LookupHeap(address + size - 1) != heap)
    {
        return nullptr;
    }
    const auto access   = static_cast<uint32_t>(heap->QueryRangeAccess(address, address + size - 1));
    const auto required = static_cast<uint32_t>(write ? rex::memory::PageAccess::kReadWrite : rex::memory::PageAccess::kReadOnly);
    return (access & required) == required ? memory->TranslateVirtual<uint8_t*>(address) : nullptr;
}

class GuestMemory final : public cb::Memory
{
public:
    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        const auto* bytes = guestRange(address, size, false);
        if (!bytes)
        {
            return false;
        }
        std::memcpy(out, bytes, size);
        return true;
    }

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        auto* bytes = guestRange(address, size, true);
        if (!bytes)
        {
            return false;
        }
        std::memcpy(bytes, data, size);
        return true;
    }
};

bool readU32(uint32_t address, uint32_t& value)
{
    GuestMemory memory;
    uint8_t     bytes[4]{};
    if (!memory.Read(address, bytes, sizeof(bytes)))
    {
        return false;
    }
    value = (uint32_t{ bytes[0] } << 24) | (uint32_t{ bytes[1] } << 16) | (uint32_t{ bytes[2] } << 8) | bytes[3];
    return true;
}

bool readCivilization(int32_t player, int32_t& civilization)
{
    uint32_t value = 0;
    if (player < 0 || player >= kPlayerCount || !readU32(kPlayerCivilizations + 4 * static_cast<uint32_t>(player), value) || value >= CIVILIZATION_COUNT)
    {
        return false;
    }
    civilization = static_cast<int32_t>(value);
    return true;
}

// Each distinct text gets one guest copy that outlives the call.
uint32_t guestText(const std::string& text)
{
    static std::mutex                      mutex;
    static std::map<std::string, uint32_t> copies;

    std::lock_guard lock(mutex);
    if (const auto found = copies.find(text); found != copies.end())
    {
        return found->second;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return 0;
    }
    const uint32_t buffer = memory->SystemHeapAlloc(static_cast<uint32_t>(text.size() + 1));
    if (buffer == 0)
    {
        return 0;
    }
    std::memcpy(memory->TranslateVirtual<char*>(buffer), text.c_str(), text.size() + 1);
    copies.emplace(text, buffer);
    return buffer;
}

uint32_t nameEntry(uint32_t array, int32_t identity)
{
    return array + cb::kNameEntryStride * static_cast<uint32_t>(identity);
}

std::string readName(uint32_t array, int32_t identity)
{
    uint32_t pointer = 0;
    if (!readU32(nameEntry(array, identity) + cb::kNameStringOffset, pointer) || pointer == 0)
    {
        return {};
    }
    std::string text;
    for (uint32_t i = 0; i < kMaximumNameBytes; ++i)
    {
        const auto* byte = guestRange(pointer + i, 1, false);
        if (!byte || *byte == 0)
        {
            break;
        }
        text.push_back(static_cast<char>(*byte));
    }
    return text;
}

// Assigns through the game's own string routine, so the entry's string stays well formed.
void assignName(PPCContext& caller, uint8_t* base, uint32_t array, int32_t identity, const std::string& text)
{
    const uint32_t guest = guestText(text);
    if (guest == 0)
    {
        return;
    }
    PPCContext call = caller;
    call.r3.u64     = nameEntry(array, identity) + cb::kNameStringOffset;
    call.r4.u64     = guest;
    __imp__sub_821B2AD8(call, base);
    caller.fpscr = call.fpscr;
}

void applyChuKoNuNames(PPCContext& ctx, uint8_t* base)
{
    uint32_t array = 0;
    if (!readU32(cb::kNameArrayPointer, array) || !guestRange(array, cb::kNameEntryStride * cb::kNameCount, true))
    {
        return;
    }
    const std::string unit = readName(array, cb::kCrossbowArcherNameIdentity);
    const std::string army = readName(array, cb::kCrossbowArcherNameIdentity + cb::kArmyNameOffset);
    assignName(ctx, base, array, cb::kChuKoNuNameIdentity, std::string(cb::kChuKoNuName));
    assignName(ctx, base, array, cb::kChuKoNuNameIdentity + cb::kArmyNameOffset, cb::ArmyName(unit, army));
}

// Set by each game-start install; the scan ends move past record 38 only while it is in place.
std::atomic<bool> installed{ false };

// A rule commit only records the requested stats, from any thread; the guest thread writes the
// record at game start and next frame. Commit holds the registry lock while taking this one, so guest code never takes it.
std::mutex               syncMutex;
std::optional<cb::Stats> desiredStats;
std::atomic<bool>        recordStale{ false };

void recordPublishedStats(const std::optional<cb::Stats>& stats)
{
    std::lock_guard lock(syncMutex);
    desiredStats = stats;
    recordStale.store(true, std::memory_order_release);
}

const bool listenerRegistered = (cb::SetPublicationListener(&recordPublishedStats), true);

// Guest thread only. A failed write keeps the record stale, so the next frame retries it.
bool writeRecord(std::optional<cb::Stats>& written)
{
    std::lock_guard lock(syncMutex);
    GuestMemory     memory;
    written = desiredStats;
    if (!cb::InstallRecord(memory, desiredStats))
    {
        recordStale.store(true, std::memory_order_release);
        return false;
    }
    recordStale.store(false, std::memory_order_release);
    return true;
}

} // namespace

REX_HOOK_RAW(sub_82CFD210)
{
    __imp__sub_82CFD210(ctx, base);
    applyChuKoNuNames(ctx, base);
    rerevved::custom_civilization_probe::ApplyCivilizationNames(ctx, base);
}

void ApplyCrossbowArcherUnitCount(PPCRegister& count)
{
    std::optional<cb::Stats> stats;
    const bool               written = writeRecord(stats);
    installed.store(written, std::memory_order_release);
    if (!written)
    {
        static bool reported = false;
        if (!reported)
        {
            reported = true;
            REXLOG_ERROR("Crossbow Archer: the definition record could not be written; the type is not added");
        }
        return;
    }
    count.s64          = cb::kTypeCount;
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        if (stats)
        {
            REXLOG_INFO("Crossbow Archer: added as type 38, attack {} defense {} production {}", stats->attack, stats->defense, stats->production);
        }
        else
        {
            REXLOG_INFO("Crossbow Archer: added as type 38, not buildable without a crossbow_archer_unit rule");
        }
    }
}

void ExtendCrossbowArcherScanEnd(PPCRegister& end)
{
    if (installed.load(std::memory_order_acquire))
    {
        end.s64 += cb::kDefinitionStride;
    }
}

void MatchCrossbowArcherBelowBound(PPCRegister& type, PPCCRRegister& cr6)
{
    if (type.s32 == cb::kRecordType && installed.load(std::memory_order_acquire))
    {
        cr6.lt = true;
        cr6.gt = false;
        cr6.eq = false;
    }
}

void ClearCrossbowArcherCounts()
{
    cb::ClearCounts();
}

namespace rerevved::crossbow_archer_unit
{

void ApplyPendingRecord() noexcept
{
    if (!installed.load(std::memory_order_acquire) || !recordStale.load(std::memory_order_acquire))
    {
        return;
    }
    static bool              reported = false;
    std::optional<cb::Stats> stats;
    if (writeRecord(stats))
    {
        reported = false;
    }
    else if (!reported)
    {
        reported = true;
        REXLOG_ERROR("Crossbow Archer: the definition record could not be updated after a rule change; retrying each frame");
    }
}

} // namespace rerevved::crossbow_archer_unit

bool CountCrossbowArcherUnit(PPCRegister& type, PPCRegister& player)
{
    if (type.s32 != cb::kRecordType)
    {
        return false;
    }
    cb::CountUnit(player.s32);
    return true;
}

void ServeCrossbowArcherCount(PPCRegister& count, PPCRegister& byteOffset, PPCRegister& type)
{
    if (type.s32 == cb::kRecordType)
    {
        count.s64 = cb::ServeCount(count.s32, byteOffset.u32);
    }
}

bool SelectCrossbowArcherIdentity(PPCRegister& type, PPCRegister& player)
{
    if (type.s32 != cb::kRecordType)
    {
        return false;
    }
    int32_t civilization = CIVILIZATION_UNKNOWN;
    readCivilization(player.s32, civilization);
    type.s64 = cb::NameIdentity(civilization);
    return true;
}

void ApplyCrossbowArcherIcon(PPCRegister& type, PPCRegister& key)
{
    if (type.s32 != cb::kRecordType || !rerevved::map_packs::IsModContentEntry(cb::kIconEntry))
    {
        return;
    }
    if (const uint32_t guest = guestText(std::string(cb::kIconKey)))
    {
        key.u64 = guest;
    }
}

void VisitCrossbowArcherUniqueUnit(PPCRegister& type, PPCCRRegister& cr6)
{
    if (type.s32 == cb::kRecordType)
    {
        cr6.lt = true;
        cr6.gt = false;
        cr6.eq = false;
    }
}

void ListChuKoNuUniqueUnit(PPCRegister& type, PPCRegister& identity, PPCCRRegister& cr6)
{
    if (type.s32 != cb::kRecordType)
    {
        return;
    }
    const bool listed = identity.s32 == cb::kChuKoNuNameIdentity && cb::PublishedStats().has_value();
    // Listed reads as identity 24 below type 38; otherwise as equal, which skips the type.
    cr6.lt = listed;
    cr6.gt = false;
    cr6.eq = !listed;
}
