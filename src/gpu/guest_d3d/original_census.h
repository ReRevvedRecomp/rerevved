#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "hook_stop_scope.h"

namespace rerevved::gpu::guest_d3d
{

// Across windows each completed entry has one outcome; an in-flight call can split its entry and outcome.
enum class CensusEntry : std::uint8_t
{
    IndexedBuffer,  // 0x826A39F8
    IndexedUp,      // 0x826A3568
    NonindexedUp,   // 0x826A3000
    Lowerer,        // 0x826A3048
    NonindexedSink, // 0x826A2B58
    AutomaticIndex, // 0x826A3608
    Commit,         // 0x826A2FF0
    ShaderPatch,    // 0x826AD150
    Clear,          // 0x826A2970
    Resolve,        // 0x8269E520
    SetPredication, // 0x8269CD20
    WindowWriter,   // 0x8268D3A0
    Flush,          // 0x8269C588
    Publish,        // 0x8269C400
    Submit,         // 0x8269BD98
    Publisher,      // 0x8269B900
    DirectWriter,   // 0x8269B2A0
    RingWait,       // 0x8269B1F0
    Fence,          // 0x8269BCA8
    Callback,       // 0x8269BF40
    Timestamp,      // 0x826A9BA0
    Drain,          // 0x8269C810
    PreSwap,        // 0x826A4150
    Present,        // the VdSwap call at 0x826A4884
    TilingBegin,    // 0x826AC0A8
    TilingEnd,      // 0x826AC218
    TilingRestore,  // 0x8269B118
    WorkerKick,     // 0x826AC020
    TokenHandler,   // 0x826AB740
    Count,
};
inline constexpr std::size_t kCensusEntryCount = static_cast<std::size_t>(CensusEntry::Count);

enum class CensusCause : std::uint8_t
{
    Refused,    // a preflight refused the call
    Off,        // consumption is disabled, services are unpublished or a guest turn was selected
    Lease,      // the publication lease was lost
    Inactive,   // ring stubs inactive, not ready or layout mismatched
    Exception,  // a missing stub runner or an exception before effects began
    NoConsume,  // no consume path was selected for this call
    Diverged,   // the live walk refused a token and Original resumed at its cursor
    Registers,  // entry r1, r3 or r4 holds a high half the host does not reproduce
    Device,     // the device, queue selection or ring allocation is unavailable
    Frame,      // the prologue's stack words are not writable
    Unreadable, // a list word, field, stack word or range word is not accessible
    Token,      // an unsupported token (0x82, 0x8A..0x8E) or unmodelled copy
    Bound,      // a walk, range, tile-count or output limit was exceeded
    Alias,      // a required span has no backing key or overlaps a dependency
    Stack,      // a required span overlaps the guest stack
    Allocation, // the prescan could not allocate
    Count,
};
inline constexpr std::size_t kCensusCauseCount = static_cast<std::size_t>(CensusCause::Count);

std::string_view CensusCauseName(CensusCause cause) noexcept;

constexpr CensusEntry RoutedCensusEntry(std::uint32_t address) noexcept
{
    switch (address)
    {
        case 0x826A3048:
            return CensusEntry::Lowerer;
        case 0x826A2B58:
            return CensusEntry::NonindexedSink;
        case 0x826A3608:
            return CensusEntry::AutomaticIndex;
        case 0x8269E520:
            return CensusEntry::Resolve;
        case 0x8269C588:
            return CensusEntry::Flush;
        case 0x8269B900:
            return CensusEntry::Publisher;
        case 0x8269B2A0:
            return CensusEntry::DirectWriter;
        case 0x8269B1F0:
            return CensusEntry::RingWait;
        case 0x8269BCA8:
            return CensusEntry::Fence;
        case 0x8269BF40:
            return CensusEntry::Callback;
        case 0x8269C810:
            return CensusEntry::Drain;
        case 0x826A4150:
            return CensusEntry::PreSwap;
        case 0x826AC020:
            return CensusEntry::WorkerKick;
        default:
            return CensusEntry::Count;
    }
}

inline constexpr std::size_t kCensusCallerEntryCount = 7;
inline constexpr std::size_t kCensusCallerSlots      = 16;

constexpr std::size_t CensusCallerIndex(CensusEntry entry) noexcept
{
    switch (entry)
    {
        case CensusEntry::Lowerer:
            return 0;
        case CensusEntry::NonindexedSink:
            return 1;
        case CensusEntry::Commit:
            return 2;
        case CensusEntry::ShaderPatch:
            return 3;
        case CensusEntry::DirectWriter:
            return 4;
        case CensusEntry::TilingBegin:
            return 5;
        case CensusEntry::TilingEnd:
            return 6;
        default:
            return kCensusCallerEntryCount;
    }
}

// Every word the token handler 0x826AB740 dispatches, by its loop's tests. Slots 0..14 are the high
// bytes 0x80..0x8E; Terminator is exactly 0xC0000000, Link any other word with bit 31 set, Other a
// word with bit 31 clear, which the hook never sees.
inline constexpr std::size_t kWorkerTokenFirst      = 0x80;
inline constexpr std::size_t kWorkerTokenKinds      = 15;
inline constexpr std::size_t kWorkerTokenOther      = 15;
inline constexpr std::size_t kWorkerTokenLink       = 16;
inline constexpr std::size_t kWorkerTokenTerminator = 17;
inline constexpr std::size_t kWorkerTokenSlots      = 18;

// Every list word the replay interpreter 0x826ABB90 reads. Exactly 0x8C000000 and 0x8D000000 install
// the callback and mask, a word with bit 31 clear is a block record, exactly 0xC0000000 ends the list,
// any other word with both high bits set is a link; the rest are controls.
enum class ListWord : std::uint8_t
{
    Install8C,
    Install8D,
    Block,
    Link,
    Terminator,
    Control,
    Unreadable,
    Count,
};
inline constexpr std::size_t kListWordSlots = static_cast<std::size_t>(ListWord::Count);

constexpr ListWord ClassifyListWord(std::uint32_t word) noexcept
{
    if (!(word & 0x80000000U))
        return ListWord::Block;
    if (word == 0x8C000000U)
        return ListWord::Install8C;
    if (word == 0x8D000000U)
        return ListWord::Install8D;
    if ((word & 0xC0000000U) == 0xC0000000U)
        return word == 0xC0000000U ? ListWord::Terminator : ListWord::Link;
    return ListWord::Control;
}

// Queue depth Q38 - Q3C at the worker kick 0x826AC020. The queue ring holds four words, so a larger
// difference (counters read at different times) is Inconsistent.
inline constexpr std::size_t kWorkerDepthBuckets = 5;

enum class WorkerTarget : std::uint8_t
{
    None, // not an install word
    Zero,
    Set,
    Unreadable,
};

// Not counted: the mid-body observers and completion probes, which never call Original or wait, so no
// producer can park in them.
enum class HookFamily : std::uint8_t
{
    Draw,     // draw_hooks.cpp
    Route,    // route_hooks.cpp, except thread bodies
    GuestApi, // guest_api_hooks.cpp
    Ring,     // ring_stub_hooks.cpp
    // Only the VdSwap replacement call. The Original VdSwap runs after it returns, inside the
    // pre-swap route hook 0x826A4150, so the route family covers that span.
    PresentReplace,
    WindowWriter, // 0x8268D3A0
    Aux,          // resource mirror, tiling dependency and vertex-shader readback wrappers
    // Thread entry bodies wait for work by design and can leave through ExitThread; they stay out of the
    // total so a parked or exited worker does not look like a draw call in flight.
    WorkerBody, // 0x826ABEA8
    Count,
};
inline constexpr std::size_t kHookFamilyCount = static_cast<std::size_t>(HookFamily::Count);

constexpr HookFamily RouteHookFamily(std::uint32_t address) noexcept
{
    return address == 0x826ABEA8 ? HookFamily::WorkerBody : HookFamily::Route;
}

struct HookDepths
{
    std::array<std::int64_t, kHookFamilyCount> depth{};
    std::int64_t                               total  = 0;     // every family but WorkerBody
    bool                                       stable = false; // consecutive reads of every family agreed
};

struct CensusCallerCount
{
    std::uint32_t lr    = 0;
    std::uint64_t calls = 0;
};

inline constexpr std::size_t kCensusTilingByteSlots = 8;

struct CensusTilingByteCount
{
    bool          used  = false;
    std::uint8_t  value = 0;
    std::uint64_t calls = 0;
};

struct CensusCounts
{
    std::array<std::uint64_t, kCensusEntryCount>                                           enter{};
    std::array<std::uint64_t, kCensusEntryCount>                                           consumed{};
    std::array<std::uint64_t, kCensusEntryCount>                                           fault{};
    std::array<std::array<std::uint64_t, kCensusCauseCount>, kCensusEntryCount>            original{};
    std::array<std::array<CensusCallerCount, kCensusCallerSlots>, kCensusCallerEntryCount> callers{};
    std::array<std::uint64_t, kCensusCallerEntryCount>                                     callersOther{}; // past the slots, or LR zero
    std::array<std::uint64_t, kWorkerTokenSlots>                                           workerTokens{};
    std::array<std::uint64_t, kListWordSlots>                                              listWords{};
    std::array<std::uint64_t, 3>                                                           list8cTarget{}; // zero, set, unreadable
    std::array<std::uint64_t, 3>                                                           list8dTarget{};
    std::array<std::uint64_t, kWorkerDepthBuckets>                                         workerDepth{};
    std::uint64_t                                                                          workerDepthUnreadable   = 0;
    std::uint64_t                                                                          workerDepthInconsistent = 0; // more than the ring holds
    std::array<CensusTilingByteCount, kCensusTilingByteSlots>                              tilingBytes{};
    std::uint64_t                                                                          tilingBytesOther = 0;
};

// Held for the whole call, Original included, so a stop request cannot park or end the guest thread
// inside the hook. The worker body holds none (it waits by design); the leaf setters are unhooked by default.
class HookStopHold
{
public:
    explicit HookStopHold(HookFamily family) noexcept
    {
        if (family == HookFamily::WorkerBody)
            return;
        deferral.emplace();
    }

