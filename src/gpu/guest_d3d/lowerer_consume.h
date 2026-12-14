#pragma once

#include "indexed_buffer_consume.h"
#include "lowerer_derive.h"
#include "native_draw_dispatch.h"
#include "native_draw_hook.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

// A consume replays Original's stores (allocator state, G+0x3484..0x3494 staging, two buffer pointers in the
// caller's out words, G+0x18 bit 0, r3 = 0) and omits ring words, G+0x30 and dirty-qword zeroing, which no host
// reader needs. Dirty words stay a superset, so the next Original flushes skipped groups. Sink 0x826A2B58 is unconsumed.

// Skipped-body footprint (stack_guard.h): stack [limit, r1 + 88) with the vertex-out pointer at caller r1+84;
// device through kLowererDeviceSpan, highest word G+0x3A58; entry frame 224 bytes (stwu r1,-224(r1)).
// Aliases refuse before Original can overwrite modeled inputs.
inline constexpr StackFootprint kLowererStackFootprint{ 88, kLowererDeviceSpan, 224 };

enum class LowererFallback : std::uint8_t
{
    Dispatcher,    // no live dispatcher observes the call
    Nested,        // the call is not a held root: nested in another observed draw, or the child call of an IndexedUp wrapper
    Stubs,         // ring stubs are off or have not checked this device
    StackOverlap,  // the thread's stack reach holds a device word or an object the model reads or writes, or is unknown
    Tiling,        // the tiling byte at G+0x2ABC admits the tile-record branch and is not the consumed 0x21, or the tiled cvar is off
    Unreadable,    // a guest word could not be read, or an out word or store target is not writable
    StateDirty,    // 0x826ADD88 would run: a dirty bit of 0x1E0000 or a stride change
    TiledState,    // a tiled root with a tripped tiled-state tripwire
    AllocMarker,   // G+0x2ABD & 0x20 at the entry
    TileGrowth,    // the tile list cannot take the record
    AllocPath,     // a pool object without a fixed buffer
    RingSpace,     // Original could flush: its ring words may pass a limit, or a take passes the pool threshold
    AllocCapacity, // an allocation may fail
    AllocWait,     // the null pool allocator would wait
    Diagnostics,   // a capture, harvest, scene session, route trace, effect sample or probe needs the Original body
};
inline constexpr std::size_t                                         kLowererFallbackCount = static_cast<std::size_t>(LowererFallback::Diagnostics) + 1;
inline constexpr std::array<std::string_view, kLowererFallbackCount> kLowererFallbackNames{
    "dispatcher",
    "nested",
    "stubs",
    "stack_overlap",
    "tiling",
    "unreadable",
    "state_dirty",
    "tiled_state",
    "alloc_marker",
    "tile_growth",
    "alloc_path",
    "ring_space",
    "alloc_capacity",
    "alloc_wait",
    "diagnostics",
};

// The cvar native_consume_lowerer while ring stubs are published; without them the entry
// counts off and its Original runs.
bool LowererConsumeRequested() noexcept;
bool LowererTiledConsumeRequested() noexcept;

LowererEntry LowererEntryOf(const PPCContext& ctx) noexcept;

struct LowererPlan
{
    LowererEntry              entry;
    LowererWatch              watch;
    LowererExitState          exit;
    std::vector<LowererWrite> writes;
    bool                      tiled = false;
};

// An empty refusal means skip Original, with plan filled and root
// open. Dirty 0x1E0000 or stride change is StateDirty here;
// diagnostics are last, after state/read/model guards.
std::optional<LowererFallback> LowererConsumeVerdict(const NativeDrawScope& scope, const LowererEntry& entry, std::uint32_t caller, bool diagnostics, LowererPlan* plan = nullptr) noexcept;

// Skips Original only when the plan writes r3 = 0; diagnostics can retain the body.
bool ConsumeLowerer(const NativeDrawScope& scope, PPCContext& ctx, bool diagnostics) noexcept;

inline bool ConsumeLowerer(const NativeDrawUnobserved&, PPCContext&, bool) noexcept
{
    return false;
}

#if REREVVED_DEVELOPER
struct LowererConsumeCounts
{
    std::uint64_t                                    consumed = 0, consumedTiled = 0;
    std::array<std::uint64_t, kLowererFallbackCount> fallback{};
};

LowererConsumeCounts TakeLowererConsumeCounts() noexcept;
std::string          FormatLowererConsumeCounts(const LowererConsumeCounts& counts);
#endif

bool LowererTileListObservationRequested() noexcept;

#if REREVVED_DEVELOPER
// lowerer_derive.h supplies the entry/exit model for Original calls; the probe does not change execution.
class LowererExitProbe
{
public:
    explicit LowererExitProbe(const PPCContext& ctx) noexcept;
    ~LowererExitProbe();

    LowererExitProbe(const LowererExitProbe&)            = delete;
    LowererExitProbe& operator=(const LowererExitProbe&) = delete;

    bool Armed() const noexcept
    {
        return static_cast<bool>(state);
    }

private:
    struct State;
    std::unique_ptr<State> state;
    const PPCContext*      context    = nullptr;
    int                    exceptions = 0;
};

#endif
struct LowererExitUnobserved
{
};

// The shipping build has no probe.
template <std::uint32_t Address>
auto ObserveLowererExit([[maybe_unused]] const PPCContext& ctx) noexcept
{
#if REREVVED_DEVELOPER
    if constexpr (LowererConsumeEntry(Address))
        return LowererExitProbe(ctx);
    else
#endif
        return LowererExitUnobserved{};
}

} // namespace rerevved::gpu::guest_d3d
