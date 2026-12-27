#pragma once

#include "native_draw_families.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

namespace detail
{

inline std::atomic<bool>          uiDrawFast{ true };
inline std::atomic<std::uint32_t> uiDrawFastVerify{ 0 };
inline std::atomic<bool>          uiDrawFastRoute{ true };
inline std::atomic<bool>          uiTextureCacheRoute{ true };
inline std::atomic<bool>          uiDrawFastClassify{ false };
inline std::atomic<bool>          uiDrawFastGroupReads{ false };
inline std::atomic<std::uint32_t> uiDrawFastRouteVerify{ 0 };
inline std::atomic<void (*)()>    uiHitTakenHook{ nullptr };
inline std::atomic<std::uint8_t>  uiHitSplitMode{ 0 };
inline std::atomic<bool>          uiHitSplitDirect{ false };
inline std::atomic<std::uint8_t>  uiHitSplitPerturb{ 0 };
inline std::atomic<std::uint8_t>  uiStatePatchMode{ 0 };
inline thread_local bool          uiHitStaged = false;

} // namespace detail

inline void SetUiDrawFast(bool enabled, std::uint32_t verifyInterval) noexcept
{
    detail::uiDrawFast.store(enabled, std::memory_order_relaxed);
    detail::uiDrawFastVerify.store(verifyInterval, std::memory_order_relaxed);
}

inline void SetUiDrawFastRoute(bool enabled, std::uint32_t verifyInterval = 0) noexcept
{
    detail::uiDrawFastRoute.store(enabled, std::memory_order_relaxed);
    detail::uiDrawFastRouteVerify.store(verifyInterval, std::memory_order_relaxed);
}

inline void SetUiTextureCacheRoute(bool enabled) noexcept
{
    detail::uiTextureCacheRoute.store(enabled, std::memory_order_relaxed);
}

inline void SetUiDrawFastClassify(bool enabled) noexcept
{
    detail::uiDrawFastClassify.store(enabled, std::memory_order_relaxed);
}

inline bool UiDrawFastClassifyEnabled() noexcept
{
    return detail::uiDrawFastClassify.load(std::memory_order_relaxed);
}

inline void SetUiDrawFastGroupReads(bool enabled) noexcept
{
    detail::uiDrawFastGroupReads.store(enabled, std::memory_order_relaxed);
}

inline bool UiDrawFastGroupReadsEnabled() noexcept
{
    return detail::uiDrawFastGroupReads.load(std::memory_order_relaxed);
}

// A caller that did not arm gets the recipe in `draw`.
struct UiHitSlot
{
    bool                                             armed = false;
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
};

inline thread_local UiHitSlot uiHitSlot;

class UiHitAdmissionScope
{
public:
    explicit UiHitAdmissionScope(bool on) noexcept
    : on(on)
    , before(uiHitSlot.armed)
    {
        if (on)
        {
            uiHitSlot.armed = true;
            uiHitSlot.admission.reset();
        }
    }

    ~UiHitAdmissionScope()
    {
        if (on)
        {
            uiHitSlot.armed = before;
            uiHitSlot.admission.reset();
        }
    }

    UiHitAdmissionScope(const UiHitAdmissionScope&)            = delete;
    UiHitAdmissionScope& operator=(const UiHitAdmissionScope&) = delete;

    std::shared_ptr<const NativeDrawReplayAdmission> Take() noexcept
    {
        return std::move(uiHitSlot.admission);
    }

private:
    bool on, before;
};

inline void SetUiHitTakenHookForTest(void (*hook)()) noexcept
{
    detail::uiHitTakenHook.store(hook, std::memory_order_relaxed);
}

inline void RunUiHitTakenHook()
{
    if (const auto hook = detail::uiHitTakenHook.load(std::memory_order_relaxed))
        hook();
}

enum class UiHitSplitMode : std::uint8_t
{
    Off,
    Split,   // native_ui_hit_split: a hit the worker can finish is captured for it in place of a recipe copy
    Compare, // native_ui_hit_split_compare: every hit is served inline and checked against what the worker would make
};