    HookStopHold(const HookStopHold&)            = delete;
    HookStopHold& operator=(const HookStopHold&) = delete;

private:
    std::optional<HookStopDeferral> deferral;
};

#if REREVVED_DEVELOPER
struct alignas(128) HookDepthSlot
{
    std::atomic<std::int64_t> depth{ 0 };
};

inline std::array<HookDepthSlot, kHookFamilyCount> hookDepthSlots{};

inline void NoteHookEnter(HookFamily family) noexcept
{
    hookDepthSlots[static_cast<std::size_t>(family)].depth.fetch_add(1, std::memory_order_relaxed);
}

inline void NoteHookLeave(HookFamily family) noexcept
{
    hookDepthSlots[static_cast<std::size_t>(family)].depth.fetch_sub(1, std::memory_order_relaxed);
}

// A thread that leaves through ExitThread never runs the destructor, so its count stays in the depth.
class HookDepthGuard
{
public:
    explicit HookDepthGuard(HookFamily family) noexcept
    : stop(family)
    , family(family)
    {
        NoteHookEnter(family);
    }

    ~HookDepthGuard()
    {
        NoteHookLeave(family);
    }

    HookDepthGuard(const HookDepthGuard&)            = delete;
    HookDepthGuard& operator=(const HookDepthGuard&) = delete;

private:
    // First member: constructed before the depth count, destroyed after it, so a thread that
    // parks as the guard ends has already left the depth.
    HookStopHold stop;
    HookFamily   family;
};

HookDepths SettleHookDepths(const std::function<void(std::array<std::int64_t, kHookFamilyCount>&)>& read);
// After producers stop, a stable zero total excludes active non-worker hooks; WorkerBody is separate.
HookDepths  SnapshotHookDepths() noexcept;
std::string FormatHookDepths(const HookDepths& depths);

void         CountCensusEnter(CensusEntry entry) noexcept;
void         CountCensusCaller(CensusEntry entry, std::uint32_t lr) noexcept;
void         CountCensusConsumed(CensusEntry entry) noexcept;
void         CountCensusOriginal(CensusEntry entry, CensusCause cause) noexcept;
void         CountCensusFault(CensusEntry entry) noexcept;
void         CountCensusTilingByte(std::uint8_t value) noexcept;
void         ResetCensusTilingBytes() noexcept;
void         CountCensusHandlerToken(std::uint32_t word) noexcept;
void         CountCensusListWord(std::optional<std::uint32_t> word, WorkerTarget target) noexcept;
void         CountCensusWorkerDepth(std::optional<std::uint32_t> depth) noexcept;
bool         WaitForCensusQuiet(std::chrono::milliseconds quiet, std::chrono::milliseconds limit) noexcept;
CensusCounts TakeCensusCounts() noexcept;
std::string  FormatCensusCounts(const CensusCounts& counts);
bool         OriginalCensusRequested() noexcept;
#else
class HookDepthGuard
{
public:
    explicit HookDepthGuard(HookFamily family) noexcept
    : stop(family)
    {
    }

private:
    HookStopHold stop;
};

inline void CountCensusEnter(CensusEntry) noexcept
{
}

inline void CountCensusCaller(CensusEntry, std::uint32_t) noexcept
{
}

inline void CountCensusConsumed(CensusEntry) noexcept
{
}

inline void CountCensusOriginal(CensusEntry, CensusCause) noexcept
{
}

inline void CountCensusFault(CensusEntry) noexcept
{
}

inline void CountCensusTilingByte(std::uint8_t) noexcept
{
}
#endif

} // namespace rerevved::gpu::guest_d3d
