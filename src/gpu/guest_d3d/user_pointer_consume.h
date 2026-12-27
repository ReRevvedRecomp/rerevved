#pragma once

#include "indexed_buffer_consume.h"
#include "native_draw_hook.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

// Skips the wrappers' Original (IndexedUp 0x826A3568, NonindexedUp 0x826A3000), which only copies bytes into the
// ring through the lowerer or sink (g188:13083, g26:13041) and publishes the cursor; the host never reads that copy.
// The stride transient G+0x30F0, allocation outputs and G+0x30 remain at entry; the next Original reallocates.

enum class UserPointerWrapper : std::uint8_t
{
    IndexedUp,
    NonindexedUp,
};
// Wrapper checks device through G+0x3A58, VS pointer G+0x3198 (header+872,
// VS+40/VS+456), declaration G+0x2E2C (+32..+51). Lowerer vertex-out word r1+84
// lies inside wrapper (g63:13775,13798).
inline constexpr std::size_t kUserPointerWrapperCount = static_cast<std::size_t>(UserPointerWrapper::NonindexedUp) + 1;

#if REREVVED_DEVELOPER
inline constexpr std::array<std::string_view, kUserPointerWrapperCount> kUserPointerWrapperNames{
    "indexed_up",
    "nonindexed_up",
};
#endif

using UserPointerFallback = IndexedBufferFallback;

enum class UserPointerReservation : std::uint8_t
{
    AllocatorFailed,
    FlushShaderDirty,
    FlushTargetCount,
    CursorMargin,
    SoftLimit,
    HardLimit,
    TileList,
    PoolFields,
    PoolExtent,
    ProgressAlias,
    VertexThreshold,
    IndexThreshold,
    VertexFixedUnderflow,
    IndexFixedUnderflow,
    VertexFixedCandidate,
    IndexFixedCandidate,
    VertexNullArithmetic,
    IndexNullArithmetic,
    VertexNullModel,
    IndexNullModel,
    VertexNullWait,
    IndexNullWait,
    VertexNullWrap,
    IndexNullWrap,
};
inline constexpr std::size_t kUserPointerReservationCount = static_cast<std::size_t>(UserPointerReservation::IndexNullWrap) + 1;

enum class UserPointerDirtyGuard : std::uint8_t
{
    Row,
    Ordinary,
    Primary,
    Extent,
    Import,
    HizBit0,
    HizBit1,
    HizEmit,
    HizPending,
    Sticky,
    PsRecords,
    VsRecords,
    FreshMask,
};
inline constexpr std::size_t kUserPointerDirtyGuardCount = static_cast<std::size_t>(UserPointerDirtyGuard::FreshMask) + 1;

#if REREVVED_DEVELOPER
inline constexpr std::array<std::string_view, kUserPointerReservationCount> kUserPointerReservationNames{
    "allocator_failed",
    "flush_shader_dirty",
    "flush_target_count",
    "cursor_margin",
    "soft_limit",
    "hard_limit",
    "tile_list",
    "pool_fields",
    "pool_extent",
    "progress_alias",
    "vertex_threshold",
    "index_threshold",
    "vertex_fixed_underflow",
    "index_fixed_underflow",
    "vertex_fixed_candidate",
    "index_fixed_candidate",
    "vertex_null_arithmetic",
    "index_null_arithmetic",
    "vertex_null_model",
    "index_null_model",
    "vertex_null_wait",
    "index_null_wait",
    "vertex_null_wrap",
    "index_null_wrap",
};

inline constexpr std::array<std::string_view, kUserPointerDirtyGuardCount> kUserPointerDirtyGuardNames{
    "row",
    "ordinary",
    "primary",
    "extent",
    "import",
    "hiz_bit0",
    "hiz_bit1",
    "hiz_emit",
    "hiz_pending",
    "sticky",
    "ps_records",
    "vs_records",
    "fresh_mask",
};
#endif

// stack_guard.h checks reach[limit,r1+88): IndexedUp stride r1+84 (260 under
// 176-byte frame,g188:13053); NonindexedUp no above-r1 use. Frames 176/128
// bytes (g188:13049,g26:13025); insufficient stack refuses.
inline constexpr std::array<StackFootprint, 2> kUserPointerStackFootprints{ { { 88, 0x3A5C, 176 }, { 88, 0x3A5C, 128 } } };

// The cvar native_consume_user_pointer while ring stub services are published;
// a consume does nothing without them.
bool UserPointerConsumeRequested() noexcept;
// The cvar native_consume_user_pointer_tiled, effective only with the one above.
bool UserPointerTiledConsumeRequested() noexcept;
// The cvar native_consume_user_pointer_dirty, effective only with the base cvar.
bool UserPointerDirtyConsumeRequested() noexcept;

// Wrapper entry stride: IndexedUp r1+84 (g188:13050, loaded 260(r1) after the 176-byte frame),
// NonindexedUp r7 (g26:13030). Nested call compares it with cached byte G+0x2E38.
inline constexpr std::uint32_t kIndexedUpStrideSlot = 84;
EntryStride                    UserPointerEntryStride(UserPointerWrapper wrapper, const PPCContext& ctx) noexcept;

std::optional<UserPointerFallback> UserPointerConsumeVerdict(UserPointerWrapper wrapper, const NativeDrawScope& scope, std::uint32_t graphics, const EntryStride& stride, bool diagnostics, bool* tiled = nullptr, bool* dirty = nullptr, bool* vertexFetch = nullptr) noexcept;

bool ConsumeUserPointer(UserPointerWrapper wrapper, const NativeDrawScope& scope, const PPCContext& ctx, bool diagnostics) noexcept;

#if REREVVED_DEVELOPER
struct UserPointerConsumeCounts
{
    std::array<std::uint64_t, kUserPointerWrapperCount>                                           consumed{};
    std::uint64_t                                                                                 consumedTiled            = 0;
    std::uint64_t                                                                                 consumedDirty            = 0;
    std::uint64_t                                                                                 consumedDirtyVertexFetch = 0;
    std::array<std::array<std::uint64_t, kIndexedBufferFallbackCount>, kUserPointerWrapperCount>  fallback{};
    std::array<std::array<std::uint64_t, kUserPointerReservationCount>, kUserPointerWrapperCount> reservation{};
    std::array<std::array<std::uint64_t, 16>, kUserPointerWrapperCount>                           flushDirtyBits{};
    std::array<std::uint64_t, kUserPointerWrapperCount>                                           flushDirtyExact{};
    std::array<std::array<std::uint64_t, kUserPointerDirtyGuardCount>, kUserPointerWrapperCount>  dirtyGuard{};
    std::array<std::array<std::uint64_t, kFetchRouteCount>, kUserPointerWrapperCount>             fetchRoute{};
};

UserPointerConsumeCounts TakeUserPointerConsumeCounts() noexcept;

std::string FormatUserPointerConsumeCounts(const UserPointerConsumeCounts& counts);
#endif

} // namespace rerevved::gpu::guest_d3d
