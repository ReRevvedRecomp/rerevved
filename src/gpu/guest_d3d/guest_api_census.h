#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lean_hooks.h"

namespace rerevved::gpu::guest_d3d
{

// Roles of the title's statically linked D3D runtime entries; every hook still runs Original.
enum class GuestApiRole : std::uint8_t
{
    Device,
    ResourceCreate,
    Lock,
    Unlock,
    Release,
    SetRenderTarget,
    SetDepthStencil,
    SetTexture,
    SetSamplerState,
    SetStreamSource,
    SetIndices,
    SetVertexShader,
    SetPixelShader,
    SetVertexDeclaration,
    SetShaderConstants,
    SetRenderState,
    Viewport,
    Scissor,
    Clear,
    Draw,
    Resolve,
    Present,
    RingInternal, // ring reservation and PM4 internals
    Other,
};
inline constexpr std::size_t kGuestApiRoleCount = static_cast<std::size_t>(GuestApiRole::Other) + 1;

inline constexpr std::array<std::string_view, kGuestApiRoleCount> kGuestApiRoleNames{
    "device",
    "resource_create",
    "lock",
    "unlock",
    "release",
    "set_render_target",
    "set_depth_stencil",
    "set_texture",
    "set_sampler_state",
    "set_stream_source",
    "set_indices",
    "set_vertex_shader",
    "set_pixel_shader",
    "set_vertex_declaration",
    "set_shader_constants",
    "set_render_state",
    "viewport",
    "scissor",
    "clear",
    "draw",
    "resolve",
    "present",
    "ring_internal",
    "other",
};

struct GuestApiEntry
{
    std::uint32_t    address = 0;
    GuestApiRole     role    = GuestApiRole::Other;
    std::string_view name;
    bool             leaf = false; // a CensusLeaf or RouteLeaf row: see leaf_setter_hooks.h
};

#define GUEST_API_LEAF_Census     false
#define GUEST_API_LEAF_Route      false
#define GUEST_API_LEAF_Raw        false
#define GUEST_API_LEAF_CensusLeaf true
#define GUEST_API_LEAF_RouteLeaf  true
inline constexpr auto kGuestApiEntries = std::to_array<GuestApiEntry>({
#define GUEST_API_ENTRY(address, role, name, hook) { 0x##address, GuestApiRole::role, name, GUEST_API_LEAF_##hook },
#include "guest_api_entries.inc"
#undef GUEST_API_ENTRY
});
#undef GUEST_API_LEAF_Census
#undef GUEST_API_LEAF_Route
#undef GUEST_API_LEAF_Raw
#undef GUEST_API_LEAF_CensusLeaf
#undef GUEST_API_LEAF_RouteLeaf

constexpr std::optional<GuestApiEntry> FindGuestApiEntry(std::uint32_t address) noexcept
{
    for (const auto& entry : kGuestApiEntries)
        if (entry.address == address)
            return entry;
    return std::nullopt;
}

#if REREVVED_DEVELOPER

using GuestApiCounts = std::array<std::uint64_t, kGuestApiRoleCount>;

extern std::atomic<bool>                           guestApiCensusEnabled;
extern std::array<LeanCounter, kGuestApiRoleCount> guestApiCensusCalls;

void           EnableGuestApiCensus(bool enabled) noexcept;
GuestApiCounts TakeGuestApiCounts() noexcept;
std::string    FormatGuestApiCounts(const GuestApiCounts& counts);

// What this thread is doing, for ThreadPcSampler's tag: 0 outside any counted call, the role plus one inside
// one (the innermost), kSampleTagDrawBuild inside a draw family build. Maintained only while the census is on.
inline constexpr std::uint8_t kSampleTagDrawBuild = static_cast<std::uint8_t>(kGuestApiRoleCount + 1);
// Atomic so the stores are never elided or reordered away from the sampler's cross-thread read; relaxed stores
// are plain byte moves on x64, and the constant initializer keeps it a plain TLS byte.
inline thread_local std::atomic<std::uint8_t> guestSampleTag{ 0 };

std::vector<std::string> SampleTagNames();

class [[nodiscard]] SampleTagScope
{
public:
    explicit SampleTagScope(std::uint8_t tag) noexcept
    : previous(guestSampleTag.load(std::memory_order_relaxed))
    {
        guestSampleTag.store(tag, std::memory_order_relaxed);
    }

    ~SampleTagScope()
    {
        guestSampleTag.store(previous, std::memory_order_relaxed);
    }

    SampleTagScope(const SampleTagScope&)            = delete;
    SampleTagScope& operator=(const SampleTagScope&) = delete;

private:
    std::uint8_t previous;
};

// A call made inside another call of its role is part of that call and is not counted again.
inline thread_local std::array<std::uint32_t, kGuestApiRoleCount> guestApiCallDepth{};

class [[nodiscard]] GuestApiCall
{
public:
    explicit GuestApiCall(GuestApiRole role) noexcept
    {
        if (guestApiCensusEnabled.load(std::memory_order_relaxed)) [[unlikely]]
        {
            index = static_cast<std::size_t>(role);
            if (guestApiCallDepth[index]++ == 0)
                LeanAdd(guestApiCensusCalls[index], 1);
            previousTag = guestSampleTag.load(std::memory_order_relaxed);
            guestSampleTag.store(static_cast<std::uint8_t>(index + 1), std::memory_order_relaxed);
        }
    }

    ~GuestApiCall()
    {
        if (index != kGuestApiRoleCount)
        {
            --guestApiCallDepth[index];
            guestSampleTag.store(previousTag, std::memory_order_relaxed);
        }
    }

    GuestApiCall(const GuestApiCall&)            = delete;
    GuestApiCall& operator=(const GuestApiCall&) = delete;

private:
    std::size_t  index       = kGuestApiRoleCount; // not counting
    std::uint8_t previousTag = 0;
};

struct GuestApiUncounted
{
};

template <std::uint32_t Address>
[[nodiscard]] auto CountGuestApiCall() noexcept
{
    if constexpr (constexpr auto entry = FindGuestApiEntry(Address); entry.has_value())
        return GuestApiCall(entry->role);
    else
        return GuestApiUncounted{};
}

#endif

} // namespace rerevved::gpu::guest_d3d
