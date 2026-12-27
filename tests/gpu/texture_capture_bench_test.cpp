#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/guest_d3d/leader_draw_adapter.h"
#include "gpu/guest_d3d/native_frame_assembler.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_memory_watch.h"
#include "gpu/native_texture_footprint.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/kernel/init.h>
#include <rex/runtime.h>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;
using rex::X_STATUS;

namespace
{

constexpr std::uint32_t kPhysicalHeapBase = 0xA0000000;

// A texture form of the census: format, endian, extent, tiling, mip levels.
struct Form
{
    const char*   name;
    std::uint32_t format, endian, width, height;
    bool          tiled;
    std::uint32_t maxMip;
};

// Forms from the world capture's CPU uploads and creation-only textures:
// linear DXT with packed mips, tiled Rgba8 single level, linear Rgba8 and k_8
// with mips, tiled DXT with mips and a single-level tiled DXT4_5.
constexpr std::array kLinear{
    Form{ "lin_dxt1_512_mips", 18, 1, 512, 512, false, 9 },
    Form{ "lin_dxt23_512_mips", 19, 1, 512, 512, false, 9 },
    Form{ "lin_dxt45_256_mips", 20, 1, 256, 256, false, 8 },
    Form{ "lin_rgba8_256_mips", 6, 2, 256, 256, false, 8 },
    Form{ "lin_k8_512_mips", 2, 0, 512, 512, false, 9 },
};
constexpr std::array kTiled{
    Form{ "til_rgba8_512", 6, 2, 512, 512, true, 0 },
    Form{ "til_dxt1_256x128_mips", 18, 1, 256, 128, true, 8 },
    Form{ "til_dxt23_256_mips", 19, 1, 256, 256, true, 8 },
    Form{ "til_dxt45_128", 20, 1, 128, 128, true, 0 },
    Form{ "til_rgba8_1024x256", 6, 2, 1024, 256, true, 0 },
};

NativeTextureFetch fetchOf(const Form& form, std::uint32_t base, std::uint32_t mips)
{
    const std::uint32_t pitch = (form.width + 31) / 32;
    NativeTextureFetch  words{ 2U | (pitch << 22) | (form.tiled ? 0x80000000U : 0),
                               base | (form.endian << 6) | form.format,
                               (form.width - 1) | ((form.height - 1) << 13),
                               0xD10,
                               form.maxMip << 6,
                               0x200 };
    if (form.maxMip)
        words[5] |= 0x800 | mips;
    return words;
}

struct Texture
{
    NativeTextureFetch        fetch{};
    NativeTextureMemoryRanges ranges;
};

// One frame of new textures: copies of `forms` until about `target` bytes.
struct Frame
{
    std::vector<Texture> textures;
    std::uint32_t        guest = 0, size = 0;
    std::uint64_t        bytes = 0;
};

Frame layOut(rex::memory::Memory& memory, std::span<const Form> forms, std::uint64_t target)
{
    Frame frame;
    // Sizes first, with placeholder addresses; then one allocation holds them all.
    std::vector<std::pair<const Form*, NativeTextureMemoryRanges>> sized;
    std::uint64_t                                                  total = 0, place = 0;
    for (std::size_t i = 0; total < target; ++i)
    {
        const auto&               form = forms[i % forms.size()];
        NativeTextureMemoryRanges ranges;
        std::string               error;
        INFO(error);
        REQUIRE(GetNativeTextureMemoryRanges(fetchOf(form, 0x100000, 0x200000), ranges, error));
        sized.emplace_back(&form, ranges);
        total += ranges.base.size + ranges.mips.size;
        place += ((ranges.base.size + 0xFFFU) & ~0xFFFU) + ((ranges.mips.size + 0xFFFU) & ~0xFFFU);
    }
    auto* heap = memory.LookupHeap(kPhysicalHeapBase);
    frame.size = static_cast<std::uint32_t>((place + 0xFFFFU) & ~0xFFFFU);
    REQUIRE((heap && heap->Alloc(frame.size, 0x10000, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit, rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false, &frame.guest)));
    std::uint32_t physical = memory.GetPhysicalAddress(frame.guest);
    std::uint64_t state    = 0x9E3779B97F4A7C15ULL;
    auto*         bytes    = memory.TranslatePhysical<std::uint8_t*>(physical);
    for (std::uint32_t i = 0; i < frame.size; ++i)
    {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        bytes[i] = std::uint8_t(state);
    }
    for (const auto& [form, ranges] : sized)
    {
        const auto base = physical;
        physical += (ranges.base.size + 0xFFFU) & ~0xFFFU;
        const auto mips = physical;
        physical += (ranges.mips.size + 0xFFFU) & ~0xFFFU;
        Texture     texture{ fetchOf(*form, base, mips), {} };
        std::string error;
        REQUIRE(GetNativeTextureMemoryRanges(texture.fetch, texture.ranges, error));
        REQUIRE((texture.ranges.base.address == base && (!texture.ranges.mips.size || texture.ranges.mips.address == mips)));
        frame.bytes += texture.ranges.base.size + texture.ranges.mips.size;
        frame.textures.push_back(texture);
    }
    return frame;
}

// A guest store to every page of the frame ends its watches, as the loader's
// writes of new textures do.
void touch(rex::memory::Memory& memory, const Frame& frame)
{
    for (std::uint32_t offset = 0; offset < frame.size; offset += 0x1000)
    {
        auto* byte = memory.TranslateVirtual<volatile std::uint8_t*>(frame.guest + offset);
        *byte      = *byte;
    }
}

struct Split
{
    // read is the part of capture spent in the registry's read callback.
    double capture = 0, decode = 0, fill = 0, read = 0;
    // Every filled upload footprint in order, copied outside the timers.
    std::vector<std::uint8_t> uploaded;
};

// One round: every texture is new to a fresh registry, read mirror and cache.
Split round(rex::memory::Memory& memory, const Frame& frame, std::vector<std::uint8_t>& upload, bool shareRead)
{
    using Clock = std::chrono::steady_clock;
    NativeFrameAssemblerConfig config;
    config.watchMirror = [&memory](std::uint32_t address, std::uint32_t length)
    {
        return WatchGuestPhysicalWrites(memory, address, length);
    };
    NativeFrameAssembler assembler(std::move(config));
    GuestResourceMirrors mirrors({ .watch = [&memory](std::uint32_t address, std::uint32_t length)
                                   {
                                       return WatchGuestPhysicalWrites(memory, address, length);
                                   },
                                   .shareRead = shareRead });
    LeaderTextureCache   cache;
    std::uint32_t        header = 0x40000000;
    for (const auto& texture : frame.textures)
    {
        GuestResourceRegistration registration;
        registration.kind      = GuestResourceKind::Texture;
        registration.header    = header += 0x40;
        registration.words     = texture.fetch;
        registration.ranges[0] = { texture.ranges.base.address, texture.ranges.base.size };
        registration.ranges[1] = { texture.ranges.mips.address, texture.ranges.mips.size };
        mirrors.Register(registration);
    }
    Split split;
    // As app.cpp's readBytes: the assembler's resolved read over a guest memory view.
    const GuestResourceMirrors::RangeRead read = [&assembler, &split](std::uint32_t address, std::uint32_t size)
    {
        const auto started = std::chrono::steady_clock::now();
        const auto timed   = [&]
        {
            split.read += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        };
        GuestBytes  bytes;
        std::string error;
        if (!assembler.ReadResolved(address, size, [&]
                                    {
                                        return ViewGuestMemory(address, size, true);
                                    },
                                    bytes,
                                    error))
            bytes = GuestBytes{};
        timed();
        return bytes;
    };
    std::vector<NativeDrawReplayTexture> kept;
    std::size_t                          offset = 0;
    for (const auto& texture : frame.textures)
    {
        const auto        started = Clock::now();
        GuestResourceRead request;
        request.kind                   = GuestResourceKind::Texture;
        request.words                  = texture.fetch;
        request.address                = texture.ranges.base.address;
        request.size                   = texture.ranges.base.size;
        auto                      base = mirrors.Bind(request, read);
        std::optional<GuestBytes> mips;
        if (texture.ranges.mips.size)
        {
            request.address = texture.ranges.mips.address;
            request.size    = texture.ranges.mips.size;
            mips            = mirrors.Bind(request, read);
        }
        const auto captured = Clock::now();
        REQUIRE((base && (!texture.ranges.mips.size || mips)));
        NativeDrawReplayTexture decoded;
        std::string             error;
        INFO(error);
        REQUIRE(cache.Decode(texture.fetch, *base, mips.value_or(GuestBytes{}), decoded, error));
        const auto decodedAt = Clock::now();
        // As NativePlumeExecutor::UploadTexture fills upload memory.
        NativeTextureDesc desc;
        desc.width     = decoded.width;
        desc.height    = decoded.height;
        desc.arraySize = 1;
        desc.mipLevels = static_cast<std::uint16_t>(decoded.mipLevels);
        desc.format    = NativeTextureFormatOf(decoded.format);
        std::vector<NativeTextureFootprint> footprints;
        std::uint64_t                       total = 0;
        REQUIRE(NativeTextureFootprints(desc, 0, decoded.mipLevels, 0, footprints, total) == nullptr);
        offset = (offset + 511) & ~std::size_t(511);
        if (offset + total > upload.size())
            offset = 0;
        auto* const bytes   = upload.data() + offset;
        const auto  payload = decoded.payloadBytes();
        std::memset(bytes, 0, static_cast<std::size_t>(total));
        std::size_t source = 0;
        for (const auto& footprint : footprints)
            for (std::uint32_t row = 0; row < footprint.rows; ++row)
            {
                std::memcpy(bytes + footprint.layout.offset + std::size_t(row) * footprint.layout.rowPitch, payload.data() + source, footprint.rowBytes);
                source += footprint.rowBytes;
            }
        REQUIRE(source == payload.size());
        offset += static_cast<std::size_t>(total);
        const auto filled = Clock::now();
        split.uploaded.insert(split.uploaded.end(), bytes, bytes + total);
        split.capture += std::chrono::duration<double, std::milli>(captured - started).count();
        split.decode += std::chrono::duration<double, std::milli>(decodedAt - captured).count();
        split.fill += std::chrono::duration<double, std::milli>(filled - decodedAt).count();
        kept.push_back(std::move(decoded));
    }
    return split;
}

double median(std::vector<double> values)
{
    std::ranges::sort(values);
    return values[values.size() / 2];
}

void report(const char* set, const Frame& frame, const std::vector<Split>& splits)
{
    std::vector<double> capture, decode, game, fill, read;
    for (const auto& split : splits)
    {
        read.push_back(split.read);
        capture.push_back(split.capture);
        decode.push_back(split.decode);
        game.push_back(split.capture + split.decode);
        fill.push_back(split.fill);
    }
    const double mb = double(frame.bytes) / (1024.0 * 1024.0);
    std::printf("texture_capture_bench set=%s textures=%zu mb=%.2f rounds=%zu capture_ms_per_mb=%.3f read_ms_per_mb=%.3f decode_ms_per_mb=%.3f game_ms_per_mb=%.3f fill_ms_per_mb=%.3f game_ms_frame=%.2f\n",
                set,
                frame.textures.size(),
                mb,
                splits.size(),
                median(capture) / mb,
                median(read) / mb,
                median(decode) / mb,
                median(game) / mb,
                median(fill) / mb,
                median(game));
}

} // namespace

