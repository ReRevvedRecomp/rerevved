#pragma once

#include "gpu/guest_d3d/guest_resource_read.h"
#include "gpu/guest_d3d/native_draw_hook.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include <rex/ppc/context.h>

namespace rerevved::gpu::guest_d3d
{

// Counts the guest events before which a reader of deferred draw records would have to wait for that
// reader, and the worker's jobs outstanding at each. A draw never waits on the census mutex.

// The event classes of the drain rule, plus Run: the first draw of a run of draws that are not
// IndexedBuffer draws, which a reader serving only those would drain before.
enum class DrainCensusClass : std::uint8_t
{
    Lock,        // lock core 0x82697CA0, any flags, any thread
    Unlock,      // unlock core 0x82697F38
    Destroy,     // destroy 0x82697AA8, which Release 0x826981D8 calls at refcount 0
    Free,        // physical free 0x8280DEC8
    PatchReplay, // a consumed draw's planned VS fetch patch stores
    PatchGuest,  // the guest fetch patcher 0x826AD150
    NoticeLb,    // a guest store fault on a watched mirrored range; a lower bound, see the docs
    Register,    // a mirror registration overlapping a held range or replacing a header
    Epoch,       // a shader epoch move
    Reset,       // device reset 0x8268CE90
    Run,
    Count,
};

inline constexpr std::size_t                                     kDrainCensusClassCount = std::size_t(DrainCensusClass::Count);
inline constexpr std::array<const char*, kDrainCensusClassCount> kDrainCensusClassNames{ "lock", "unlock", "destroy", "free", "patch_replay", "patch_guest", "notice_lb", "register", "epoch", "reset", "run" };

// A direct lowerer or sink call is its own draw; the UP wrappers' child calls belong to the wrapper's draw.
enum class DrainCensusFamily : std::uint8_t
{
    IndexedBuffer,  // 0x826A39F8
    IndexedUp,      // 0x826A3568
    NonindexedUp,   // 0x826A3000
    LowererDirect,  // 0x826A3048 not called from 0x826A35AC; its draw commits later at 0x826A2FF0
    SinkDirect,     // 0x826A2B58 not called from 0x826A3020
    AutomaticIndex, // 0x826A3608
    Count,
};

inline constexpr std::size_t                                      kDrainCensusFamilyCount = std::size_t(DrainCensusFamily::Count);
inline constexpr std::array<const char*, kDrainCensusFamilyCount> kDrainCensusFamilyNames{ "indexed_buffer", "indexed_up", "nonindexed_up", "lowerer_direct", "sink_direct", "automatic_index" };

// A locked or unlocked resource's binding: bound now with a draw issued since its bind, bound
// with none, unbound but bound at a draw issued since the last swap, or none of these.
enum class DrainCensusBinding : std::uint8_t
{
    BoundDrawn,
    BoundIdle,
    UnboundNamed,
    Unnamed,
    Count,
};

inline constexpr std::size_t                                       kDrainCensusBindingCount = std::size_t(DrainCensusBinding::Count);
inline constexpr std::array<const char*, kDrainCensusBindingCount> kDrainCensusBindingNames{ "bound_drawn", "bound_idle", "unbound_named", "unnamed" };

enum class DrainCensusRecord : std::uint8_t
{
    Resolve,
    Clear,
    Tiling,
    Swap,
    Count,
};

inline constexpr std::size_t                                      kDrainCensusRecordCount = std::size_t(DrainCensusRecord::Count);
inline constexpr std::array<const char*, kDrainCensusRecordCount> kDrainCensusRecordNames{ "resolve", "clear", "tiling", "swap" };

// Set before the guest runs and read relaxed: each hook site pays one load and one branch.
extern std::atomic<bool> drainCensusOn;

inline bool DrainCensusOn() noexcept
{
    return drainCensusOn.load(std::memory_order_relaxed);
}

void EnableDrainCensus(bool on) noexcept;

void NoteDrainCensusEventOn(DrainCensusClass cls) noexcept;

inline void NoteDrainCensusEvent(DrainCensusClass cls) noexcept
{
    if (DrainCensusOn()) [[unlikely]]
        NoteDrainCensusEventOn(cls);
}

void CountDrainCensusDraw(DrainCensusFamily family) noexcept;

inline void NoteDrainCensusDraw(DrainCensusFamily family) noexcept
{
    if (DrainCensusOn()) [[unlikely]]
        CountDrainCensusDraw(family);
}

void CountDrainCensusRecord(DrainCensusRecord record) noexcept;

inline void NoteDrainCensusRecord(DrainCensusRecord record) noexcept
{
    if (DrainCensusOn()) [[unlikely]]
        CountDrainCensusRecord(record);
}

// Entries the census counts that have no hook of their own.
template <std::uint32_t Address>
inline void ObserveDrainCensusEntry(const PPCContext& ctx) noexcept
{
    if constexpr (Address == 0x826A3048 || Address == 0x826A2B58)
    {
        if (DrainCensusOn()) [[unlikely]]
            if (static_cast<std::uint32_t>(ctx.lr) != (Address == 0x826A3048 ? kIndexedUpLowererReturn : kNonindexedSinkReturn))
                CountDrainCensusDraw(Address == 0x826A3048 ? DrainCensusFamily::LowererDirect : DrainCensusFamily::SinkDirect);
    }
    else if constexpr (Address == 0x826A3608)
        NoteDrainCensusDraw(DrainCensusFamily::AutomaticIndex);
    else if constexpr (Address == 0x8269D320)
        NoteDrainCensusRecord(DrainCensusRecord::Tiling);
    else if constexpr (Address == 0x8268CE90)
        NoteDrainCensusEvent(DrainCensusClass::Reset);
}

struct DrainCensusSample
{
    std::uint64_t jobs, posted, draws, records;
    bool          other;
};

DrainCensusSample SampleDrainCensus() noexcept;

// A release samples at entry onto a per-thread stack and files a destroy at its return when Original returned refcount 0.
void NoteDrainCensusBind(GuestResourceKind kind, std::uint32_t slot, std::uint32_t header) noexcept;
void BeginDrainCensusRelease() noexcept;
void EndDrainCensusRelease(bool destroyed) noexcept;
void NoteDrainCensusResolve() noexcept;
void NoteDrainCensusSwap() noexcept;

void CountDrainCensusPost() noexcept;
void CountDrainCensusFinish() noexcept;
void CountDrainCensusJob(std::uint64_t nanoseconds) noexcept;

void NoteDrainCensusLocked(std::uint32_t header) noexcept;
void NoteDrainCensusUnlocked(std::uint32_t header, bool closed) noexcept;
void RetireDrainCensusLocks(std::uint32_t count) noexcept;
void ClearDrainCensusLocks() noexcept;
void NoteDrainCensusRegister(const DrainCensusSample& entry, bool overlapping) noexcept;
void NoteDrainCensusNotice(bool exact) noexcept;

struct DrainCensusBucket
{
    // pending: outstanding jobs posted since the previous event. held: per event, the larger of the
    // draws and other records since the previous event, and pending; the records a reader could
    // hold. readerOnly: draws since the previous event less jobs posted since it, at least 0.
    std::uint64_t events = 0, jobsSum = 0, jobsMax = 0, pendingSum = 0, pendingMax = 0, heldSum = 0, readerOnlySum = 0, sinceEvent = 0, recordsSinceEvent = 0, sinceResolve = 0;
};

inline constexpr std::size_t kDrainCensusThreadSlots = 8;

struct DrainCensusWindow
{
    std::array<std::array<DrainCensusBucket, 2>, kDrainCensusClassCount> classes{};
    std::array<std::array<std::uint64_t, kDrainCensusBindingCount>, 2>   bindings{}; // lock, unlock
    std::array<std::uint64_t, kDrainCensusFamilyCount>                   draws{}, inLockWindow{};
    std::array<std::uint64_t, kDrainCensusRecordCount>                   records{};
    std::uint64_t                                                        releaseCalls = 0, registerDisjoint = 0, noticeOther = 0, retiredLocks = 0, runMissed = 0;
    std::array<std::uint64_t, kDrainCensusThreadSlots>                   drawsByThread{};
    std::uint64_t                                                        drawThreadOverflow = 0, drawThreadChanges = 0;
    std::uint64_t                                                        workerPosted = 0, workerJobs = 0, workerJobNanoseconds = 0;
};

DrainCensusWindow TakeDrainCensus() noexcept;

// The projected reader wait: outstanding jobs at each event x (2,000 / 1,246) x 3 us.
inline constexpr double kDrainCensusC1RecordScale           = 2000.0 / 1246.0;
inline constexpr double kDrainCensusC1MicrosecondsPerRecord = 3.0;

std::string FormatDrainCensus(const DrainCensusWindow& window, std::uint64_t swaps);

} // namespace rerevved::gpu::guest_d3d
