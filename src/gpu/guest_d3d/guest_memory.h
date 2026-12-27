#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// Throws for any unreadable byte; a view is valid while its range is committed.
std::vector<std::uint8_t>     ReadGuestMemory(std::uint64_t address, std::uint64_t size, bool physical);
std::span<const std::uint8_t> ViewGuestMemory(std::uint64_t address, std::uint64_t size, bool physical);

bool CopyGuestGuarded(void* destination, const void* source, std::size_t size) noexcept;

// The same with the copy function chosen by the caller, for tests. Not noexcept: an
// exception the guard does not take unwinds through it, and a noexcept frame would
// terminate instead.
using GuestCopyFn = void* (*)(void*, const void*, std::size_t);
bool CopyGuestGuardedWith(GuestCopyFn copy, void* destination, const void* source, std::size_t size);

// Runs `read(context, source)` under the same guard: false when it faulted on an unmapped,
// decommitted or protected page of the guest bytes it reads from `source`. `read` may have
// written part of what `context` holds by then, and it may not hold a resource that needs
// unwinding when it faults. Not noexcept, like CopyGuestGuardedWith.
using GuestReadFn = void (*)(void* context, const void* source);
bool GuestGuardedCall(GuestReadFn read, void* context, const void* source);

} // namespace rerevved::gpu::guest_d3d
