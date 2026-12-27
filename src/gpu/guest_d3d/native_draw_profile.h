#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace rerevved::gpu::guest_d3d
{

enum class DrawProfileStage : std::uint8_t
{
    Open,        // the root's registers, shadow words and entry state, before its drain
    Drain,       // the sequencer's drain at the root's begin
    Target,      // the assembler's target decode and draft reset
    Scopes,      // the composition's read scope and claim scope
    Lookup,      // the UI table's key, lock and entry
    Words,       // the UI entry's shadow words
    Journal,     // the UI entry's journaled reads, stamps and unmirrored queries
    Copy,        // the UI entry's recipe copied and refreshed for the draw
    ServeKey,    // the scene table's views and key match
    ServeRecord, // the scene entry's stale check, stamps and shader record
    ServeChecks, // the scene entry's facts
    ServeSlots,  // the scene entry's resolved-texture queries
    Serve,       // the rest of the scene table's lookup: the hit's capture and tally
    Build,       // the families' build of a draw no table served
    File,        // the UI table filing the build
    Settle,      // the assembler's settle, or a hit's tail
    Began,       // the rest of the begin
    Consume,     // the hook's body: the consume or Original, with every nested draw
    EndDrain,    // the root's end: drains and the hit's post
    Count,       // the verdict and the dispatcher's counts
    Recorded,    // the recorded callback: admission and the ledger
    Close,       // the rest of the root's end
    Total,
};
inline constexpr std::size_t kDrawProfileStageCount = static_cast<std::size_t>(DrawProfileStage::Total);

inline constexpr std::array<std::string_view, kDrawProfileStageCount> kDrawProfileStageNames{
    "open", "drain", "target", "scopes", "lookup", "words", "journal", "copy", "serve_key", "serve_record", "serve_checks", "serve_slots", "serve", "build", "file", "settle", "began", "consume", "end_drain", "count", "recorded", "close"
};

enum class DrawProfileClass : std::uint8_t
{
    UiHit,
    UiNew,   // no entry for the call shape
    UiState, // the entry's shadow words differed
    UiReads, // a journaled read differed
    UiStamp, // a mirror stamp or query differed
    UiOther, // a draw the table could not serve
    LeaderHit,
    LeaderMiss,
    SceneHit,
    SceneMiss,
    Lane,
    Other,
    Count,
};
inline constexpr std::size_t kDrawProfileClassCount = static_cast<std::size_t>(DrawProfileClass::Count);

inline constexpr std::array<std::string_view, kDrawProfileClassCount> kDrawProfileClassNames{ "ui_hit", "ui_new", "ui_state", "ui_reads", "ui_stamp", "ui_other", "leader_hit", "leader_miss", "scene_hit", "scene_miss", "lane", "other" };

inline constexpr std::uint32_t kDrawProfileSampleEvery = 64;

struct DrawProfileCounts
{
    struct Class
    {
        std::uint64_t                                     samples = 0;
        std::array<std::uint64_t, kDrawProfileStageCount> nanoseconds{};
    };

    std::array<Class, kDrawProfileClassCount> classes{};
};

namespace detail
{

struct DrawProfileRoot
{
    bool                                              active = false;
    DrawProfileClass                                  cls    = DrawProfileClass::Other;
    std::int64_t                                      last   = 0;
    std::array<std::uint64_t, kDrawProfileStageCount> stages{};
};

struct DrawProfileTotals
{
    struct Class
    {
        std::atomic<std::uint64_t>                                     samples{ 0 };
        std::array<std::atomic<std::uint64_t>, kDrawProfileStageCount> nanoseconds{};
    };

    std::array<Class, kDrawProfileClassCount> classes{};
};

inline thread_local DrawProfileRoot              drawProfileRoot;
inline thread_local std::array<std::uint32_t, 8> drawProfileSeen{};
inline DrawProfileTotals                         drawProfileTotals;

inline std::int64_t drawProfileNow() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace detail

inline void DrawProfileBegin(std::size_t hook) noexcept
{
    auto& root  = detail::drawProfileRoot;
    root.active = false;
    if (++detail::drawProfileSeen[hook & 7] % kDrawProfileSampleEvery != 0)
        return;
    root        = {};
    root.active = true;
    root.last   = detail::drawProfileNow();
}

inline void DrawProfileDrop() noexcept
{
    detail::drawProfileRoot.active = false;
}

inline bool DrawProfileActive() noexcept
{
    return detail::drawProfileRoot.active;
}

inline void DrawProfileMark(DrawProfileStage stage) noexcept
{
    auto& root = detail::drawProfileRoot;
    if (!root.active)
        return;
    const auto now = detail::drawProfileNow();
    root.stages[static_cast<std::size_t>(stage)] += static_cast<std::uint64_t>(now - root.last);
    root.last = now;
}

inline void DrawProfileClassify(DrawProfileClass cls) noexcept
{
    detail::drawProfileRoot.cls = cls;
}

inline DrawProfileClass DrawProfileCurrentClass() noexcept
{
    return detail::drawProfileRoot.cls;
}

inline void DrawProfileEnd() noexcept
{
    auto& root = detail::drawProfileRoot;
    if (!root.active)
        return;
    DrawProfileMark(DrawProfileStage::Close);
    root.active = false;
    auto& total = detail::drawProfileTotals.classes[static_cast<std::size_t>(root.cls)];
    total.samples.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
        total.nanoseconds[i].fetch_add(root.stages[i], std::memory_order_relaxed);
}

inline DrawProfileCounts SnapshotDrawProfile() noexcept
{
    DrawProfileCounts counts;
    for (std::size_t c = 0; c < kDrawProfileClassCount; ++c)
    {
        const auto& total         = detail::drawProfileTotals.classes[c];
        counts.classes[c].samples = total.samples.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
            counts.classes[c].nanoseconds[i] = total.nanoseconds[i].load(std::memory_order_relaxed);
    }
    return counts;
}

inline void ResetDrawProfile() noexcept
{
    for (auto& total : detail::drawProfileTotals.classes)
    {
        total.samples.store(0, std::memory_order_relaxed);
        for (auto& value : total.nanoseconds)
            value.store(0, std::memory_order_relaxed);
    }
    detail::drawProfileSeen = {};
    detail::drawProfileRoot = {};
}

inline std::string FormatDrawProfile(const DrawProfileCounts& counts, DrawProfileClass first, DrawProfileClass last)
{
    std::string text;
    for (auto c = static_cast<std::size_t>(first); c < static_cast<std::size_t>(last); ++c)
    {
        const auto& value = counts.classes[c];
        if (!value.samples)
            continue;
        std::uint64_t sum = 0;
        for (const auto nanoseconds : value.nanoseconds)
            sum += nanoseconds;
        const auto name = kDrawProfileClassNames[c];
        text += std::format(" {}_samples={} {}_us={:.1f}", name, value.samples, name, double(sum) / double(value.samples) / 1e3);
        for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
            if (value.nanoseconds[i])
                text += std::format(" {}_{}_us={:.1f}", name, kDrawProfileStageNames[i], double(value.nanoseconds[i]) / double(value.samples) / 1e3);
    }
    return text;
}

} // namespace rerevved::gpu::guest_d3d
