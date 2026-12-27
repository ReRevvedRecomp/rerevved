#pragma once

#include "label_draw_inputs.h"
#include "native_draw_families.h"
#include "native_frame_assembler.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::array<std::uint32_t, 3> kLabelAttributeOffsets{ 0, 16, 24 };

// Label state follows native_menu_draw.cpp:96-135; 0x2200/0x2202 differ only in
// disabled compare tests.
inline constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 21> kLabelFixedState{ {
    { 0x2001, 0 },
    { 0x200E, 0 },
    { 0x200F, 0x20002000 },
    { 0x2080, 0 },
    { 0x2100, 0xFFFFFF },
    { 0x2101, 0 },
    { 0x2102, 0 },
    { 0x2104, 15 },
    { 0x2113, 0 },
    { 0x2114, 0 },
    { 0x2180, 0x10110201 },
    { 0x2181, 8 },
    { 0x2182, 0x10003 },
    { 0x2201, 0x07060706 },
    { 0x2204, 0x80000 },
    { 0x2205, 0x18000 },
    { 0x2206, 0x43F },
    { 0x2208, 4 },
    { 0x2302, 4 },
    { 0x2307, 0xFF000 },
    { 0x2308, 0xFF100 },
} };

// Masked label: depth off, front stencil equals reference and keeps
// stencil(kGfxDepthControls). World frame 007561C9EFB23973-0 draws key 9E3FD59C
// with refs 1/2.
inline constexpr std::uint32_t kLabelMaskedDepthControl = 0x24F00271;
inline constexpr std::uint32_t kLabelStencilMasks       = 0x00FFFF00;

struct LabelTargetForm
{
    std::uint32_t surfaceInfo = 0, depthInfo = 0, scissor = 0, width = 0, height = 0;
};

inline constexpr LabelTargetForm kLabelPresentedForm{ 0x0A010280, 0x530 };
// The 256x32 single-sample RGBA8 off-screen target (pitch 320, depth 0x7F8)
// the label pair also draws into, with the whole target as viewport and
// window scissor (world harvest key 735031E1).
inline constexpr LabelTargetForm kLabelOffscreenForm{ 0x04000140, 0x7F8, 0x00200100, 256, 32 };
inline constexpr LabelTargetForm kLabelNarrowOffscreenForm{ 0x020000A0, 0x7FC, 0x00200080, 128, 32 };

constexpr const LabelTargetForm* LabelTargetFormFor(std::uint32_t surfaceInfo) noexcept
{
    for (const auto* form : { &kLabelPresentedForm, &kLabelOffscreenForm, &kLabelNarrowOffscreenForm })
        if (form->surfaceInfo == surfaceInfo)
            return form;
    return nullptr;
}

struct LabelDrawShaders
{
    NativeGameplayShaderInterface                presented;
    std::optional<NativeGameplayShaderInterface> offscreen;
};

struct LabelTextureCacheCounters
{
    std::uint64_t identityHits = 0, compareHits = 0, compareBytes = 0;
};

LabelTextureCacheCounters LabelTextureCacheCountersSnapshot() noexcept;
std::string               FormatLabelTextureCacheCounters();

class LabelTextureCache
{
public:
    static constexpr std::size_t kUiEntries = 64;

    LabelTextureCache() = default;

    explicit LabelTextureCache(std::size_t maxEntries) noexcept
    : maxEntries(maxEntries)
    {
    }

    bool Decode(const std::array<std::uint32_t, 6>& fetch, std::span<const std::uint8_t> bytes, NativeDrawReplayTexture& texture, std::string& error, std::span<const std::uint8_t> mips = {});
    bool DecodeShared(const std::array<std::uint32_t, 6>& fetch, const GuestBytes& bytes, const GuestBytes& mips, NativeDrawReplayTexture& texture, std::string& error);

private:
    struct Entry
    {
        std::array<std::uint32_t, 6> fetch{};
        GuestBytes                   base, mips;
        NativeDrawReplayTexture      decoded;
        std::uint64_t                used = 0;
    };

    bool DecodeLocked(const std::array<std::uint32_t, 6>& fetch, std::span<const std::uint8_t> bytes, std::span<const std::uint8_t> mips, const GuestBytes* sharedBytes, const GuestBytes* sharedMips, NativeDrawReplayTexture& texture, std::string& error);

    std::mutex         mutex;
    std::size_t        maxEntries = 1;
    std::vector<Entry> entries;
    std::uint64_t      clock = 0;
};

struct LabelDrawRecipe
{
    NativeDrawReplayRecipe    native;
    std::vector<std::uint8_t> patchedVertexCode, effectiveState;
    NativeDrawReplayTexture   texture;
    NativeDrawReplaySampler   sampler;
};

// Exactly one 2X label catalog entry (sample mask 9), at most one 1X; each must match pinned word
// digests/interface. Other entries fail label_catalog_entry.
bool LoadLabelDrawShaders(const std::filesystem::path& directory, LabelDrawShaders& shaders, std::string& error);
bool LoadLabelDrawShader(const std::filesystem::path& directory, NativeGameplayShaderInterface& shader, std::string& error);
// The fetch's LOD bias has no effect on a single level, and mip filter base map (kBaseMap) samples that level
// like point or linear.
bool DecodeLabelSampler(const std::array<std::uint32_t, 6>& fetch, NativeDrawReplaySampler& sampler, std::string& error);
// Label refusal uses 0x2000/0x2002 fixed-state words or 0x210d stencil mask.
bool                              BuildLabelDrawRecipe(const LabelDrawInputs& inputs, const LabelDrawShaders& shaders, LabelDrawRecipe& recipe, std::string& error, LabelTextureCache* cache = nullptr);
bool                              BuildLabelDraw(const LabelDrawInputs& inputs, const LabelDrawShaders& shaders, NativeDrawReplayRecipe& draw, std::string& detail, LabelTextureCache* cache = nullptr);
inline constexpr std::string_view kLabelFamilyContract = "label.corpus.v1";

bool BuildLabelCorpusDraw(const LabelDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& detail, LabelTextureCache* cache = nullptr);

NativeDrawFamily MakeLabelCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest = kLabelPixelWordDigest);

NativeDrawFamily             MakeLabelDrawFamily(ReadMemory read, std::shared_ptr<const LabelDrawShaders> shaders);
NativeDrawFamilyRegistration LabelDrawFamily();

} // namespace rerevved::gpu::guest_d3d
