#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>

#include <rex/system/guest_stop.h>

#include "close_deadline.h"

namespace rerevved::gpu::guest_d3d
{

using HookStopDeferral = rex::system::GuestStopDeferral;

// Parking order for every wrapper that holds a deferral: the thread parks only after the hook body
// returned and everything it accounts is written, so the deferral that can park is declared first and
// destroyed last.

// The replay worker's scope: one deferral from entry to the list interpreter 0x826ABB90 until it
// exits, so a stop never parks the worker holding a list it began. Release from another thread does
// nothing. Inside a section (device critical section G+0x3A60 or deferred-swap bracket) no release ends it.
class FrameStopScope
{
public:
    static void Enter() noexcept
    {
        auto& slot = Slot();
        if (!slot)
            slot.emplace();
    }

    static void Release() noexcept
    {
        if (!Section())
            Slot().reset();
    }

    static void EnterSection() noexcept
    {
        Enter();
        Section() = true;
    }

    static void LeaveSection() noexcept
    {
        Section() = false;
        Slot().reset();
    }

    static bool Held() noexcept
    {
        return Slot().has_value();
    }

    static bool InSection() noexcept
    {
        return Section();
    }

private:
    static std::optional<HookStopDeferral>& Slot() noexcept
    {
        static thread_local std::optional<HookStopDeferral> slot;
        return slot;
    }

    static bool& Section() noexcept
    {
        static thread_local bool section = false;
        return section;
    }
};

// Hooks that run while their thread holds the device critical section with no later release point: their
// deferral can park the thread inside it. The count rises before the hook's deferral exists and falls only
// after release without parking, so a thread parked there leaves it nonzero.
inline std::atomic<std::int64_t> deviceSectionParkCandidates{ 0 };

class DeviceSectionHook
{
public:
    DeviceSectionHook() noexcept
    {
        deviceSectionParkCandidates.fetch_add(1, std::memory_order_acq_rel);
    }

    ~DeviceSectionHook()
    {
        deviceSectionParkCandidates.fetch_sub(1, std::memory_order_acq_rel);
    }

    DeviceSectionHook(const DeviceSectionHook&)            = delete;
    DeviceSectionHook& operator=(const DeviceSectionHook&) = delete;
};

inline std::int64_t DeviceSectionParks() noexcept
{
    return deviceSectionParkCandidates.load(std::memory_order_acquire);
}

// The producer (guest main thread) parks where its frame driver 0x82C7DF58 is entered and at the pause
// menu's confirmed quit sites. Consumers never pass those points; the replay worker is also marked, so it
// can never park through the gate.
class CloseGate
{
public:
    static void MarkConsumerThread() noexcept
    {
        Consumer() = true;
    }

    static bool ConsumerThread() noexcept
    {
        return Consumer();
    }

    static bool ProducerParked() noexcept
    {
        return Parked().load(std::memory_order_acquire);
    }

    // Parks through `park` when the close is committed, the thread is not a consumer, holds no frame scope,
    // does not own (or cannot be shown not to own) the device critical section, and `canPark` says so.
    // `park` returns true when it parked. `ownsDeviceSection` and `canPark` run only once the close is committed.
    template <typename OwnsSection, typename CanPark, typename Park>
    static bool ParkAtBoundary(OwnsSection&& ownsDeviceSection, CanPark&& canPark, Park&& park) noexcept
    {
        if (!close_deadline::Committed())
            return false;
        if (Consumer() || FrameStopScope::Held() || ownsDeviceSection())
            return false;
        if (!canPark())
            return false;
        Parked().store(true, std::memory_order_release);
        if (park())
            return true;
        Parked().store(false, std::memory_order_release);
        return false;
    }

    static void ResetForTest() noexcept
    {
        Parked().store(false, std::memory_order_release);
        Consumer() = false;
    }

private:
    static bool& Consumer() noexcept
    {
        static thread_local bool consumer = false;
        return consumer;
    }

    static std::atomic<bool>& Parked() noexcept
    {
        static std::atomic<bool> parked{ false };
        return parked;
    }
};

// The device critical section G+0x3A60 is embedded in the device object G; the SDK's section keeps
// its recursion count at +0x14 and the owning thread's guest object at +0x18, both big-endian.
inline constexpr std::uint32_t kDeviceSectionOffset    = 0x3A60;
inline constexpr std::uint32_t kSectionRecursionOffset = 0x14;
inline constexpr std::uint32_t kSectionOwnerOffset     = 0x18;

// True when the thread owns the device critical section, or when that cannot be told (unknown device
// or thread, unreadable word), so the producer waits for its next boundary instead of parking on a guess.
template <typename Read>
bool DeviceSectionOwnedOrUnknown(std::uint32_t device, std::optional<std::uint32_t> self, Read&& read) noexcept
{
    if (device == 0 || !self || device > 0xFFFFFFFFU - kDeviceSectionOffset - kSectionOwnerOffset - 4)
        return true;
    const std::uint32_t section   = device + kDeviceSectionOffset;
    std::uint32_t       recursion = 0;
    std::uint32_t       owner     = 0;
    if (!read(section + kSectionRecursionOffset, recursion) || !read(section + kSectionOwnerOffset, owner))
        return true;
    return recursion != 0 && owner == *self;
}

// The route hook of the replay worker's thread body marks its thread a consumer; no other route
// hook does. The wrapper holds no deferral, so the worker can park at its idle wait.
constexpr bool IsReplayWorkerBody(std::uint32_t address) noexcept
{
    return address == 0x826ABEA8;
}

inline void NoteThreadBody(std::uint32_t address) noexcept
{
    if (IsReplayWorkerBody(address))
        CloseGate::MarkConsumerThread();
}

} // namespace rerevved::gpu::guest_d3d
