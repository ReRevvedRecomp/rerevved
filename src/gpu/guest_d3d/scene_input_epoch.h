#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace rerevved::gpu::guest_d3d
{

// Bracket each write BEFORE its first store and end it AFTER its last, under the change's own lock.
// A reader loads the words before reading state and reuses an answer only while they were quiet and are unchanged.
// Buckets are 64 KiB granules modulo 1024 (ResolveSurfaceRegistry::Find), so colliding surfaces can invalidate several entries.
enum class SceneInputSource : std::uint8_t
{
    Mirror,
    Surface,
    Shader,
    Pack,
    Table,
    Device,
    Count
};
inline constexpr std::size_t kSceneInputSourceCount = static_cast<std::size_t>(SceneInputSource::Count);

inline constexpr std::array<std::string_view, kSceneInputSourceCount> kSceneInputSourceNames{ "mirror", "surface", "shader", "pack", "table", "device" };

inline constexpr bool SceneInputMovesEpoch(SceneInputSource source) noexcept
{
    return source == SceneInputSource::Device;
}

inline constexpr std::uint64_t kSceneInputInProgress = std::uint64_t(1) << 48;

// Starts above zero: a memo's epoch of zero is no epoch.
inline std::atomic<std::uint64_t>                                     sceneInputEpoch{ 1 };
inline std::array<std::atomic<std::uint64_t>, kSceneInputSourceCount> sceneInputBumps{};

// Of use only when SceneInputQuiet says so.
inline std::uint64_t SceneInputEpoch() noexcept
{
    return sceneInputEpoch.load(std::memory_order_seq_cst);
}

inline constexpr bool SceneInputQuiet(std::uint64_t epoch) noexcept
{
    return epoch < kSceneInputInProgress;
}

inline bool SceneInputHolds(std::uint64_t seen) noexcept
{
    return SceneInputQuiet(seen) && SceneInputEpoch() == seen;
}

class SceneInputMutation
{
public:
    explicit SceneInputMutation(SceneInputSource source) noexcept
    : moves(SceneInputMovesEpoch(source))
    {
        sceneInputBumps[static_cast<std::size_t>(source)].fetch_add(1, std::memory_order_relaxed);
        if (moves)
            sceneInputEpoch.fetch_add(kSceneInputInProgress, std::memory_order_seq_cst);
    }

    ~SceneInputMutation()
    {
        if (moves)
            sceneInputEpoch.fetch_add(std::uint64_t(1) - kSceneInputInProgress, std::memory_order_seq_cst);
    }

    SceneInputMutation(const SceneInputMutation&)            = delete;
    SceneInputMutation& operator=(const SceneInputMutation&) = delete;

private:
    bool moves;
};

inline std::uint64_t SceneInputBumps(SceneInputSource source) noexcept
{
    return sceneInputBumps[static_cast<std::size_t>(source)].load(std::memory_order_relaxed);
}

inline constexpr unsigned      kSceneInputGranuleShift = 16;
inline constexpr std::size_t   kSceneInputBuckets      = 1024;
inline constexpr std::uint64_t kSceneInputAddressEnd   = std::uint64_t(1) << 29;
static_assert((kSceneInputBuckets & (kSceneInputBuckets - 1)) == 0);

inline std::array<std::atomic<std::uint64_t>, kSceneInputBuckets> sceneInputBuckets{};
// The pages [first, last) of the latest range that began each bucket. Diagnostic only.
inline std::array<std::atomic<std::uint64_t>, kSceneInputBuckets> sceneInputBucketRanges{};

inline constexpr std::size_t SceneInputBucketOf(std::uint64_t address) noexcept
{
    return static_cast<std::size_t>((address >> kSceneInputGranuleShift) & (kSceneInputBuckets - 1));
}

inline std::uint64_t SceneInputBucketWord(std::size_t bucket) noexcept
{
    return sceneInputBuckets[bucket].load(std::memory_order_seq_cst);
}

inline bool SceneInputBucketHeld(std::size_t bucket, std::uint64_t address) noexcept
{
    const auto packed = sceneInputBucketRanges[bucket].load(std::memory_order_relaxed);
    const auto page   = (address & (kSceneInputAddressEnd - 1)) >> 12;
    return page >= (packed & 0xFFFFFFFFU) && page < (packed >> 32);
}

// Declare it after the lock that guards the change, so it ends before that lock is released.
// Count it once, at its first range.
class SceneInputBracket
{
public:
    SceneInputBracket() noexcept = default;

    ~SceneInputBracket()
    {
        if (!any)
            return;
        for (std::size_t word = 0; word < begun.size(); ++word)
            for (auto bits = begun[word]; bits; bits &= bits - 1)
            {
                const auto bucket = word * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                sceneInputBuckets[bucket].fetch_add(std::uint64_t(1) - kSceneInputInProgress, std::memory_order_seq_cst);
            }
    }

    SceneInputBracket(const SceneInputBracket&)            = delete;
    SceneInputBracket& operator=(const SceneInputBracket&) = delete;

    // An empty range names its first granule; 1024 granules or more name every bucket.
    void Begin(std::uint64_t first, std::uint64_t last) noexcept
    {
        first = std::min(first, kSceneInputAddressEnd - 1);
        last  = std::clamp(last, first + 1, kSceneInputAddressEnd);
        if (!any)
        {
            any = true;
            sceneInputBumps[static_cast<std::size_t>(SceneInputSource::Surface)].fetch_add(1, std::memory_order_relaxed);
        }
        const auto packed = (first >> 12) | (((last + 0xFFF) >> 12) << 32);
        const auto from = first >> kSceneInputGranuleShift, to = (last - 1) >> kSceneInputGranuleShift;
        if (to - from + 1 >= kSceneInputBuckets)
        {
            for (std::size_t bucket = 0; bucket < kSceneInputBuckets; ++bucket)
                begin(bucket, packed);
            return;
        }
        for (auto granule = from; granule <= to; ++granule)
            begin(static_cast<std::size_t>(granule & (kSceneInputBuckets - 1)), packed);
    }

private:
    void begin(std::size_t bucket, std::uint64_t packed) noexcept
    {
        auto&      bits = begun[bucket / 64];
        const auto bit  = std::uint64_t(1) << (bucket % 64);
        if (bits & bit)
            return;
        bits |= bit;
        sceneInputBucketRanges[bucket].store(packed, std::memory_order_relaxed);
        sceneInputBuckets[bucket].fetch_add(kSceneInputInProgress, std::memory_order_seq_cst);
    }

    std::array<std::uint64_t, kSceneInputBuckets / 64> begun{};
    bool                                               any = false;
};

using SceneInputReplayHook = void (*)() noexcept;
inline std::atomic<SceneInputReplayHook> sceneInputReplayHook{ nullptr };

struct SceneQueryCounts
{
    std::uint32_t                 hits = 0, depthViews = 0;
    std::uint32_t                 misses = 0, pending = 0;
    std::array<std::uint32_t, 16> missKinds{};
};

// Armed before the queries and read after. `impure` is set by any side effect (a reservation, a flush,
// a form pair noted, a thrown error); only side-effect-free lookups may be replayed.
struct SceneQueryNotes
{
    bool             armed  = false;
    bool             impure = false;
    std::uint32_t    asked  = 0;
    SceneQueryCounts counts;
};

inline SceneQueryNotes& CurrentSceneQueryNotes() noexcept
{
    thread_local SceneQueryNotes notes;
    return notes;
}

} // namespace rerevved::gpu::guest_d3d
