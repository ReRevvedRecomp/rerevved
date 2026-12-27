#pragma once

#include <atomic>
#include <cstdint>

namespace rerevved::gpu::guest_d3d
{

// One thread's diagnostic counts use plain stores instead of atomic read-modify-writes. Set once at startup, before guest code runs.
inline std::atomic<bool> leanHooksEnabled{ false };

inline void SetLeanHooks(bool enabled) noexcept
{
    leanHooksEnabled.store(enabled, std::memory_order_relaxed);
}

[[nodiscard]] inline bool LeanHooksEnabled() noexcept
{
    return leanHooksEnabled.load(std::memory_order_relaxed);
}

inline thread_local bool tlsLeanOwner = false;
inline std::atomic<bool> leanOwnerClaimed{ false };

// The first caller becomes the lean thread; call it after the depth and stop guards exist.
inline bool ClaimLeanOwner() noexcept
{
    if (tlsLeanOwner)
        return true;
    if (!LeanHooksEnabled() || leanOwnerClaimed.load(std::memory_order_relaxed))
        return false;
    bool expected = false;
    if (leanOwnerClaimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        tlsLeanOwner = true;
    return tlsLeanOwner;
}

// A monotonic diagnostic total in two parts: `owner` has one writer, the lean thread, with a plain load and
// store; every other thread adds to `shared`. Read() is their sum and never hides an add or goes backward.
// Drain() is a delta since its previous call and needs its callers serialized by one mutex per counter group.
class LeanCounter
{
public:
    void Add(std::uint64_t amount) noexcept
    {
        if (tlsLeanOwner)
            owner.store(owner.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
        else
            shared.fetch_add(amount, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t Read() const noexcept
    {
        return owner.load(std::memory_order_relaxed) + shared.load(std::memory_order_relaxed);
    }

    std::uint64_t Drain() noexcept
    {
        const auto now   = Read();
        const auto delta = now - drained;
        drained          = now;
        return delta;
    }

    void Reset() noexcept
    {
        owner.store(0, std::memory_order_relaxed);
        shared.store(0, std::memory_order_relaxed);
        drained = 0;
    }

    [[nodiscard]] std::uint64_t OwnerPart() const noexcept
    {
        return owner.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t SharedPart() const noexcept
    {
        return shared.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> owner{ 0 };
    std::atomic<std::uint64_t> shared{ 0 };
    std::uint64_t              drained = 0;
};

inline void LeanAdd(LeanCounter& counter, std::uint64_t amount) noexcept
{
    counter.Add(amount);
}

} // namespace rerevved::gpu::guest_d3d
