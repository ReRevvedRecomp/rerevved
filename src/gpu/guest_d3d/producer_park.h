#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

#include <rex/system/xthread.h>

#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/guest_d3d/hook_stop_scope.h"
#include "gpu/guest_d3d/ring_stubs.h"

namespace rerevved::gpu::guest_d3d
{

namespace producer_park_detail
{

inline bool ReadBigEndian(std::uint32_t address, std::uint32_t& value) noexcept
{
    try
    {
        const auto   view = ViewGuestMemory(address, 4, false);
        std::uint8_t bytes[4];
        if (!CopyGuestGuarded(bytes, view.data(), sizeof(bytes)))
            return false;
        value = std::uint32_t{ bytes[0] } << 24 | std::uint32_t{ bytes[1] } << 16 | std::uint32_t{ bytes[2] } << 8 | std::uint32_t{ bytes[3] };
        return true;
    }
    catch (...)
    {
        return false;
    }
}

} // namespace producer_park_detail

// True when the thread owns the device critical section G+0x3A60, or when that cannot be told: with
// the stubs off or the device unpublished the answer is unknown and the gate declines.
inline bool OwnsDeviceSection() noexcept
{
    std::optional<std::uint32_t> self;
    if (auto* thread = rex::system::XThread::GetCurrentThread())
        self = thread->guest_object();
    return DeviceSectionOwnedOrUnknown(ringStubsValidatedDevice.load(std::memory_order_acquire),
                                       self,
                                       [](std::uint32_t address, std::uint32_t& value)
                                       {
                                           return producer_park_detail::ReadBigEndian(address, value);
                                       });
}

// The producer's stop once the close is committed; call only with no hook of this thread active,
// so no deferral is held (CanParkForStop says so). Never returns when it parks.
inline bool ParkProducerAtBoundary() noexcept
{
    return CloseGate::ParkAtBoundary([]
                                     {
                                         return OwnsDeviceSection();
                                     },
                                     []
                                     {
                                         return rex::system::XThread::CanParkForStop();
                                     },
                                     []
                                     {
                                         return rex::system::XThread::ParkForStop();
                                     });
}

} // namespace rerevved::gpu::guest_d3d
