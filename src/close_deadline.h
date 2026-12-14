#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rerevved::close_deadline
{

inline constexpr std::chrono::milliseconds kTotalTimeout{ 10000 };
inline constexpr std::chrono::milliseconds kGuestStopTimeout{ 3000 };
// Reserve time for the exit report when calculating host deadlines.
inline constexpr std::chrono::milliseconds kProofReserve{ 2000 };
// The process exit code of a watchdog termination; no other path in the title exits with it.
inline constexpr std::uint32_t kWatchdogExitCode = 86;

using ArmFunction = bool (*)() noexcept;

inline std::atomic<ArmFunction> armFunction{ nullptr };

inline void Bind(ArmFunction arm) noexcept
{
    armFunction.store(arm, std::memory_order_release);
}

// The first call wins. Allocates, locks and logs nothing, so it is safe from a guest thread inside a hook.
inline bool Arm() noexcept
{
    const ArmFunction arm = armFunction.load(std::memory_order_acquire);
    return arm != nullptr && arm();
}

// A committed close permits the producer thread to park at its next safe frame boundary.
inline std::atomic<bool> committed{ false };

inline void MarkCommitted() noexcept
{
    committed.store(true, std::memory_order_release);
}

inline bool Committed() noexcept
{
    return committed.load(std::memory_order_relaxed);
}

inline void Commit() noexcept
{
    if (Arm())
        MarkCommitted();
}

} // namespace rerevved::close_deadline
