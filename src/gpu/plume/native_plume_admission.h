#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>

namespace rerevved::gpu
{

struct NativePlumeAdmissionLimits
{
    // Requests held at once, prefix packets included. Used when heldTerminals is 0.
    std::size_t queueDepth = 2;
    // Only terminal frames count against this, and a prefix packet never waits for it. 0 selects the queueDepth rule.
    std::size_t heldTerminals = 0;
};

struct NativePlumeAdmissionStats
{
    // Bytes stays as a column that always reads 0: no wait is for bytes.
    enum Cause : std::size_t
    {
        Slot  = 0,
        Bytes = 1
    };

    std::uint64_t                waits = 0, waitNanoseconds = 0;
    std::array<std::uint64_t, 2> causeWaits{}, causeNanoseconds{};
    std::uint64_t                peakRequests = 0, peakTerminals = 0;
};

struct NativePlumeSlotReleaseStats
{
    static constexpr std::array<const char*, 4> kBands{ "under_1ms", "1_to_10ms", "10_to_100ms", "over_100ms" };
    std::uint64_t                               releases = 0, nanoseconds = 0;
    std::array<std::uint64_t, kBands.size()>    bands{};
    std::uint64_t                               waitEvents = 0;

    void Add(std::uint64_t latency) noexcept
    {
        ++releases;
        nanoseconds += latency;
        ++bands[latency < 1'000'000ULL ? 0 : latency < 10'000'000ULL ? 1
                                         : latency < 100'000'000ULL  ? 2
                                                                     : 3];
    }
};

inline std::string FormatNativePlumeSlotReleaseFields(const NativePlumeSlotReleaseStats& now, const NativePlumeSlotReleaseStats& last)
{
    auto text = std::format(" slot_release_count={} slot_release_ms={:.1f}", now.releases - last.releases, double(now.nanoseconds - last.nanoseconds) / 1e6);
    for (std::size_t band = 0; band < NativePlumeSlotReleaseStats::kBands.size(); ++band)
        text += std::format(" slot_release_{}={}", NativePlumeSlotReleaseStats::kBands[band], now.bands[band] - last.bands[band]);
    return text + std::format(" admission_wait_events={}", now.waitEvents - last.waitEvents);
}

// Not thread safe: the producer's mutex guards every call but Stats. A request is held from Admit until Release,
// when the stream finished with it, not when the GPU retires it; the executor's own caps bound what the GPU holds.
class NativePlumeAdmission
{
public:
    explicit NativePlumeAdmission(const NativePlumeAdmissionLimits& limits = {}) noexcept
    : limits_(limits)
    {
    }

    bool HasSlot(bool prefix) const noexcept
    {
        if (limits_.heldTerminals)
            return prefix || terminals_ < limits_.heldTerminals;
        return requests_ < limits_.queueDepth;
    }

    // Blocks on cv, with lock held by the caller, until a slot is open or unavailable() is true. A wait that
    // blocked is counted and timed.
    template <class Lock, class Unavailable>
    void Wait(Lock& lock, std::condition_variable& cv, bool prefix, Unavailable unavailable)
    {
        struct None
        {
            void Begin() noexcept
            {
            }

            void End(NativePlumeAdmissionStats::Cause, std::uint64_t) noexcept
            {
            }
        } none;

        Wait(lock, cv, prefix, unavailable, none);
    }

    // As above; a wait that blocks calls observer.Begin() before it sleeps and
    // observer.End(cause, nanoseconds) after it woke, both with lock held.
    template <class Lock, class Unavailable, class Observer>
    void Wait(Lock& lock, std::condition_variable& cv, bool prefix, Unavailable unavailable, Observer& observer)
    {
        const auto ready = [&]
        {
            return unavailable() || HasSlot(prefix);
        };
        if (ready())
            return;
        const auto cause = NativePlumeAdmissionStats::Slot;
        observer.Begin();
        const auto start = std::chrono::steady_clock::now();
        ++blocked_;
        cv.wait(lock, ready);
        --blocked_;
        const auto waited = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        waits_.fetch_add(1, std::memory_order_relaxed);
        waitNanoseconds_.fetch_add(waited, std::memory_order_relaxed);
        observer.End(cause, waited);
    }

    void Admit(bool prefix, std::uint64_t bytes) noexcept
    {
        ++requests_;
        terminals_ += prefix ? 0 : 1;
        bytes_ += bytes;
        peakRequests_.store(std::max<std::uint64_t>(peakRequests_.load(std::memory_order_relaxed), requests_), std::memory_order_relaxed);
        peakTerminals_.store(std::max<std::uint64_t>(peakTerminals_.load(std::memory_order_relaxed), terminals_), std::memory_order_relaxed);
    }

    void Release(bool prefix, std::uint64_t bytes) noexcept
    {
        --requests_;
        terminals_ -= prefix ? 0 : 1;
        bytes_ -= bytes;
    }

    // Release in two parts, for a request whose slot ends before its bytes are freed.
    void ReleaseSlot(bool prefix) noexcept
    {
        --requests_;
        terminals_ -= prefix ? 0 : 1;
    }

    void ReleaseBytes(std::uint64_t bytes) noexcept
    {
        bytes_ -= bytes;
    }

    std::size_t Blocked() const noexcept
    {
        return blocked_;
    }

    std::size_t Requests() const noexcept
    {
        return requests_;
    }

    std::size_t Terminals() const noexcept
    {
        return terminals_;
    }

    std::uint64_t Bytes() const noexcept
    {
        return bytes_;
    }

    NativePlumeAdmissionStats Stats() const noexcept
    {
        NativePlumeAdmissionStats stats;
        stats.waits                                             = waits_.load(std::memory_order_relaxed);
        stats.waitNanoseconds                                   = waitNanoseconds_.load(std::memory_order_relaxed);
        stats.causeWaits[NativePlumeAdmissionStats::Slot]       = stats.waits;
        stats.causeNanoseconds[NativePlumeAdmissionStats::Slot] = stats.waitNanoseconds;
        stats.peakRequests                                      = peakRequests_.load(std::memory_order_relaxed);
        stats.peakTerminals                                     = peakTerminals_.load(std::memory_order_relaxed);
        return stats;
    }

private:
    NativePlumeAdmissionLimits limits_;
    std::size_t                requests_ = 0, terminals_ = 0, blocked_ = 0;
    std::uint64_t              bytes_ = 0;

    std::atomic<std::uint64_t> waits_{ 0 }, waitNanoseconds_{ 0 }, peakRequests_{ 0 }, peakTerminals_{ 0 };
};

} // namespace rerevved::gpu
