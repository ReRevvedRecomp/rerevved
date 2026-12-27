#pragma once

#include "guest_api_census.h"
#include "owned_state.h"

#include <cstdint>
#include <optional>

#include <rex/ppc/context.h>

namespace rerevved::gpu::guest_d3d
{

bool ReadOwnedShadowRanges(std::uint32_t graphics, const OwnedRange* ranges, std::size_t count, std::uint8_t* shadow) noexcept;

enum class OwnedWriterKind : std::uint8_t
{
    Scope,
    Release,
};

enum class OwnedDynamic : std::uint8_t
{
    None,
    TextureStage,
    StreamIndex,
};

struct OwnedWriter
{
    OwnedSite       site    = OwnedSite::Snapshot;
    OwnedMask       full    = 0;
    OwnedMask       diff    = 0;
    OwnedWriterKind kind    = OwnedWriterKind::Scope;
    OwnedDynamic    dynamic = OwnedDynamic::None;
};

constexpr std::optional<OwnedWriter> FindOwnedWriter(std::uint32_t address) noexcept
{
    constexpr OwnedMask regs = kOwnedRegisterCells;
    constexpr auto      bit  = [](unsigned cell)
    {
        return OwnedCellBit(cell);
    };
    switch (address)
    {
        case 0x82690B08:
        case 0x826904D0:
            return OwnedWriter{ OwnedSite::SetRenderTarget, 0, bit(kCellTargets) | regs };
        case 0x82690830:
            return OwnedWriter{ OwnedSite::SetDepthStencil, 0, bit(kCellTargets) | regs };
        case 0x8269AF10:
            return OwnedWriter{ OwnedSite::SetTexture, 0, 0, OwnedWriterKind::Scope, OwnedDynamic::TextureStage };
        case 0x8268FB08:
            return OwnedWriter{ OwnedSite::SetStreamSource, 0, 0, OwnedWriterKind::Scope, OwnedDynamic::StreamIndex };
        case 0x8268FCB0:
            return OwnedWriter{ OwnedSite::SetIndices, bit(kCellIndex), 0 };
        case 0x82692C48:
            return OwnedWriter{ OwnedSite::SetVertexShader, bit(kCellVertexShader), 0 };
        case 0x82692948:
            return OwnedWriter{ OwnedSite::SetPixelShader, bit(kCellPixelShader), 0 };
        case 0x82692E60:
        case 0x826946D8:
            return OwnedWriter{ OwnedSite::SetVertexDeclaration, bit(kCellDeclaration), 0 };
        case 0x826903A0:
            return OwnedWriter{ OwnedSite::SetViewport, 0, bit(kCellViewport) | regs };
        case 0x82690138:
            return OwnedWriter{ OwnedSite::ViewportBody, 0, bit(kCellViewport) | regs };
        case 0x8268F9C0:
        case 0x82690440:
            return OwnedWriter{ OwnedSite::ScissorBody, 0, bit(kCellScissor) | regs };
        case 0x826A2970:
            return OwnedWriter{ OwnedSite::Clear, 0, kOwnedAllCells };
        case 0x826A2A98:
            return OwnedWriter{ OwnedSite::ClearInner, 0, kOwnedAllCells };
        case 0x8269E520:
            return OwnedWriter{ OwnedSite::Resolve, 0, kOwnedAllCells };
        // The alternate tiling begin 0x8269D7D8 has no hook; its owned-word effects arrive through the hooked
        // scissor and viewport bodies below it, counted at their sites.
        case 0x8269CE90:
            return OwnedWriter{ OwnedSite::TilingBegin, 0, kOwnedAllCells };
        case 0x8269D320:
            return OwnedWriter{ OwnedSite::TilingEnd, 0, kOwnedAllCells };
        case 0x8269CD20:
            return OwnedWriter{ OwnedSite::SetPredication, 0, kOwnedAllCells };
        case 0x8268CE90:
            return OwnedWriter{ OwnedSite::DeviceReset, 0, kOwnedAllCells };
        case 0x8268CE38:
            return OwnedWriter{ OwnedSite::DeviceRelease, 0, 0, OwnedWriterKind::Release };
        case 0x826A2B58:
        case 0x826A3608:
            return OwnedWriter{ OwnedSite::DrawSink, 0, regs };
        case 0x826A3048:
            return OwnedWriter{ OwnedSite::Lowerer, 0, regs };
        default:
            break;
    }
    if (const auto entry = FindGuestApiEntry(address); entry && entry->role == GuestApiRole::SetRenderState)
        return OwnedWriter{ OwnedSite::RenderState, 0, regs };
    return std::nullopt;
}

class [[nodiscard]] OwnedReleaseScope
{
public:
    OwnedReleaseScope(OwnedSite site, const PPCContext& ctx) noexcept
    : context(ctx)
    , graphics(ctx.r3.u32)
    , site(site)
    {
        if (OwnedStateEnabled()) [[unlikely]]
        {
            active    = true;
            unwinding = std::uncaught_exceptions();
            OwnedStateScopeEnter();
        }
    }

    ~OwnedReleaseScope()
    {
        if (active) [[unlikely]]
        {
            if (context.r3.u32 == 0 && std::uncaught_exceptions() <= unwinding)
                OwnedStateRelease(graphics, site);
            OwnedStateScopeLeave();
        }
    }

    OwnedReleaseScope(const OwnedReleaseScope&)            = delete;
    OwnedReleaseScope& operator=(const OwnedReleaseScope&) = delete;

    void Note(OwnedPath) const noexcept
    {
    }

private:
    const PPCContext& context;
    std::uint32_t     graphics;
    OwnedSite         site;
    bool              active    = false;
    int               unwinding = 0;
};

struct OwnedUnobserved
{
    void Note(OwnedPath) const noexcept
    {
    }
};

// r3 is the device for every address in the table.
template <std::uint32_t Address>
[[nodiscard]] auto ObserveOwnedState(const PPCContext& ctx) noexcept
{
    if constexpr (constexpr auto writer = FindOwnedWriter(Address); writer.has_value())
    {
        if constexpr (writer->kind == OwnedWriterKind::Release)
            return OwnedReleaseScope(writer->site, ctx);
        else
        {
            OwnedMask full = writer->full;
            if constexpr (writer->dynamic == OwnedDynamic::TextureStage)
                full = ctx.r4.u32 < kOwnedTextureStages ? OwnedCellBit(kCellTexture + ctx.r4.u32) : 0;
            else if constexpr (writer->dynamic == OwnedDynamic::StreamIndex)
                full = ctx.r4.u32 < kOwnedStreams ? OwnedCellBit(kCellStream + ctx.r4.u32) : 0;
            return OwnedWriteScope(writer->site, ctx.r3.u32, full, writer->diff);
        }
    }
    else
        return OwnedUnobserved{};
}

// Held by a route hook that is a draw root of its own (called directly by guest code): compares before the
// draw's writes; nested under another root it only counts.
template <std::uint32_t Address>
[[nodiscard]] auto ObserveOwnedRoot(const PPCContext& ctx) noexcept
{
    if constexpr (Address == 0x826A3048)
        return OwnedRootScope(OwnedDrawKind::Lowerer, ctx.r3.u32, static_cast<std::uint32_t>(ctx.lr));
    else if constexpr (Address == 0x826A2B58 || Address == 0x826A3608)
        return OwnedRootScope(OwnedDrawKind::Sink, ctx.r3.u32, static_cast<std::uint32_t>(ctx.lr));
    else
        return OwnedUnobserved{};
}

} // namespace rerevved::gpu::guest_d3d
