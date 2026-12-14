#include "tiling_probe.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <span>
#include <string_view>
#include <utility>

#include "gpu/guest_d3d/completion_probe.h"
#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/guest_d3d/original_census.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/ring_stubs.h"

REXCVAR_DEFINE_BOOL(native_tiling_quiesce_check,
                    false,
                    "ReRevved",
                    "Bring-up only: observe the tile-replay chain without changing the output or the guest: whether the replay worker leaves "
                    "G[0x2AC0,0x2D00) as EndTiling left it, the shape of EndTiling's submits, the list tokens and the 0x8C callback, the "
                    "destinations of the list-selected stores, the ring sinks and the progress watchdog; tiling_* fields on the "
                    "native_frame_timing line and Native tiling log lines")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_tiling_end_guest_turns,
                    false,
                    "ReRevved",
                    "Bring-up only: with native_tiling_quiesce_check, run every other EndTiling 0x826AC218 as the guest's body instead of its "
                    "stub, so one run compares both with the model; its coherency barriers are not recorded on those calls")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rerevved::gpu::guest_d3d
{

namespace
{

using namespace ring_layout;

constexpr std::uint32_t kEndTilingCallbackReturn = 0x826AC330;
constexpr std::uint32_t kEndTilingFenceReturn    = 0x826AC340;
constexpr std::uint32_t kEndTilingRestoreReturn  = 0x826AC2A0;
constexpr std::uint32_t kEndTilingOptionalReturn = 0x826AC368;
constexpr std::uint32_t kEndTilingMiddleReturn   = 0x826AC3B4;
constexpr std::uint32_t kEndTilingFinalReturn    = 0x826AC3E8;
constexpr std::uint32_t kWaitCountOffset         = kTilingWorker + 0x2C;
constexpr std::uint32_t kQueuePushedOffset       = 0x38;
constexpr std::uint32_t kQueueConsumedOffset     = 0x3C;
constexpr std::uint32_t kWorkerListsOffset       = 0x3C;
constexpr std::uint32_t kWorkerPendingListOffset = 0x48;

bool readGuest(std::uint32_t address, std::span<std::uint8_t> bytes)
{
    auto* kernel = rex::system::kernel_state();
    if (!kernel || !kernel->memory() || !address || address > UINT32_MAX - bytes.size())
        return false;
    auto*      memory = kernel->memory();
    auto*      heap   = memory->LookupHeap(address);
    const auto last   = address + static_cast<std::uint32_t>(bytes.size() - 1);
    if (!heap || memory->LookupHeap(last) != heap)
        return false;
    // The physical views share pages, but each heap's table records only the view that allocated them.
    if (address < 0xA0000000 && !(static_cast<unsigned>(heap->QueryRangeAccess(address, last)) & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
        return false;
    return CopyGuestGuarded(bytes.data(), memory->TranslateVirtual<const std::uint8_t*>(address), bytes.size());
}

std::optional<std::uint32_t> readWord(std::uint32_t address)
{
    std::array<std::uint8_t, 4> bytes{};
    if (!readGuest(address, bytes))
        return std::nullopt;
    return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
}

std::optional<TilingWindow> readWindow(std::uint32_t device)
{
    if (device < 0x10000 || device > UINT32_MAX - kTilingWindowEnd)
        return std::nullopt;
    std::array<std::uint8_t, kTilingWindowWords * 4> bytes{};
    if (!readGuest(device + kTilingWindowBase, bytes))
        return std::nullopt;
    TilingWindow window{};
    for (std::size_t i = 0; i < window.size(); ++i)
        window[i] = (std::uint32_t(bytes[i * 4]) << 24) | (std::uint32_t(bytes[i * 4 + 1]) << 16) | (std::uint32_t(bytes[i * 4 + 2]) << 8) | bytes[i * 4 + 3];
    return window;
}

std::uint32_t currentDevice()
{
    const auto global = readWord(kDeviceGlobal);
    if (!global || !*global)
        return 0;
    return readWord(*global).value_or(0);
}

std::string describeAllocation(std::uint32_t address)
{
    auto* kernel = rex::system::kernel_state();
    if (!kernel || !kernel->memory())
        return "unknown";
    auto* heap = kernel->memory()->LookupHeap(address);
    if (!heap)
        return "unmapped";
    std::uint32_t base = address, size = 0;
    if (!heap->QueryBaseAndSize(&base, &size))
        return "no region";
    return std::format("{:08X}+{:X}", base, size);
}

bool contains(const std::vector<std::uint64_t>& values, std::uint64_t value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool insertDistinct(std::vector<std::uint64_t>& values, std::uint64_t value, std::uint64_t& distinct)
{
    if (contains(values, value) || values.size() >= kTilingDistinctCap)
        return false;
    values.push_back(value);
    ++distinct;
    return values.size() <= kTilingLogLimit;
}

thread_local TilingArm submitArm = TilingArm::None;
// boundRoot is the latest worker-kick emission, until a counted add binds it.
thread_local std::optional<std::uint32_t> boundRoot;
thread_local bool                         exitStoreRan = false;

constexpr std::uint32_t kPendingOffset = kTilingWorker + 0x40; // N = G+0x2B00

bool noteError(TilingErrorSite site) noexcept
{
    return PublishedTilingProbe().NoteError(site);
}

void logRootAnomalies(TilingRootLog mask, std::uint32_t device, std::uint32_t root, std::uint32_t queue)
{
    if (!mask)
        return;
    const auto word = [&](std::uint32_t offset)
    {
        const auto value = device && device <= UINT32_MAX - kTilingDeviceBytes ? readWord(device + offset) : std::nullopt;
        return value ? std::format("{:08X}", *value) : std::string("-");
    };
    for (std::size_t i = 0; i < kTilingRootKinds; ++i)
        if (mask & (TilingRootLog(1) << i))
            REXLOG_INFO("Native tiling probe: root {} root={:08X} G={:08X} N={} W3C={} W48={} W4C={} Q={:08X}",
                        TilingRootName(static_cast<TilingRoot>(i)),
                        root,
                        device,
                        word(kPendingOffset),
                        word(kTilingWorker + kWorkerListsOffset),
                        word(kTilingWorker + kWorkerPendingListOffset),
                        word(kTilingWorker + 0x4C),
                        queue);
}

std::string formatDiff(const QuiesceDiff& diff)
{
    std::string text;
    for (std::uint32_t i = 0; i < diff.logged; ++i)
        text += std::format(" +{:04X}:{:08X}->{:08X}", diff.first[i].offset, diff.first[i].before, diff.first[i].after);
    return text;
}

} // namespace

bool IsExpectedQuiesceOffset(std::uint32_t offset) noexcept
{
    if (offset == kRingWriteIndex || offset == kWaitCountOffset || offset == kWorkerPending || offset == kWorkerPending + 4)
        return true;
    for (std::size_t i = 0; i < kTilingQueueCount; ++i)
    {
        const std::uint32_t queue = kTilingQueueBase + kTilingQueueStride * static_cast<std::uint32_t>(i);
        if (offset == queue + kQueuePushedOffset || offset == queue + kQueueConsumedOffset)
            return true;
    }
    return false;
}

QuiesceDiff CompareQuiesceWindow(const TilingWindow& before, const TilingWindow& after) noexcept
{
    QuiesceDiff diff;
    for (std::size_t i = 0; i < before.size(); ++i)
    {
        if (before[i] == after[i])
            continue;
        const std::uint32_t offset = kTilingWindowBase + static_cast<std::uint32_t>(i) * 4;
        if (offset == kWaitCountOffset)
            diff.waitCount = true;
        if (IsExpectedQuiesceOffset(offset))
            continue;
        if (diff.logged < diff.first.size())
            diff.first[diff.logged++] = { offset, before[i], after[i] };
        ++diff.words;
    }
    return diff;
}

bool TilingWorkersIdle(const TilingWorkerState& state) noexcept
{
    if (state.lock != 0 || state.lists != 0 || state.pending != 0)
        return false;
    for (std::size_t i = 0; i < kTilingQueueCount; ++i)
        if (state.pushed[i] != state.consumed[i])
            return false;
    return true;
}

TilingToken ClassifyTilingToken(std::uint32_t word) noexcept
{
    if (!(word & 0x80000000U))
        return TilingToken::Record;
    if (word == 0x8C000000U)
        return TilingToken::T8C;
    if (word == 0x8D000000U)
        return TilingToken::T8D;
    if ((word & 0xC0000000U) == 0xC0000000U)
        return word == 0xC0000000U ? TilingToken::End : TilingToken::Link;
    switch (word >> 24)
    {
        case 0x80:
            return TilingToken::T80;
        case 0x81:
            return TilingToken::T81;
        case 0x82:
            return TilingToken::T82;
        case 0x83:
            return TilingToken::T83;
        case 0x84:
            return TilingToken::T84;
        case 0x85:
            return TilingToken::T85;
        case 0x86:
            return TilingToken::T86;
        case 0x87:
            return TilingToken::T87;
        case 0x88:
            return TilingToken::T88;
        case 0x89:
            return TilingToken::T89;
        case 0x8A:
            return TilingToken::T8A;
        case 0x8B:
            return TilingToken::T8B;
        case 0x8E:
            return TilingToken::T8E;
        default:
            return TilingToken::Other;
    }
}

const char* TilingErrorSiteName(TilingErrorSite site) noexcept
{
    static constexpr const char* names[kTilingErrorSites] = { "exception", "submit_unreadable", "list_word", "install_8c", "callback", "idle_worker_address", "idle_unreadable", "publisher", "interpreter_exit", "idle_window", "root_unreadable" };
    return names[static_cast<std::size_t>(site)];
}

const char* TilingRootName(TilingRoot kind) noexcept
{
    static constexpr const char* names[kTilingRootKinds] = { "emitted", "emitted_null", "added", "add_zero", "add_unbound", "reuse_live", "delivered", "delivered_unknown", "delivered_null", "selected_fresh", "selected_resume", "selected_pending", "selected_unknown", "exit_participant", "exit_final_pending", "exit_final", "exit_store_mismatch", "underflow", "retired", "retired_undelivered", "retired_unknown", "device_change", "reset", "overflow" };
    return names[static_cast<std::size_t>(kind)];
}

const char* TilingTokenName(TilingToken token) noexcept
{
    static constexpr const char* names[kTilingTokenKinds] = { "record", "80", "81", "82", "83", "84", "85", "86", "87", "88", "89", "8a", "8b", "8e", "8c", "8d", "end", "link", "other" };
    return names[static_cast<std::size_t>(token)];
}

TilingSubmitSite ClassifyTilingSubmitSite(std::uint32_t lr) noexcept
{
    switch (lr)
    {
        case kEndTilingOptionalReturn:
            return TilingSubmitSite::Optional;
        case kEndTilingMiddleReturn:
            return TilingSubmitSite::Middle;
        case kEndTilingFinalReturn:
            return TilingSubmitSite::Final;
        default:
            return TilingSubmitSite::Other;
    }
}

const char* TilingSubmitSiteName(TilingSubmitSite site) noexcept
{
    static constexpr const char* names[kTilingSubmitSites] = { "opt", "mid", "final", "other" };
    return names[static_cast<std::size_t>(site)];
}

TilingWriteClass ClassifyTilingWrite(std::uint32_t address, std::uint32_t device, std::uint32_t physical, std::uint32_t ringPhysical, std::uint32_t ringBytes) noexcept
{
    if (device && address >= device && std::uint64_t(address) + 4 <= std::uint64_t(device) + kTilingDeviceBytes)
        return TilingWriteClass::Device;
    if (ringBytes && physical >= ringPhysical && std::uint64_t(physical) + 4 <= std::uint64_t(ringPhysical) + ringBytes)
        return TilingWriteClass::Ring;
    if (physical >= kCompletionExtentBegin && std::uint64_t(physical) + 4 <= kCompletionExtentEnd)
        return TilingWriteClass::Chunk;
    return TilingWriteClass::Other;
}

std::uint32_t CompareTilingBegin(const TilingBeginEntry& entry, const TilingBeginExit& exit) noexcept
{
    std::uint32_t mismatch = 0;
    const auto    check    = [&](TilingBeginField field, bool same)
    {
        if (!same)
            mismatch |= std::uint32_t(1) << static_cast<unsigned>(field);
    };
    check(TilingBeginField::Flag, exit.flag == entry.flagSource + 1);
    check(TilingBeginField::Tiling, exit.tiling == entry.tilingSource);
    check(TilingBeginField::Previous, exit.previous == entry.list);
    check(TilingBeginField::Saved, exit.saved == entry.published);
    for (std::size_t i = 0; i < exit.lists.size(); ++i)
    {
        // Each list is zeroed, then 0x8269C170 takes a chunk H and leaves H+4; a failed take clears its first word.
        const auto& list = exit.lists[i];
        check(TilingBeginField::Descriptor, list[4] == entry.device && list[3] == list[1] + 4220 && (list[0] == list[1] || list[0] == 0) && (i == 0 || list[2] == list[1] + 4));
    }
    const std::uint32_t record = exit.lists[0][1] + 4;
    check(TilingBeginField::Result, exit.result == record);
    check(TilingBeginField::Cursor, exit.lists[0][2] == record + 252);
    check(TilingBeginField::Head, exit.head == std::array<std::uint32_t, 3>{ 0x80000000, exit.flags, exit.count });
    for (std::size_t i = 0; i < std::min<std::size_t>(exit.count, kTilingBeginRectangles); ++i)
    {
        const auto& from = exit.source[i];
        check(TilingBeginField::Rectangle, exit.stored[i] == std::array<std::uint32_t, 4>{ from[0] - exit.originX, from[1] - exit.originY, from[2] - exit.originX, from[3] - exit.originY });
    }
    check(TilingBeginField::Abi, exit.r1 == entry.r1 && exit.r30 == entry.r30 && exit.r31 == entry.r31 && std::uint32_t(exit.lr) == std::uint32_t(entry.lr));
    return mismatch;
}

const char* TilingDependencyName(TilingDependency field) noexcept
{
    static constexpr const char* names[kTilingDependencies] = { "sink_dispatch",
                                                                "sink_set",
                                                                "sink_set_nonnull",
                                                                "sink_init_checks",
                                                                "sink_init_nonnull",
                                                                "pool_reselect",
                                                                "pool_reselect_pending",
                                                                "pool_reselect_active",
                                                                "guard_calls",
                                                                "guard_waited",
                                                                "guard_waited_pending",
                                                                "guard_waited_active",
                                                                "guard_unsatisfied",
                                                                "ring_init",
                                                                "ring_init_unequal",
                                                                "worker_stop",
                                                                "worker_stop_threads",
                                                                "worker_stopped",
                                                                "suspend",
                                                                "suspend_to_worker",
                                                                "suspend_pending",
                                                                "unreadable" };
    return names[static_cast<std::size_t>(field)];
}

const char* TilingBeginFieldName(TilingBeginField field) noexcept
{
    static constexpr const char* names[kTilingBeginFields] = { "flag", "tiling", "previous", "saved", "descriptor", "head", "rectangle", "cursor", "result", "abi" };
    return names[static_cast<std::size_t>(field)];
}

std::uint32_t CompareTilingEnd(const TilingEndEntry& entry, const TilingEndExit& exit) noexcept
{
    std::uint32_t mismatch = 0;
    const auto    check    = [&](TilingEndField field, bool same)
    {
        if (!same)
            mismatch |= std::uint32_t(1) << static_cast<unsigned>(field);
    };
    const auto& callback = entry.call[static_cast<std::size_t>(TilingEndCall::Callback)];
    const auto& fence    = entry.call[static_cast<std::size_t>(TilingEndCall::Fence)];
    const auto& optional = entry.call[static_cast<std::size_t>(TilingEndCall::Optional)];
    const auto& middle   = entry.call[static_cast<std::size_t>(TilingEndCall::Middle)];
    const auto& final    = entry.call[static_cast<std::size_t>(TilingEndCall::Final)];

    check(TilingEndField::Cleared, exit.tiling == 0 && exit.tilingNext == 0);
    check(TilingEndField::Result, exit.result == (entry.restored ? 1 : 0));
    check(TilingEndField::Mode, (exit.mode & kModeAllocFailed) == 0 && (exit.mode | kModeAllocFailed) == (entry.mode | kModeAllocFailed));
    check(TilingEndField::Abi, exit.r1 == entry.r1 && exit.saved == entry.saved && std::uint32_t(exit.lr) == std::uint32_t(entry.lr));

    if (entry.restored)
    {
        for (std::size_t i = 0; i < entry.published.size(); ++i)
            check(TilingEndField::Restore, exit.published[i] == entry.published[i]);
        check(TilingEndField::Restore, exit.published[6] == entry.published[1] - 160);
        check(TilingEndField::Callback, callback.count == 0);
        check(TilingEndField::Fence, fence.count == 0);
        check(TilingEndField::Submit, optional.count == 0 && middle.count == 0 && final.count == 0);
        return mismatch;
    }

    check(TilingEndField::Coherency, exit.coherency == kEmptyCoherencyRange);
    for (std::size_t i = 0; i < entry.lists.size(); ++i)
    {
        // 0x8269B508 links and terminates only a list that has a tail.
        const auto& list = entry.lists[i];
        check(TilingEndField::List, list[3] == 0 && (list[1] == 0 || (entry.links[i] == CommandBufferPhysical(list[2]) + 0xC0000000U && entry.terminators[i] == 0xC0000000U)));
    }
    const std::uint32_t root = entry.lists[0][0] ? CommandBufferPhysical(entry.lists[0][0]) + 0xC0000000U : 0;
    check(TilingEndField::Callback, callback.count == 1 && callback.r5 == (entry.flags | 1) && callback.r6 == kWorkerKick && callback.r7 == root);
    check(TilingEndField::Fence, fence.count == 1 && callback.order < fence.order);

    std::uint32_t                order = fence.order;
    std::optional<std::uint32_t> token;
    const auto                   chained = [&](const TilingEndCallRecord& record, std::uint32_t r7, std::uint32_t list)
    {
        const bool same = record.count == 1 && record.order > order && record.r7 == r7 && record.r8 == entry.device + list && (!token || record.r4 == *token);
        order           = record.order;
        token           = record.result;
        return same;
    };
    if (optional.count)
        check(TilingEndField::Submit, chained(optional, 0, kPreviousList));
    if (exit.sink == 0 && (exit.mode & kModeCpuFence))
        check(TilingEndField::Submit, middle.count == 0);
    else
        check(TilingEndField::Submit, chained(middle, 1, kPreviousList) && middle.r5 == CommandBufferPhysical(callback.r4 + 4) && middle.r6 == (callback.result - callback.r4) / 4);
    check(TilingEndField::Submit, chained(final, 0, kTileList) && final.r5 == CommandBufferPhysical(fence.r4 + 4) && final.r6 == (fence.result - fence.r4) / 4);
    return mismatch;
}

const char* TilingEndFieldName(TilingEndField field) noexcept
{
    static constexpr const char* names[kTilingEndFields] = { "cleared", "result", "mode", "restore", "list", "callback", "fence", "submit", "coherency", "abi" };
    return names[static_cast<std::size_t>(field)];
}

const char* TilingWriteSiteName(TilingWriteSite site) noexcept
{
    static constexpr const char* names[kTilingWriteSites] = { "b120", "b4c8", "b60c", "b6fc" };
    return names[static_cast<std::size_t>(site)];
}

const char* TilingWriteClassName(TilingWriteClass kind) noexcept
{
    static constexpr const char* names[kTilingWriteClasses] = { "device", "ring", "chunk", "other" };
    return names[static_cast<std::size_t>(kind)];
}

TilingProbe::Generation TilingProbe::Sample()
{
    std::lock_guard lock(mutex_);
    return { bracketTotal_, interpreterTotal_, inFlight_ };
}

std::uint64_t TilingProbe::NoteBracketStart()
{
    std::lock_guard lock(mutex_);
    return interpreterTotal_;
}

bool TilingProbe::NoteBracketEnd(bool dropped, const TilingWindow* window, std::uint64_t started)
{
    std::lock_guard lock(mutex_);
    ++counts_.bracketEnd;
    if (dropped)
    {
        ++counts_.bracketDropped;
        return false;
    }
    if (!window)
    {
        ++counts_.bracketUnreadable;
        return false;
    }
    const bool replaced = pending_;
    if (replaced)
        ++counts_.quiesceUnobserved;
    pending_  = true;
    snapshot_ = *window;
    // Lists the worker started while EndTiling ran count: its next idle is then a real one.
    pendingInterpreter_ = started;
    pendingOverlap_     = interpreterTotal_ != started;
    ++bracketTotal_;
    ++counts_.quiesceSnapshots;
    return replaced;
}

void TilingProbe::NoteInterpreterEntry()
{
    std::lock_guard lock(mutex_);
    ++interpreterTotal_;
    ++inFlight_;
    ++counts_.workerLists;
}

void TilingProbe::NoteInterpreterExit()
{
    std::lock_guard lock(mutex_);
    if (inFlight_ == 0)
        countError(TilingErrorSite::InterpreterExit);
    else
        --inFlight_;
}

IdleVerdict TilingProbe::NoteWorkerIdle(const Generation& sampled, const TilingWorkerState& state, const TilingWindow* current, bool pendingNonzero)
{
    std::lock_guard lock(mutex_);
    ++counts_.workerIdle;
    IdleVerdict verdict;
    if (!pending_)
        return verdict;
    if (sampled.inFlight != 0 || sampled.bracket != bracketTotal_ || sampled.interpreter != interpreterTotal_)
    {
        // Another worker sharing W may consume queued work after the fields read zero, so the counters
        // alone cannot show a list was missed.
        ++counts_.quiesceStale;
        verdict.kind = IdleVerdict::Kind::Stale;
        return verdict;
    }
    if (!TilingWorkersIdle(state))
    {
        ++counts_.quiesceBusy;
        verdict.kind = IdleVerdict::Kind::Busy;
        return verdict;
    }
    if (interpreterTotal_ == pendingInterpreter_)
    {
        ++counts_.quiesceEarly;
        verdict.kind = IdleVerdict::Kind::Early;
        return verdict;
    }
    if (!current)
    {
        countError(TilingErrorSite::IdleWindow);
        return verdict;
    }
    pending_ = false;
    if (pendingOverlap_)
        ++counts_.quiesceOverlap;
    if (pendingNonzero)
        ++counts_.quiescePendingNonzero;
    verdict.diff = CompareQuiesceWindow(snapshot_, *current);
    if (verdict.diff.waitCount)
        ++counts_.quiesceWaitCount;
    if (verdict.diff.words == 0)
    {
        ++counts_.quiesceOk;
        verdict.kind = IdleVerdict::Kind::Ok;
        return verdict;
    }
    ++counts_.quiesceDelta;
    counts_.quiesceDeltaWords += verdict.diff.words;
    verdict.kind = IdleVerdict::Kind::Delta;
    if (deltaLogged_ >= kTilingLogLimit)
        verdict.diff.logged = 0;
    else
        ++deltaLogged_;
    return verdict;
}

void TilingProbe::NoteGuard(bool nonzero)
{
    std::lock_guard lock(mutex_);
    ++(nonzero ? counts_.guardNonzero : counts_.guardZero);
}

void TilingProbe::NoteSubmit(TilingSubmitSite site, std::uint32_t r7, std::uint32_t before, std::uint32_t after, TilingArm arm)
{
    std::lock_guard lock(mutex_);
    auto&           submit = counts_.submit[static_cast<std::size_t>(site)];
    ++submit.calls;
    ++(r7 == 0 ? submit.r7Zero : r7 == 1 ? submit.r7One
                                         : submit.r7Other);
    ++(arm == TilingArm::Deferred ? submit.deferred : arm == TilingArm::Direct ? submit.direct
                                                                               : submit.noArm);
    submit.beforeNonzero += before != 0 ? 1 : 0;
    submit.afterNonzero += after != 0 ? 1 : 0;
    ++(after - before == r7 ? submit.addsR7 : submit.addsOther);
}

bool TilingProbe::NoteToken(std::uint32_t word, bool handler)
{
    const auto      kind = ClassifyTilingToken(word);
    std::lock_guard lock(mutex_);
    switch (kind)
    {
        case TilingToken::Record:
        case TilingToken::T8C:
        case TilingToken::T8D:
        case TilingToken::End:
        case TilingToken::Link:
            // The interpreter reads these itself; the handler returns on 0x8C and 0x8D.
            if (handler)
                return false;
            break;
        default:
            // Control words are the handler's, wherever the interpreter first met them.
            if (!handler)
                return false;
            break;
    }
    ++counts_.token[static_cast<std::size_t>(kind)];
    if (kind != TilingToken::Other)
        return false;
    if (std::find(otherWords_.begin(), otherWords_.end(), word) != otherWords_.end() || otherWords_.size() >= kTilingDistinctCap)
        return false;
    otherWords_.push_back(word);
    return otherWords_.size() <= kTilingLogLimit;
}

bool TilingProbe::NoteInstalled(std::uint32_t function, std::uint32_t context)
{
    std::lock_guard lock(mutex_);
    return insertDistinct(installs_, (std::uint64_t(function) << 32) | context, counts_.installDistinct);
}

bool TilingProbe::NoteCallback(std::uint32_t function, std::uint32_t context)
{
    std::lock_guard lock(mutex_);
    ++counts_.callbackCalls;
    return insertDistinct(callbacks_, (std::uint64_t(function) << 32) | context, counts_.callbackDistinct);
}

bool TilingProbe::NoteWrite(TilingWriteSite site, TilingWriteClass kind, std::uint32_t address)
{
    std::lock_guard lock(mutex_);
    ++counts_.write[static_cast<std::size_t>(site)][static_cast<std::size_t>(kind)];
    if (kind != TilingWriteClass::Other)
        return false;
    std::uint64_t unused = 0;
    return insertDistinct(writes_, address, unused);
}

bool TilingProbe::NoteBegin(std::uint32_t mismatch, std::uint32_t count, bool allocationFailure)
{
    std::lock_guard lock(mutex_);
    ++counts_.beginChecked;
    counts_.beginCount0 += count == 0;
    counts_.beginOver += count > kTilingBeginRectangles;
    counts_.beginAllocationFailure += allocationFailure;
    for (std::size_t i = 0; i < kTilingBeginFields; ++i)
        counts_.beginMismatch[i] += (mismatch >> i) & 1;
    if (!mismatch || beginMismatchLogs_ >= kTilingLogLimit)
        return false;
    ++beginMismatchLogs_;
    return true;
}

void TilingProbe::NoteBeginUnreadable()
{
    std::lock_guard lock(mutex_);
    ++counts_.beginUnreadable;
}

bool TilingProbe::NoteEnd(bool stub, std::uint32_t mismatch, bool failure, bool bypass, bool optional, bool rootZero)
{
    std::lock_guard lock(mutex_);
    ++(stub ? counts_.endStub : counts_.endGuest);
    counts_.endFailure += failure;
    counts_.endBypass += bypass;
    counts_.endOptional += optional;
    counts_.endRootZero += rootZero;
    for (std::size_t i = 0; i < kTilingEndFields; ++i)
        counts_.endMismatch[stub ? 0 : 1][i] += (mismatch >> i) & 1;
    if (!mismatch || endMismatchLogs_ >= kTilingLogLimit)
        return false;
    ++endMismatchLogs_;
    return true;
}

void TilingProbe::NoteEndUnreadable()
{
    std::lock_guard lock(mutex_);
    ++counts_.endUnreadable;
}

void TilingProbe::NoteRing(std::uint32_t physical, std::uint32_t log2)
{
    std::lock_guard lock(mutex_);
    ++counts_.ringRegistered;
    ringPhysical_ = physical;
    ringBytes_    = log2 < 29 ? std::uint32_t(1) << (log2 + 3) : 0;
}

void TilingProbe::RingExtent(std::uint32_t& physical, std::uint32_t& bytes)
{
    std::lock_guard lock(mutex_);
    physical = ringPhysical_;
    bytes    = ringBytes_;
}

bool TilingProbe::NotePublisher(std::uint32_t sink, std::uint32_t callback)
{
    std::lock_guard lock(mutex_);
    ++counts_.publisher;
    counts_.sink541C += sink ? 1 : 0;
    counts_.sink5B0C += callback ? 1 : 0;
    if (!sink && !callback)
        return false;
    std::uint64_t unused = 0;
    return insertDistinct(sinks_, (std::uint64_t(sink) << 32) | callback, unused);
}

bool TilingProbe::NoteWatchdog(int kind)
{
    std::lock_guard lock(mutex_);
    switch (kind)
    {
        case 0:
            ++counts_.watchdogEnter;
            return false;
        case 1:
            ++counts_.watchdogGlobal;
            return false;
        case 2:
            ++counts_.watchdogReset;
            bumpRoot(TilingRoot::Reset);
            break;
        default:
            ++counts_.watchdogZero;
            break;
    }
    return watchdogLogged_++ < kTilingLogLimit;
}

bool TilingProbe::NoteError(TilingErrorSite site) noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        countError(site);
        return site == TilingErrorSite::ListWord && listWordLogged_++ < kTilingLogLimit;
    }
    catch (...)
    {
        return false;
    }
}

void TilingProbe::countError(TilingErrorSite site)
{
    ++counts_.errors;
    ++counts_.errorSite[static_cast<std::size_t>(site)];
}

TilingRootLog TilingProbe::bumpRoot(TilingRoot kind, bool log)
{
    const auto i = static_cast<std::size_t>(kind);
    ++counts_.root[i];
    if (!log || rootLogged_[i] >= kTilingLogLimit)
        return 0;
    ++rootLogged_[i];
    return TilingRootLog(1) << i;
}

bool TilingProbe::acceptDevice(std::uint32_t device)
{
    if (device == 0 || rootDevice_ == device)
        return true;
    if (rootDevice_ == 0)
    {
        rootDevice_ = device;
        return true;
    }
    bumpRoot(TilingRoot::DeviceChange);
    return false;
}

TilingRootEntry* TilingProbe::findRoot(std::uint32_t root)
{
    TilingRootEntry* found = nullptr;
    for (auto& entry : roots_)
        if (entry.live && entry.root == root && (!found || entry.generation < found->generation))
            found = &entry;
    return found;
}

void TilingProbe::NoteRootEmit(std::uint32_t device, std::uint32_t root)
{
    std::lock_guard lock(mutex_);
    if (!acceptDevice(device))
        return;
    bumpRoot(TilingRoot::Emitted);
    if (root == 0)
        bumpRoot(TilingRoot::EmittedNull);
}

TilingRootLog TilingProbe::NoteRootAdd(std::uint32_t device, std::uint32_t amount, std::uint32_t nAfter, std::optional<std::uint32_t> root)
{
    std::lock_guard lock(mutex_);
    if (!acceptDevice(device))
        return 0;
    if (amount == 0)
    {
        bumpRoot(TilingRoot::AddZero);
        return 0;
    }
    TilingRootLog mask = bumpRoot(TilingRoot::Added);
    if (!rootStarted_)
    {
        rootStarted_ = true;
        rootNFirst_  = nAfter - amount;
    }
    rootLive_ += amount;
    rootLiveMax_ = std::max(rootLiveMax_, rootLive_);
    if (!root)
        mask |= bumpRoot(TilingRoot::AddUnbound, true);
    else
    {
        if (findRoot(*root))
            mask |= bumpRoot(TilingRoot::ReuseLive, true);
        const auto slot = std::find_if(roots_.begin(), roots_.end(), [](const TilingRootEntry& entry)
                                       {
                                           return !entry.live;
                                       });
        if (slot == roots_.end())
            bumpRoot(TilingRoot::Overflow);
        else
            *slot = { *root, amount, 0, 0, ++rootGeneration_, true };
    }
    rootNLast_ = nAfter;
    return mask;
}

TilingRootLog TilingProbe::NoteRootDelivered(std::uint32_t device, std::uint32_t root)
{
    std::lock_guard lock(mutex_);
    if (!acceptDevice(device))
        return 0;
    if (root == 0)
        bumpRoot(TilingRoot::DeliveredNull);
    if (auto* entry = findRoot(root))
    {
        ++entry->delivered;
        bumpRoot(TilingRoot::Delivered);
        return 0;
    }
    return bumpRoot(TilingRoot::DeliveredUnknown, true);
}

TilingRootLog TilingProbe::NoteRootSelected(std::uint32_t device, std::uint32_t root, std::uint32_t cursor, std::uint32_t w3c)
{
    std::lock_guard lock(mutex_);
    if (!acceptDevice(device))
        return 0;
    bumpRoot(w3c > 1 ? TilingRoot::SelectedResume : cursor == root + 4 ? TilingRoot::SelectedFresh
                                                                       : TilingRoot::SelectedPending);
    if (auto* entry = findRoot(root))
    {
        ++entry->selected;
        return 0;
    }
    return bumpRoot(TilingRoot::SelectedUnknown, true);
}

TilingRootLog TilingProbe::NoteRootExit(std::uint32_t device, std::uint32_t w3c, std::uint32_t w48, std::uint32_t w4c, bool begun, std::uint32_t stored)
{
    std::lock_guard lock(mutex_);
    if (!acceptDevice(device))
        return 0;
    const auto kind = w3c != 0 ? TilingRoot::ExitParticipant : w48 != 0 ? TilingRoot::ExitFinalPending
                                                                        : TilingRoot::ExitFinal;
    auto       mask = bumpRoot(kind);
    if ((kind == TilingRoot::ExitFinal) != begun)
        mask |= bumpRoot(TilingRoot::ExitStoreMismatch, true);
    if (!begun)
        return mask;
    if (!rootStarted_)
    {
        rootStarted_ = true;
        rootNFirst_  = stored;
    }
    if (rootLive_ == 0)
        mask |= bumpRoot(TilingRoot::Underflow, true);
    else
        --rootLive_;
    if (auto* entry = findRoot(w4c))
    {
        if (entry->delivered == 0)
            mask |= bumpRoot(TilingRoot::RetiredUndelivered, true);
        *entry = {};
        bumpRoot(TilingRoot::Retired);
    }
    else
        mask |= bumpRoot(TilingRoot::RetiredUnknown, true);
    rootNLast_ = stored;
    return mask;
}

std::vector<TilingRootEntry> TilingProbe::LiveRoots()
{
    std::lock_guard              lock(mutex_);
    std::vector<TilingRootEntry> live;
    for (const auto& entry : roots_)
        if (entry.live)
            live.push_back(entry);
    return live;
}

TilingRootGauges TilingProbe::RootGauges()
{
    std::lock_guard lock(mutex_);
    return { rootLive_, rootLiveMax_, rootNFirst_, rootNLast_ };
}

std::uint64_t TilingProbe::NoteDependency(TilingDependency field)
{
    std::lock_guard lock(mutex_);
    return ++counts_.dependency[static_cast<std::size_t>(field)];
}

TilingProbeCounts TilingProbe::Take()
{
    std::lock_guard   lock(mutex_);
    TilingProbeCounts taken = counts_;
    counts_                 = TilingProbeCounts{};
    return taken;
}

std::atomic<std::int8_t> tilingProbeState{ -1 };

bool RefreshTilingProbeRequested() noexcept
{
    const bool requested = REXCVAR_GET(native_tiling_quiesce_check);
    tilingProbeState.store(requested ? 1 : 0, std::memory_order_relaxed);
    return requested;
}

TilingProbe& PublishedTilingProbe() noexcept
{
    static TilingProbe probe;
    return probe;
}

namespace
{

thread_local TilingBeginEntry* activeBeginEntry = nullptr;
thread_local TilingEndEntry*   activeEndEntry   = nullptr;

template <std::size_t N>
bool readWords(std::uint32_t address, std::array<std::uint32_t, N>& words)
{
    for (std::size_t i = 0; i < N; ++i)
    {
        const auto word = readWord(address + static_cast<std::uint32_t>(4 * i));
        if (!word)
            return false;
        words[i] = *word;
    }
    return true;
}

bool readOne(std::uint32_t address, std::uint32_t& value)
{
    const auto word = readWord(address);
    if (word)
        value = *word;
    return word.has_value();
}

bool readBeginExit(std::uint32_t device, TilingBeginExit& exit)
{
    bool read = readOne(device + 0x33B4, exit.flag) && readOne(device + 0x33B0, exit.tiling) && readOne(device + 0x3384, exit.flags) && readOne(device + 0x31CC, exit.count) &&
                readOne(device + 0x32C0, exit.originX) && readOne(device + 0x32C4, exit.originY) && readWords(device + 0x344C, exit.previous) && readWords(device + 0x3460, exit.saved);
    for (std::size_t i = 0; read && i < exit.lists.size(); ++i)
        read = readWords(device + ring_layout::kEndTilingLists[i], exit.lists[i]);
    const auto record = static_cast<std::uint32_t>(exit.result);
    read              = read && readWords(record, exit.head);
    for (std::size_t i = 0; read && i < std::min<std::size_t>(exit.count, kTilingBeginRectangles); ++i)
    {
        const auto offset = static_cast<std::uint32_t>(16 * i);
        read              = readWords(device + 0x31D0 + offset, exit.source[i]) && readWords(record + 12 + offset, exit.stored[i]);
    }
    return read;
}

bool readModeHigh(std::uint32_t device, std::uint8_t& mode)
{
    std::uint32_t word = 0;
    if (!readOne(device + (kModeHigh & ~std::uint32_t(3)), word))
        return false;
    mode = static_cast<std::uint8_t>(word >> 16);
    return true;
}

bool readEndExit(std::uint32_t device, TilingEndExit& exit)
{
    std::array<std::uint32_t, 2> coherency{};
    bool                         read = readOne(device + kTiling, exit.tiling) && readOne(device + kTilingNext, exit.tilingNext) && readOne(device + kCpuFenceSink, exit.sink) && readModeHigh(device, exit.mode) &&
                                        readWords(device + kCoherencyRange, coherency) && readOne(device + 0x30, exit.published[0]) && readOne(device + 0x34, exit.published[1]) &&
                                        readOne(device + 0x3A50, exit.published[2]) && readOne(device + 0x3A4C, exit.published[3]) && readOne(device + 0x3A44, exit.published[4]) &&
                                        readOne(device + 0x3A48, exit.published[5]) && readOne(device + 0x38, exit.published[6]);
    exit.coherency                    = (std::uint64_t(coherency[0]) << 32) | coherency[1];
    return read;
}

bool readEndLists(TilingEndEntry& entry)
{
    bool read = true;
    for (std::size_t i = 0; read && i < entry.lists.size(); ++i)
    {
        read = readWords(entry.device + kEndTilingLists[i], entry.lists[i]);
        if (read && entry.lists[i][1])
            read = readOne(entry.lists[i][1], entry.links[i]) && readOne(entry.lists[i][2], entry.terminators[i]);
    }
    return read;
}

std::optional<TilingEndCall> classifyTilingEndCall(std::uint32_t lr) noexcept
{
    switch (lr)
    {
        case kEndTilingCallbackReturn:
            return TilingEndCall::Callback;
        case kEndTilingFenceReturn:
            return TilingEndCall::Fence;
        case kEndTilingOptionalReturn:
            return TilingEndCall::Optional;
        case kEndTilingMiddleReturn:
            return TilingEndCall::Middle;
        case kEndTilingFinalReturn:
            return TilingEndCall::Final;
        default:
            return std::nullopt;
    }
}

std::array<std::uint64_t, 8> savedRegisters(const PPCContext& context) noexcept
{
    return { context.r24.u64, context.r25.u64, context.r26.u64, context.r27.u64, context.r28.u64, context.r29.u64, context.r30.u64, context.r31.u64 };
}

} // namespace

void TilingEndScope::Begin() noexcept
{
    try
    {
        entry_.device     = context_.r3.u32;
        entry_.flags      = context_.r5.u32;
        entry_.r1         = context_.r1.u64;
        entry_.lr         = context_.lr;
        entry_.saved      = savedRegisters(context_);
        entry_.inputsRead = readModeHigh(entry_.device, entry_.mode) && readWords(entry_.device + 0x3460, entry_.published);
        activeEndEntry    = &entry_;
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingEndScope::End() noexcept
{
    try
    {
        activeEndEntry = nullptr;
        TilingEndExit exit;
        exit.result             = context_.r3.u64;
        exit.r1                 = context_.r1.u64;
        exit.lr                 = context_.lr;
        exit.saved              = savedRegisters(context_);
        auto&      probe        = PublishedTilingProbe();
        const bool listsMissing = entry_.call[static_cast<std::size_t>(TilingEndCall::Callback)].count != 0 && !entry_.listsRead;
        if (!entry_.inputsRead || listsMissing || !readEndExit(entry_.device, exit))
        {
            probe.NoteEndUnreadable();
            return;
        }
        const auto mismatch = CompareTilingEnd(entry_, exit);
        const bool success  = !entry_.restored;
        const bool bypass   = success && exit.sink == 0 && (exit.mode & kModeCpuFence);
        const bool optional = entry_.call[static_cast<std::size_t>(TilingEndCall::Optional)].count != 0;
        if (probe.NoteEnd(stub_, mismatch, entry_.restored, bypass, optional, success && entry_.lists[0][0] == 0))
            REXLOG_INFO("Native tiling probe: EndTiling on {:08X} ({}) mismatch {:03X}, result {:016X} mode {:02X}->{:02X} calls {} root {:08X}",
                        entry_.device,
                        stub_ ? "stub" : "guest",
                        mismatch,
                        exit.result,
                        entry_.mode,
                        exit.mode,
                        entry_.calls,
                        entry_.lists[0][0]);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingEndCallScope::Begin() noexcept
{
    if (!activeEndEntry)
        return;
    const auto call = classifyTilingEndCall(static_cast<std::uint32_t>(context_.lr));
    if (!call)
        return;
    record_ = &activeEndEntry->call[static_cast<std::size_t>(*call)];
    record_->count += 1;
    record_->order = ++activeEndEntry->calls;
    record_->r4    = context_.r4.u32;
    record_->r5    = context_.r5.u32;
    record_->r6    = context_.r6.u32;
    record_->r7    = context_.r7.u32;
    record_->r8    = context_.r8.u32;
    if (*call != TilingEndCall::Callback)
        return;
    try
    {
        activeEndEntry->listsRead = readEndLists(*activeEndEntry);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingEndCallScope::End() noexcept
{
    record_->result = context_.r3.u32;
}

void ObserveTilingEndRestore(std::uint64_t lr) noexcept
{
    if (TilingProbeRequested() && activeEndEntry && static_cast<std::uint32_t>(lr) == kEndTilingRestoreReturn)
        activeEndEntry->restored = true;
}

bool TilingEndGuestTurn() noexcept
{
    if (!TilingProbeRequested() || !REXCVAR_GET(native_tiling_end_guest_turns))
        return false;
    static std::atomic<std::uint32_t> turn{ 0 };
    return (turn.fetch_add(1, std::memory_order_relaxed) & 1) != 0;
}

void TilingBeginScope::Begin() noexcept
{
    entry_.device    = context_.r3.u32;
    entry_.r1        = context_.r1.u64;
    entry_.r30       = context_.r30.u64;
    entry_.r31       = context_.r31.u64;
    entry_.lr        = context_.lr;
    activeBeginEntry = &entry_;
}

void TilingBeginScope::End() noexcept
{
    try
    {
        activeBeginEntry = nullptr;
        TilingBeginExit exit;
        exit.result = context_.r3.u64;
        exit.r1     = context_.r1.u64;
        exit.r30    = context_.r30.u64;
        exit.r31    = context_.r31.u64;
        exit.lr     = context_.lr;
        auto& probe = PublishedTilingProbe();
        if (!entry_.inputsRead || !readBeginExit(entry_.device, exit))
        {
            probe.NoteBeginUnreadable();
            return;
        }
        const auto mismatch          = CompareTilingBegin(entry_, exit);
        const bool allocationFailure = std::any_of(exit.lists.begin(), exit.lists.end(), [](const auto& list)
                                                   {
                                                       return list[0] == 0;
                                                   });
        if (probe.NoteBegin(mismatch, exit.count, allocationFailure))
            REXLOG_INFO("Native tiling probe: BeginTiling on {:08X} mismatch {:03X}, result {:016X} count {} list {:08X} {:08X} {:08X} {:08X}",
                        entry_.device,
                        mismatch,
                        exit.result,
                        exit.count,
                        exit.lists[0][0],
                        exit.lists[0][1],
                        exit.lists[0][2],
                        exit.lists[0][3]);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingBeginSave(std::uint32_t device) noexcept
{
    if (!TilingProbeRequested() || !activeBeginEntry)
        return;
    try
    {
        // In the order 0x8269B0E0 stores them to G+0x3460.
        auto& entry      = *activeBeginEntry;
        entry.inputsRead = readOne(device + 0x33BC, entry.flagSource) && readOne(device + 0x33B8, entry.tilingSource) && readWords(device + 0x3438, entry.list) &&
                           readOne(device + 0x30, entry.published[0]) && readOne(device + 0x34, entry.published[1]) && readOne(device + 0x3A50, entry.published[2]) &&
                           readOne(device + 0x3A4C, entry.published[3]) && readOne(device + 0x3A44, entry.published[4]) && readOne(device + 0x3A48, entry.published[5]);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

namespace
{

constexpr std::uint32_t kWorkerActiveWord = 0x2AFC, kWaitersA = 0x2AE8, kWaitersB = 0x2AEC;
constexpr std::uint32_t kPoolGeneration = 0x3A48, kOwnerThread = 0x2A88, kWorkerOrdinal = 0x2C38;
constexpr std::uint32_t kWorkerQueues = 0x2C3C, kWorkerQueueBytes = 80, kQueueHandle = 0x30, kQueueThread = 0x34;

void noteNonzero(TilingProbe& probe, std::uint32_t address, TilingDependency nonzero)
{
    std::uint32_t value = 0;
    if (!readOne(address, value))
        probe.NoteDependency(TilingDependency::Unreadable);
    else if (value)
        probe.NoteDependency(nonzero);
}

std::optional<bool> guardSatisfied(std::uint32_t device, std::uint32_t address, std::uint32_t generation)
{
    std::uint32_t block = 0, endpoint = 0;
    if (!readOne(device + kProgressBlock, block) || !readOne(block + 4, endpoint))
        return std::nullopt;
    return TilingGuardSatisfied(endpoint, generation, address);
}

} // namespace

void TilingDependencyScope::Begin(const PPCContext& context) noexcept
{
    try
    {
        auto& probe = PublishedTilingProbe();
        device_     = context.r3.u32;
        switch (site_)
        {
            case TilingDependencySite::SinkDispatch:
                probe.NoteDependency(TilingDependency::SinkDispatch);
                if (context.r3.u32 != 34)
                    break;
                probe.NoteDependency(TilingDependency::SinkSet);
                if (context.r4.u32 && probe.NoteDependency(TilingDependency::SinkSetNonnull) <= kTilingLogLimit)
                    REXLOG_INFO("Native tiling probe: 0x826A9810 selector 34 stores {:08X} from {:08X}", context.r4.u32, static_cast<std::uint32_t>(context.lr));
                break;
            case TilingDependencySite::PoolTake:
                pending_ = readOne(device_ + kPoolGeneration, generation_) && readOne(device_ + kWorkerPending, workerPending_) && readOne(device_ + kWorkerActiveWord, workerActive_);
                if (!pending_)
                    probe.NoteDependency(TilingDependency::Unreadable);
                break;
            case TilingDependencySite::Guard:
            {
                address_    = context.r4.u32;
                generation_ = context.r5.u32;
                probe.NoteDependency(TilingDependency::GuardCalls);
                const auto satisfied = guardSatisfied(device_, address_, generation_);
                if (!satisfied)
                    probe.NoteDependency(TilingDependency::Unreadable);
                pending_ = satisfied == false;
                if (!pending_)
                    break;
                probe.NoteDependency(TilingDependency::GuardWaited);
                noteNonzero(probe, device_ + kWorkerPending, TilingDependency::GuardWaitedPending);
                noteNonzero(probe, device_ + kWorkerActiveWord, TilingDependency::GuardWaitedActive);
                break;
            }
            case TilingDependencySite::RingInit:
            {
                probe.NoteDependency(TilingDependency::RingInit);
                std::uint32_t a = 0, b = 0;
                if (!readOne(device_ + kWaitersA, a) || !readOne(device_ + kWaitersB, b))
                    probe.NoteDependency(TilingDependency::Unreadable);
                else if (a != b)
                    probe.NoteDependency(TilingDependency::RingInitUnequal);
                break;
            }
            case TilingDependencySite::WorkerStop:
                probe.NoteDependency(TilingDependency::WorkerStop);
                for (std::uint32_t i = 0; i < 6; ++i)
                    noteNonzero(probe, device_ + kWorkerQueues + kWorkerQueueBytes * i + kQueueHandle, TilingDependency::WorkerStopThreads);
                break;
            case TilingDependencySite::SinkInit:
            case TilingDependencySite::Suspend:
                break;
        }
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingDependencyScope::End() noexcept
{
    try
    {
        auto& probe = PublishedTilingProbe();
        switch (site_)
        {
            case TilingDependencySite::SinkInit:
            {
                std::uint32_t sink = 0, callback = 0;
                probe.NoteDependency(TilingDependency::SinkInitChecks);
                if (!readOne(device_ + 0x541C, sink) || !readOne(device_ + 0x5B0C, callback))
                    probe.NoteDependency(TilingDependency::Unreadable);
                else if (sink || callback)
                    probe.NoteDependency(TilingDependency::SinkInitNonnull);
                break;
            }
            case TilingDependencySite::PoolTake:
            {
                std::uint32_t after = 0;
                if (!pending_)
                    break;
                if (!readOne(device_ + kPoolGeneration, after))
                    probe.NoteDependency(TilingDependency::Unreadable);
                else if (after != generation_)
                {
                    probe.NoteDependency(TilingDependency::PoolReselect);
                    if (workerPending_)
                        probe.NoteDependency(TilingDependency::PoolReselectPending);
                    if (workerActive_)
                        probe.NoteDependency(TilingDependency::PoolReselectActive);
                }
                break;
            }
            case TilingDependencySite::Guard:
            {
                if (!pending_)
                    break;
                const auto satisfied = guardSatisfied(device_, address_, generation_);
                if (!satisfied)
                    probe.NoteDependency(TilingDependency::Unreadable);
                else if (!*satisfied)
                    probe.NoteDependency(TilingDependency::GuardUnsatisfied);
                break;
            }
            case TilingDependencySite::WorkerStop:
                probe.NoteDependency(TilingDependency::WorkerStopped);
                break;
            case TilingDependencySite::Suspend:
            {
                probe.NoteDependency(TilingDependency::Suspend);
                noteNonzero(probe, device_ + kWorkerPending, TilingDependency::SuspendPending);
                std::uint32_t owner = 0, ordinal = 0, thread = 0;
                if (!readOne(device_ + kOwnerThread, owner) || !readOne(device_ + kWorkerOrdinal, ordinal) ||
                    !readOne(device_ + kWorkerQueues + kWorkerQueueBytes * ordinal + kQueueThread, thread))
                    probe.NoteDependency(TilingDependency::Unreadable);
                else if (owner == thread)
                    probe.NoteDependency(TilingDependency::SuspendToWorker);
                break;
            }
            case TilingDependencySite::SinkDispatch:
            case TilingDependencySite::RingInit:
                break;
        }
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingBracketScope::Begin() noexcept
{
    try
    {
        started_ = PublishedTilingProbe().NoteBracketStart();
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingBracketScope::End() noexcept
{
    try
    {
        auto&      probe   = PublishedTilingProbe();
        const auto window  = readWindow(device_);
        const bool dropped = static_cast<std::uint32_t>(result_) != 0;
        if (probe.NoteBracketEnd(dropped, window ? &*window : nullptr, started_))
            REXLOG_INFO("Native tiling probe: a bracket ended before the worker was idle for the previous one (device {:08X})", device_);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingSubmitScope::Begin() noexcept
{
    submitArm = TilingArm::None;
    try
    {
        if (device_ <= UINT32_MAX - kWorkerPending - 4)
        {
            const auto word = readWord(device_ + kWorkerPending);
            readable_       = word.has_value();
            before_         = word.value_or(0);
        }
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void TilingSubmitScope::End() noexcept
{
    try
    {
        const auto arm   = submitArm;
        submitArm        = TilingArm::None;
        const auto after = device_ <= UINT32_MAX - kWorkerPending - 4 ? readWord(device_ + kWorkerPending) : std::nullopt;
        if (!readable_ || !after)
        {
            PublishedTilingProbe().NoteError(TilingErrorSite::SubmitUnreadable);
            return;
        }
        PublishedTilingProbe().NoteSubmit(ClassifyTilingSubmitSite(lr_), r7_, before_, *after, arm);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void NoteTilingSubmitArm(TilingArm arm) noexcept
{
    if (TilingProbeRequested())
        submitArm = arm;
}

void ObserveTilingGuard(std::uint32_t guard) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        PublishedTilingProbe().NoteGuard(guard != 0);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingInterpreter() noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        PublishedTilingProbe().NoteInterpreterEntry();
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingInterpreterExit() noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        PublishedTilingProbe().NoteInterpreterExit();
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

namespace
{

class CensusMemory final : public IRingStubMemory
{
public:
    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        return readWord(address);
    }

    std::optional<std::uint8_t> Read8(std::uint32_t address) override
    {
        std::array<std::uint8_t, 1> byte{};
        if (!readGuest(address, byte))
            return std::nullopt;
        return byte[0];
    }

    bool Write32(std::uint32_t, std::uint32_t) override
    {
        return false;
    }

    bool Write8(std::uint32_t, std::uint8_t) override
    {
        return false;
    }

    std::optional<std::uint64_t> Exchange64(std::uint32_t, std::uint64_t) override
    {
        return std::nullopt;
    }

    std::optional<std::uint32_t> Physical(std::uint32_t) override
    {
        return std::nullopt;
    }
};

void censusListWord(std::uint32_t address) noexcept
{
    try
    {
        const auto word   = readWord(address);
        auto       target = WorkerTarget::None;
        if (word && (ClassifyListWord(*word) == ListWord::Install8C || ClassifyListWord(*word) == ListWord::Install8D))
        {
            const auto payload = readWord(address + 4);
            target             = WorkerTarget::Unreadable;
            if (payload)
                target = *payload ? WorkerTarget::Set : WorkerTarget::Zero;
        }
        CountCensusListWord(word, target);
    }
    catch (...)
    {
    }
}

} // namespace

void ObserveCensusWorkerKick(const PPCContext& context) noexcept
{
    if (!OriginalCensusRequested()) [[likely]]
        return;
    try
    {
        CensusMemory memory;
        CountCensusWorkerDepth(WorkerQueueDepth(memory, context.r13.u32));
    }
    catch (...)
    {
    }
}

void ObserveTilingListWord(std::uint32_t address) noexcept
{
    if (OriginalCensusRequested()) [[unlikely]]
        censusListWord(address);
    if (!TilingProbeRequested())
        return;
    try
    {
        auto&      probe = PublishedTilingProbe();
        const auto word  = readWord(address);
        if (!word)
        {
            if (probe.NoteError(TilingErrorSite::ListWord))
                REXLOG_INFO("Native tiling probe: list word unreadable at {:08X}; allocation {}", address, describeAllocation(address));
            return;
        }
        if (probe.NoteToken(*word, false))
            REXLOG_INFO("Native tiling probe: list word {:08X} at {:08X}", *word, address);
        if (ClassifyTilingToken(*word) == TilingToken::T8C)
        {
            const auto function = readWord(address + 4);
            const auto context  = readWord(address + 8);
            if (!function || !context)
            {
                probe.NoteError(TilingErrorSite::Install8C);
                return;
            }
            if (probe.NoteInstalled(*function, *context))
                REXLOG_INFO("Native tiling probe: token 0x8C installs function={:08X} context={:08X}", *function, *context);
        }
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingHandlerToken(std::uint32_t word) noexcept
{
    if (OriginalCensusRequested()) [[unlikely]]
        CountCensusHandlerToken(word);
    if (!TilingProbeRequested())
        return;
    try
    {
        if (PublishedTilingProbe().NoteToken(word, true))
            REXLOG_INFO("Native tiling probe: handler token {:08X}", word);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingHandlerLink(std::uint32_t word) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        // The handler follows a link word itself; the interpreter never sees it.
        PublishedTilingProbe().NoteToken(word, false);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingCallback(std::uint32_t function, std::uint32_t worker) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        auto&      probe   = PublishedTilingProbe();
        const auto context = worker <= UINT32_MAX - 0x14 - 4 ? readWord(worker + 0x14) : std::nullopt;
        if (!context)
        {
            probe.NoteError(TilingErrorSite::Callback);
            return;
        }
        if (probe.NoteCallback(function, *context))
            REXLOG_INFO("Native tiling probe: callback call W+0x10={:08X} W+0x14={:08X}", function, *context);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingWrite(TilingWriteSite site, std::uint32_t destination) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        auto&         probe        = PublishedTilingProbe();
        std::uint32_t ringPhysical = 0, ringBytes = 0;
        probe.RingExtent(ringPhysical, ringBytes);
        const auto device = currentDevice();
        const auto kind   = ClassifyTilingWrite(destination, device, GuestPhysicalAddress(destination), ringPhysical, ringBytes);
        if (probe.NoteWrite(site, kind, destination))
            REXLOG_INFO("Native tiling probe: list-selected store {} to {:08X} outside the device {:08X} and the ring ({:08X}+{:X}); allocation {}",
                        TilingWriteSiteName(site),
                        destination,
                        device,
                        ringPhysical,
                        ringBytes,
                        describeAllocation(destination));
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingWorkerIdle(std::uint32_t worker) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        auto& probe = PublishedTilingProbe();
        if (worker < kTilingWorker + 0x10000)
        {
            probe.NoteError(TilingErrorSite::IdleWorkerAddress);
            return;
        }
        const std::uint32_t device  = worker - kTilingWorker;
        const auto          sampled = probe.Sample();
        TilingWorkerState   state;
        bool                readable = true;
        const auto          word     = [&](std::uint32_t offset)
        {
            const auto value = readWord(device + offset);
            readable         = readable && value.has_value();
            return value.value_or(0);
        };
        state.lock    = word(kTilingWorker);
        state.lists   = word(kTilingWorker + kWorkerListsOffset);
        state.pending = word(kTilingWorker + kWorkerPendingListOffset);
        for (std::size_t i = 0; i < kTilingQueueCount; ++i)
        {
            const std::uint32_t queue = kTilingQueueBase + kTilingQueueStride * static_cast<std::uint32_t>(i);
            state.pushed[i]           = word(queue + kQueuePushedOffset);
            state.consumed[i]         = word(queue + kQueueConsumedOffset);
        }
        const bool pendingNonzero = word(kWorkerPending) != 0;
        const auto current        = readWindow(device);
        if (!readable)
        {
            probe.NoteError(TilingErrorSite::IdleUnreadable);
            return;
        }
        const auto verdict = probe.NoteWorkerIdle(sampled, state, current ? &*current : nullptr, pendingNonzero);
        if (verdict.kind == IdleVerdict::Kind::Delta && verdict.diff.logged)
            REXLOG_INFO("Native tiling probe: quiesce delta device={:08X} words={} pending_nonzero={}:{}", device, verdict.diff.words, pendingNonzero ? 1 : 0, formatDiff(verdict.diff));
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingPublisher(std::uint32_t device) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        auto&      probe    = PublishedTilingProbe();
        const auto sink     = device <= UINT32_MAX - kDeviceEnd ? readWord(device + kCpuFenceSink) : std::nullopt;
        const auto callback = device <= UINT32_MAX - kDeviceEnd ? readWord(device + kRingCallback) : std::nullopt;
        if (!sink || !callback)
        {
            probe.NoteError(TilingErrorSite::Publisher);
            return;
        }
        if (probe.NotePublisher(*sink, *callback))
        {
            const auto vtable = *sink ? readWord(*sink) : std::nullopt;
            REXLOG_INFO("Native tiling probe: publisher sinks G+0x541C={:08X} (vptr {:08X}) G+0x5B0C={:08X}", *sink, vtable.value_or(0), *callback);
        }
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingWatchdog(int kind, std::uint32_t device) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        auto& probe = PublishedTilingProbe();
        if (!probe.NoteWatchdog(kind))
            return;
        const auto pending = device <= UINT32_MAX - kDeviceEnd ? readWord(device + kWorkerPending) : std::nullopt;
        const auto input   = device <= UINT32_MAX - kDeviceEnd ? readWord(device + 0x3478) : std::nullopt;
        REXLOG_INFO("Native tiling probe: watchdog {} G+0x2B00={:08X} G+0x3478={:08X}", kind == 2 ? "reset" : "reread zero", pending.value_or(0), input.value_or(0));
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingRing(std::uint32_t physical, std::uint32_t log2) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        PublishedTilingProbe().NoteRing(physical, log2);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingRootEmit(std::uint32_t device, std::uint32_t function, std::uint32_t root) noexcept
{
    if (function != kWorkerKick || !TilingProbeRequested())
        return;
    try
    {
        boundRoot = root;
        PublishedTilingProbe().NoteRootEmit(device, root);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

// Counted adds arrive through the completion probe's store funnels: census needs native_completion_probe.
void ObserveTilingRootAdd(std::uint32_t device, std::uint32_t amount, std::uint32_t nAfter) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        const auto root = amount != 0 ? std::exchange(boundRoot, std::nullopt) : std::nullopt;
        logRootAnomalies(PublishedTilingProbe().NoteRootAdd(device, amount, nAfter, root), device, root.value_or(0), 0);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingRootDelivered(std::uint32_t queue, std::uint32_t root) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        const auto device = currentDevice();
        logRootAnomalies(PublishedTilingProbe().NoteRootDelivered(device, root), device, root, queue);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingRootSelected(std::uint32_t worker, std::uint32_t queue, std::uint32_t root, std::uint32_t cursor) noexcept
{
    if (!TilingProbeRequested())
        return;
    try
    {
        const auto w3c = worker >= kTilingWorker + 0x10000 ? readWord(worker + kWorkerListsOffset) : std::nullopt;
        if (!w3c)
        {
            noteError(TilingErrorSite::RootUnreadable);
            return;
        }
        const auto device = worker - kTilingWorker;
        logRootAnomalies(PublishedTilingProbe().NoteRootSelected(device, root, cursor, *w3c), device, root, queue);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ObserveTilingRootExitBegin() noexcept
{
    if (TilingProbeRequested())
        exitStoreRan = true;
}

void ObserveTilingRootExit(std::uint32_t worker, std::uint32_t stored) noexcept
{
    if (!TilingProbeRequested())
        return;
    const bool begun = std::exchange(exitStoreRan, false);
    try
    {
        const auto w3c = worker >= kTilingWorker + 0x10000 ? readWord(worker + kWorkerListsOffset) : std::nullopt;
        const auto w48 = worker >= kTilingWorker + 0x10000 ? readWord(worker + kWorkerPendingListOffset) : std::nullopt;
        const auto w4c = worker >= kTilingWorker + 0x10000 ? readWord(worker + 0x4C) : std::nullopt;
        if (!w3c || !w48 || !w4c)
        {
            noteError(TilingErrorSite::RootUnreadable);
            return;
        }
        const auto device = worker - kTilingWorker;
        logRootAnomalies(PublishedTilingProbe().NoteRootExit(device, *w3c, *w48, *w4c, begun, stored), device, *w4c, 0);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

void ReportTilingProbeFinal() noexcept
{
    static std::atomic<bool> reported{ false };
    if (!TilingProbeRequested() || reported.exchange(true))
        return;
    try
    {
        auto&       probe = PublishedTilingProbe();
        std::string live;
        for (const auto& entry : probe.LiveRoots())
            live += std::format(" [root={:08X} added={} delivered={} selected={}]", entry.root, entry.added, entry.delivered, entry.selected);
        const auto gauges = probe.RootGauges();
        REXLOG_INFO("Native tiling probe final:{} tiling_root_live={} tiling_root_live_max={} tiling_root_n_first={} tiling_root_n_last={} tiling_root_n_residual={} live_roots:{}",
                    FormatTilingProbeCounts(probe.Take()),
                    gauges.live,
                    gauges.liveMax,
                    gauges.nFirst,
                    gauges.nLast,
                    gauges.nLast - gauges.nFirst - gauges.live,
                    live);
    }
    catch (...)
    {
        noteError(TilingErrorSite::Exception);
    }
}

std::string FormatTilingProbeCounts(const TilingProbeCounts& counts)
{
    std::string fields = std::format(
        " tiling_bracket_end={} tiling_bracket_dropped={} tiling_bracket_unreadable={}"
        " tiling_quiesce_snapshots={} tiling_quiesce_ok={} tiling_quiesce_delta={} tiling_quiesce_delta_words={} tiling_quiesce_wait_count={}"
        " tiling_quiesce_unobserved={} tiling_quiesce_busy={} tiling_quiesce_early={} tiling_quiesce_stale={} tiling_quiesce_overlap={} tiling_quiesce_pending_nonzero={}"
        " tiling_worker_idle={} tiling_worker_lists={} tiling_submit_guard_nonzero={} tiling_submit_guard_zero={}",
        counts.bracketEnd,
        counts.bracketDropped,
        counts.bracketUnreadable,
        counts.quiesceSnapshots,
        counts.quiesceOk,
        counts.quiesceDelta,
        counts.quiesceDeltaWords,
        counts.quiesceWaitCount,
        counts.quiesceUnobserved,
        counts.quiesceBusy,
        counts.quiesceEarly,
        counts.quiesceStale,
        counts.quiesceOverlap,
        counts.quiescePendingNonzero,
        counts.workerIdle,
        counts.workerLists,
        counts.guardNonzero,
        counts.guardZero);
    for (std::size_t i = 0; i < kTilingSubmitSites; ++i)
    {
        const auto& s    = counts.submit[i];
        const auto  name = TilingSubmitSiteName(static_cast<TilingSubmitSite>(i));
        fields += std::format(
            " tiling_submit_{0}_calls={1} tiling_submit_{0}_r7_0={2} tiling_submit_{0}_r7_1={3} tiling_submit_{0}_r7_other={4}"
            " tiling_submit_{0}_deferred={5} tiling_submit_{0}_direct={6} tiling_submit_{0}_noarm={7}"
            " tiling_submit_{0}_before_nonzero={8} tiling_submit_{0}_after_nonzero={9} tiling_submit_{0}_adds_r7={10} tiling_submit_{0}_adds_other={11}",
            name,
            s.calls,
            s.r7Zero,
            s.r7One,
            s.r7Other,
            s.deferred,
            s.direct,
            s.noArm,
            s.beforeNonzero,
            s.afterNonzero,
            s.addsR7,
            s.addsOther);
    }
    for (std::size_t i = 0; i < kTilingTokenKinds; ++i)
        fields += std::format(" tiling_token_{}={}", TilingTokenName(static_cast<TilingToken>(i)), counts.token[i]);
    fields += std::format(" tiling_callback_calls={} tiling_callback_distinct={} tiling_token_8c_installs={}", counts.callbackCalls, counts.callbackDistinct, counts.installDistinct);
    for (std::size_t site = 0; site < kTilingWriteSites; ++site)
        for (std::size_t kind = 0; kind < kTilingWriteClasses; ++kind)
            fields += std::format(" tiling_write_{}_{}={}", TilingWriteSiteName(static_cast<TilingWriteSite>(site)), TilingWriteClassName(static_cast<TilingWriteClass>(kind)), counts.write[site][kind]);
    fields += std::format(" tiling_ring_registered={} tiling_sink_publisher={} tiling_sink_541c={} tiling_sink_5b0c={}"
                          " tiling_watchdog_enter={} tiling_watchdog_global={} tiling_watchdog_reset={} tiling_watchdog_zero={} tiling_probe_error={}",
                          counts.ringRegistered,
                          counts.publisher,
                          counts.sink541C,
                          counts.sink5B0C,
                          counts.watchdogEnter,
                          counts.watchdogGlobal,
                          counts.watchdogReset,
                          counts.watchdogZero,
                          counts.errors);
    for (std::size_t i = 0; i < kTilingErrorSites; ++i)
        if (counts.errorSite[i])
            fields += std::format(" tiling_error_{}={}", TilingErrorSiteName(static_cast<TilingErrorSite>(i)), counts.errorSite[i]);
    fields += std::format(" tiling_begin_checked={} tiling_begin_count0={} tiling_begin_over={} tiling_begin_alloc_failure={} tiling_begin_unreadable={}",
                          counts.beginChecked,
                          counts.beginCount0,
                          counts.beginOver,
                          counts.beginAllocationFailure,
                          counts.beginUnreadable);
    for (std::size_t i = 0; i < kTilingBeginFields; ++i)
        fields += std::format(" tiling_begin_mismatch_{}={}", TilingBeginFieldName(static_cast<TilingBeginField>(i)), counts.beginMismatch[i]);
    fields += std::format(" tiling_end_stub={} tiling_end_guest={} tiling_end_failure={} tiling_end_bypass={} tiling_end_optional={} tiling_end_root_zero={} tiling_end_unreadable={}",
                          counts.endStub,
                          counts.endGuest,
                          counts.endFailure,
                          counts.endBypass,
                          counts.endOptional,
                          counts.endRootZero,
                          counts.endUnreadable);
    for (std::size_t arm = 0; arm < counts.endMismatch.size(); ++arm)
        for (std::size_t i = 0; i < kTilingEndFields; ++i)
            fields += std::format(" tiling_end_{}_mismatch_{}={}", arm == 0 ? "stub" : "guest", TilingEndFieldName(static_cast<TilingEndField>(i)), counts.endMismatch[arm][i]);
    for (std::size_t i = 0; i < kTilingRootKinds; ++i)
        fields += std::format(" tiling_root_{}={}", TilingRootName(static_cast<TilingRoot>(i)), counts.root[i]);
    for (std::size_t i = 0; i < kTilingDependencies; ++i)
        fields += std::format(" tiling_dep_{}={}", TilingDependencyName(static_cast<TilingDependency>(i)), counts.dependency[i]);
    return fields;
}

} // namespace rerevved::gpu::guest_d3d
