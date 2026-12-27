// The neutral copyable footprints against what D3D12 reports for the same
// texture, for every format, and against hand-computed layouts.

#include "gpu/native_texture_footprint.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "gpu/d3d12/native_backend_formats.h"
#include "native_plume_backend_probe.h"

#include <Windows.h>
#include <d3d12.h>
#include <format>
#include <wrl/client.h>
#endif

using namespace rerevved::gpu;

namespace
{

NativeTextureDesc Desc(NativeTextureFormat format, std::uint32_t width, std::uint32_t height, std::uint16_t mips = 1, std::uint16_t slices = 1)
{
    NativeTextureDesc desc;
    desc.format    = format;
    desc.width     = width;
    desc.height    = height;
    desc.mipLevels = mips;
    desc.arraySize = slices;
    return desc;
}

} // namespace

TEST_CASE("native_texture_footprint_hand_values", "[ctest][native-texture-footprint]")
{
    UNSCOPED_INFO("an Rgba8 chain pads each row to 256 bytes and each subresource to 512");
    std::vector<NativeTextureFootprint> out;
    std::uint64_t                       total = 0;
    REQUIRE(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 100, 50, 3), 0, 3, 0, out, total) == nullptr);
    REQUIRE(out.size() == 3);
    CHECK(out[0].layout.offset == 0);
    CHECK(out[0].layout.width == 100);
    CHECK(out[0].layout.height == 50);
    CHECK(out[0].layout.rowPitch == 512);
    CHECK(out[0].rowBytes == 400);
    CHECK(out[0].rows == 50);
    // End of mip 0 is 49 * 512 + 400 = 25488; the next placement is 25600.
    CHECK(out[1].layout.offset == 25600);
    CHECK(out[1].layout.width == 50);
    CHECK(out[1].layout.height == 25);
    CHECK(out[1].layout.rowPitch == 256);
    CHECK(out[1].rowBytes == 200);
    // End of mip 1 is 25600 + 24 * 256 + 200 = 31944; the next placement is 32256.
    CHECK(out[2].layout.offset == 32256);
    CHECK(out[2].layout.width == 25);
    CHECK(out[2].layout.height == 12);
    CHECK(out[2].layout.format == NativeTextureFormat::Rgba8);
    CHECK(total == 32256 + 11 * 256 + 100);

    UNSCOPED_INFO("the first footprint keeps the base offset and the total is relative to it");
    REQUIRE(NativeTextureFootprints(Desc(NativeTextureFormat::R8, 10, 4), 0, 1, 1024, out, total) == nullptr);
    CHECK(out[0].layout.offset == 1024);
    CHECK(out[0].layout.rowPitch == 256);
    CHECK(total == 3 * 256 + 10);

    UNSCOPED_INFO("a block-compressed mip counts whole blocks, down to one");
    NativeTextureFootprint one;
    REQUIRE(NativeTextureFootprintOf(Desc(NativeTextureFormat::Bc1, 5, 5, 3), 0, 0, one) == nullptr);
    CHECK(one.rows == 2);
    CHECK(one.rowBytes == 16);
    REQUIRE(NativeTextureFootprintOf(Desc(NativeTextureFormat::Bc3, 5, 5, 3), 2, 0, one) == nullptr);
    CHECK(one.rows == 1);
    CHECK(one.rowBytes == 16);
    UNSCOPED_INFO("a 2x2 block mip has a 4x4 buffer layout but its image extent is 2x2");
    CHECK(one.layout.width == 4);
    CHECK(one.layout.height == 4);
    REQUIRE(NativeTextureFootprintOf(Desc(NativeTextureFormat::Bc1, 4, 4, 3), 1, 0, one) == nullptr);
    CHECK(one.layout.width == 4);
    CHECK(one.layout.height == 4);
    CHECK(one.mipWidth == 2);
    CHECK(one.mipHeight == 2);
    REQUIRE(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 5, 3), 0, 0, one) == nullptr);
    CHECK(one.mipWidth == one.layout.width);
    CHECK(one.mipHeight == one.layout.height);

    UNSCOPED_INFO("later placements are 512-aligned from the base offset, as in D3D12");
    REQUIRE(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 2), 0, 2, 1, out, total) == nullptr);
    CHECK(out[0].layout.offset == 1);
    CHECK(out[1].layout.offset == 513);

    UNSCOPED_INFO("a slice index follows the mips: subresource = mip + slice * mips");
    REQUIRE(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 16, 16, 2, 6), 2 * 5 + 1, 0, one) == nullptr);
    CHECK(one.layout.width == 8);
    CHECK(one.layout.height == 8);

    UNSCOPED_INFO("what a copy cannot honour is refused by name");
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Unknown, 4, 4), 0, 1, 0, out, total)) == "texture footprint format");
    auto sampled        = Desc(NativeTextureFormat::Rgba8, 4, 4);
    sampled.sampleCount = 4;
    CHECK(std::string(NativeTextureFootprints(sampled, 0, 1, 0, out, total)) == "texture footprint multisample");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 4, 2), 2, 0, one)) == "texture footprint range");
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 4, 4, 2), 1, 2, 0, out, total)) == "texture footprint range");
    UNSCOPED_INFO("a depth-stencil texture is refused whatever the subresource");
    for (const std::uint32_t subresource : { 0U, 1U, 2U })
        CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Depth24Stencil8, 4, 4), subresource, 0, one)) == "texture footprint depth plane");

    UNSCOPED_INFO("an impossible chain, size or slice count is refused by name");
    CHECK(NativeTextureMaxMips(1, 1) == 1);
    CHECK(NativeTextureMaxMips(2, 1) == 2);
    CHECK(NativeTextureMaxMips(1280, 720) == 11);
    CHECK(NativeTextureMaxMips(256, 256) == 9);
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 1, 1, 2), 0, 0, one)) == "texture footprint mips");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 4, 4), 0, 0, one)) == "texture footprint mips");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 4, 0), 0, 0, one)) == "texture footprint mips");
    CHECK(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 4, 3), 0, 0, one) == nullptr);
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 0, 4), 0, 0, one)) == "texture footprint size");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 0), 0, 0, one)) == "texture footprint size");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 4, 4, 1, 0), 0, 0, one)) == "texture footprint slices");

    UNSCOPED_INFO("an offset or size that does not fit is refused, not wrapped");
    constexpr std::uint64_t kMax = ~std::uint64_t(0);
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 2), 0, 2, kMax - 511, out, total)) == "texture footprint overflow");
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 2), 0, 2, kMax - 4, out, total)) == "texture footprint overflow");
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 1), 0, 1, kMax - 3, out, total)) == "texture footprint overflow");
    // The 2x2 texture ends 264 bytes past its base: one padded row and one row.
    CHECK(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 1), 0, 1, kMax - 264, out, total) == nullptr);
    CHECK(std::string(NativeTextureFootprints(Desc(NativeTextureFormat::Rgba8, 2, 2, 1), 0, 1, kMax - 263, out, total)) == "texture footprint overflow");
    UNSCOPED_INFO("a width whose row pitch exceeds 32 bits is refused");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Bc3, 0xFFFFFFF0U, 4), 0, 0, one)) == "texture footprint overflow");
    CHECK(std::string(NativeTextureFootprintOf(Desc(NativeTextureFormat::Rgba8, 0x40000000U, 2), 0, 0, one)) == "texture footprint overflow");
}