// Bench of what a frame of new textures costs: game-thread capture and
// decode, and the stream thread's upload fill, per MB of guest bytes.
TEST_CASE("texture_capture_bench", "[.][renderer-research][texture-capture-bench][timeout-900]")
{
    rex::Runtime runtime(std::filesystem::path{});
    REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == X_STATUS_SUCCESS);
    auto& memory = *runtime.memory();
    // Two 6 MB sets: about the most new texture bytes a single frame brings
    // in the game's heaviest loads.
    constexpr std::uint64_t   kTarget = 6ULL << 20;
    const Frame               linear  = layOut(memory, kLinear, kTarget);
    const Frame               tiled   = layOut(memory, kTiled, kTarget);
    std::vector<std::uint8_t> upload(std::size_t(64) << 20, 1);
    constexpr int             kRounds = 15;
    // Options off, the untile alone, then both, alternating so machine load
    // falls on every mode alike.
    constexpr std::array<const char*, 3> kModes{ "off", "untile", "untile_share" };
    std::array<std::vector<Split>, 3>    linearSplits, tiledSplits;
    std::vector<std::uint8_t>            offLinear, offTiled;
    for (int i = 0; i < kRounds; ++i)
        for (std::size_t mode = 0; mode < kModes.size(); ++mode)
        {
            SetNativeTextureFastUntile(mode >= 1, 0);
            touch(memory, linear);
            touch(memory, tiled);
            auto a = round(memory, linear, upload, mode == 2);
            auto b = round(memory, tiled, upload, mode == 2);
            // The options must not change one uploaded byte.
            if (!mode)
            {
                offLinear = std::move(a.uploaded);
                offTiled  = std::move(b.uploaded);
                REQUIRE((!offLinear.empty() && !offTiled.empty()));
            }
            else
            {
                INFO("mode " << kModes[mode] << " round " << i);
                REQUIRE((a.uploaded.size() == offLinear.size() && std::memcmp(a.uploaded.data(), offLinear.data(), offLinear.size()) == 0));
                REQUIRE((b.uploaded.size() == offTiled.size() && std::memcmp(b.uploaded.data(), offTiled.data(), offTiled.size()) == 0));
            }
            a.uploaded = {};
            b.uploaded = {};
            if (i)
            {
                linearSplits[mode].push_back(a);
                tiledSplits[mode].push_back(b);
            }
        }
    SetNativeTextureFastUntile(false, 0);
    Frame union_;
    union_.bytes = linear.bytes + tiled.bytes;
    union_.textures.resize(linear.textures.size() + tiled.textures.size());
    for (std::size_t mode = 0; mode < kModes.size(); ++mode)
    {
        std::printf("texture_capture_bench mode=%s\n", kModes[mode]);
        report("linear", linear, linearSplits[mode]);
        report("tiled", tiled, tiledSplits[mode]);
        std::vector<Split> unionSplits;
        for (std::size_t i = 0; i < linearSplits[mode].size(); ++i)
            unionSplits.push_back({ linearSplits[mode][i].capture + tiledSplits[mode][i].capture, linearSplits[mode][i].decode + tiledSplits[mode][i].decode, linearSplits[mode][i].fill + tiledSplits[mode][i].fill, linearSplits[mode][i].read + tiledSplits[mode][i].read });
        report("union", union_, unionSplits);
    }
}