// Set once at startup, before any table files an entry; compare wins over the split.
inline void SetUiHitSplit(bool split, bool compare, bool direct = false) noexcept
{
    const auto mode = compare ? UiHitSplitMode::Compare : split ? UiHitSplitMode::Split
                                                                : UiHitSplitMode::Off;
    detail::uiHitSplitDirect.store(direct, std::memory_order_relaxed);
    detail::uiHitSplitMode.store(static_cast<std::uint8_t>(mode), std::memory_order_relaxed);
    SetNativeDrawUiHitsPost(mode == UiHitSplitMode::Split);
}

inline UiHitSplitMode CurrentUiHitSplitMode() noexcept
{
    return static_cast<UiHitSplitMode>(detail::uiHitSplitMode.load(std::memory_order_relaxed));
}

inline bool UiHitSplitCompareEnabled() noexcept
{
    return CurrentUiHitSplitMode() == UiHitSplitMode::Compare;
}

inline bool UiHitSplitReported() noexcept
{
    return CurrentUiHitSplitMode() != UiHitSplitMode::Off;
}

inline void SetUiHitSplitPerturbForTest(bool on, bool throws = false) noexcept
{
    detail::uiHitSplitPerturb.store(throws ? 2 : on ? 1
                                                    : 0,
                                    std::memory_order_relaxed);
}

struct UiHitSplitCounts
{
    std::uint64_t staged = 0, verify = 0, armed = 0, mode = 0, failed = 0, compared = 0, mismatched = 0, checkFailed = 0, words = 0, wordMismatched = 0;
};

UiHitSplitCounts TakeUiHitSplitCounts() noexcept;
std::string      FormatUiHitSplitCounts(const UiHitSplitCounts& counts);

struct HitBlock;
struct UiHitCheck;
void                        DropUiHitCheck() noexcept;
std::shared_ptr<UiHitCheck> TakeUiHitCheck(const NativeDrawSubmission& submission) noexcept;
const HitBlock&             UiHitCheckBlock(const UiHitCheck& check) noexcept;
void                        PostUiHitCheck(std::shared_ptr<UiHitCheck> check, const NativeDrawReplayRecipe& served, const std::string& detail) noexcept;
void                        NoteUiHitWordCheck(bool same) noexcept;
void                        NoteUiHitCapture(bool handedOff) noexcept;

inline void ResolveUiHitStage(bool handedOff) noexcept
{
    if (detail::uiHitStaged)
        NoteUiHitCapture(handedOff);
}

enum class UiStatePatchMode : std::uint8_t
{
    Off,
    Serve,   // native_ui_state_patch: a state miss is served from a way's rederive on the new shadow
    Compare, // native_ui_state_patch_compare: the families build the draw, and the rederive is compared
};

inline void SetUiStatePatch(bool serve, bool compare) noexcept
{
    const auto mode = compare ? UiStatePatchMode::Compare : serve ? UiStatePatchMode::Serve
                                                                  : UiStatePatchMode::Off;
    detail::uiStatePatchMode.store(static_cast<std::uint8_t>(mode), std::memory_order_relaxed);
}

inline UiStatePatchMode CurrentUiStatePatchMode() noexcept
{
    return static_cast<UiStatePatchMode>(detail::uiStatePatchMode.load(std::memory_order_relaxed));
}

class UiStateRederive
{
public:
    virtual ~UiStateRederive()                          = default;
    virtual const ShadowReadSet& Fixed() const noexcept = 0;
    // `state` is lent and comes back unchanged. False, with any detail, when the build does not succeed; the
    // families then build the draw. Called under the table's lock, on one thread at a time.
    virtual bool Build(std::vector<std::uint8_t>& state, NativeDrawReplayRecipe& draw, std::string& detail) const = 0;
};

bool UiDrawRecording() noexcept;

inline bool UiStateRederiveWanted() noexcept
{
    return CurrentUiStatePatchMode() != UiStatePatchMode::Off && UiDrawRecording();
}

void OfferUiStateRederive(std::shared_ptr<const UiStateRederive> rederive) noexcept;

inline bool UiTextureCacheEnabled() noexcept
{
    return detail::uiDrawFast.load(std::memory_order_relaxed) && detail::uiTextureCacheRoute.load(std::memory_order_relaxed);
}

