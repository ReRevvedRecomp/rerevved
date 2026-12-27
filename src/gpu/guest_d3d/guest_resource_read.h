#pragma once

#include "gpu/guest_d3d/guest_bytes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace rerevved::gpu::guest_d3d
{

// Guest D3D resource kinds the mirror registry tracks; a surface is counted only when a lock names it, before the lock core resolves it.
enum class GuestResourceKind : std::uint8_t
{
    Texture,
    VertexBuffer,
    IndexBuffer,
    Surface,
};
inline constexpr std::size_t kGuestResourceKindCount = 4;

// Index object G+0x3094 uses words+0x18/words+0x1C; textures have six fetch words, streams two.
struct GuestResourceBindHint;

// Read in the same step as the bytes a bind returned: those bytes remain what a bind of the same
// read returns while the counter holds `value`.
struct GuestResourceStamp
{
    std::shared_ptr<const std::atomic<std::uint64_t>> counter;
    std::uint64_t                                     value = 0;

    bool Current() const noexcept
    {
        return counter && counter->load(std::memory_order_acquire) == value;
    }
};

struct GuestResourceRead
{
    GuestResourceKind            kind    = GuestResourceKind::Texture;
    std::uint32_t                address = 0, size = 0;
    std::uint32_t                header = 0;
    std::array<std::uint32_t, 6> words{};
    GuestResourceBindHint*       hint  = nullptr;
    GuestResourceStamp*          stamp = nullptr;
};

// Reuse a mirror lookup only for an identical read in the same registry generation while its object is live.
struct GuestResourceBindHint
{
    std::uint64_t                registry = 0, generation = 0, serial = 0;
    std::size_t                  range   = 0;
    bool                         found   = false;
    GuestResourceKind            kind    = GuestResourceKind::Texture;
    std::uint32_t                address = 0, size = 0, header = 0;
    std::array<std::uint32_t, 6> words{};
};

using MirroredResourceQuery = std::function<std::optional<GuestBytes>(const GuestResourceRead&)>;

// For native_frame_timing's split of resolved reads. A read nothing names is Other; Mirror* are a mirror's refreshing reads.
enum class GuestReadSite : std::uint8_t
{
    Other,
    ShaderCode,
    Texture,
    VertexBuffer,
    IndexBuffer,
    MirrorTexture,
    MirrorVertexBuffer,
    MirrorIndexBuffer,
};
inline constexpr std::size_t                                  kGuestReadSiteCount = 8;
inline constexpr std::array<const char*, kGuestReadSiteCount> kGuestReadSiteNames{ "other", "code", "texture", "vertex", "index", "mirror_texture", "mirror_vertex", "mirror_index" };

inline GuestReadSite& CurrentGuestReadSite() noexcept
{
    thread_local GuestReadSite site = GuestReadSite::Other;
    return site;
}

class GuestReadSiteScope
{
public:
    explicit GuestReadSiteScope(GuestReadSite site) noexcept
    : saved(CurrentGuestReadSite())
    {
        CurrentGuestReadSite() = site;
    }

    ~GuestReadSiteScope()
    {
        CurrentGuestReadSite() = saved;
    }

    GuestReadSiteScope(const GuestReadSiteScope&)            = delete;
    GuestReadSiteScope& operator=(const GuestReadSiteScope&) = delete;

private:
    GuestReadSite saved;
};

constexpr GuestReadSite GuestResourceReadSite(GuestResourceKind kind, bool mirror) noexcept
{
    switch (kind)
    {
        case GuestResourceKind::Texture:
            return mirror ? GuestReadSite::MirrorTexture : GuestReadSite::Texture;
        case GuestResourceKind::VertexBuffer:
            return mirror ? GuestReadSite::MirrorVertexBuffer : GuestReadSite::VertexBuffer;
        case GuestResourceKind::IndexBuffer:
            return mirror ? GuestReadSite::MirrorIndexBuffer : GuestReadSite::IndexBuffer;
        default:
            return GuestReadSite::Other;
    }
}

} // namespace rerevved::gpu::guest_d3d
