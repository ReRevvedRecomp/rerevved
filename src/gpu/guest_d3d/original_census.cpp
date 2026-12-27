#include "original_census.h"

#include <rex/cvar.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <string_view>
#include <thread>

REXCVAR_DEFINE_BOOL(native_original_census, false, "ReRevved", "Report what ran at each consumed-hook entry: enter, consumed, fault and Original by cause")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rerevved::gpu::guest_d3d
{
namespace
{

constexpr std::array<std::string_view, kCensusEntryCount> kEntryNames{
    "indexed_buffer",
    "indexed_up",
    "nonindexed_up",
    "lowerer",
    "nonindexed_sink",
    "automatic_index",
    "commit",
    "shader_patch",
    "clear",
    "resolve",
    "set_predication",
    "window_writer",
    "flush",
    "publish",
    "submit",
    "publisher",
    "direct_writer",
    "ring_wait",
    "fence",
    "callback",
    "timestamp",
    "drain",
    "pre_swap",
    "present",
    "tiling_begin",
    "tiling_end",
    "tiling_restore",
    "worker_kick",
    "token_handler",
};

constexpr std::array<std::string_view, kCensusCauseCount> kCauseNames{
    "refused",
    "off",
    "lease",
    "inactive",
    "exception",
    "no_consume",
    "diverged",
    "registers",
    "device",
    "frame",
    "unreadable",
    "token",
    "bound",
    "alias",
    "stack",
    "allocation",
};

std::array<std::atomic<std::uint64_t>, kCensusEntryCount>                                enterCalls{};
std::array<std::atomic<std::uint64_t>, kCensusEntryCount>                                consumedCalls{};
std::array<std::atomic<std::uint64_t>, kCensusEntryCount>                                faultCalls{};
std::array<std::array<std::atomic<std::uint64_t>, kCensusCauseCount>, kCensusEntryCount> originalCalls{};

constexpr std::array<std::string_view, kHookFamilyCount> kHookFamilyNames{
    "draw",
    "route",
    "guest_api",
    "ring",
    "present_replace",
    "window_writer",
    "aux",
    "worker_body",
};

std::array<std::atomic<std::uint64_t>, kWorkerTokenSlots>   workerTokenCalls{};
std::array<std::atomic<std::uint64_t>, kListWordSlots>      listWordCalls{};
std::array<std::atomic<std::uint64_t>, 3>                   list8cTargetCalls{};
std::array<std::atomic<std::uint64_t>, 3>                   list8dTargetCalls{};
std::array<std::atomic<std::uint64_t>, kWorkerDepthBuckets> workerDepthCalls{};
std::atomic<std::uint64_t>                                  workerDepthUnreadableCalls{ 0 };
std::atomic<std::uint64_t>                                  workerDepthInconsistentCalls{ 0 };

std::array<std::atomic<std::uint16_t>, kCensusTilingByteSlots> tilingByteKeys{};
std::array<std::atomic<std::uint64_t>, kCensusTilingByteSlots> tilingByteCalls{};
std::atomic<std::uint64_t>                                     tilingByteOther{ 0 };

struct CallerSlot
{
    std::atomic<std::uint32_t> lr{ 0 };
    std::atomic<std::uint64_t> calls{ 0 };
};

std::array<std::array<CallerSlot, kCensusCallerSlots>, kCensusCallerEntryCount> callerSlots{};
std::array<std::atomic<std::uint64_t>, kCensusCallerEntryCount>                 callerOther{};

void appendField(std::string& fields, std::string_view kind, std::string_view name, std::string_view cause, std::uint64_t value)
{
    if (!value)
        return;
    fields += " n5_";
    fields += kind;
    fields += '_';
    fields += name;
    if (!cause.empty())
    {
        fields += '_';
        fields += cause;
    }
    fields += '=';
    fields += std::to_string(value);
}

} // namespace

void CountCensusEnter(CensusEntry entry) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    enterCalls[static_cast<std::size_t>(entry)].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusCaller(CensusEntry entry, std::uint32_t lr) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    const auto index = CensusCallerIndex(entry);
    if (index == kCensusCallerEntryCount)
        return;
    if (lr)
        for (auto& slot : callerSlots[index])
        {
            auto held = slot.lr.load(std::memory_order_relaxed);
            if (!held && slot.lr.compare_exchange_strong(held, lr, std::memory_order_relaxed))
                held = lr;
            if (held == lr)
            {
                slot.calls.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    callerOther[index].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusTilingByte(std::uint8_t value) noexcept
{
    const auto key = static_cast<std::uint16_t>(0x100U | value);
    for (std::size_t slot = 0; slot < kCensusTilingByteSlots; ++slot)
    {
        std::uint16_t held = tilingByteKeys[slot].load(std::memory_order_relaxed);
        if (!held && tilingByteKeys[slot].compare_exchange_strong(held, key, std::memory_order_relaxed))
            held = key;
        if (held == key)
        {
            tilingByteCalls[slot].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    tilingByteOther.fetch_add(1, std::memory_order_relaxed);
}

void ResetCensusTilingBytes() noexcept
{
    for (std::size_t slot = 0; slot < kCensusTilingByteSlots; ++slot)
    {
        tilingByteKeys[slot].store(0, std::memory_order_relaxed);
        tilingByteCalls[slot].store(0, std::memory_order_relaxed);
    }
    tilingByteOther.store(0, std::memory_order_relaxed);
}

void CountCensusHandlerToken(std::uint32_t word) noexcept
{
    const auto high = static_cast<std::size_t>(word >> 24);
    auto       slot = kWorkerTokenOther;
    if (word == 0xC0000000U)
        slot = kWorkerTokenTerminator;
    else if ((word & 0x80000000U) && high - kWorkerTokenFirst < kWorkerTokenKinds)
        slot = high - kWorkerTokenFirst;
    else if (word & 0x80000000U)
        slot = kWorkerTokenLink;
    workerTokenCalls[slot].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusListWord(std::optional<std::uint32_t> word, WorkerTarget target) noexcept
{
    const auto kind = word ? ClassifyListWord(*word) : ListWord::Unreadable;
    listWordCalls[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    if (target == WorkerTarget::None)
        return;
    std::size_t which = 2;
    if (target == WorkerTarget::Zero)
        which = 0;
    else if (target == WorkerTarget::Set)
        which = 1;
    if (kind == ListWord::Install8C)
        list8cTargetCalls[which].fetch_add(1, std::memory_order_relaxed);
    else if (kind == ListWord::Install8D)
        list8dTargetCalls[which].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusWorkerDepth(std::optional<std::uint32_t> depth) noexcept
{
    if (!depth)
        workerDepthUnreadableCalls.fetch_add(1, std::memory_order_relaxed);
    else if (*depth > kWorkerDepthBuckets - 1)
        workerDepthInconsistentCalls.fetch_add(1, std::memory_order_relaxed);
    else
        workerDepthCalls[*depth].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusConsumed(CensusEntry entry) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    consumedCalls[static_cast<std::size_t>(entry)].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusOriginal(CensusEntry entry, CensusCause cause) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    originalCalls[static_cast<std::size_t>(entry)][static_cast<std::size_t>(cause)].fetch_add(1, std::memory_order_relaxed);
}

void CountCensusFault(CensusEntry entry) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    faultCalls[static_cast<std::size_t>(entry)].fetch_add(1, std::memory_order_relaxed);
}

namespace
{

std::uint64_t censusActivity() noexcept
{
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < kCensusEntryCount; ++i)
    {
        total += enterCalls[i].load(std::memory_order_relaxed) + consumedCalls[i].load(std::memory_order_relaxed) + faultCalls[i].load(std::memory_order_relaxed);
        for (const auto& original : originalCalls[i])
            total += original.load(std::memory_order_relaxed);
    }
    for (const auto& calls : workerTokenCalls)
        total += calls.load(std::memory_order_relaxed);
    for (const auto& calls : listWordCalls)
        total += calls.load(std::memory_order_relaxed);
    for (const auto& calls : workerDepthCalls)
        total += calls.load(std::memory_order_relaxed);
    total += workerDepthUnreadableCalls.load(std::memory_order_relaxed) + workerDepthInconsistentCalls.load(std::memory_order_relaxed);
    return total;
}

} // namespace

bool WaitForCensusQuiet(std::chrono::milliseconds quiet, std::chrono::milliseconds limit) noexcept
{
    const auto start      = std::chrono::steady_clock::now();
    auto       lastChange = start;
    auto       seen       = censusActivity();
    for (auto now = start; now - start < limit; now = std::chrono::steady_clock::now())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (const auto activity = censusActivity(); activity != seen)
        {
            seen       = activity;
            lastChange = std::chrono::steady_clock::now();
        }
        else if (std::chrono::steady_clock::now() - lastChange >= quiet)
        {
            return true;
        }
    }
    return false;
}

CensusCounts TakeCensusCounts() noexcept
{
    CensusCounts counts;
    for (std::size_t i = 0; i < kCensusEntryCount; ++i)
    {
        counts.consumed[i] = consumedCalls[i].exchange(0, std::memory_order_relaxed);
        counts.fault[i]    = faultCalls[i].exchange(0, std::memory_order_relaxed);
        for (std::size_t cause = 0; cause < kCensusCauseCount; ++cause)
            counts.original[i][cause] = originalCalls[i][cause].exchange(0, std::memory_order_relaxed);
        counts.enter[i] = enterCalls[i].exchange(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kCensusCallerEntryCount; ++i)
    {
        for (std::size_t slot = 0; slot < kCensusCallerSlots; ++slot)
            if (const auto lr = callerSlots[i][slot].lr.load(std::memory_order_relaxed))
                counts.callers[i][slot] = { lr, callerSlots[i][slot].calls.exchange(0, std::memory_order_relaxed) };
        counts.callersOther[i] = callerOther[i].exchange(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kWorkerTokenSlots; ++i)
        counts.workerTokens[i] = workerTokenCalls[i].exchange(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kListWordSlots; ++i)
        counts.listWords[i] = listWordCalls[i].exchange(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < 3; ++i)
    {
        counts.list8cTarget[i] = list8cTargetCalls[i].exchange(0, std::memory_order_relaxed);
        counts.list8dTarget[i] = list8dTargetCalls[i].exchange(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kWorkerDepthBuckets; ++i)
        counts.workerDepth[i] = workerDepthCalls[i].exchange(0, std::memory_order_relaxed);
    counts.workerDepthUnreadable   = workerDepthUnreadableCalls.exchange(0, std::memory_order_relaxed);
    counts.workerDepthInconsistent = workerDepthInconsistentCalls.exchange(0, std::memory_order_relaxed);
    for (std::size_t slot = 0; slot < kCensusTilingByteSlots; ++slot)
        if (const auto key = tilingByteKeys[slot].load(std::memory_order_relaxed))
            counts.tilingBytes[slot] = { true, static_cast<std::uint8_t>(key & 0xFF), tilingByteCalls[slot].exchange(0, std::memory_order_relaxed) };
    counts.tilingBytesOther = tilingByteOther.exchange(0, std::memory_order_relaxed);
    return counts;
}

std::string_view CensusCauseName(CensusCause cause) noexcept
{
    return kCauseNames[static_cast<std::size_t>(cause)];
}

std::string FormatCensusCounts(const CensusCounts& counts)
{
    std::string fields;
    for (std::size_t i = 0; i < kCensusEntryCount; ++i)
    {
        appendField(fields, "enter", kEntryNames[i], {}, counts.enter[i]);
        appendField(fields, "consumed", kEntryNames[i], {}, counts.consumed[i]);
        appendField(fields, "fault", kEntryNames[i], {}, counts.fault[i]);
        for (std::size_t cause = 0; cause < kCensusCauseCount; ++cause)
            appendField(fields, "original", kEntryNames[i], kCauseNames[cause], counts.original[i][cause]);
        const auto caller = CensusCallerIndex(static_cast<CensusEntry>(i));
        if (caller == kCensusCallerEntryCount)
            continue;
        for (const auto& slot : counts.callers[caller])
            appendField(fields, "caller", kEntryNames[i], std::format("{:08x}", slot.lr), slot.calls);
        appendField(fields, "caller", kEntryNames[i], "other", counts.callersOther[caller]);
    }
    for (std::size_t i = 0; i < kWorkerTokenSlots; ++i)
    {
        constexpr std::array<std::string_view, kWorkerTokenSlots - kWorkerTokenKinds> extraNames{ "other", "link", "terminator" };
        appendField(fields, "token", i < kWorkerTokenKinds ? std::format("{:x}", kWorkerTokenFirst + i) : std::string(extraNames[i - kWorkerTokenKinds]), {}, counts.workerTokens[i]);
    }
    constexpr std::array<std::string_view, kListWordSlots> listNames{ "8c", "8d", "block", "link", "terminator", "other", "unreadable" };
    for (std::size_t i = 0; i < kListWordSlots; ++i)
        appendField(fields, "list", listNames[i], {}, counts.listWords[i]);
    constexpr std::array<std::string_view, 3> targetNames{ "target_zero", "target_set", "target_unreadable" };
    for (std::size_t i = 0; i < 3; ++i)
        appendField(fields, "list", "8c", targetNames[i], counts.list8cTarget[i]);
    for (std::size_t i = 0; i < 3; ++i)
        appendField(fields, "list", "8d", targetNames[i], counts.list8dTarget[i]);
    for (std::size_t i = 0; i < kWorkerDepthBuckets; ++i)
        appendField(fields, "depth", "worker_kick", i + 1 == kWorkerDepthBuckets ? "4plus" : std::to_string(i), counts.workerDepth[i]);
    appendField(fields, "depth", "worker_kick", "inconsistent", counts.workerDepthInconsistent);
    appendField(fields, "depth", "worker_kick", "unreadable", counts.workerDepthUnreadable);
    for (const auto& slot : counts.tilingBytes)
        if (slot.used)
            appendField(fields, "tiling_byte", "indexed_buffer", std::format("{:02x}", slot.value), slot.calls);
    appendField(fields, "tiling_byte", "indexed_buffer", "other", counts.tilingBytesOther);
    return fields;
}

HookDepths SettleHookDepths(const std::function<void(std::array<std::int64_t, kHookFamilyCount>&)>& read)
{
    // The families are read one by one, so one pass can miss a call that moves between them while
    // hooks are active. Three equal passes in a row are the most that can be said without a lock.
    constexpr int                              kMaxReads = 8;
    HookDepths                                 depths;
    std::array<std::int64_t, kHookFamilyCount> next{};
    read(depths.depth);
    int agreed = 0;
    for (int reads = 1; reads < kMaxReads && !depths.stable; ++reads)
    {
        read(next);
        if (next == depths.depth)
            depths.stable = ++agreed >= 2;
        else
        {
            agreed       = 0;
            depths.depth = next;
        }
    }
    for (std::size_t i = 0; i < kHookFamilyCount; ++i)
        if (static_cast<HookFamily>(i) != HookFamily::WorkerBody)
            depths.total += depths.depth[i];
    return depths;
}

HookDepths SnapshotHookDepths() noexcept
{
    return SettleHookDepths(
        [](std::array<std::int64_t, kHookFamilyCount>& into)
        {
            for (std::size_t i = 0; i < kHookFamilyCount; ++i)
                into[i] = hookDepthSlots[i].depth.load(std::memory_order_relaxed);
        });
}

std::string FormatHookDepths(const HookDepths& depths)
{
    std::string fields = std::format(" n5_final_hook_depth_total={}", depths.total);
    for (std::size_t i = 0; i < kHookFamilyCount; ++i)
        fields += std::format(" n5_final_hook_depth_{}={}", kHookFamilyNames[i], depths.depth[i]);
    fields += std::format(" n5_final_hook_depth_stable={}", depths.stable ? 1 : 0);
    return fields;
}

bool OriginalCensusRequested() noexcept
{
    return REXCVAR_GET(native_original_census);
}

} // namespace rerevved::gpu::guest_d3d