inline bool UiDrawFastEnabled() noexcept
{
    return detail::uiDrawFast.load(std::memory_order_relaxed) && detail::uiDrawFastRoute.load(std::memory_order_relaxed);
}

inline std::uint32_t UiDrawFastVerifyInterval() noexcept
{
    const auto own = detail::uiDrawFastRouteVerify.load(std::memory_order_relaxed);
    return own ? own : detail::uiDrawFastVerify.load(std::memory_order_relaxed);
}

inline constexpr std::size_t kUiDrawFastWays = 4;

struct UiDrawFastCounters
{
    struct Family
    {
        std::string   name;
        std::uint64_t hits = 0, misses = 0;
    };

    std::uint64_t                              lookups = 0, hits = 0;
    std::uint64_t                              noEntry = 0, state = 0, reads = 0, stamp = 0, ineligible = 0;
    std::uint64_t                              admitted = 0, refused = 0, entries = 0;
    std::uint64_t                              verified = 0, mismatches = 0;
    std::array<std::uint64_t, kUiDrawFastWays> wayHits{};
    std::uint64_t                              replaced = 0, clears = 0, shapes = 0, noEntryFirst = 0, noEntryKnown = 0;
    std::uint64_t                              journalReads = 0, journalViews = 0;
    std::uint64_t                              admissionReused = 0, admissionBuilt = 0, admissionRefused = 0;
    std::uint64_t                              patchServed = 0, patchRefused = 0, patchFiled = 0, patchCompared = 0, patchMismatch = 0;
    std::vector<std::string>                   causes;
    std::string                                stateWords;
    std::vector<Family>                        families;

    struct Caller
    {
        std::string   hook;
        std::uint32_t caller  = 0;
        std::uint64_t lookups = 0, hits = 0;
    };

    std::vector<Caller> callers;

    std::string Format() const;
};

const ShadowReadSet& UiDrawShadowReads();
ShadowReadSet        UiDrawShadowReads(std::uint32_t textureMask);

class UiDrawFastTable
{
public:
    struct Impl;

    explicit UiDrawFastTable(const ReadMemory& base);
    ~UiDrawFastTable();
    UiDrawFastTable(const UiDrawFastTable&)            = delete;
    UiDrawFastTable& operator=(const UiDrawFastTable&) = delete;

    ReadMemory Read() const;

    enum class Serve
    {
        Miss,
        Hit,
        HitVerify,
        Patched,
    };

    class Recording
    {
    public:
        Recording() noexcept;
        ~Recording();
        explicit operator bool() const noexcept;

    private:
        friend class UiDrawFastTable;
        struct State;
        std::unique_ptr<State> state;
    };

    Serve              Lookup(const NativeDrawSubmission& submission, std::size_t prefix, NativeDrawReplayRecipe& draw, std::string& detail, std::size_t& claimer, Recording& recording) const;
    void               Finish(Recording& recording, const NativeDrawSubmission& submission, std::size_t prefix, bool built, std::optional<std::size_t> claimer, const NativeDrawReplayRecipe& draw, const std::string& detail) const;
    void               Judge(std::size_t claimer, const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool ok, const NativeDrawSubmission& submission) const;
    void               NameFamily(std::size_t index, std::string_view name) const;
    void               Bind(const std::vector<std::uint64_t>& families) const;
    UiDrawFastCounters Counters(bool reset) const;

private:
    std::unique_ptr<Impl> impl;
};

constexpr bool IsUiDrawFamilyDirectory(std::string_view directory) noexcept
{
    return directory == "panel" || directory == "label" || directory == "gfx";
}

std::shared_ptr<UiDrawFastTable> MakeUiDrawFastTable(const ReadMemory& base);

NativeDrawFamily MakeUiDrawFastFamily(std::shared_ptr<UiDrawFastTable> table, NativeDrawFamily inner, std::string_view name);

struct UiDrawFastFamilyInfo
{
    std::shared_ptr<UiDrawFastTable> table;
    std::string                      name;
    std::uint64_t                    id = 0;
};

const UiDrawFastFamilyInfo* UiDrawFastFamilyOf(const NativeDrawFamily& family) noexcept;

UiDrawFastCounters UiDrawFastCountersSnapshot(bool reset = false);

} // namespace rerevved::gpu::guest_d3d