#if defined(_WIN32)

TEST_CASE("native_texture_footprint_matches_d3d12", "[ctest][native-texture-footprint][native_gpu][timeout-120]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    REQUIRE(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));

    struct Size
    {
        std::uint32_t width, height;
    };

    // Odd, non-multiple-of-four, one-texel and large sizes.
    const Size                                    sizes[]  = { { 1, 1 }, { 3, 5 }, { 4, 4 }, { 5, 7 }, { 17, 1 }, { 1, 33 }, { 64, 64 }, { 100, 50 }, { 255, 129 }, { 257, 3 }, { 1280, 720 } };
    const std::pair<std::uint16_t, std::uint16_t> chains[] = { { 1, 1 }, { 4, 1 }, { 1, 3 }, { 5, 6 } };
    std::size_t                                   compared = 0;
    for (std::size_t index = 1; index < kNativeResourceFormats.size(); ++index)
    {
        const auto format = static_cast<NativeTextureFormat>(index);
        // The depth-stencil plane copy format has no neutral name; the function refuses it.
        if (format == NativeTextureFormat::Depth24Stencil8)
            continue;
        for (const auto [width, height] : sizes)
            for (const auto [requestedMips, slices] : chains)
            {
                // A chain cannot be longer than the size allows.
                const std::uint16_t mips = std::min<std::uint16_t>(requestedMips, NativeTextureMaxMips(width, height));
                // D3D12 creates a block-compressed texture only at a multiple-of-four
                // base size; the neutral rule rounds up for any size.
                const bool block = format == NativeTextureFormat::Bc1 || format == NativeTextureFormat::Bc2 || format == NativeTextureFormat::Bc3;
                if (block && (width % 4 || height % 4))
                    continue;
                const auto desc = Desc(format, width, height, mips, slices);
                INFO(std::format("format {} {}x{} mips {} slices {}", index, width, height, mips, slices));

                D3D12_RESOURCE_DESC description{};
                description.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                description.Width            = width;
                description.Height           = height;
                description.DepthOrArraySize = slices;
                description.MipLevels        = mips;
                description.Format           = kNativeResourceFormats[index].d3d12;
                description.SampleDesc       = { 1, 0 };
                description.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                const UINT count             = UINT(mips) * slices;
                // A base that is not a multiple of 512 shifts later placements with it.
                for (const std::uint64_t base : { std::uint64_t(0), std::uint64_t(1), std::uint64_t(100), std::uint64_t(512), std::uint64_t(4096) })
                {
                    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
                    std::vector<UINT>                               rows(count);
                    std::vector<UINT64>                             rowBytes(count);
                    UINT64                                          total = 0;
                    device->GetCopyableFootprints(&description, 0, count, base, footprints.data(), rows.data(), rowBytes.data(), &total);

                    std::vector<NativeTextureFootprint> mine;
                    std::uint64_t                       mineTotal = 0;
                    REQUIRE(NativeTextureFootprints(desc, 0, count, base, mine, mineTotal) == nullptr);
                    REQUIRE(mine.size() == count);
                    CHECK(mineTotal == total);
                    for (UINT sub = 0; sub < count; ++sub)
                    {
                        INFO("subresource " << sub << " base " << base);
                        CHECK(mine[sub].layout.offset == footprints[sub].Offset);
                        CHECK(mine[sub].layout.width == footprints[sub].Footprint.Width);
                        CHECK(mine[sub].layout.height == footprints[sub].Footprint.Height);
                        // The true mip size is separate from the block-rounded layout extent.
                        CHECK(mine[sub].mipWidth == std::max(width >> (sub % mips), 1U));
                        CHECK(mine[sub].mipHeight == std::max(height >> (sub % mips), 1U));
                        CHECK(mine[sub].layout.depth == footprints[sub].Footprint.Depth);
                        CHECK(mine[sub].layout.rowPitch == footprints[sub].Footprint.RowPitch);
                        CHECK(mine[sub].rows == rows[sub]);
                        CHECK(mine[sub].rowBytes == rowBytes[sub]);
                        // A one-subresource query agrees with the run.
                        NativeTextureFootprint single;
                        REQUIRE(NativeTextureFootprintOf(desc, sub, footprints[sub].Offset, single) == nullptr);
                        CHECK(single.layout.offset == mine[sub].layout.offset);
                        CHECK(single.layout.rowPitch == mine[sub].layout.rowPitch);
                    }
                    ++compared;
                }
            }
    }
    UNSCOPED_INFO("every format, size and chain shape was compared");
    CHECK(compared > 100);
}

#endif
