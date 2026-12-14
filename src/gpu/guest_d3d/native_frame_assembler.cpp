#include "native_frame_assembler.h"

#include "gfx_draw_inputs.h"
#include "label_draw_inputs.h"
#include "leader_draw_adapter.h"
#include "lean_hooks.h"
#include "native_draw_hit.h"
#include "native_draw_profile.h"
#include "resource_mirror_registry.h"
#include "scene_draw_adapter.h"
#include "scene_input_epoch.h"
#include "scene_lane_memo.h"
#include "ui_draw_fast.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <initializer_list>
#include <list>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace rerevved::gpu::guest_d3d
{
namespace
{

using Target = NativeRenderFramePass::Target;

constexpr std::uint32_t kOutputWidth = 1280, kOutputHeight = 720;
// RB_COPY_CONTROL color_clear_enable (bit 8) and depth_clear_enable (bit 9), rex/graphics/registers.h.
constexpr std::uint32_t kCopyClearBits = 0x300;
// A scanout's copy control without clear bits: color 0, sample select k01 (0x40), which Resolve
// (0x8269E520) sets only for a 2X source. The host presents samples 0 and 3.
constexpr std::uint32_t kScanoutControl = 0x00100040;
constexpr std::uint64_t kOutputTexture  = 1;
// RB_COPY_DEST_INFO copy_dest_swap (bit 24), rex/graphics/registers.h. A scanout resolve admits only
// k_8_8_8_8 (format 6 at bit 7) plus it, with no endian swap, number format, exponent bias, array or slice.
constexpr std::uint32_t kScanoutDestSwap = 0x01000000, kScanoutDestForm = 0x300;
// RB_COPY_DEST_PITCH of the title's scanouts: pitch 1280 (bits 0..13), height 720 (bits 16..29).
constexpr std::uint32_t kScanoutDestPitch = 0x02D00500;

// VS digests are of post-fetch-patch words.
struct EndedSetForm
{
    NativeDrawHook   hook;
    std::uint32_t    caller;
    std::string_view vertex, pixel;
};

constexpr std::array<EndedSetForm, 3> kEndedSetForms{ {
    { NativeDrawHook::IndexedUp, kGfxDrawCaller, kGfxVertexWordDigest, kGfxPixelWordDigest },
    { NativeDrawHook::IndexedUp, kGfxDrawCaller, kGfxMenuVertexWordDigest, kGfxMenuPixelWordDigest },
    { NativeDrawHook::NonindexedUp, kLabelDrawCaller, kLabelVertexWordDigest, kLabelPixelWordDigest },
} };

struct PresentedWrite
{
    std::uint32_t                    surface = 0;
    GuestEdramRange                  range;
    std::uint32_t                    right = 0, bottom = 0;
    std::optional<GuestDepthSurface> depth;
};

std::string boundPresentedWrite(const GuestWordReader& read, std::uint32_t g, const GuestTarget& target, const GuestTiling& tiling, PresentedWrite& out)
{
    // PA_SC_WINDOW_OFFSET (G+0x28C0), PA_SC_WINDOW_SCISSOR_BR (G+0x28C8: x
    // bits 0..14, y bits 16..30), and the ended-set path's guards: RB_COLOR_MASK,
    // the conditional and recorded modes, and the occlusion query state.
    std::uint32_t offset = 0, bottomRight = 0, depthControl = 0, colorMask = 0, modes = 0, sampleControl = 0, sampleAddress = 0;
    if (g > UINT32_MAX - 0x3384 || !read(g + 0x28C0, offset) || !read(g + 0x28C8, bottomRight) || !read(g + 0x2934, depthControl) ||
        !read(g + 0x28DC, colorMask) || !read(g + 0x2ABC, modes) || !read(g + 0x2A48, sampleControl) || !read(g + 0x2A4C, sampleAddress))
        return "state_unreadable";
    if (target.colorCount != 1)
        return std::format("color_targets {}", target.colorCount);
    if (offset)
        return std::format("window_offset {:08X}", offset);
    const auto right = bottomRight & 0x7FFF, bottom = (bottomRight >> 16) & 0x7FFF;
    const auto pitch = target.surfaceInfo & 0x3FFF;
    if (right > std::min(pitch, target.surfaceWidth) || bottom > target.surfaceHeight)
        return std::format("window_scissor {}x{} outside surface {}x{} pitch {}", right, bottom, target.surfaceWidth, target.surfaceHeight, pitch);
    if (colorMask >> 4)
        return std::format("color_mask {:#x}", colorMask);
    if (modes & 0x40004000U)
        return std::format("conditional_or_recorded_shader: {:08X}", modes);
    if (sampleControl != 2 || sampleAddress)
        return std::format("query_state: sample_count_ctl {:08X} addr {:08X}", sampleControl, sampleAddress);
    out = { target.surface, target.ranges[0], right, bottom, std::nullopt };
    // RB_DEPTHCONTROL stencil enable (bit 0) or depth write (bit 2).
    if (depthControl & 5)
    {
        GuestDepthSurface depth;
        if (!ReadGuestDepthSurface(read, g, tiling, depth) || depth.tiled)
            return std::format("depth_unreadable: depth_control {:08X}", depthControl);
        out.depth = depth;
    }
    return {};
}

struct DraftLight
{
    const void*                            owner  = nullptr;
    NativeDrawHook                         hook   = NativeDrawHook::IndexedBuffer;
    std::uint32_t                          caller = 0, stack = 0;
    std::array<std::uint32_t, 8>           arguments{};
    bool                                   admitted = false;
    std::optional<Target>                  decoded;
    std::optional<Target>                  route;
    std::optional<std::uint32_t>           depthBase;
    bool                                   endedSetWrite = false;
    std::optional<GuestTiling>             tiling;
    GuestTarget                            target;
    bool                                   mapped    = false;
    bool                                   deferred  = false;
    bool                                   building  = false;
    bool                                   depthView = false;
    std::uint64_t                          needs     = 0;
    std::optional<PresentedWrite>          presentedWrite;
    std::optional<NativeDrawReplayScissor> overwrite;
    std::optional<GuestTiling>             overwriteTiling;
};

static_assert(std::is_trivially_destructible_v<DraftLight> && std::is_copy_assignable_v<DraftLight>, "a storage-owning member belongs in DraftHeavy");

struct DraftHeavy
{
    std::string                                      detail;
    NativeDrawReplayRecipe                           draw;
    std::string                                      presentedWriteRefusal;
    std::shared_ptr<const NativeDrawReplayAdmission> admitted;
    std::shared_ptr<const NativeDrawReplayRecipe>    refused;

    bool direct() const noexcept
    {
        return admitted || refused;
    }

    const NativeDrawReplayRecipe& recipe() const noexcept
    {
        return admitted ? admitted->Recipe() : refused ? *refused
                                                       : draw;
    }

    void dropRecipe() noexcept
    {
        draw = {};
        admitted.reset();
        refused.reset();
    }
};

struct Draft
{
    DraftLight light;
    DraftHeavy heavy;

    bool Matches(const void* assembler, const NativeDrawSubmission& submission) const noexcept
    {
        return light.owner == assembler && light.hook == submission.hook && light.caller == submission.caller &&
               light.stack == submission.stack && light.arguments == submission.arguments;
    }
};

thread_local Draft draft;
thread_local bool  draftClean = true;

// A recipe byte-identical to this owns nothing; one differing only in padding reads as dirty and
// takes the full reset.
const NativeDrawReplayRecipe kDefaultRecipe{};

// Keeping an untouched recipe avoids destroying and rebuilding its 32 texture slots per draw.
std::atomic<bool>       keepUntouchedRecipe{ true };
std::atomic<bool>       verifyPerturbForTest{ false };
std::atomic<bool>       preparePerturbForTest{ false };
std::atomic<int>        prepareFailForTest{ 0 };
std::atomic<bool>       uiCheckPerturbForTest{ false };
std::atomic<void (*)()> uiFallbackHookForTest{ nullptr };

void resetDraft(Draft& value) noexcept
{
    std::destroy_at(&value);
    std::construct_at(&value);
}

bool heavyIsDefault(const DraftHeavy& heavy) noexcept
{
    return heavy.detail.empty() && heavy.presentedWriteRefusal.empty() && !heavy.direct() && std::memcmp(&heavy.draw, &kDefaultRecipe, sizeof(NativeDrawReplayRecipe)) == 0;
}

#if REREVVED_DEVELOPER
const GuestTarget             kDefaultTarget{};
const NativeDrawReplaySampler kDefaultSampler{};
const NativeDrawReplayTexture kDefaultTexture{};

bool targetIsDefault(const GuestTarget& value) noexcept
{
    const GuestTarget& fresh = kDefaultTarget;
    return value.native == fresh.native && value.surface == fresh.surface && value.colorInfo == fresh.colorInfo && value.surfaceInfo == fresh.surfaceInfo &&
           value.surfaceWidth == fresh.surfaceWidth && value.surfaceHeight == fresh.surfaceHeight && value.surfacePitch == fresh.surfacePitch && !value.tiling &&
           value.slot == fresh.slot && value.colorCount == fresh.colorCount && value.surfaces == fresh.surfaces && value.ranges == fresh.ranges;
}

bool lightIsDefault(const DraftLight& value) noexcept
{
    return !value.owner && value.hook == NativeDrawHook::IndexedBuffer && !value.caller && !value.stack && value.arguments == std::array<std::uint32_t, 8>{} && !value.admitted &&
           !value.decoded && !value.route && !value.depthBase && !value.endedSetWrite && !value.tiling && targetIsDefault(value.target) && !value.mapped && !value.deferred &&
           !value.building && !value.depthView && !value.needs && !value.presentedWrite && !value.overwrite &&
           !value.overwriteTiling;
}

bool samplerIsDefault(const NativeDrawReplaySampler& value) noexcept
{
    const NativeDrawReplaySampler& fresh = kDefaultSampler;
    return value.minLinear == fresh.minLinear && value.magLinear == fresh.magLinear && value.mipLinear == fresh.mipLinear && value.anisotropy == fresh.anisotropy &&
           value.address == fresh.address && value.border == fresh.border && value.minLod == fresh.minLod && value.maxLod == fresh.maxLod && value.mipBias == fresh.mipBias;
}

bool textureIsDefault(const NativeDrawReplayTexture& value) noexcept
{
    const NativeDrawReplayTexture& fresh = kDefaultTexture;
    return value.bytes.empty() && value.width == fresh.width && value.height == fresh.height && value.format == fresh.format && value.swizzle == fresh.swizzle &&
           value.mipLevels == fresh.mipLevels && value.dimension == fresh.dimension && !value.sharedBytes && value.frameTextureId == fresh.frameTextureId && !value.textureVersion;
}

bool recipeIsDefault(const NativeDrawReplayRecipe& value) noexcept
{
    const auto& fresh = kDefaultRecipe;
    const bool  owned = value.sourcePath.empty() && value.outputPath.empty() && value.vertexShaderDxil.empty() && value.pixelShaderDxil.empty() && value.vertexData.empty() &&
                        !value.sharedVertexData && value.indices.empty() && !value.sharedIndices && value.vertexConstants.empty() && value.pixelConstants.empty() &&
                        value.sharedConstants.empty() && value.initialSample0.empty() && value.initialSample1.empty() && value.samplers.empty() &&
                        !value.sharedVertexShaderDxil && !value.sharedPixelShaderDxil && !value.shaderVersion;
    const bool  state = value.schemaVersion == fresh.schemaVersion && value.clearColor == fresh.clearColor && value.blend == fresh.blend && value.extraTargets == fresh.extraTargets &&
                        value.targetFormat == fresh.targetFormat && value.extraTargetCount == fresh.extraTargetCount && value.depthOnly == fresh.depthOnly &&
                        value.maskUnboundTargets == fresh.maskUnboundTargets && value.userClipPlane == fresh.userClipPlane && samplerIsDefault(value.sampler);
    const bool  shape = value.width == fresh.width && value.height == fresh.height && value.sampleCount == fresh.sampleCount && value.sampleMask == fresh.sampleMask &&
                        value.vertexStrideBytes == fresh.vertexStrideBytes && value.vertexAttributeCount == fresh.vertexAttributeCount && value.indexCount == fresh.indexCount &&
                        value.textureMask == fresh.textureMask && value.vertexShaderHash == fresh.vertexShaderHash && value.pixelShaderHash == fresh.pixelShaderHash;
    const bool  fixed = value.viewport.x == fresh.viewport.x && value.viewport.y == fresh.viewport.y && value.viewport.width == fresh.viewport.width &&
                        value.viewport.height == fresh.viewport.height && value.viewport.minDepth == fresh.viewport.minDepth && value.viewport.maxDepth == fresh.viewport.maxDepth &&
                        value.scissor.left == fresh.scissor.left && value.scissor.top == fresh.scissor.top && value.scissor.right == fresh.scissor.right &&
                        value.scissor.bottom == fresh.scissor.bottom && value.depth.enabled == fresh.depth.enabled && value.depth.writeEnabled == fresh.depth.writeEnabled &&
                        value.depth.compare == fresh.depth.compare && value.depth.initialClear == fresh.depth.initialClear && value.depth.initialSamples.empty() &&
                        value.rasterizer.cull == fresh.rasterizer.cull && value.rasterizer.frontCounterClockwise == fresh.rasterizer.frontCounterClockwise &&
                        value.rasterizer.depthClip == fresh.rasterizer.depthClip && value.stencil.enabled == fresh.stencil.enabled &&
                        value.stencil.reference == fresh.stencil.reference && value.stencil.readMask == fresh.stencil.readMask && value.stencil.writeMask == fresh.stencil.writeMask &&
                        value.stencil.front.compare == fresh.stencil.front.compare && value.stencil.front.fail == fresh.stencil.front.fail &&
                        value.stencil.front.depthFail == fresh.stencil.front.depthFail && value.stencil.front.pass == fresh.stencil.front.pass &&
                        value.stencil.back.compare == fresh.stencil.back.compare && value.stencil.back.fail == fresh.stencil.back.fail &&
                        value.stencil.back.depthFail == fresh.stencil.back.depthFail && value.stencil.back.pass == fresh.stencil.back.pass;
    return owned && state && shape && fixed && std::ranges::all_of(value.textures, textureIsDefault);
}

void checkDraftDefault(const Draft& value) noexcept
{
    if (!lightIsDefault(value.light) || !value.heavy.detail.empty() || !value.heavy.presentedWriteRefusal.empty() || value.heavy.direct() || !recipeIsDefault(value.heavy.draw))
        std::abort();
}
#endif

void spendDraft(Draft& value) noexcept
{
    if (keepUntouchedRecipe.load(std::memory_order_relaxed) && heavyIsDefault(value.heavy))
    {
        value.light = DraftLight{};
#if REREVVED_DEVELOPER
        if (!LeanHooksEnabled())
            checkDraftDefault(value);
#endif
    }
    else
        resetDraft(value);
}

// Valid only for a lane root: BeginLane requires a clean draft and writes only the light members, so
// the heavy part is still the default one and is not compared.
void spendLaneDraft(Draft& value) noexcept
{
    if (!keepUntouchedRecipe.load(std::memory_order_relaxed))
    {
        resetDraft(value);
        return;
    }
    static const DraftLight fresh{};
    auto&                   light = value.light;
    light.owner                   = fresh.owner;
    light.hook                    = fresh.hook;
    light.caller                  = fresh.caller;
    light.stack                   = fresh.stack;
    light.arguments               = fresh.arguments;
    light.decoded                 = fresh.decoded;
    light.tiling                  = fresh.tiling;
    light.target                  = fresh.target;
    light.mapped                  = fresh.mapped;
    light.building                = fresh.building;
    light.depthView               = fresh.depthView;
    light.needs                   = fresh.needs;
    light.admitted                = fresh.admitted;
#if REREVVED_DEVELOPER
    if (!LeanHooksEnabled())
        checkDraftDefault(value);
#endif
}

// The previous Began's target and tiling decode at device `g`, with every word it read (sorted and
// unique). The decode reads nothing else, so it holds while those words are unchanged.
struct TargetDecode
{
    std::uint32_t                                        g = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
    bool                                                 decoded = false, mapped = false;
    GuestTarget                                          target;
    std::optional<GuestTiling>                           tiling;
};

thread_local std::optional<TargetDecode> targetDecode;

bool wordsUnchanged(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& words, const GuestWordReader& read, const NativeFrameAssemblerConfig::TargetView& view) noexcept
{
    try
    {
        std::uint32_t                 base = 1;
        std::span<const std::uint8_t> page;
        for (const auto& [address, value] : words)
        {
            std::uint32_t word = 0;
            if (!view)
            {
                if (!read(address, word))
                    return false;
            }
            else
            {
                if ((address & 0xFFF) > 0xFFC)
                    return false;
                if ((address & ~0xFFFU) != base)
                {
                    base = address & ~0xFFFU;
                    page = view(base, 0x1000);
                    if (page.size() != 0x1000)
                        return false;
                }
                const auto* bytes = page.data() + (address - base);
                word              = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
            }
            if (word != value)
                return false;
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool wordsUnchangedByRange(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& words, const GuestWordReader& read, const NativeFrameAssemblerConfig::TargetView& view, std::span<const std::uint8_t> (*direct)(std::uint32_t, std::uint32_t)) noexcept
{
    if (!view)
    {
        NoteSceneLaneMemo(SceneLaneMemo::TargetRange, false);
        return wordsUnchanged(words, read, view);
    }
    try
    {
        for (std::size_t first = 0; first < words.size();)
        {
            const auto base = words[first].first & ~0xFFFU;
            auto       last = first;
            while (last < words.size() && (words[last].first & ~0xFFFU) == base)
            {
                if ((words[last].first & 0xFFF) > 0xFFC)
                {
                    NoteSceneLaneMemo(SceneLaneMemo::TargetRange, false);
                    return false;
                }
                // The memo keeps its words ascending; any other order is read as the chain reads it.
                if (last > first && words[last].first <= words[last - 1].first)
                {
                    NoteSceneLaneMemo(SceneLaneMemo::TargetRange, false);
                    return wordsUnchanged(words, read, view);
                }
                ++last;
            }
            // A pair that cannot be viewed whole is read a page at a time below, with the same answer.
            if (last < words.size() && (words[last].first & ~0xFFFU) == base + 0x1000)
            {
                auto end = last;
                while (end < words.size() && (words[end].first & ~0xFFFU) == base + 0x1000 && (words[end].first & 0xFFF) <= 0xFFC && (end == last || words[end].first > words[end - 1].first))
                    ++end;
                if (end == words.size() || (words[end].first & ~0xFFFU) != base + 0x1000)
                {
                    const auto                    begin = words[first].first, size = words[end - 1].first + 4 - begin;
                    std::span<const std::uint8_t> pair;
                    try
                    {
                        pair = direct ? direct(begin, size) : view(begin, size);
                    }
                    catch (...)
                    {
                        pair = {};
                    }
                    if (pair.size() == size)
                    {
                        for (auto i = first; i < end; ++i)
                        {
                            const auto* at = pair.data() + (words[i].first - begin);
                            if (((std::uint32_t(at[0]) << 24) | (std::uint32_t(at[1]) << 16) | (std::uint32_t(at[2]) << 8) | at[3]) != words[i].second)
                            {
                                NoteSceneLaneMemo(SceneLaneMemo::TargetRange, true);
                                return false;
                            }
                        }
                        first = end;
                        continue;
                    }
                }
            }
            const auto begin = words[first].first, size = words[last - 1].first + 4 - begin;
            const auto bytes = direct ? direct(begin, size) : view(begin, size);
            if (bytes.size() != size)
            {
                NoteSceneLaneMemo(SceneLaneMemo::TargetRange, false);
                return false;
            }
            for (auto i = first; i < last; ++i)
            {
                const auto* at = bytes.data() + (words[i].first - begin);
                if (((std::uint32_t(at[0]) << 24) | (std::uint32_t(at[1]) << 16) | (std::uint32_t(at[2]) << 8) | at[3]) != words[i].second)
                {
                    NoteSceneLaneMemo(SceneLaneMemo::TargetRange, true);
                    return false;
                }
            }
            first = last;
        }
        NoteSceneLaneMemo(SceneLaneMemo::TargetRange, true);
        return true;
    }
    catch (...)
    {
        NoteSceneLaneMemo(SceneLaneMemo::TargetRange, false);
        return false;
    }
}

struct TileBackground
{
    std::uint32_t                tile = 0;
    std::uint32_t                slot = 0;
    NativeRenderFramePass::Clear clear;
};

// Recorded recipes are immutable and shared; refused admission keeps raw
// storage so frame validation reports the error.
struct SharedDraw
{
    std::shared_ptr<const NativeDrawReplayAdmission> admitted;
    std::shared_ptr<const NativeDrawReplayRecipe>    raw;

    const NativeDrawReplayRecipe& recipe() const noexcept
    {
        return admitted ? admitted->Recipe() : *raw;
    }
};

SharedDraw shareDraw(NativeDrawReplayRecipe&& recipe)
{
    SharedDraw  draw;
    std::string error;
    if (!TryAdmitNativeDrawReplayRecipe(recipe, draw.admitted, error))
        draw.raw = std::make_shared<const NativeDrawReplayRecipe>(std::move(recipe));
    return draw;
}

// A pass holds admitted owners until a raw draw joins it, which turns the whole pass to raw
// recipes: a pass never mixes the two.
void addDraw(NativeRenderFramePass& pass, const SharedDraw& draw)
{
    if (draw.admitted && pass.draws.empty())
    {
        pass.admittedDraws.push_back(draw.admitted);
        return;
    }
    for (const auto& admitted : pass.admittedDraws)
        pass.draws.push_back(admitted->Recipe());
    pass.admittedDraws.clear();
    pass.draws.push_back(draw.recipe());
}

struct SourceContent
{
    std::vector<NativeRenderFramePass::Clear> clears;
    std::vector<SharedDraw>                   draws;
    std::uint32_t                             depthEdramBase = kNoDepthEdramBase;
    std::optional<GuestDepthSurface>          depthSurface;
    std::optional<GuestTiling>                tiling;
    std::uint32_t                             clearedSlots = 0;
    bool                                      depthCleared = false;
    // The clear defined these planes of its depth surface; host depth starts
    // at the far clear, so only then may a draw test them.
    bool                                   depthDefined = false, stencilDefined = false;
    std::vector<TileBackground>            backgrounds;
    std::uint32_t                          resolvedTile = 0, resolvedSlots = 0;
    std::optional<NativeDrawReplayScissor> defined;
    // resolveGraph appends draws only while a lineage's clears and backgrounds
    // stay unchanged; copies preserve lineage.
    std::uint64_t lineage         = 0;
    std::uint32_t backgroundEdits = 0;
    std::uint64_t needs           = 0;
};

struct Work
{
    std::uint64_t                               sequence = 0;
    SharedDraw                                  draw;
    Target                                      target;
    std::optional<NativeRenderFramePass::Clear> clear;
    std::optional<GuestResolveCopy>             resolve;
    std::shared_ptr<const SourceContent>        source;
    std::uint32_t                               slot  = 0;
    std::uint64_t                               needs = 0;
};

std::uint64_t needsOf(const Work& item)
{
    return item.resolve ? (item.source ? item.source->needs : 0) : item.needs;
}

struct TiledScanout
{
    GuestTiling                               tiling;
    Target                                    target;
    std::uint32_t                             destBase = 0, destInfo = 0;
    std::uint64_t                             end         = 0;
    std::uint64_t                             watchedFrom = 0;
    std::uint32_t                             received    = 0;
    std::string                               overwriter;
    std::vector<NativeRenderFramePass::Clear> backgrounds;
};

// A swap presents only its own epoch's record.
struct ScanoutRecord
{
    std::uint32_t                base        = 0;
    std::uint64_t                end         = 0;
    std::uint64_t                watchedFrom = 0;
    std::optional<std::uint32_t> destInfo;
    std::string                  overwriter;
};

struct DisplayedImage
{
    ScanoutRecord                              scanout;
    std::optional<std::array<std::uint8_t, 4>> swizzle;
    std::array<std::uint32_t, 256>             gamma{};
};

struct GuestWrite
{
    std::uint64_t number = 0, begin = 0, end = 0;
};

struct Epoch
{
    NativeFrameCoverage            coverage;
    std::vector<Work>              work;
    std::uint64_t                  firstSequence = 0, lastSequence = 0;
    std::optional<std::thread::id> thread;
    std::string                    failure, firstRejection;
    bool                           frontbuffer = false;
    std::optional<TiledScanout>    tiled;
    std::optional<ScanoutRecord>   scanout;
    std::optional<std::uint64_t>   tiledClear;
    std::optional<GuestTiling>     tiledClearTiling;
    bool                           clearSkipped = false;

    struct RejectedClear
    {
        std::uint32_t base = 0;
        std::string   rejection;
    };

    std::vector<RejectedClear> rejectedClears;

    struct HeldWrites
    {
        PresentedWrite write;
        std::string    failure;
    };

    std::optional<HeldWrites> presentedWrites;
    std::uint64_t             heldFrom = 0;

    bool Skipped() const
    {
        return clearSkipped || std::any_of(coverage.skipped.begin(), coverage.skipped.end(), [](std::uint64_t count)
                                           {
                                               return count != 0;
                                           });
    }
};

// Off-screen clear/draw content replays in each resolve frame across segments,
// terminals, swaps. Any operation on another target ends it, because EDRAM
// ranges may alias.
struct RenderSource
{
    std::optional<Target>          target;
    bool                           initialized = false, partial = false;
    std::shared_ptr<SourceContent> content;
};

struct EndedSet
{
    GuestTarget                      target;
    std::optional<GuestDepthSurface> depth;
};

struct Submitted
{
    std::uint64_t work  = 0;
    std::uint64_t first = 0, last = 0;
    std::uint64_t fence = 0;
};

void assign(std::string& target, const char* text) noexcept
{
    try
    {
        target = text;
    }
    catch (...)
    {
        target.clear();
    }
}

// Only NoNativeRoute may skip a raster draw; other refusals carry guest effects
// or unknown behavior.
bool rasterOnly(NativeDrawReason reason) noexcept
{
    return reason == NativeDrawReason::NoNativeRoute;
}

std::string threadName(std::thread::id id)
{
    std::ostringstream text;
    text << id;
    return text.str();
}

// The host replays k_2_10_10_10 and k_16_16 only depth-free, and a family builds such a draw only
// from shaders specialized for that format.
bool fitsTarget(const NativeDrawReplayRecipe& draw)
{
    const auto extras = std::span(draw.extraTargets).first(std::min<std::size_t>(draw.extraTargetCount, draw.extraTargets.size()));
    const bool color  = draw.targetFormat == NativeDrawReplayTargetFormat::Rgba8 ||
                        ((draw.targetFormat == NativeDrawReplayTargetFormat::Rgb10a2 || draw.targetFormat == NativeDrawReplayTargetFormat::Rg16Snorm) &&
                         !draw.depth.enabled && !draw.depth.writeEnabled && !draw.stencil.enabled && !draw.extraTargetCount);
    return draw.schemaVersion == 2 && draw.width > 0 && draw.height > 0 && (draw.sampleCount == 1 || draw.sampleCount == 4) && color &&
           draw.initialSample0.empty() &&
           draw.initialSample1.empty() && draw.depth.initialSamples.empty() && draw.extraTargetCount <= draw.extraTargets.size() &&
           std::all_of(extras.begin(), extras.end(), [](const NativeDrawReplayExtraTarget& extra)
                       {
                           return extra.format == NativeDrawReplayTargetFormat::Rgba8 || extra.format == NativeDrawReplayTargetFormat::Rgb10a2;
                       });
}

bool presentable(const Target& target)
{
    return target.width == kOutputWidth && target.height == kOutputHeight && target.sampleCount == 4 &&
           target.format == NativeDrawReplayTargetFormat::Rgba8 && target.extraColorTargets == 0;
}

std::optional<NativeDrawReplayScissor> overwrittenRect(const NativeDrawReplayRecipe& draw, const NativeFrameDrawCover& cover)
{
    using Factor        = NativeDrawReplayBlendFactor;
    const auto& blend   = draw.blend;
    const auto& covered = cover.rect;
    const auto  factors = [&](Factor source, Factor destination)
    {
        return blend.sourceColor == source && blend.destinationColor == destination && blend.colorOp == NativeDrawReplayBlendOp::Add &&
               blend.sourceAlpha == source && blend.destinationAlpha == destination && blend.alphaOp == NativeDrawReplayBlendOp::Add;
    };
    const auto opaque  = !blend.enabled || factors(Factor::One, Factor::Zero) || (cover.alphaOne && factors(Factor::SourceAlpha, Factor::InverseSourceAlpha));
    const auto samples = draw.sampleCount == 4 ? 9U : 1U;
    if (!opaque || draw.depthOnly || draw.depth.enabled || draw.stencil.enabled || blend.alphaToCoverage || blend.logicOpEnabled ||
        blend.writeMask != 0x0F || draw.extraTargetCount || (draw.sampleMask & samples) != samples)
        return std::nullopt;
    const NativeDrawReplayScissor rect{ std::max({ covered.left, draw.scissor.left, 0 }),
                                        std::max({ covered.top, draw.scissor.top, 0 }),
                                        std::min({ covered.right, draw.scissor.right, static_cast<std::int32_t>(draw.width) }),
                                        std::min({ covered.bottom, draw.scissor.bottom, static_cast<std::int32_t>(draw.height) }) };
    if (rect.right <= rect.left || rect.bottom <= rect.top)
        return std::nullopt;
    return rect;
}

bool tilesCoverScreen(const GuestTiling& tiling)
{
    if (!tiling.Maps() || !tiling.screenWidth || !tiling.screenHeight)
        return false;
    std::uint64_t area = 0;
    for (std::uint32_t i = 0; i < tiling.count; ++i)
    {
        const auto& rect = tiling.rects[i];
        if (rect.x0 >= rect.x1 || rect.y0 >= rect.y1 || rect.x1 > tiling.screenWidth || rect.y1 > tiling.screenHeight)
            return false;
        for (std::uint32_t j = 0; j < i; ++j)
        {
            const auto& other = tiling.rects[j];
            if (rect.x0 < other.x1 && other.x0 < rect.x1 && rect.y0 < other.y1 && other.y0 < rect.y1)
                return false;
        }
        area += std::uint64_t(rect.x1 - rect.x0) * (rect.y1 - rect.y0);
    }
    return area == std::uint64_t(tiling.screenWidth) * tiling.screenHeight;
}

std::string tiledClearForm(const GuestClear& clear)
{
    const auto& tiling = clear.tiling;
    const auto& rect   = clear.clear.rectangle;
    if (!tiling.Maps())
        return std::format("tiled_count {}", tiling.count);
    if (tiling.predicateMask != 3)
        return std::format("tiled_predicate {:#x}", tiling.predicateMask);
    if (!tilesCoverScreen(tiling))
        return "tiled_rects";
    if (rect.left || rect.top || rect.right != static_cast<std::int32_t>(tiling.screenWidth) ||
        rect.bottom != static_cast<std::int32_t>(tiling.screenHeight))
        return std::format("tiled_rect {},{},{},{}", rect.left, rect.top, rect.right, rect.bottom);
    if (!clear.target.tiling)
        return "tiled_target_unmapped";
    return {};
}

std::string targetText(const Target& target)
{
    return std::format("{}x{}x{} f{} base {:03X} depth {} mrt {}",
                       target.width,
                       target.height,
                       target.sampleCount,
                       static_cast<unsigned>(target.format),
                       target.edramBase,
                       target.depthEdramBase == kNoDepthEdramBase ? std::string("none") : std::format("{:03X}", target.depthEdramBase),
                       target.extraColorTargets + 1);
}

std::string clearText(const GuestClear& clear)
{
    const auto& rect = clear.clear.rectangle;
    return std::format("index {:x} flags {:x} predicate {} rect {},{},{},{} cds {}{}{} target {} depth {} tiling {} mask {:x}",
                       clear.index,
                       clear.flags,
                       clear.predicate,
                       rect.left,
                       rect.top,
                       rect.right,
                       rect.bottom,
                       int(clear.clear.color),
                       int(clear.clear.depth),
                       int(clear.clear.stencil),
                       targetText(clear.target.native),
                       clear.depth ? std::format("{:03X} {}x{}x{}", clear.depth->edramBase, clear.depth->width, clear.depth->height, clear.depth->sampleCount) : std::string("none"),
                       clear.tiling.Active() ? clear.tiling.count : 0,
                       clear.tiling.predicateMask);
}

std::string copyText(const GuestTarget& target, const GuestResolveCopy& copy)
{
    return std::format("slot {} control {:08X} rect {},{},{},{} point {},{} dest {:08X} info {:08X} source {}",
                       target.slot,
                       copy.copyControl,
                       copy.rectX,
                       copy.rectY,
                       copy.rectX + copy.rectWidth,
                       copy.rectY + copy.rectHeight,
                       copy.destX,
                       copy.destY,
                       copy.destBase,
                       copy.destInfo,
                       targetText(target.native));
}

std::string failed(std::initializer_list<std::pair<bool, const char*>> conditions)
{
    std::string names;
    for (const auto& [holds, name] : conditions)
        if (holds)
            names += (names.empty() ? "" : "+") + std::string(name);
    return names;
}

bool coversEveryTile(const GuestTiling& tiling)
{
    if (!tiling.predicated)
        return true;
    if (!tiling.Maps())
        return false;
    for (std::uint32_t i = 0; i < tiling.count; ++i)
        if (((tiling.predicateMask >> (2 * i)) & 3) != 3)
            return false;
    return true;
}

bool sameShape(const Target& left, const Target& right)
{
    return left.width == right.width && left.height == right.height && left.sampleCount == right.sampleCount &&
           left.format == right.format && left.extraColorTargets == right.extraColorTargets && left.extraFormats == right.extraFormats;
}

bool sameStorage(const Target& left, const Target& right)
{
    return left.edramBase == right.edramBase && left.format == right.format && left.extraColorTargets == right.extraColorTargets &&
           left.extraFormats == right.extraFormats && left.extraEdramBases == right.extraEdramBases;
}

NativeDrawReplayScissor scissorOf(const GuestRect& rect)
{
    return { static_cast<std::int32_t>(rect.x0), static_cast<std::int32_t>(rect.y0), static_cast<std::int32_t>(rect.x1), static_cast<std::int32_t>(rect.y1) };
}

std::array<float, 4> clearWordColor(std::uint32_t word, NativeDrawReplayTargetFormat format)
{
    if (format == NativeDrawReplayTargetFormat::Rgb10a2)
        return { float(word & 1023) / 1023.0F, float((word >> 10) & 1023) / 1023.0F, float((word >> 20) & 1023) / 1023.0F, float(word >> 30) / 3.0F };
    return { float(word & 255) / 255.0F, float((word >> 8) & 255) / 255.0F, float((word >> 16) & 255) / 255.0F, float(word >> 24) / 255.0F };
}

// SDK render_target_cache.cpp PerformTransfersAndResolveClears: RGBA bytes
// red-up; depth upper 24 bits via UNorm24To32, low 8 stencil. RGBA8 ignores
// RB_COLOR_CLEAR_LO, upper 64bpp half.
NativeRenderFramePass::Clear scanoutClear(const GuestResolveCopy& copy, const GuestRect& rect)
{
    NativeRenderFramePass::Clear clear;
    clear.rectangle = scissorOf(rect);
    clear.color = clear.depth = clear.stencil = true;
    for (std::uint32_t i = 0; i < 4; ++i)
        clear.colorValue[i] = float((copy.colorClear >> (8 * i)) & 0xFF) * (1.0F / 255.0F);
    const auto depth   = (copy.depthClear >> 8) & 0xFFFFFF;
    clear.depthValue   = float(depth + (depth >> 23)) * (1.0F / float(1 << 24));
    clear.stencilValue = static_cast<std::uint8_t>(copy.depthClear & 0xFF);
    return clear;
}

// k_2_10_10_10 and k_16_16 take the words of their guest destination formats 7 and 31.
GuestResolvePacking colorPacking(NativeDrawReplayTargetFormat format, bool words)
{
    switch (format)
    {
        case NativeDrawReplayTargetFormat::Rgb10a2:
            return GuestResolvePacking::Color2101010Words;
        case NativeDrawReplayTargetFormat::Rg16Snorm:
            return GuestResolvePacking::Float16x2Words;
        default:
            return words ? GuestResolvePacking::Color8888Words : GuestResolvePacking::HostRgba8;
    }
}

// A clear value as the host target holds it: Rg16Snorm stores a 32nd of the
// k_16_16 value, clamped to the fixed-point range.
NativeRenderFramePass::Clear hostClear(NativeRenderFramePass::Clear clear, NativeDrawReplayTargetFormat format)
{
    if (format == NativeDrawReplayTargetFormat::Rg16Snorm)
        for (auto& value : clear.colorValue)
            value = std::clamp(value / 32.0F, -1.0F, 1.0F);
    return clear;
}

NativeGuestWordPacking framePacking(GuestResolvePacking packing)
{
    switch (packing)
    {
        case GuestResolvePacking::Color8888Words:
            return NativeGuestWordPacking::Color8888;
        case GuestResolvePacking::Color2101010Words:
            return NativeGuestWordPacking::Color2101010;
        case GuestResolvePacking::Depth24Stencil8Words:
            return NativeGuestWordPacking::Depth24Stencil8;
        case GuestResolvePacking::Float16x2Words:
            return NativeGuestWordPacking::Float16x2;
        default:
            return NativeGuestWordPacking::None;
    }
}

std::uint32_t word(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() != 4)
        throw std::runtime_error("solid_panel_stride_extent");
    return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
}

bool selectOutput(const NativeFrameSwap& swap, std::array<std::uint8_t, 4>& swizzle, std::string& error)
{
    const auto format = swap.fetch[1] & 0x3FU;
    const auto width = (swap.fetch[2] & 0x1FFFU) + 1U, height = ((swap.fetch[2] >> 13) & 0x1FFFU) + 1U;
    if ((swap.fetch[0] & 3U) != 2U || format != 6 || swap.textureFormat != 6 || swap.colorSpace != 0 ||
        (swap.fetch[1] & 0xFFFFF000U) != swap.frontbufferPhysical || width != swap.width || height != swap.height)
    {
        error = "swap_frontbuffer_fetch_mismatch";
        return false;
    }
    if (swap.width != kOutputWidth || swap.height != kOutputHeight)
    {
        error = std::format("swap_frontbuffer_extent_unsupported: {}x{}", swap.width, swap.height);
        return false;
    }
    if (const auto endian = (swap.fetch[1] >> 6) & 3U; endian != 0)
    {
        error = std::format("swap_frontbuffer_endian_unsupported: {}", endian);
        return false;
    }
    for (std::size_t component = 0; component < swizzle.size(); ++component)
    {
        swizzle[component] = static_cast<std::uint8_t>((swap.fetch[3] >> (1U + 3U * component)) & 7U);
        if (swizzle[component] > 5)
        {
            error = "swap_frontbuffer_swizzle_unsupported";
            return false;
        }
    }
    return true;
}

// The host presents the target itself, not the frontbuffer bytes the guest
// resolve wrote. A scanout resolve's red/blue swap stored the target's X in
// byte 2 and Z in byte 0, so the fetch's X and Z selectors read them swapped.
void composeScanoutSwap(std::uint32_t destInfo, std::array<std::uint8_t, 4>& swizzle)
{
    if (!(destInfo & kScanoutDestSwap))
        return;
    for (auto& component : swizzle)
        if (component == 0 || component == 2)
            component = static_cast<std::uint8_t>(2 - component);
}

// Resolve extent bounds GetResolveInfo (src/graphics/util/draw.cpp): full 32x32
// destination pitch/height tiles, 8 array slices. Depth writes 32 bits;
// unlisted formats use widest 128 bits.
std::uint64_t resolveDestEnd(const GuestResolveCopy& copy)
{
    std::uint64_t bytes = 16;
    switch ((copy.destInfo >> 7) & 0x3F)
    {
        case 2:
        case 8:
        case 9: // k_8, k_8_A, k_8_B
            bytes = 1;
            break;
        case 3:
        case 4:
        case 5:
        case 10:
        case 15:
        case 24:
        case 30: // 16-bit formats
            bytes = 2;
            break;
        case 6:
        case 7:
        case 14:
        case 16:
        case 17:
        case 25:
        case 31:
        case 36:
        case 50:
        case 54:
        case 55:
        case 56: // 32-bit formats
            bytes = 4;
            break;
        case 26:
        case 32:
        case 37: // k_16_16_16_16, k_16_16_16_16_FLOAT, k_32_32_FLOAT
            bytes = 8;
            break;
        default:
            break;
    }
    if ((copy.copyControl & 7) >= 4)
        bytes = 4;
    const auto tiles = [](std::uint64_t value)
    {
        return (value + 31) & ~std::uint64_t(31);
    };
    const std::uint64_t pitch = std::max<std::uint64_t>(copy.destPitch & 0x3FFF, std::uint64_t(copy.destX) + copy.rectWidth);
    const std::uint64_t rows  = std::max<std::uint64_t>((copy.destPitch >> 16) & 0x3FFF, std::uint64_t(copy.destY) + copy.rectHeight);
    return copy.destBase + tiles(pitch) * tiles(rows) * bytes * ((copy.destInfo & 8) ? 8 : 1);
}

struct PendingImage
{
    std::uint64_t                            mark = 0, begin = 0, end = 0;
    std::shared_ptr<const GuestResolveImage> image;
    bool                                     taking = false;
    std::shared_ptr<const IHeldGuestImage>   held;
    std::uint64_t                            heldBytes = 0;
    bool                                     dropped   = false;
};

struct ClaimedImage
{
    std::uint64_t                          mark = 0;
    std::shared_ptr<const IHeldGuestImage> held;
};

// Mirror bytes are written only under the map lock and when no reader shares
// the range.
using MirrorKey = std::pair<std::uint32_t, std::uint32_t>;

struct MirroredRead
{
    std::shared_ptr<std::vector<std::uint8_t>> bytes;
    std::list<MirrorKey>::iterator             order;
    std::uint64_t                              id = 0, writes = 0, swap = 0;
    std::uint32_t                              equalRun = 0, armAfter = 1;
    bool                                       watched = false;
};

constexpr std::uint32_t kMirrorArmAfterLimit = 64;
constexpr std::size_t   kMirrorSweepPops     = 16;

constexpr std::size_t               kPendingImages = 256;
constexpr std::chrono::milliseconds kResolvedWait{ 2000 };

void overlayImage(const GuestResolveImage& image, std::uint64_t begin, std::vector<std::uint8_t>& bytes)
{
    const auto copy = [&](std::uint64_t offset, std::uint64_t length)
    {
        const auto from = std::max<std::uint64_t>(image.physical + offset, begin);
        const auto to   = std::min<std::uint64_t>(image.physical + offset + length, begin + bytes.size());
        if (from < to)
            std::memcpy(bytes.data() + (from - begin), image.bytes.data() + (from - image.physical), to - from);
    };
    if (image.runs.empty())
        copy(0, image.bytes.size());
    for (const auto& run : image.runs)
        copy(run.offset, run.length);
}

void appendWork(std::vector<NativeRenderFramePass>& passes, Work& item)
{
    auto* back = passes.empty() ? nullptr : &passes.back();
    if (!back || back->target != item.target || (item.clear && back->DrawCount()))
    {
        NativeRenderFramePass pass;
        pass.target                      = item.target;
        pass.preservePreviousAttachments = back && back->target == item.target;
        pass.presented                   = true;
        passes.push_back(std::move(pass));
        back = &passes.back();
    }
    if (item.clear)
        back->clears.push_back(*item.clear);
    else
        addDraw(*back, item.draw);
}

constexpr std::uint64_t kGraphTextureBase = std::uint64_t(1) << 62;
constexpr std::uint64_t kChainEndTexture = kGraphTextureBase - 1, kChainEndKey = ~std::uint64_t(0);

NativeRenderFramePass sourcePass(const Work& item, std::optional<std::size_t> continueFrom, std::uint64_t textureId, NativeRenderFrameTexture& texture)
{
    const auto&           copy   = *item.resolve;
    const auto&           source = *item.source;
    NativeRenderFramePass pass;
    pass.target                = item.target;
    pass.target.depthEdramBase = source.depthEdramBase;
    if (continueFrom)
    {
        pass.preservePreviousAttachments = true;
        for (auto draw = source.draws.begin() + static_cast<std::ptrdiff_t>(*continueFrom); draw != source.draws.end(); ++draw)
            addDraw(pass, *draw);
    }
    else
    {
        pass.clears = source.clears;
        for (const auto& background : source.backgrounds)
            pass.clears.push_back(background.clear);
        for (const auto& draw : source.draws)
            addDraw(pass, draw);
    }
    NativeRenderFrameResolve resolve;
    resolve.textureId = textureId;
    resolve.width     = copy.rectWidth;
    resolve.height    = copy.rectHeight;
    resolve.sourceX   = copy.rectX;
    resolve.sourceY   = copy.rectY;
    // Samples follow the copy's select: k0 {0,0}, k1 {3,3}, k01 {0,3}
    // (guest 2X sample 1 is host sample 3, sample mask 9).
    const auto select = (copy.copyControl >> 4) & 7;
    resolve.samples   = select == 1 ? std::array<std::uint32_t, 2>{ 3, 3 } : select == 4 ? std::array<std::uint32_t, 2>{ 0, 3 }
                                                                                         : std::array<std::uint32_t, 2>{ 0, 0 };
    auto format       = NativeDrawReplayTextureFormat::Rgba8;
    if (source.tiling)
    {
        resolve.depth       = item.slot == kGuestDepthSlot;
        resolve.colorTarget = resolve.depth ? 0 : item.slot;
    }
    resolve.guestWords = framePacking(copy.packing);
    if (resolve.guestWords != NativeGuestWordPacking::None)
        format = NativeDrawReplayTextureFormat::R32Uint;
    pass.resolves.push_back(resolve);
    texture = { textureId, copy.rectWidth, copy.rectHeight, format };
    return pass;
}

NativeRenderFrameTexture surfaceImport(const Work& item)
{
    const auto&              copy    = *item.resolve;
    const auto               packing = framePacking(copy.packing);
    NativeRenderFrameTexture texture{ ResolveSurfaceTexture(item.sequence), copy.rectWidth, copy.rectHeight, packing == NativeGuestWordPacking::None ? NativeDrawReplayTextureFormat::Rgba8 : NativeDrawReplayTextureFormat::R32Uint, ResolveSurfaceKey(item.sequence), true };
    texture.importedWords = packing;
    return texture;
}

void declareSurfaces(NativeRenderFrame& frame, const ResolveSurfaceRegistry* surfaces)
{
    if (!surfaces)
        return;
    for (const auto& pass : frame.passes)
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
            for (const auto& texture : pass.Draw(index).textures)
                if (IsResolveSurfaceTexture(texture.frameTextureId) && std::none_of(frame.textures.begin(), frame.textures.end(), [&](const NativeRenderFrameTexture& declared)
                                                                                    {
                                                                                        return declared.id == texture.frameTextureId;
                                                                                    }))
                    if (auto import = surfaces->Import(texture.frameTextureId))
                    {
                        frame.typedGuestWords |= import->importedWords != NativeGuestWordPacking::None;
                        frame.textures.push_back(std::move(*import));
                    }
}

bool resolveFrame(const Work& item, NativeRenderFrame& frame, bool identity, std::string& error, const ResolveSurfaceRegistry* surfaces = nullptr)
{
    NativeRenderFrameTexture texture;
    frame.passes.push_back(sourcePass(item, std::nullopt, item.sequence, texture));
    texture.persistentKey = (std::uint64_t(item.resolve->destBase) << 32) | item.sequence;
    frame.textures.push_back(std::move(texture));
    frame.outputTextureId     = item.sequence;
    frame.retainOnly          = true;
    frame.returnRawOutput     = true;
    frame.identityAttachments = identity;
    if (const auto surface = surfaces ? surfaces->FrameSurface(item.sequence, item.sequence) : std::nullopt)
        frame.surfaces.push_back(*surface);
    declareSurfaces(frame, surfaces);
    return BatchNativeRenderFrame(frame, error) && ValidateNativeRenderFrame(frame, error);
}

} // namespace

void SetNativeDraftKeepUntouchedRecipeForTest(bool keep) noexcept
{
    keepUntouchedRecipe.store(keep, std::memory_order_relaxed);
}

void SetNativeHitDirectVerifyPerturbForTest(bool perturb) noexcept
{
    verifyPerturbForTest.store(perturb, std::memory_order_relaxed);
}

void SetNativePreparePerturbForTest(bool perturb) noexcept
{
    preparePerturbForTest.store(perturb, std::memory_order_relaxed);
}

void SetNativePrepareFailForTest(int count) noexcept
{
    prepareFailForTest.store(count, std::memory_order_relaxed);
}

void SetUiHitCheckBeginPerturbForTest(bool perturb) noexcept
{
    uiCheckPerturbForTest.store(perturb, std::memory_order_relaxed);
}

void SetUiCaptureFallbackHookForTest(void (*hook)()) noexcept
{
    uiFallbackHookForTest.store(hook, std::memory_order_relaxed);
}

struct NativeFrameAssembler::State
{
    NativeFrameAssemblerConfig config;
    mutable std::mutex         mutex;
    Epoch                      epoch;
    std::uint64_t              epochs = 0, lastSwap = 0, lastFence = 0;
    // Highest sequence closed by a swap; a later record at or below it crossed one.
    std::uint64_t                closedSequence  = 0;
    std::uint64_t                recorded        = 0;
    unsigned                     diagnosticDraws = 0;
    std::uint64_t                opMark          = 0;
    std::uint64_t                recordedMark    = 0;
    std::atomic<std::uint64_t>   directHits{ 0 };
    std::atomic<std::uint64_t>   offWorkerHits{ 0 };
    bool                         splitPrepare = false;
    RenderSource                 source;
    std::optional<std::uint32_t> mainBase;
    // Guest writes GuestWrote reported, not yet applied to the scanouts. The
    // memory access handler holds the global memory lock while reporting, and
    // the assembler arms notices under `mutex`, so reports take only this lock.
    std::mutex              writesMutex;
    std::vector<GuestWrite> writes;
    std::uint64_t           writeCount = 0;
    bool                    writesLost = false;
    // A swap without presented work leaves it on screen, so it must name the same unwritten
    // frontbuffer with the same interpretation.
    std::optional<DisplayedImage> displayed;
    std::optional<std::uint32_t>  mainDepthBase;
    // A tiled scanout leaves the presented EDRAM as a cleared tile 0 beside tile-1 content until a full
    // clear; a tiled MRT pass sets it too, since its storage may alias the presented EDRAM.
    bool                           tilingUndefined    = false;
    bool                           undefinedByScanout = false;
    bool                           depthUndefined = false, stencilUndefined = false;
    std::string                    colorAliased, depthAliased;
    std::optional<GuestEdramRange> mainRange, mainDepthRange;
    bool                           presentedWork = false;
    std::optional<EndedSet>        endedSet;
    std::optional<std::string>     failure;
    std::atomic<bool>              stopped{ false };
    std::mutex                     swapMutex;
    // Eager flush helper: the highest posted mark, under flushMutex, which is
    // never held across FlushThrough.
    std::mutex              flushMutex;
    std::condition_variable flushWake;
    std::uint64_t           flushMark = 0, flushEpoch = 0;
    std::uint64_t           postedMark = 0, postedEpoch = 0;
    bool                    flushStop   = false;
    bool                    flushExited = false;
    std::condition_variable flushExit;
    std::thread             flushThread;
    // The helper runs and is not stopping; set under flushMutex, so `bury` never reads the thread object
    // the destructor joins.
    bool                                                flushRunning = false;
    std::vector<std::shared_ptr<const IHeldGuestImage>> graveyard;
    std::size_t                                         buryingCount = 0;
    std::deque<Submitted>                               submitted;
    // Off-screen resolves, in op-mark order, whose images guest memory may not hold yet: the ledger
    // writes one only when it releases its span, and draws after the resolve may already sample the destination.
    std::vector<PendingImage>           pendingImages;
    std::unique_ptr<GuestReadTemplates> readTemplates = std::make_unique<GuestReadTemplates>();
    std::condition_variable             imageTaken;
    std::size_t                         heldImages = 0;
    std::uint64_t                       heldBytes  = 0;
    // Under imageDebtMutex: failures recorded without a bound ledger debt, added to the ledger's count.
    std::uint64_t                unboundImageFailures = 0;
    std::mutex                   imageWritesMutex;
    completion::GuestImageWrites imageWrites;
    // Under imageDebtMutex, which only a debt leaf lock nests in.
    std::mutex                                imageDebtMutex;
    std::weak_ptr<completion::GuestImageDebt> imageDebt;
    std::mutex                                readMirrorMutex;
    std::map<MirrorKey, MirroredRead>         readMirror;
    std::list<MirrorKey>                      readMirrorOrder;
    std::uint64_t                             readMirrorIds         = 0;
    bool                                      failMirrorOrderInsert = false;
    std::uint64_t                             readMirrorSwaps       = 0;
    // The largest size ever mirrored; no entry reaches further past its start.
    std::size_t                               readMirrorLongest  = 0;
    std::uint32_t                             hostWritesInFlight = 0;
    std::shared_ptr<std::atomic<std::size_t>> readMirrorLive     = std::make_shared<std::atomic<std::size_t>>(0);
    NativeFrameAssembler::ReadMirrorStats     readMirrorStats;
    std::array<std::uint64_t, 4>              smallReads{}, smallBytes{};

    // Caller holds readMirrorMutex.
    void touchMirror(MirroredRead& entry) noexcept
    {
        entry.swap = readMirrorSwaps;
        readMirrorOrder.splice(readMirrorOrder.end(), readMirrorOrder, entry.order);
    }

    void sweepReadMirror()
    {
        std::lock_guard lock(readMirrorMutex);
        const auto      swaps = ++readMirrorSwaps;
        for (std::size_t pops = 0; pops < kMirrorSweepPops && !readMirrorOrder.empty(); ++pops)
        {
            const auto found = readMirror.find(readMirrorOrder.front());
            if (found != readMirror.end() && swaps - found->second.swap < config.mirroredReadIdleSwaps)
                break;
            readMirrorOrder.pop_front();
            if (found != readMirror.end())
                readMirror.erase(found);
        }
    }

    // Caller holds readMirrorMutex.
    void mirrorWritten(std::uint64_t begin, std::uint64_t end) noexcept
    {
        // Small mirrored reads multiply the entries; only those starting within
        // the longest mirrored size before the write can overlap it.
        const auto first = std::min<std::uint64_t>(begin - std::min<std::uint64_t>(begin, readMirrorLongest), UINT32_MAX);
        for (auto it = readMirror.lower_bound({ std::uint32_t(first), 0 }); it != readMirror.end() && it->first.first < end; ++it)
        {
            auto& [key, entry] = *it;
            if (!(begin < std::uint64_t(key.first) + key.second))
                continue;
            ++entry.writes;
            entry.equalRun = 0;
            if (std::exchange(entry.watched, false))
                entry.armAfter = std::min(entry.armAfter * 2, kMirrorArmAfterLimit);
        }
    }

    void retireImage(std::uint64_t mark) noexcept
    {
        std::lock_guard lock(imageDebtMutex);
        if (const auto debt = imageDebt.lock())
            debt->Retire(mark);
    }

    void failImage(std::uint64_t mark) noexcept
    {
        std::lock_guard lock(imageDebtMutex);
        if (const auto debt = imageDebt.lock())
            debt->Failed(mark);
        else
            ++unboundImageFailures;
    }

    std::uint64_t imageFailures() noexcept
    {
        std::lock_guard lock(imageDebtMutex);
        const auto      debt = imageDebt.lock();
        return unboundImageFailures + (debt ? debt->Failures() : 0);
    }

    // Caller holds mutex.
    void pendingImageEnded(const PendingImage& image)
    {
        retireImage(image.mark);
        {
            std::lock_guard lock(readMirrorMutex);
            mirrorWritten(image.begin, image.end);
            if (image.image)
                mirrorWritten(image.image->physical, std::uint64_t(image.image->physical) + image.image->bytes.size());
        }
        if (config.resourceWritten)
        {
            config.resourceWritten(image.begin, image.end, true);
            if (image.image)
                config.resourceWritten(image.image->physical, std::uint64_t(image.image->physical) + image.image->bytes.size(), true);
        }
    }

    completion::GuestImageWrites writesGate()
    {
        std::lock_guard lock(imageWritesMutex);
        return imageWrites;
    }

    struct Released
    {
        std::vector<std::shared_ptr<const IHeldGuestImage>> images;
    };

    // Caller holds mutex. With room reserved in `released` the last reference moves there, so a large
    // free runs outside the lock; without room it dies here. Never throws.
    void releaseHeld(PendingImage& image, Released* released = nullptr) noexcept
    {
        if (!image.held)
            return;
        if (released && released->images.size() < released->images.capacity())
        {
            released->images.push_back(std::move(image.held));
        }
        image.held.reset();
        --heldImages;
        heldBytes -= image.heldBytes;
        image.heldBytes = 0;
        if (config.surfaces)
            config.surfaces->SetHeldBytes(heldBytes);
    }

    // Caller holds mutex. Claims chosen and older overlaps in op order; later writes never land under
    // older. Never claim registry-queued drops: a dropping store may already have landed.
    std::vector<ClaimedImage> claimHeld(const std::function<bool(const PendingImage&)>& chosen, const PendingImage& writing = {})
    {
        const auto                       dropping = config.surfaces ? config.surfaces->PendingDrops() : std::vector<std::uint64_t>{};
        std::vector<const PendingImage*> written;
        if (writing.mark)
            written.push_back(&writing);
        std::vector<bool> claim(pendingImages.size());
        for (bool grew = true; grew;)
        {
            grew = false;
            for (std::size_t i = 0; i < pendingImages.size(); ++i)
            {
                const auto& image = pendingImages[i];
                if (claim[i] || !image.held || std::ranges::find(dropping, image.mark) != dropping.end())
                    continue;
                if (!chosen(image) && std::none_of(written.begin(), written.end(), [&](const PendingImage* later)
                                                   {
                                                       return later->mark > image.mark && later->begin < image.end && image.begin < later->end;
                                                   }))
                    continue;
                claim[i] = true;
                written.push_back(&image);
                grew = true;
            }
        }
        std::vector<ClaimedImage> claimed;
        for (std::size_t i = 0; i < pendingImages.size(); ++i)
            if (claim[i])
            {
                auto& image = pendingImages[i];
                claimed.push_back({ image.mark, image.held });
                releaseHeld(image);
                image.taking = true;
            }
        return claimed;
    }

    std::vector<completion::GuestImageTake> encodeClaimed(const std::vector<ClaimedImage>& claimed)
    {
        std::vector<completion::GuestImageTake> takes;
        for (const auto& image : claimed)
        {
            completion::GuestImageTake take;
            try
            {
                take = image.held->Encode();
            }
            catch (...)
            {
                take.error = "held_image_encode_threw";
            }
            if (!take.image && take.error.empty())
                take.error = "held_image_encode_failed";
            takes.push_back(std::move(take));
        }
        {
            std::lock_guard lock(mutex);
            for (std::size_t i = 0; i < claimed.size(); ++i)
                if (const auto found = std::ranges::find(pendingImages, claimed[i].mark, &PendingImage::mark); found != pendingImages.end())
                {
                    if (takes[i].image)
                        found->image = std::make_shared<const GuestResolveImage>(*takes[i].image);
                    found->taking = false;
                }
        }
        imageTaken.notify_all();
        return takes;
    }

    // Caller holds no assembler locks.
    void writeHeld(const std::function<bool(const PendingImage&)>& chosen, bool forLock)
    {
        const auto gate = writesGate();
        if (!gate)
            return;
        gate([&](const completion::GuestImageWriter& write)
             {
                 std::vector<ClaimedImage> claimed;
                 {
                     std::lock_guard lock(mutex);
                     claimed = claimHeld(chosen);
                 }
                 if (claimed.empty())
                     return;
                 const auto  takes  = encodeClaimed(claimed);
                 std::size_t landed = 0;
                 for (std::size_t i = 0; i < claimed.size(); ++i)
                 {
                     bool written = false;
                     try
                     {
                         written = takes[i].image && write(*takes[i].image);
                     }
                     catch (...)
                     {
                         failImage(claimed[i].mark);
                         throw;
                     }
                     landed += written;
                     if (!written)
                     {
                         failImage(claimed[i].mark);
                         std::lock_guard lock(mutex);
                         if (!failure && config.mode != NativeDrawMode::Census)
                             failure = std::format("held_image_unwritten: op mark {}{}", claimed[i].mark, takes[i].error.empty() ? "" : ": " + takes[i].error);
                     }
                     imageEnded(claimed[i].mark, written);
                 }
                 if (config.surfaces)
                     forLock ? config.surfaces->CountLockReadbacks(landed) : config.surfaces->CountFlushes(landed);
             });
    }

    // Caller holds no assembler lock. The flush helper destroys `released` while its queue has room; with
    // no helper, once it is stopping, beyond the bound or on any failure, the calling thread does. Never throws.
    void bury(Released& released) noexcept
    {
        if (released.images.empty())
            return;
        bool queued = false;
        try
        {
            std::lock_guard lock(flushMutex);
            const auto      count = released.images.size();
            if (flushRunning && !flushStop && graveyard.size() + buryingCount + count <= NativeFrameAssembler::kDroppedImages)
            {
                // Room first, so the moves below cannot fail halfway.
                graveyard.reserve(graveyard.size() + count);
                std::ranges::move(released.images, std::back_inserter(graveyard));
                queued = true;
            }
        }
        catch (...)
        {
        }
        if (queued)
            flushWake.notify_all();
        released = {};
    }

    // Destroys its images after the scope's locks, declared before them.
    struct Burier
    {
        State&   owner;
        Released released;

        ~Burier()
        {
            owner.bury(released);
        }
    };

    void settle(const ResolveSurfaceLockRanges* locked) noexcept
    {
        try
        {
            if (!config.surfaces)
                return;
            const auto marked = [](const std::vector<std::uint64_t>& marks)
            {
                return [&marks](const PendingImage& image)
                {
                    return std::find(marks.begin(), marks.end(), image.mark) != marks.end();
                };
            };
            // Under mutex with the drops' removal, so a claim sees each
            // dropped image either queued or gone.
            ResolveSurfaceRegistry::Endings endings;
            Released                        released;
            {
                std::lock_guard lock(mutex);
                try
                {
                    released.images.reserve(heldImages);
                }
                catch (...)
                {
                }
                endings            = config.surfaces->TakeEndings();
                const auto dropped = marked(endings.dropped);
                std::erase_if(pendingImages, [&](PendingImage& image)
                              {
                                  if (!dropped(image))
                                      return false;
                                  // The drop settles the mark first, before any release a close could see, under this mutex; the
                                  // debt's leaf lock nests inside it as in pendingImageEnded.
                                  retireImage(image.mark);
                                  if (!image.held)
                                  {
                                      image.dropped = true;
                                      return false;
                                  }
                                  releaseHeld(image, &released);
                                  pendingImageEnded(image);
                                  return true;
                              });
            }
            bury(released);
            if (!endings.dropped.empty())
                imageTaken.notify_all();
            if (!endings.owed.empty())
                writeHeld(marked(endings.owed), false);
            if (locked)
            {
                const auto marks = config.surfaces->LockedMarks(*locked);
                if (!marks.empty())
                    writeHeld(marked(marks), true);
            }
        }
        catch (...)
        {
            std::lock_guard lock(mutex);
            if (!failure && config.mode != NativeDrawMode::Census)
                failure = "held_image_settle_failed";
        }
    }

    void flushHeld(std::uint64_t begin, std::uint64_t end)
    {
        writeHeld(
            [&](const PendingImage& image)
            {
                return image.begin < end && begin < image.end;
            },
            false);
    }

    bool heldAt(std::uint64_t mark)
    {
        std::lock_guard lock(mutex);
        const auto      found = std::ranges::find(pendingImages, mark, &PendingImage::mark);
        return found != pendingImages.end() && found->held;
    }

    bool droppingAt(std::uint64_t mark)
    {
        if (!config.surfaces)
            return false;
        {
            std::lock_guard lock(mutex);
            const auto      found = std::ranges::find(pendingImages, mark, &PendingImage::mark);
            if (found == pendingImages.end())
                return false;
            if (found->dropped)
                return true;
        }
        const auto dropping = config.surfaces->PendingDrops();
        return std::ranges::find(dropping, mark) != dropping.end();
    }

    std::optional<std::string> pendingImagesFull() const
    {
        if (pendingImages.size() < kPendingImages)
            return std::nullopt;
        return std::format("resolve_images_unwritten: {} off-screen resolves await the ledger", pendingImages.size());
    }

    // Retired resolve guest bytes serve later reads; stop mirror watching
    // before those reads see them. Only a skipped image ends its surface,
    // because guest memory kept older bytes.
    void imageEnded(std::uint64_t mark, bool written)
    {
        retireImage(mark);
        Burier          burier{ *this, {} };
        std::lock_guard lock(mutex);
        try
        {
            burier.released.images.reserve(1);
        }
        catch (...)
        {
        }
        std::erase_if(pendingImages, [&](PendingImage& image)
                      {
                          if (image.mark != mark)
                              return false;
                          releaseHeld(image, &burier.released);
                          pendingImageEnded(image);
                          return true;
                      });
        if (written && config.surfaces)
            config.surfaces->Landed(mark);
        else if (config.surfaces)
            config.surfaces->Skipped(mark);
    }

    // Caller holds mutex.
    void notePendingImage(std::uint64_t mark, const GuestResolveCopy& copy, bool staged = false)
    {
        pendingImages.push_back({ mark, copy.destBase, resolveDestEnd(copy) });
        if (config.resourceWritten)
            config.resourceWritten(copy.destBase, resolveDestEnd(copy), true);
        if (config.surfaces)
        {
            surfaceNoted = true;
            ResolveSurfaceRecord record;
            record.mark    = mark;
            record.copy    = copy;
            record.destEnd = resolveDestEnd(copy);
            record.packing = framePacking(copy.packing);
            record.staged  = staged;
            {
                // The watch is armed before the image can land.
                std::lock_guard writing(writesMutex);
                record.watchedFrom = writeCount;
                config.surfaces->Record(record);
            }
            if (config.watchWrites)
                config.watchWrites(copy.destBase, static_cast<std::uint32_t>(std::min<std::uint64_t>(record.destEnd - copy.destBase, UINT32_MAX)));
        }
    }

    std::optional<NativeRenderFramePrefixState> chain;
    std::optional<Target>                       lastTarget;
    std::vector<Work>                           mainSubmitted;

    struct GraphChain
    {
        std::optional<Target> last;
        bool                  lastPresented = false;
        std::optional<Target> presented;
        std::uint64_t         lineage = 0, clears = 0, draws = 0;
        std::uint32_t         backgroundEdits = 0;
    };

    GraphChain graph;

    enum GraphCount : std::size_t
    {
        Continuation,
        Replay,
        NotReady,
        Signed16,
        NoSource,
        SwapBatch,
        EagerPosted,
        EagerFlushes,
        LookupFlushUnposted,
        LookupFlushPosted,
        LookupFlushNs,
        EagerTerminalPosted,
        LookupFlushPresentedSingle,
        LookupFlushPresentedAssembled,
        LookupFlushOtherSingle,
        LookupFlushOtherAssembled,
        Reserved,
        ReservedPresented,
        ReservedSource,
        ReserveCut,
        ReserveGuard,
        ReserveSwapSplit,
        ReserveRefusedCensus,
        ReserveRefusedAssembled,
        ReserveRefusedNotPosted,
        ReserveRefusedTiledClear,
        ReservedAssembled,
        ReservedAssembledRefused,
        GraphCounts,
    };

    std::array<std::atomic<std::uint64_t>, GraphCounts> graphCounts{};

    void count(GraphCount which, std::uint64_t amount = 1)
    {
        if (config.timing)
            graphCounts[which].fetch_add(amount, std::memory_order_relaxed);
    }

    std::array<LeanCounter, kNativeAliasMissNames.size()> aliasMisses{};
    std::array<LeanCounter, kNativeAliasFormNames.size()> aliasForms{};
    // Under swapMutex.
    std::vector<Work> segmentResolves;

    bool surfaceNoted = false;

    bool sourceBinds(std::uint64_t id) const
    {
        if (!source.content)
            return false;
        for (const auto& draw : source.content->draws)
            for (const auto& texture : draw.recipe().textures)
                if (texture.frameTextureId == id)
                    return true;
        return false;
    }

    // Under swapMutex.
    void releaseSurfaces(NativeRenderFrame& frame)
    {
        if (!config.surfaces)
            return;
        std::lock_guard lock(mutex);
        auto            keys = config.surfaces->TakeReleases([&](std::uint64_t id)
                                                             {
                                                      return sourceBinds(id);
                                                             });
        frame.releasedSurfaces.insert(frame.releasedSurfaces.end(), keys.begin(), keys.end());
    }

    // Under swapMutex.
    void admitResolves()
    {
        auto resolves = std::exchange(segmentResolves, {});
        if (config.surfaces)
            for (const auto& item : resolves)
                config.surfaces->Admit(item.sequence, surfaceImport(item));
    }

    // Prefix packets refuse k_16_16; off-screen passes on presented EDRAM are allowed because
    // attachment identity separates them and presented work later resumes.
    GraphCount graphRefusal(const Work& item) const
    {
        const auto& target   = item.target;
        bool        signed16 = target.format == NativeDrawReplayTargetFormat::Rg16Snorm;
        for (std::uint32_t slot = 0; slot < target.extraColorTargets && slot < target.extraFormats.size(); ++slot)
            signed16 |= target.extraFormats[slot] == NativeDrawReplayTargetFormat::Rg16Snorm;
        if (!item.resolve || !item.source)
            return NoSource;
        if (signed16)
            return Signed16;
        return GraphCounts;
    }

    bool graphable(const Work& item) const
    {
        return graphRefusal(item) == GraphCounts;
    }

    // Caller holds swapMutex.
    void appendGraph(NativeRenderFrame& frame, Work& item, NativeCompletionSpan* span)
    {
        auto& passes = frame.passes;
        if (item.resolve)
        {
            const auto& content                = *item.source;
            auto        target                 = item.target;
            target.depthEdramBase              = content.depthEdramBase;
            const bool               continued = graph.last && !graph.lastPresented && *graph.last == target && graph.lineage == content.lineage &&
                                                 graph.clears == content.clears.size() && graph.backgroundEdits == content.backgroundEdits && graph.draws <= content.draws.size();
            NativeRenderFrameTexture texture;
            const auto               textureId = kGraphTextureBase + item.sequence;
            passes.push_back(sourcePass(item, continued ? std::optional<std::size_t>(graph.draws) : std::nullopt, textureId, texture));
            passes.back().resolves.back().readback = true;
            frame.textures.push_back(std::move(texture));
            if (span)
            {
                count(continued ? Continuation : Replay);
                span->resolves.push_back({ item.sequence, textureId, *item.resolve });
                span->coverage.attempted += passes.back().DrawCount();
                span->coverage.admitted += passes.back().DrawCount();
            }
            graph.last            = target;
            graph.lastPresented   = false;
            graph.lineage         = content.lineage;
            graph.clears          = content.clears.size();
            graph.backgroundEdits = content.backgroundEdits;
            graph.draws           = content.draws.size();
            return;
        }
        if (passes.empty() || !graph.lastPresented || !graph.last || *graph.last != item.target || (item.clear && passes.back().DrawCount()))
        {
            NativeRenderFramePass pass;
            pass.target                      = item.target;
            pass.presented                   = true;
            pass.preservePreviousAttachments = graph.last && graph.lastPresented && *graph.last == item.target;
            pass.resumeAttachments           = graph.last && !graph.lastPresented && graph.presented && *graph.presented == item.target;
            passes.push_back(std::move(pass));
        }
        if (item.clear)
            passes.back().clears.push_back(*item.clear);
        else
            addDraw(passes.back(), item.draw);
        graph.last          = item.target;
        graph.lastPresented = true;
        graph.presented     = item.target;
    }

    bool graphSegment(std::vector<Work> work, const std::vector<Work>& main, NativeCompletionSpan& span, std::vector<Work>& kept, std::string& error)
    {
        span.segment       = true;
        span.firstSequence = work.front().sequence;
        span.lastSequence  = work.back().sequence;
        segmentResolves.clear();
        NativeRenderFrame frame;
        frame.identityAttachments = true;
        if (!chain)
        {
            graph = {};
            chain.emplace();
            for (auto item : main)
                appendGraph(frame, item, nullptr);
        }
        for (auto& item : work)
        {
            if (!item.resolve)
            {
                kept.push_back(item);
                if (!item.clear)
                {
                    ++span.coverage.attempted;
                    ++span.coverage.admitted;
                }
            }
            else if (config.surfaces)
            {
                segmentResolves.push_back(item);
                if (const auto surface = config.surfaces->FrameSurface(item.sequence, kGraphTextureBase + item.sequence))
                    frame.surfaces.push_back(*surface);
            }
            appendGraph(frame, item, &span);
        }
        const auto presented          = std::find_if(frame.passes.begin(), frame.passes.end(), [](const NativeRenderFramePass& pass)
                                                     {
                                                return pass.presented;
                                                     });
        span.assumptions.clearAssumed = presented != frame.passes.end() && !presented->preservePreviousAttachments && !presented->resumeAttachments && presented->clears.empty();
        declareSurfaces(frame, config.surfaces.get());
        if (!BatchNativeRenderFrame(frame, error) || !chain->Append(frame, error))
            return false;
        lastTarget = frame.passes.back().target;
        span.frame = std::move(frame);
        return true;
    }

    // Caller holds swapMutex.
    bool chainEnd(NativeRenderFrame& frame, std::string& error) const
    {
        if (!graph.last || graph.lastPresented)
        {
            error = "graph_chain_end_without_source";
            return false;
        }
        NativeRenderFramePass pass;
        pass.target = *graph.last;
        NativeRenderFrameResolve resolve;
        resolve.textureId  = kChainEndTexture;
        resolve.width      = 1;
        resolve.height     = 1;
        resolve.guestWords = NativeRenderFrameSlotFormat(pass.target, 0) == NativeDrawReplayTargetFormat::Rgb10a2 ? NativeGuestWordPacking::Color2101010 : NativeGuestWordPacking::Color8888;
        pass.resolves.push_back(resolve);
        frame.passes.push_back(std::move(pass));
        frame.textures.push_back({ kChainEndTexture, 1, 1, NativeDrawReplayTextureFormat::R32Uint, kChainEndKey });
        frame.outputTextureId     = kChainEndTexture;
        frame.retainOnly          = true;
        frame.returnRawOutput     = true;
        frame.identityAttachments = true;
        if (!ValidateNativeRenderFrame(frame, error))
            return false;
        frame.passes.front().preservePreviousAttachments = true;
        return true;
    }

    std::optional<Target> openSegments;
    std::uint64_t         lineages = 0;

    std::uint64_t newLineage()
    {
        return config.resolveGraph ? ++lineages : 0;
    }

    GraphChain                     openGraph;
    std::array<std::uint32_t, 256> censusGamma{};

    Target presentedPass(Target target) const
    {
        target.depthEdramBase = mainDepthBase.value_or(kNoDepthEdramBase);
        return target;
    }

    // An MRT set is never the presented target, though its RT0 may alias the presented base.
    bool presented(const Target& target) const
    {
        return target.extraColorTargets == 0 && (presentable(target) || (mainBase && target.edramBase == *mainBase));
    }

    bool scanoutFrozen(const Target& target) const
    {
        return epoch.tiled && (epoch.tiled->received < epoch.tiled->tiling.count || target.extraColorTargets == 0);
    }

    bool endedDepth(const GuestClear& clear) const
    {
        if (clear.index != kGuestDepthOnlyClearIndex || !endedSet || !endedSet->depth || !clear.depth)
            return false;
        const auto& set = *endedSet->depth;
        const auto& hit = *clear.depth;
        return !hit.tiled && hit.surface == set.surface && hit.range == set.range;
    }

    bool scannedOut(std::uint32_t base) const
    {
        return mainBase == base || mainDepthBase == base;
    }

    void definePresentedDepth(bool depth, bool stencil)
    {
        depthUndefined   = depthUndefined && !depth;
        stencilUndefined = stencilUndefined && !stencil;
        if (!depthUndefined && !stencilUndefined)
            depthAliased.clear();
    }

    // Caller holds mutex.
    void aliasPresented(std::uint32_t base, const GuestEdramRange& range, const std::string& cause)
    {
        const auto hits = [&](const std::optional<std::uint32_t>& presentedBase, const std::optional<GuestEdramRange>& presentedRange)
        {
            if (!presentedBase)
                return false;
            return presentedRange && range.end > range.begin ? range.Overlaps(*presentedRange) : base == *presentedBase;
        };
        if (hits(mainBase, mainRange))
        {
            if (!tilingUndefined)
                undefinedByScanout = false;
            tilingUndefined = true;
            colorAliased    = cause;
        }
        if (hits(mainDepthBase, mainDepthRange))
        {
            depthUndefined = stencilUndefined = true;
            depthAliased                      = cause;
        }
    }

    void endPresentedWrites(std::string_view reason)
    {
        auto& held = epoch.presentedWrites;
        if (!held)
            return;
        if (epoch.failure.empty())
            epoch.failure = std::format("{}; dead_write_unproven: {}", held->failure, reason);
        held.reset();
    }

    bool holdPresentedWrite(const PresentedWrite& write, const std::string& failure, std::uint64_t mark)
    {
        auto& held = epoch.presentedWrites;
        if (!held)
        {
            held = Epoch::HeldWrites{ write, failure };
            if (!epoch.heldFrom)
                epoch.heldFrom = mark;
            return true;
        }
        auto& all = held->write;
        if (all.surface != write.surface || all.range != write.range ||
            (all.depth && write.depth && (all.depth->surface != write.depth->surface || all.depth->range != write.depth->range)))
        {
            endPresentedWrites(std::format("then a draw into surface {:08X}", write.surface));
            return false;
        }
        all.right  = std::max(all.right, write.right);
        all.bottom = std::max(all.bottom, write.bottom);
        if (!all.depth)
            all.depth = write.depth;
        return true;
    }

    std::string presentedWritesUncovered(const GuestClear& clear) const
    {
        const auto& write = epoch.presentedWrites->write;
        if (clear.index == kGuestDepthOnlyClearIndex || !clear.predicate || !clear.tiling.Active())
            return "untiled";
        if (auto form = tiledClearForm(clear); !form.empty())
            return form;
        if (!clear.clear.color || !presentable(clear.target.native))
            return "not_presented_color";
        if (clear.target.surface != write.surface || clear.target.ranges[0] != write.range)
            return std::format("surface {:08X} edram {:03X}..{:03X}, draws {:08X} edram {:03X}..{:03X}",
                               clear.target.surface,
                               clear.target.ranges[0].begin,
                               clear.target.ranges[0].end,
                               write.surface,
                               write.range.begin,
                               write.range.end);
        const auto& tile = clear.tiling.rects[0];
        if (write.right > tile.x1 - tile.x0 || write.bottom > tile.y1 - tile.y0)
            return std::format("tile_0 {}x{}, draws {}x{}", tile.x1 - tile.x0, tile.y1 - tile.y0, write.right, write.bottom);
        if (write.depth && (!clear.clear.depth || !clear.clear.stencil || !clear.depth || clear.depth->surface != write.depth->surface ||
                            clear.depth->range != write.depth->range))
            return std::format("depth {:08X} uncleared", write.depth->surface);
        return {};
    }

    void markClearSkipped(const std::string& rejection)
    {
        epoch.clearSkipped = true;
        if (epoch.firstRejection.empty())
            epoch.firstRejection = rejection;
    }

    // While the base is unset, a clear of another decoded base is held until an operation names the
    // presented base.
    void skipClear(const Target& target, const std::string& detail)
    {
        if (config.mode == NativeDrawMode::Strict)
            return;
        if (presented(target))
            markClearSkipped("clear: " + detail);
        else if (!mainBase && std::none_of(epoch.rejectedClears.begin(), epoch.rejectedClears.end(), [&](const auto& held)
                                           {
                                               return held.base == target.edramBase;
                                           }))
            epoch.rejectedClears.push_back({ target.edramBase, "clear: " + detail });
    }

    void skipUndecodedClear(const std::string& detail)
    {
        if (config.mode != NativeDrawMode::Strict)
            markClearSkipped("clear: " + detail);
    }

    void adoptBase(std::uint32_t base)
    {
        const bool unset = !mainBase;
        if (mainBase != base)
            mainRange.reset();
        mainBase = base;
        if (!unset)
            return;
        const auto held = std::find_if(epoch.rejectedClears.begin(), epoch.rejectedClears.end(), [&](const auto& clear)
                                       {
                                           return clear.base == base;
                                       });
        if (held != epoch.rejectedClears.end())
            markClearSkipped(held->rejection);
        epoch.rejectedClears.clear();
    }

    void clearedByResolve(const Target& target)
    {
        touch(target);
        source.initialized = false;
        source.content.reset();
        source.partial = true;
    }

    // Under mutex, writer changes [begin, end), anywhere if range absent:
    // reached display/scanout form unknown. Guest number reaches only older
    // watches, resolves all. tiles=false for open tiled scanout tile.
    void dropScanouts(const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range, const std::string& writer, bool tiles = true, std::uint64_t number = UINT64_MAX)
    {
        const auto reaches = [&](std::uint64_t base, std::uint64_t end, std::uint64_t watchedFrom)
        {
            return number > watchedFrom && (!range || (range->first < end && base < range->second));
        };
        const auto drop = [&](ScanoutRecord& record)
        {
            if (record.destInfo && reaches(record.base, record.end, record.watchedFrom))
            {
                record.destInfo.reset();
                record.overwriter = writer;
            }
        };
        if (epoch.scanout)
            drop(*epoch.scanout);
        if (displayed)
            drop(displayed->scanout);
        if (auto& tiled = epoch.tiled; tiles && tiled && tiled->received < tiled->tiling.count && tiled->overwriter.empty() &&
                                       reaches(tiled->destBase, tiled->end, tiled->watchedFrom))
            tiled->overwriter = writer;
    }

    void dropScanouts(const GuestResolveCopy* copy, bool tiles = true)
    {
        if (copy)
            dropScanouts(std::pair{ std::uint64_t(copy->destBase), resolveDestEnd(*copy) }, std::format("a resolve to {:#010x}", copy->destBase), tiles);
        else
            dropScanouts(std::nullopt, "an unread resolve", tiles);
    }

    void applyWrites()
    {
        std::vector<GuestWrite> reported;
        bool                    lost = false;
        {
            std::lock_guard lock(writesMutex);
            reported.swap(writes);
            lost = std::exchange(writesLost, false);
        }
        if (lost)
            dropScanouts(std::nullopt, "an unqueued guest write");
        for (const auto& write : reported)
            dropScanouts(std::pair{ write.begin, write.end }, std::format("a guest write at {:#010x}", write.begin), true, write.number);
    }

    std::uint64_t watch(std::uint32_t base, std::uint64_t end)
    {
        std::uint64_t from = 0;
        {
            std::lock_guard lock(writesMutex);
            from = writeCount;
        }
        if (config.watchWrites)
            config.watchWrites(base, static_cast<std::uint32_t>(std::min<std::uint64_t>(end - base, UINT32_MAX)));
        return from;
    }

    void touch(const Target& target)
    {
        if (!source.target || *source.target != target)
        {
            source        = {};
            source.target = target;
        }
    }

    // 0x826A22F8 clears each tiled MRT RT under tile-0 predicate, then
    // depth/stencil index 0; later tiles start from prior resolve.
    std::string clearSet(const GuestClear& clear, std::uint64_t& mark)
    {
        const auto& target = clear.target.native;
        const auto  count  = std::uint32_t(target.extraColorTargets) + 1;
        const auto  colors = (1U << count) - 1;
        if (failure || !clear.predicate || !clear.target.tiling || (clear.flags & ~0x3FU) || !clear.clear.color || clear.index >= count)
            return "clear_form_unsupported: mrt " + failed({ { failure.has_value(), "after_failure" },
                                                             { !clear.predicate, "unpredicated" },
                                                             { !clear.target.tiling, "untiled" },
                                                             { (clear.flags & ~0x3FU) != 0, "flags" },
                                                             { !clear.clear.color, "no_color" },
                                                             { clear.index >= count, "index" } });
        if ((clear.clear.depth || clear.clear.stencil) && !clear.depth)
            return "clear_form_unsupported: depth_surface_undecoded";
        auto slotClear          = clear.clear;
        slotClear.rectangle     = scissorOf(clear.tiling.rects[0]);
        const auto    depthBase = clear.depth ? clear.depth->edramBase : kNoDepthEdramBase;
        SourceContent next;
        next.lineage = newLineage();
        if (clear.index == 0)
        {
            if ((clear.flags & colors) != colors)
                return std::format("mrt_clear_partial: flags {:#x} count {}", clear.flags, count);
            next.clears         = { slotClear };
            next.depthEdramBase = depthBase;
            next.depthSurface   = clear.depth;
            next.tiling         = clear.tiling;
            next.clearedSlots   = 1;
            next.depthCleared   = clear.clear.depth && clear.clear.stencil;
            next.depthDefined   = clear.depth && clear.clear.depth;
            next.stencilDefined = clear.depth && clear.clear.stencil;
        }
        else
        {
            const auto* content = source.target == target && source.initialized ? source.content.get() : nullptr;
            if (!content || !content->tiling || content->clearedSlots != (1U << clear.index) - 1 || !content->draws.empty() ||
                content->clears.front().colorValue != clear.clear.colorValue || content->tiling->count != clear.tiling.count ||
                content->tiling->rects != clear.tiling.rects)
                return std::format("mrt_clear_unpaired: RT{}", clear.index);
            next = *content;
            next.clears.push_back(slotClear);
            next.clearedSlots |= 1U << clear.index;
        }
        NativeRenderFrame     validation;
        NativeRenderFramePass pass;
        pass.target                = target;
        pass.target.depthEdramBase = next.depthEdramBase;
        pass.clears                = next.clears;
        validation.passes.push_back(std::move(pass));
        if (std::string error; !ValidateNativeRenderFramePrefix(validation, error))
            return "clear_form_unsupported: " + error;
        mark         = ++opMark;
        recordedMark = std::max(recordedMark, mark);
        if (!epoch.firstSequence)
            epoch.firstSequence = mark;
        epoch.lastSequence = mark;
        touch(target);
        if (clear.index == 0)
            source.partial = false;
        source.initialized = true;
        source.content     = std::make_shared<SourceContent>(std::move(next));
        tilingUndefined = depthUndefined = stencilUndefined = true;
        undefinedByScanout                                  = false;
        colorAliased.clear();
        depthAliased.clear();
        return {};
    }

    std::uint64_t resolveTile(const GuestTarget& target, const GuestResolveCopy& copy, std::string& error)
    {
        const auto fail = [&](std::string detail)
        {
            source.partial = true;
            error          = detail + " (" + copyText(target, copy) + ")";
            return std::uint64_t(0);
        };
        if (!source.content->tiling)
            return fail("resolve_source_unmodeled");
        const auto&                  content = *source.content;
        const auto&                  tiling  = *content.tiling;
        const auto&                  entry   = *target.tiling;
        std::optional<std::uint32_t> tile;
        for (std::uint32_t i = 0; i < tiling.count; ++i)
            if (entry.predicated == 1 && entry.predicateMask == 3U << (2 * i))
                tile = i;
        const auto& rect = tiling.rects[tile.value_or(0)];
        if (!tile || copy.rectX != rect.x0 || copy.rectY != rect.y0 || copy.rectWidth != rect.x1 - rect.x0 || copy.rectHeight != rect.y1 - rect.y0 ||
            copy.destX != rect.x0 || copy.destY != rect.y0)
            return fail(std::format("tiled_resolve_form: tile {} rect {},{},{},{} point {},{} mask {:#x}", tile ? std::to_string(*tile) : std::string("none"), copy.rectX, copy.rectY, copy.rectX + copy.rectWidth, copy.rectY + copy.rectHeight, copy.destX, copy.destY, entry.predicateMask));
        const auto  slot        = target.slot;
        const bool  depth       = slot == kGuestDepthSlot;
        const auto& defined     = content.defined;
        const bool  overwritten = !depth && slot == 0 && defined && defined->left <= std::int32_t(rect.x0) && defined->top <= std::int32_t(rect.y0) &&
                                  defined->right >= std::int32_t(rect.x1) && defined->bottom >= std::int32_t(rect.y1);
        if (depth ? !content.depthCleared : !(((content.clearedSlots >> slot) & 1) || overwritten))
            return fail(depth ? "resolve_depth_uncleared" : "resolve_source_unmodeled");
        const auto required = ((1U << (target.native.extraColorTargets + 1)) - 1) | (content.depthCleared ? 1U << kGuestDepthSlot : 0);
        // The loading pass's order per tile: depth when cleared, then RT0, RT1, ...
        // A resolve's clear bits then reach only slots the tile already copied.
        std::array<std::uint32_t, 5> order{};
        std::uint32_t                slots = 0;
        if (content.depthCleared)
            order[slots++] = kGuestDepthSlot;
        for (std::uint32_t i = 0; i <= target.native.extraColorTargets; ++i)
            order[slots++] = i;
        const auto expected = order[std::popcount(content.resolvedSlots)];
        if (*tile != content.resolvedTile || slot != expected)
            return fail(std::format("tiled_resolve_order: tile {} slot {}, expected tile {} slot {}", *tile, slot, content.resolvedTile, expected));
        if (*tile && !overwritten && std::none_of(content.backgrounds.begin(), content.backgrounds.end(), [&](const TileBackground& background)
                                                  {
                                                      return background.tile == *tile && background.slot == slot;
                                                  }))
            return fail(std::format("tiled_background_undefined: tile {} slot {}", *tile, slot));
        // RB_COPY_CONTROL: source select = the slot (4 depth), copy command
        // 0..1, sample select k0, k1 or (color) k01; only a 2X source has k1.
        const auto control = copy.copyControl, select = (control >> 4) & 7;
        if ((control & 7) != slot || ((control >> 20) & 3) > 1 || (control & ~0x00300377U) || (select != 0 && select != 1 && select != 4) ||
            (select && target.native.sampleCount == 1) || (depth && (select == 4 || (control & kCopyClearBits))))
            return fail(std::format("resolve_form_unsupported: control {:08X}", control));
        const auto format = NativeRenderFrameSlotFormat(target.native, depth ? 0 : slot);
        if (!depth && format == NativeDrawReplayTargetFormat::Rg16Snorm)
            return fail("resolve_form_unsupported: tiled k_16_16");
        if (auto full = pendingImagesFull())
            return fail(std::move(*full));
        auto resolved    = copy;
        resolved.packing = depth ? GuestResolvePacking::Depth24Stencil8Words : colorPacking(format, true);
        const auto mark  = ++opMark;
        recordedMark     = std::max(recordedMark, mark);
        if (!epoch.firstSequence)
            epoch.firstSequence = mark;
        epoch.lastSequence = mark;
        epoch.work.push_back({ mark, {}, target.native, {}, resolved, source.content, slot });
        // 0x8250AC90 issues these inside the predicated bracket it ends at EndTiling.
        notePendingImage(mark, resolved, true);
        if (source.content.use_count() > 1)
            source.content = std::make_shared<SourceContent>(*source.content);
        auto&      updated    = *source.content;
        const auto next       = *tile + 1;
        const auto background = [&](std::uint32_t backgroundSlot, NativeRenderFramePass::Clear clear)
        {
            clear.rectangle = scissorOf(tiling.rects[next]);
            std::erase_if(updated.backgrounds, [&](const TileBackground& held)
                          {
                              return held.tile == next && held.slot == backgroundSlot;
                          });
            updated.backgrounds.push_back({ next, backgroundSlot, clear });
            ++updated.backgroundEdits;
        };
        if (next < tiling.count && (control & 0x100))
        {
            NativeRenderFramePass::Clear clear;
            clear.color        = true;
            clear.colorTargets = static_cast<std::uint8_t>(1U << slot);
            clear.colorValue   = clearWordColor(copy.colorClear, format);
            background(slot, clear);
        }
        if (next < tiling.count && (control & 0x200))
        {
            // RB_DEPTH_CLEAR for D24S8: depth in bits 8..31, stencil in 0..7.
            NativeRenderFramePass::Clear clear;
            clear.depth        = true;
            clear.stencil      = true;
            clear.depthValue   = float(copy.depthClear >> 8) / 16777215.0F;
            clear.stencilValue = static_cast<std::uint8_t>(copy.depthClear & 0xFF);
            background(kGuestDepthSlot, clear);
        }
        updated.resolvedSlots |= 1U << slot;
        if (updated.resolvedSlots == required)
        {
            ++updated.resolvedTile;
            updated.resolvedSlots = 0;
        }
        if (updated.resolvedTile == tiling.count)
        {
            if (target.native.extraColorTargets)
                endedSet = EndedSet{ target, updated.depthCleared ? updated.depthSurface : std::nullopt };
            source = {};
        }
        return mark;
    }

    std::uint64_t resolvePresentedTile(const GuestTarget& target, const GuestResolveCopy& copy, std::string& error)
    {
        if (source.initialized)
            return resolveTile(target, copy, error);
        const auto fail = [&](std::string detail)
        {
            source.partial = true;
            error          = detail + " (" + copyText(target, copy) + ")";
            return std::uint64_t(0);
        };
        const auto& tiling = *target.tiling;
        if (epoch.tiled)
            return fail("tiled_texture_pass_after_scanout");
        if (!epoch.tiledClear || !epoch.tiledClearTiling)
            return fail("tiled_texture_pass_uncleared");
        const auto clear = std::find_if(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                        {
                                            return item.clear && item.sequence == *epoch.tiledClear;
                                        });
        if (clear == epoch.work.end())
            return fail("tiled_texture_pass_segmented");
        const auto& issued = *epoch.tiledClearTiling;
        if (issued.count != tiling.count || issued.rects != tiling.rects)
            return fail("tiled_texture_pass_tiles");
        const auto    first = clear->sequence;
        SourceContent next;
        next.lineage        = newLineage();
        auto value          = *clear->clear;
        value.rectangle     = scissorOf(tiling.rects[0]);
        next.clears         = { value };
        next.depthEdramBase = clear->target.depthEdramBase;
        next.tiling         = tiling;
        next.clearedSlots   = 1;
        next.depthCleared   = value.depth && value.stencil && next.depthEdramBase != kNoDepthEdramBase;
        next.depthDefined   = value.depth && next.depthEdramBase != kNoDepthEdramBase;
        next.stencilDefined = value.stencil && next.depthEdramBase != kNoDepthEdramBase;
        for (const auto& item : epoch.work)
            if (item.sequence > first && (item.resolve || item.clear || item.target != clear->target))
                return fail(std::format("tiled_texture_pass_form: operation {} after clear {}", item.sequence, first));
        std::vector<Work> kept;
        for (auto& item : epoch.work)
        {
            if (item.sequence < first)
                kept.push_back(std::move(item));
            else if (item.sequence > first)
            {
                next.needs = std::max(next.needs, item.needs);
                next.draws.push_back(std::move(item.draw));
            }
        }
        epoch.work = std::move(kept);
        epoch.tiledClear.reset();
        epoch.tiledClearTiling.reset();
        presentedWork   = false;
        tilingUndefined = depthUndefined = stencilUndefined = true;
        colorAliased.clear();
        depthAliased.clear();
        source.initialized = true;
        source.partial     = false;
        source.content     = std::make_shared<SourceContent>(std::move(next));
        return resolveTile(target, copy, error);
    }
};

namespace
{

constexpr std::size_t kSubmittedHistory = 64;

} // namespace

std::uint64_t CpuCompletionSource::Submit(NativeCompletionSpan span, std::string& error)
{
    if (span.frame)
    {
        error = "cpu_completion_cannot_render";
        return 0;
    }
    return completed.fetch_add(1, std::memory_order_acq_rel) + 1;
}

std::uint64_t CpuCompletionSource::Completed() const
{
    return completed.load(std::memory_order_acquire);
}

bool CpuCompletionSource::WaitFor(std::uint64_t value, std::chrono::milliseconds)
{
    return Completed() >= value;
}

const char* NativeFrameStatusName(NativeFrameStatus status) noexcept
{
    switch (status)
    {
        case NativeFrameStatus::Complete:
            return "complete";
        case NativeFrameStatus::Provisional:
            return "provisional";
        case NativeFrameStatus::Partial:
            return "partial";
        case NativeFrameStatus::Empty:
            return "empty";
        case NativeFrameStatus::Failed:
            return "failed";
        case NativeFrameStatus::Stopped:
            return "stopped";
    }
    return "unknown";
}

NativeFrameAssembler::NativeFrameAssembler(NativeFrameAssemblerConfig config)
: state(std::make_unique<State>())
{
    const SceneInputMutation moved(SceneInputSource::Device);
    state->config       = std::move(config);
    state->splitPrepare = state->config.hitDirectAdmit && (state->config.drainHelp || state->config.prepareWorker);
    if (state->config.hitDirectAdmit)
    {
        ReportNativeDrawHitDirect();
        ReportNativeDrawHitLean();
    }
    if (state->config.hitDirectAdmit && (state->config.drainHelp || state->config.prepareWorker) && state->config.prepareAudit)
        ReportNativeDrawPrepareAudit();
    if (state->config.surfaces)
        state->config.surfaces->SetSettle([owner = state.get()](const ResolveSurfaceLockRanges* locked)
                                          {
                                              owner->settle(locked);
                                          });
    // Started here, not on first post, so Resolve never creates a thread.
    if (state->config.eagerFlushThread && state->config.eagerGraphSegments)
        try
        {
            state->flushThread = std::thread([this]
                                             {
                                                 std::unique_lock lock(state->flushMutex);
                                                 for (;;)
                                                 {
                                                     state->flushWake.wait(lock, [&]
                                                                           {
                                                                               return state->flushStop || state->flushMark || !state->graveyard.empty();
                                                                           });
                                                     if (state->flushStop)
                                                     {
                                                         state->flushExited = true;
                                                         state->flushExit.notify_all();
                                                         return;
                                                     }
                                                     const auto mark     = std::exchange(state->flushMark, 0);
                                                     const auto epoch    = state->flushEpoch;
                                                     auto       buried   = std::exchange(state->graveyard, {});
                                                     state->buryingCount = buried.size();
                                                     lock.unlock();
                                                     if (mark)
                                                     {
                                                         state->count(State::EagerFlushes);
                                                         try
                                                         {
                                                             std::string error;
                                                             for (bool retry = false, owed = true; owed;)
                                                             {
                                                                 owed = false;
                                                                 flush(mark, error, retry, owed, &epoch);
                                                             }
                                                         }
                                                         catch (...)
                                                         {
                                                         }
                                                     }
                                                     buried.clear();
                                                     lock.lock();
                                                     state->buryingCount = 0;
                                                 }
                                             });
            std::lock_guard lock(state->flushMutex);
            state->flushRunning = true;
        }
        catch (...)
        {
            if (state->config.surfaces)
                state->config.surfaces->SetSettle(nullptr);
            throw;
        }
}

NativeFrameAssembler::~NativeFrameAssembler()
{
    const SceneInputMutation moved(SceneInputSource::Device);
    if (state->flushThread.joinable())
    {
        {
            std::lock_guard lock(state->flushMutex);
            state->flushStop    = true;
            state->flushRunning = false;
        }
        state->flushWake.notify_all();
        if (state->config.helperStopping)
            state->config.helperStopping();
        state->flushThread.join();
    }
    state->graveyard.clear();
    if (state->config.surfaces)
        state->config.surfaces->SetSettle(nullptr);
}

bool NativeFrameAssembler::StopFlushWorker(std::chrono::steady_clock::time_point deadline)
{
    if (!state->flushThread.joinable())
        return true;
    std::unique_lock lock(state->flushMutex);
    state->flushStop    = true;
    state->flushRunning = false;
    state->flushWake.notify_all();
    return state->flushExit.wait_until(lock, deadline, [&]
                                       {
                                           return state->flushExited;
                                       });
}

NativeFrameAssembler::HeldRelease NativeFrameAssembler::ReleaseHeldImages() noexcept
{
    HeldRelease result;
    try
    {
        std::vector<std::uint64_t> marks;
        {
            std::lock_guard lock(state->mutex);
            for (const auto& image : state->pendingImages)
                if (image.held && !image.taking)
                    marks.push_back(image.mark);
        }
        for (const auto mark : marks)
        {
            GuestImageSkipped(mark);
            ++result.released;
        }
        state->imageTaken.notify_all();
        std::lock_guard lock(state->mutex);
        result.ok = state->heldImages == 0;
    }
    catch (...)
    {
        result.ok = false;
    }
    result.failedWrites = state->imageFailures();
    return result;
}

void NativeFrameAssembler::SetGuestImageWrites(completion::GuestImageWrites writes)
{
    std::lock_guard lock(state->imageWritesMutex);
    state->imageWrites = std::move(writes);
}

void NativeFrameAssembler::Attach(NativeDrawDispatchConfig& dispatch)
{
    dispatch.numberOperation = [this]
    {
        return NumberOperation();
    };
    dispatch.mode  = state->config.mode;
    dispatch.began = [this](const NativeDrawSubmission& submission)
    {
        Began(submission);
    };
    dispatch.admit = [this](const NativeDrawSubmission& submission)
    {
        return Admit(submission);
    };
    dispatch.committed = [this](const NativeDrawSubmission& submission)
    {
        Committed(submission);
    };
    dispatch.recorded = [this](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> verdict)
    {
        Recorded(submission, verdict);
    };
    dispatch.splitWorker = state->config.splitHits;
    dispatch.hitBegan    = [this](const NativeDrawSubmission& submission, NativeDrawHit& hit)
    {
        BeganHit(submission, hit);
    };
    dispatch.hitRecorded = [this](const NativeDrawSubmission& submission, NativeDrawHit&, std::optional<NativeDrawReason> verdict)
    {
        Recorded(submission, verdict);
    };
    if ((state->config.drainHelp || state->config.prepareWorker) && state->config.hitDirectAdmit)
    {
        dispatch.drainHelp     = state->config.drainHelp;
        dispatch.prepareWorker = state->config.prepareWorker;
        dispatch.hitJoin       = [this](NativeDrawHit& hit, NativeDrawHitPrepared& prepared)
        {
            JoinHit(hit, prepared);
        };
        dispatch.hitPrepare = [this](const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, NativeDrawHitResult& out)
        {
            PrepareHit(hit, prepared, out);
        };
    }
}

void NativeFrameAssembler::Began(const NativeDrawSubmission& submission) noexcept
{
    auto& current = draft;
    if (!draftClean)
        resetDraft(current);
    draftClean              = false;
    current.light.owner     = this;
    current.light.hook      = submission.hook;
    current.light.caller    = submission.caller;
    current.light.stack     = submission.stack;
    current.light.arguments = submission.arguments;
    try
    {
        std::optional<GuestTiling> tiling;
        bool                       mapped = false;
        const auto&                read   = state->config.readTarget;
        const auto                 g      = submission.Graphics();
        GuestTarget                target;
        if (read)
        {
            auto& memo = targetDecode;
            if (memo && memo->g == g && wordsUnchanged(memo->words, read, state->config.viewTarget))
            {
                target = memo->target;
                tiling = memo->tiling;
                mapped = memo->mapped;
                if (memo->decoded)
                    current.light.decoded = target.native;
            }
            else
            {
                memo.reset();
                std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
                bool                                                 complete = true;
                const GuestWordReader                                journal  = [&](std::uint32_t address, std::uint32_t& word)
                {
                    const bool readable = read(address, word);
                    if (readable)
                        words.emplace_back(address, word);
                    complete = complete && readable;
                    return readable;
                };
                std::uint32_t rt1  = 0;
                const bool    sets = g <= UINT32_MAX - 0x3384 && journal(g + 0x309C, rt1);
                if (sets ? ReadGuestTargetSet(journal, g, 0, target) : ReadGuestTarget(journal, g, 0, target))
                {
                    current.light.decoded = target.native;
                    mapped                = target.tiling.has_value();
                }
                if (GuestTiling value; ReadGuestTiling(journal, g, value))
                    tiling = value;
                if (complete)
                {
                    std::ranges::sort(words);
                    words.erase(std::unique(words.begin(), words.end()), words.end());
                    memo = TargetDecode{ g, std::move(words), current.light.decoded.has_value(), mapped, target, tiling };
                }
            }
            current.light.tiling = tiling;
        }
        if (current.light.decoded && !mapped && current.light.decoded->extraColorTargets)
        {
            bool ended = false;
            if (state->config.splitHits)
                DrainNativeDraws(NativeDrawDrainSite::InlineBuild);
            {
                std::lock_guard lock(state->mutex);
                const auto&     set = state->endedSet;
                ended               = set && sameStorage(set->target.native, *current.light.decoded) &&
                                      std::equal(target.ranges.begin(), target.ranges.begin() + target.colorCount, set->target.ranges.begin());
            }
            if (ended)
            {
                // Drop dead writes only when G+0x2934/G+0x28DC disable outputs;
                // G+0x2ABC/G+0x2ABE bit 6 may select VS; G+0x2A48/G+0x2A4C stay
                // 2/0.
                std::uint32_t depthControl = 0, colorMask = 0, modes = 0, sampleControl = 0, sampleAddress = 0;
                if (!read(g + 0x2934, depthControl) || !read(g + 0x28DC, colorMask) || !read(g + 0x2ABC, modes) ||
                    !read(g + 0x2A48, sampleControl) || !read(g + 0x2A4C, sampleAddress))
                    current.heavy.detail = "ended_set_state_unreadable: set " + targetText(*current.light.decoded);
                else if ((depthControl & 7) || (colorMask >> (4 * target.colorCount)))
                    current.heavy.detail = std::format("ended_set_write_unsupported: depth_control {:08X} color_mask {:#x}", depthControl, colorMask);
                else if (modes & 0x40004000U)
                    current.heavy.detail = std::format("ended_set_conditional_or_recorded_shader: {:08X}", modes);
                else if (sampleControl != 2 || sampleAddress)
                    current.heavy.detail = std::format("ended_set_query_state: sample_count_ctl {:08X} addr {:08X}", sampleControl, sampleAddress);
                else
                {
                    NativeDrawShaderWords words;
                    std::string           error;
                    bool                  named = false;
                    try
                    {
                        named = state->config.readShaders && state->config.readShaders(submission, words, error);
                    }
                    catch (const std::exception& exception)
                    {
                        error = exception.what();
                    }
                    if (!named)
                        current.heavy.detail = error.empty() ? "ended_set_shader_unreadable" : "ended_set_shader_unreadable: " + error;
                    else if (std::none_of(kEndedSetForms.begin(), kEndedSetForms.end(), [&](const EndedSetForm& form)
                                          {
                                              return form.hook == submission.hook && form.caller == submission.caller &&
                                                     form.vertex == words.vertex && form.pixel == words.pixel;
                                          }))
                        current.heavy.detail = std::format("ended_set_shader_unpinned: vs {} ps {}", words.vertex, words.pixel);
                    else
                    {
                        current.light.admitted      = true;
                        current.light.endedSetWrite = true;
                    }
                }
                return;
            }
        }
        current.light.target = target;
        current.light.mapped = mapped;
        if (NativeDrawDefersToCommit(submission.hook, submission.caller))
        {
            current.light.deferred = true;
            return;
        }
    }
    catch (const std::exception& exception)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, exception.what());
        return;
    }
    catch (...)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, "frame_draw_builder_failed");
        return;
    }

    struct HitMode
    {
        explicit HitMode(NativeDrawHitMode mode) noexcept
        {
            nativeDrawHitSlot.mode = mode;
        }

        ~HitMode()
        {
            nativeDrawHitSlot.mode = NativeDrawHitMode::Off;
        }
    } hitModeScope{ hitMode() };

    DrawProfileMark(DrawProfileStage::Target);
    build(submission);
}

NativeDrawHitMode NativeFrameAssembler::hitMode() const noexcept
{
    return !state->config.splitHits                                                                ? NativeDrawHitMode::Off
           : !state->config.surfaces                                                               ? NativeDrawHitMode::Alias
           : !state->config.readTarget || (state->config.coverage && !state->config.coverageWords) ? NativeDrawHitMode::Unsupported
                                                                                                   : NativeDrawHitMode::On;
}

NativeFrameAssembler::LaneBegin NativeFrameAssembler::BeginLane(const NativeDrawSubmission& submission) noexcept
{
    auto& current = draft;
    if (!draftClean)
        return LaneBegin::Draft;
    if (hitMode() != NativeDrawHitMode::On || !state->config.build)
        return LaneBegin::Mode;
    const auto& memo = targetDecode;
    if (!memo || memo->g != submission.Graphics() || !wordsUnchangedByRange(memo->words, state->config.readTarget, state->config.viewTarget, state->config.viewTargetDirect))
        return LaneBegin::Target;
    if (memo->decoded && !memo->mapped && memo->target.native.extraColorTargets)
        return LaneBegin::EndedSet;
    draftClean              = false;
    current.light.owner     = this;
    current.light.hook      = submission.hook;
    current.light.caller    = submission.caller;
    current.light.stack     = submission.stack;
    current.light.arguments = submission.arguments;
    if (memo->decoded)
        current.light.decoded = memo->target.native;
    current.light.tiling    = memo->tiling;
    current.light.target    = memo->target;
    current.light.mapped    = memo->mapped;
    current.light.building  = true;
    current.light.depthView = false;
    current.light.needs     = 0;
    return LaneBegin::Ready;
}

bool NativeFrameAssembler::LaneDecoded() const noexcept
{
    return draft.light.decoded.has_value();
}

void NativeFrameAssembler::ReplayLaneQueries(const SceneQueryCounts& counts) noexcept
{
    if (counts.depthViews)
        draft.light.depthView = true;
    if (const auto& surfaces = state->config.surfaces)
    {
        for (std::uint32_t i = 0; i < counts.hits; ++i)
            surfaces->CountLookup(true);
        for (std::uint32_t i = 0; i < counts.depthViews; ++i)
            surfaces->CountDepthView();
        for (std::uint32_t i = 0; i < counts.misses; ++i)
            surfaces->CountLookup(false);
        for (std::uint32_t i = 0; i < counts.pending; ++i)
            surfaces->CountPending();
        for (std::size_t kind = 0; kind < counts.missKinds.size(); ++kind)
            for (std::uint32_t i = 0; i < counts.missKinds[kind]; ++i)
                surfaces->CountMiss(static_cast<NativeResolvedTextureMiss>(kind));
    }
    if (state->config.timing)
        for (std::size_t kind = 0; kind < counts.missKinds.size() && kind < state->aliasMisses.size(); ++kind)
            if (counts.missKinds[kind])
                LeanAdd(state->aliasMisses[kind], counts.missKinds[kind]);
}

void NativeFrameAssembler::AbandonLane() noexcept
{
    spendDraft(draft);
    draftClean = true;
}

bool NativeFrameAssembler::FinishLane(NativeDrawHit& hit, const NativeDrawSubmission& submission) noexcept
{
    auto& current = draft;
    try
    {
        captureHitTail(hit, submission, true);
        return true;
    }
    catch (const std::exception& exception)
    {
        DiscardNativeDrawHit();
        current.light.admitted = false;
        assign(current.heavy.detail, exception.what());
    }
    catch (...)
    {
        DiscardNativeDrawHit();
        current.light.admitted = false;
        assign(current.heavy.detail, "frame_draw_builder_failed");
    }
    current.light.building = false;
    current.heavy.draw     = {};
    return false;
}

void NativeFrameAssembler::RejectLane() noexcept
{
    auto& current = draft;
    DiscardNativeDrawHit();
    current.light.admitted = false;
    assign(current.heavy.detail, "frame_draw_builder_failed");
    current.light.building = false;
    current.heavy.draw     = {};
}

void NativeFrameAssembler::BeganHit(const NativeDrawSubmission& submission, NativeDrawHit& hit) noexcept
{
    auto& current = draft;
    if (!draftClean)
        resetDraft(current);
    draftClean              = false;
    current.light.owner     = this;
    current.light.hook      = submission.hook;
    current.light.caller    = submission.caller;
    current.light.stack     = submission.stack;
    current.light.arguments = submission.arguments;
    const auto& begin       = hit.begin;
    current.light.decoded   = begin.decoded;
    current.light.tiling    = begin.tiling;
    current.light.target    = begin.target;
    current.light.mapped    = begin.mapped;
    current.light.depthView = begin.depthView;
    current.light.needs     = begin.needs;
    try
    {
        if (state->splitPrepare) [[unlikely]]
            beganSplitHit(hit);
        else if (state->config.hitDirectAdmit)
            admitHit(hit);
        else
            FinishHit(hit.block, current.heavy.draw, current.heavy.detail, hit.delta);
        current.light.admitted = true;
        const auto g           = submission.Graphics();
        settle(submission, [&](std::uint32_t address, std::uint32_t& word)
               {
                   return hit.ReadGuestWord(g, address, word);
               },
               true);
        if (hit.missed)
        {
            current.light.admitted = false;
            current.heavy.detail   = std::format("split_word_missing: {:08X}", *hit.missed);
            current.heavy.dropRecipe();
        }
    }
    catch (const std::exception& exception)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, exception.what());
        current.heavy.dropRecipe();
        if (dynamic_cast<const HitSequenceError*>(&exception) && hit.delta)
            hit.delta->producer.Break();
    }
    catch (...)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, "frame_draw_builder_failed");
        current.heavy.dropRecipe();
    }
}

void NativeFrameAssembler::beganSplitHit(NativeDrawHit& hit)
{
    if (auto* const prepared = CurrentNativeDrawHitPrepared(); prepared && prepared->joined)
    {
        // The hit joined its chain already; one not prepared yet is prepared here, never joined again.
        if (!prepared->Answer().done)
        {
            prepared->fromHelper = false;
            prepared->result.Reset();
            PrepareHit(hit, *prepared, prepared->result);
        }
        takePrepared(hit, *prepared);
    }
    else
        admitHit(hit);
}

void NativeFrameAssembler::admitHit(NativeDrawHit& hit)
{
    auto&       heavy = draft.heavy;
    std::string error;
    bool        leaned = false;
    if (!AdmitHitLean(hit.block, heavy.detail, hit.delta, heavy.admitted, heavy.refused, error, leaned))
    {
        RebuildHit(hit.block, heavy.draw, heavy.detail, hit.delta);
        return;
    }
    CountNativeDrawHitDirect(NativeDrawHitDirectCount::Admit);
    verifyDirect(hit, leaned, nullptr);
}

void NativeFrameAssembler::verifyDirect(NativeDrawHit& hit, bool leaned, const NativeDrawHitPrepared* prepared)
{
    auto&      heavy    = draft.heavy;
    const auto interval = state->config.hitDirectAdmitVerify;
    if (!interval || ++state->directHits % interval)
        return;
    try
    {
        NativeDrawReplayRecipe built;
        std::string            builtDetail;
        if (prepared && prepared->joined)
            RebuildJoinedHit(hit.block, prepared->imaged ? prepared->image.data() : nullptr, built, builtDetail);
        else
            RebuildHit(hit.block, built, builtDetail, hit.delta);
        if (verifyPerturbForTest.load(std::memory_order_relaxed))
            built.vertexConstants.at(1) ^= 0x5A;
        auto existing = shareDraw(std::move(built));
        bool same     = heavy.detail == builtDetail && bool(heavy.admitted) == bool(existing.admitted) && !NativeRecipeDifference(heavy.recipe(), existing.recipe());
        if (same && leaned)
            same = !NativeDrawReplayAdmissionDifference(*heavy.admitted, *existing.admitted);
        CountNativeDrawHitDirect(NativeDrawHitDirectCount::Verified);
        if (same)
            return;
        CountNativeDrawHitDirect(NativeDrawHitDirectCount::Mismatch);
        heavy.detail   = std::move(builtDetail);
        heavy.admitted = std::move(existing.admitted);
        heavy.refused  = std::move(existing.raw);
    }
    catch (...)
    {
    }
}

void NativeFrameAssembler::JoinHit(NativeDrawHit& hit, NativeDrawHitPrepared& prepared) noexcept
{
    prepared.joined = true;
    try
    {
        prepared.imaged = guest_d3d::JoinHit(hit.block, hit.delta, prepared.image, prepared.sequenceError);
    }
    catch (...)
    {
        prepared.joinFailure = std::current_exception();
    }
}

bool NativeFrameAssembler::admitJoined(const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, bool& leaned, std::unique_ptr<NativeDrawReplayRecipe>& rebuilt, bool offTurn) const
{
    const auto* joined = prepared.imaged ? prepared.image.data() : nullptr;
    std::string error;
    leaned = false;
    if (AdmitJoinedHitLean(hit.block, joined, detail, admission, refused, error, leaned, offTurn))
        return true;
    rebuilt = std::make_unique<NativeDrawReplayRecipe>();
    RebuildJoinedHit(hit.block, joined, *rebuilt, detail);
    return false;
}

void NativeFrameAssembler::PrepareHit(const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, NativeDrawHitResult& out) noexcept
{
    try
    {
        if (prepared.sequenceError)
            throw HitSequenceError("scene_hit_sequence");
        if (prepared.joinFailure)
            std::rethrow_exception(prepared.joinFailure);
        if (out.helped && prepareFailForTest.load(std::memory_order_relaxed) > 0 && prepareFailForTest.fetch_sub(1) > 0) [[unlikely]]
            throw std::bad_alloc();
        out.admitted = admitJoined(hit, prepared, out.detail, out.admission, out.refused, out.leaned, out.rebuilt, out.helped || out.early);
        if (out.helped && preparePerturbForTest.load(std::memory_order_relaxed) && preparePerturbForTest.exchange(false)) [[unlikely]]
            out.detail += '~';
    }
    catch (...)
    {
        if (out.helped || out.early)
        {
            out.Reset();
            return;
        }
        out.failure = std::current_exception();
    }
    out.done = true;
}

void NativeFrameAssembler::takePrepared(NativeDrawHit& hit, NativeDrawHitPrepared& block)
{
    auto& heavy    = draft.heavy;
    auto& prepared = block.Answer();
    if (prepared.failure)
        std::rethrow_exception(prepared.failure);
    const auto audit = state->config.prepareAudit;
    if (prepared.helped && audit && !(++state->offWorkerHits % audit))
    {
        std::string                                      detail;
        std::shared_ptr<const NativeDrawReplayAdmission> admission;
        std::shared_ptr<const NativeDrawReplayRecipe>    refused;
        std::unique_ptr<NativeDrawReplayRecipe>          rebuilt;
        bool                                             leaned   = false;
        const bool                                       admitted = admitJoined(hit, block, detail, admission, refused, leaned, rebuilt);
        bool                                             same     = admitted == prepared.admitted && detail == prepared.detail && bool(admission) == bool(prepared.admission) && bool(refused) == bool(prepared.refused);
        if (same && admission)
            same = !NativeRecipeDifference(admission->Recipe(), prepared.admission->Recipe()) && !NativeDrawReplayAdmissionDifference(*admission, *prepared.admission);
        if (same && refused)
            same = !NativeRecipeDifference(*refused, *prepared.refused);
        if (same && rebuilt)
            same = !NativeRecipeDifference(*rebuilt, *prepared.rebuilt);
        CountNativeDrawPrepareAudit(NativeDrawPrepareAuditCount::Audited);
        if (!same)
        {
            CountNativeDrawPrepareAudit(NativeDrawPrepareAuditCount::Mismatch);
            prepared.admitted  = admitted;
            prepared.detail    = std::move(detail);
            prepared.admission = std::move(admission);
            prepared.refused   = std::move(refused);
            prepared.rebuilt   = std::move(rebuilt);
            prepared.leaned    = leaned;
        }
    }
    heavy.detail.swap(prepared.detail);
    if (!prepared.admitted)
    {
        heavy.draw = std::move(*prepared.rebuilt);
        return;
    }
    heavy.admitted = std::move(prepared.admission);
    heavy.refused  = std::move(prepared.refused);
    CountNativeDrawHitDirect(NativeDrawHitDirectCount::Admit);
    verifyDirect(hit, prepared.leaned, &block);
}

void NativeFrameAssembler::Committed(const NativeDrawSubmission& submission) noexcept
{
    auto& current = draft;
    if (!current.Matches(this, submission) || !current.light.deferred)
        return;
    current.light.deferred = false;
    build(submission);
}

void NativeFrameAssembler::build(const NativeDrawSubmission& submission) noexcept
{
    auto& current = draft;
    try
    {
        if (!state->config.build)
            return;

        struct Building
        {
            Draft& draft;

            ~Building()
            {
                draft.light.building = false;
            }
        } building{ current };

        current.light.building  = true;
        current.light.depthView = false;
        current.light.needs     = 0;
        UiHitAdmissionScope uiHit(state->config.uiFastAdmission);
        current.light.admitted = state->config.build(submission, current.heavy.draw, current.heavy.detail);
        draftClean             = false;
        if (auto admission = uiHit.Take())
            current.heavy.admitted = std::move(admission);
        if (auto* const hit = PendingNativeDrawHit())
        {
            try
            {
                captureHitTail(*hit, submission);
                ResolveUiHitStage(true);
                DrawProfileMark(DrawProfileStage::Settle);
                return;
            }
            catch (...)
            {
                // A UI table hit (native_ui_hit_split) whose capture fails is built and settled inline, so the inline
                // checks decide it in their order.
                if (submission.hook == NativeDrawHook::IndexedBuffer)
                    throw;
                DrainNativeDrawHits();
                if (const auto hook = uiFallbackHookForTest.load(std::memory_order_relaxed))
                    hook();
                RebuildHit(hit->block, current.heavy.draw, current.heavy.detail, nullptr);
                DiscardNativeDrawHit();
                ResolveUiHitStage(false);
            }
        }
        if (current.light.depthView && state->config.surfaces)
            state->config.surfaces->NoteDepthConsumer(current.heavy.recipe().pixelShaderHash, submission.caller);
        DrainNativeDrawHits();
        if (UiHitSplitCompareEnabled()) [[unlikely]]
            settleChecked(submission, TakeUiHitCheck(submission));
        else
            settle(submission, state->config.readTarget, false);
        DrawProfileMark(DrawProfileStage::Settle);
        return;
    }
    catch (const std::exception& exception)
    {
        DiscardNativeDrawHit();
        DropUiHitCheck();
        ResolveUiHitStage(false);
        current.light.admitted = false;
        assign(current.heavy.detail, exception.what());
    }
    catch (...)
    {
        DiscardNativeDrawHit();
        DropUiHitCheck();
        ResolveUiHitStage(false);
        current.light.admitted = false;
        assign(current.heavy.detail, "frame_draw_builder_failed");
    }
    if (!current.light.admitted)
        current.heavy.dropRecipe();
}

void NativeFrameAssembler::captureHitTail(NativeDrawHit& hit, const NativeDrawSubmission& submission, bool lane)
{
    auto& current = draft;
    captureHitBegin(hit, lane);
    const auto& recipe = *hit.block.plan->native;
    if (current.light.depthView && state->config.surfaces)
    {
        auto& surfaces = *state->config.surfaces;
        if (!lane)
            surfaces.NoteDepthConsumer(recipe.pixelShaderHash, submission.caller);
        else
            NoteSceneLaneMemo(SceneLaneMemo::DepthConsumer, !surfaces.NoteDepthConsumerAgain(recipe.pixelShaderHash, submission.caller));
    }
    if (lane)
        spendLaneDraft(current);
    else
        spendDraft(current);
    draftClean = true;
}

void NativeFrameAssembler::captureHitBegin(NativeDrawHit& hit, bool lane)
{
    const auto& current = draft;
    auto&       begin   = hit.begin;
    begin               = {};
    begin.decoded       = current.light.decoded;
    begin.tiling        = current.light.tiling;
    begin.target        = current.light.target;
    begin.mapped        = current.light.mapped;
    begin.depthView     = current.light.depthView;
    begin.needs         = current.light.needs;
    const auto& recipe  = *hit.block.plan->native;
    if (const auto& read = state->config.readTarget;
        read && (recipe.depth.enabled || recipe.stencil.enabled || (hit.block.guestWords[HitGuestWordIndex(0x2934)] & 5)))
    {
        begin.depthCaptured = true;
        begin.depthSurface  = hit.block.guestWords[HitGuestWordIndex(0x30A8)];
        if (begin.depthSurface && begin.depthSurface <= UINT32_MAX - 0x28)
        {
            // The three words lie in one 16-byte range, which the lane reads as one view. A range that is not
            // viewable as a whole, as one across a page the guest has not committed, reads word by word, as the chain does.
            constexpr std::uint32_t kFirst = std::ranges::min(kHitDepthWords), kLast = std::ranges::max(kHitDepthWords);
            static_assert(kLast - kFirst + 4 <= 16);
            bool viewed = false;
            if (lane && state->config.viewTarget)
            {
                const auto                    direct = state->config.viewTargetDirect;
                std::span<const std::uint8_t> bytes;
                try
                {
                    bytes = direct ? direct(begin.depthSurface + kFirst, 16) : state->config.viewTarget(begin.depthSurface + kFirst, 16);
                }
                catch (...)
                {
                    bytes = {};
                }
                if (bytes.size() == 16)
                {
                    for (std::size_t i = 0; i < kHitDepthWords.size(); ++i)
                    {
                        const auto* at      = bytes.data() + (kHitDepthWords[i] - kFirst);
                        begin.depthWords[i] = (std::uint32_t(at[0]) << 24) | (std::uint32_t(at[1]) << 16) | (std::uint32_t(at[2]) << 8) | at[3];
                    }
                    viewed = true;
                }
            }
            if (lane)
                NoteSceneLaneMemo(SceneLaneMemo::DepthView, viewed);
            if (!viewed)
                for (std::size_t i = 0; i < kHitDepthWords.size(); ++i)
                    if (std::uint32_t word = 0; read(begin.depthSurface + kHitDepthWords[i], word))
                        begin.depthWords[i] = word;
        }
    }
}

namespace
{

bool sameTiling(const GuestTiling& a, const GuestTiling& b) noexcept
{
    return a.flags == b.flags && a.count == b.count && a.rects == b.rects && a.screenWidth == b.screenWidth && a.screenHeight == b.screenHeight && a.saved == b.saved &&
           a.predicateMask == b.predicateMask && a.predicated == b.predicated;
}

bool sameTiling(const std::optional<GuestTiling>& a, const std::optional<GuestTiling>& b) noexcept
{
    return a.has_value() == b.has_value() && (!a || sameTiling(*a, *b));
}

bool sameTarget(const GuestTarget& a, const GuestTarget& b) noexcept
{
    return a.native == b.native && a.surface == b.surface && a.colorInfo == b.colorInfo && a.surfaceInfo == b.surfaceInfo && a.surfaceWidth == b.surfaceWidth &&
           a.surfaceHeight == b.surfaceHeight && a.surfacePitch == b.surfacePitch && sameTiling(a.tiling, b.tiling) && a.slot == b.slot && a.colorCount == b.colorCount &&
           a.surfaces == b.surfaces && a.ranges == b.ranges;
}

bool sameDepth(const GuestDepthSurface& a, const GuestDepthSurface& b) noexcept
{
    return a.surface == b.surface && a.depthInfo == b.depthInfo && a.edramBase == b.edramBase && a.width == b.width && a.height == b.height && a.sampleCount == b.sampleCount &&
           a.tiled == b.tiled && a.range == b.range && a.pitch == b.pitch;
}

bool sameWrite(const std::optional<PresentedWrite>& a, const std::optional<PresentedWrite>& b) noexcept
{
    return a.has_value() == b.has_value() &&
           (!a || (a->surface == b->surface && a->range == b->range && a->right == b->right && a->bottom == b->bottom && a->depth.has_value() == b->depth.has_value() &&
                   (!a->depth || sameDepth(*a->depth, *b->depth))));
}

bool sameRect(const std::optional<NativeDrawReplayScissor>& a, const std::optional<NativeDrawReplayScissor>& b) noexcept
{
    return a.has_value() == b.has_value() && (!a || (a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom));
}

bool sameBegin(const NativeDrawHitBegin& begin, const DraftLight& light) noexcept
{
    return begin.decoded == light.decoded && sameTiling(begin.tiling, light.tiling) && sameTarget(begin.target, light.target) && begin.mapped == light.mapped &&
           begin.depthView == light.depthView && begin.needs == light.needs;
}

bool sameSettle(const DraftLight& a, const DraftHeavy& x, const DraftLight& b, const DraftHeavy& y) noexcept
{
    return a.admitted == b.admitted && x.detail == y.detail && a.route == b.route && a.depthBase == b.depthBase && sameWrite(a.presentedWrite, b.presentedWrite) &&
           x.presentedWriteRefusal == y.presentedWriteRefusal && sameRect(a.overwrite, b.overwrite) && sameTiling(a.overwriteTiling, b.overwriteTiling);
}

} // namespace

void NativeFrameAssembler::settleChecked(const NativeDrawSubmission& submission, std::shared_ptr<UiHitCheck> check) noexcept
{
    auto&       current = draft;
    const auto& live    = state->config.readTarget;
    if (!check || !live)
    {
        settle(submission, live, false);
        return;
    }
    PostUiHitCheck(check, current.heavy.recipe(), current.heavy.detail);
    const auto                   g     = submission.Graphics();
    const DraftLight             light = current.light;
    std::optional<NativeDrawHit> captured;
    std::optional<DraftHeavy>    heavy;
    std::optional<DraftLight>    workerLight;
    std::optional<DraftHeavy>    workerHeavy;
    bool                         same = true;
    try
    {
        captured.emplace();
        captured->block = UiHitCheckBlock(*check);
        captureHitBegin(*captured, false);
    }
    catch (...)
    {
        NoteUiHitCapture(false);
        settle(submission, live, false);
        return;
    }
    try
    {
        if (uiCheckPerturbForTest.load(std::memory_order_relaxed))
            captured->begin.target.surface ^= 0x1000;
        same = sameBegin(captured->begin, light);
        heavy.emplace(current.heavy);
        const auto& begin          = captured->begin;
        current.light.decoded      = begin.decoded;
        current.light.tiling       = begin.tiling;
        current.light.target       = begin.target;
        current.light.mapped       = begin.mapped;
        current.light.depthView    = begin.depthView;
        current.light.needs        = begin.needs;
        const GuestWordReader held = [&](std::uint32_t address, std::uint32_t& word)
        {
            return captured->ReadGuestWord(g, address, word);
        };
        settle(submission, held, true);
        if (captured->missed)
        {
            current.light.admitted = false;
            current.heavy.detail   = std::format("split_word_missing: {:08X}", *captured->missed);
        }
        workerLight.emplace(current.light);
        workerHeavy.emplace(std::move(current.heavy));
    }
    catch (...)
    {
        same = false;
        workerLight.reset();
    }
    current.light = light;
    if (heavy)
    {
        static_assert(std::is_nothrow_move_constructible_v<DraftHeavy>);
        std::destroy_at(&current.heavy);
        std::construct_at(&current.heavy, std::move(*heavy));
    }
    if (!workerLight)
    {
        settle(submission, live, false);
        NoteUiHitWordCheck(false);
        return;
    }
    try
    {
        const GuestWordReader compared = [&](std::uint32_t address, std::uint32_t& word)
        {
            const bool    read  = live(address, word);
            std::uint32_t other = 0;
            const bool    had   = captured->ReadGuestWord(g, address, other);
            same &= read == had && (!read || other == word);
            return read;
        };
        settle(submission, compared, false);
    }
    catch (...)
    {
        settle(submission, live, false);
        NoteUiHitWordCheck(false);
        return;
    }
    same &= sameSettle(current.light, current.heavy, *workerLight, *workerHeavy);
    try
    {
        if (state->config.coverage && state->config.coverageWords)
        {
            const auto& draw = current.heavy.recipe();
            const auto  rect = [&](const std::optional<NativeFrameDrawCover>& cover) -> std::optional<NativeDrawReplayScissor>
            {
                if (!cover)
                    return std::nullopt;
                return overwrittenRect(draw, *cover);
            };
            const GuestWordReader held = [&](std::uint32_t address, std::uint32_t& word)
            {
                return captured->ReadGuestWord(g, address, word);
            };
            same &= sameRect(rect(state->config.coverage(submission, draw)), rect(state->config.coverageWords(draw, g, held)));
        }
    }
    catch (...)
    {
        same = false;
    }
    NoteUiHitWordCheck(same);
}

void NativeFrameAssembler::settle(const NativeDrawSubmission& submission, const GuestWordReader& read, bool captured) noexcept
{
    auto&       current = draft;
    const auto& draw    = current.heavy.recipe();
    try
    {
        const auto  g      = submission.Graphics();
        const auto& target = current.light.target;
        const auto& tiling = current.light.tiling;
        const bool  mapped = current.light.mapped;
        if (current.light.admitted && !fitsTarget(draw))
        {
            current.light.admitted = false;
            current.heavy.detail   = "frame_target_mismatch: draw_form " + targetText(NativeRenderFrameDrawTarget(draw));
        }
        else if (current.light.admitted)
        {
            const auto                   shape = NativeRenderFrameDrawTarget(draw);
            std::optional<std::uint32_t> mainBase;
            bool                         undefined = false;
            {
                std::lock_guard lock(state->mutex);
                mainBase  = state->mainBase;
                undefined = state->tilingUndefined && state->undefinedByScanout;
            }
            if (current.light.decoded && sameShape(*current.light.decoded, shape))
                current.light.route = current.light.decoded;
            else if ((current.light.decoded && current.light.decoded->extraColorTargets) || !presentable(shape))
            {
                current.light.admitted = false;
                current.heavy.detail   = current.light.decoded ? std::format("frame_target_mismatch: decoded {} draw {}", targetText(*current.light.decoded), targetText(shape))
                                                               : "draw_target_unreadable: draw " + targetText(shape);
            }
            // A readable decode elsewhere means the guest draws into another target; while no base is set, the
            // first decode names the presented one.
            else if (current.light.decoded && mainBase && current.light.decoded->edramBase != *mainBase)
            {
                current.light.admitted = false;
                current.heavy.detail   = std::format("frame_target_mismatch: presented base {:03X} decoded {}", *mainBase, targetText(*current.light.decoded));
            }
            if (current.light.admitted && state->config.readTarget && !tiling)
            {
                current.light.admitted = false;
                current.heavy.detail   = "draw_tiling_unreadable: draw " + targetText(shape);
            }
            else if (current.light.admitted && tiling && !coversEveryTile(*tiling))
            {
                current.light.admitted = false;
                current.heavy.detail   = std::format("draw_predicated {:#x}", tiling->predicateMask);
            }
            if (current.light.admitted && (draw.depth.enabled || draw.stencil.enabled))
            {
                GuestDepthSurface depth;
                if (!tiling || !ReadGuestDepthSurface(read, g, *tiling, depth))
                {
                    current.light.admitted = false;
                    current.heavy.detail   = "draw_depth_unreadable: draw " + targetText(shape);
                }
                else
                {
                    std::lock_guard lock(state->mutex);
                    const auto&     source  = state->source;
                    const bool      matches = (mapped == depth.tiled) && depth.width == shape.width && depth.height == shape.height &&
                                              depth.sampleCount == shape.sampleCount &&
                                              (presentable(shape) ? state->mainDepthBase == depth.edramBase
                                                                  : !source.initialized || source.target != current.light.route ||
                                                                        source.content->depthEdramBase == depth.edramBase);
                    // The host starts an off-screen pass's depth at the far
                    // clear, so a test needs the planes its clear defined.
                    const auto* content   = !presentable(shape) && source.initialized && source.target == current.light.route ? source.content.get() : nullptr;
                    const bool  undefined = content && ((draw.depth.enabled && draw.depth.compare != 8 && !content->depthDefined) ||
                                                        (draw.stencil.enabled && !content->stencilDefined));
                    if (matches && undefined)
                    {
                        current.light.admitted = false;
                        current.heavy.detail   = std::format("offscreen_depth_undefined: depth {:03X} draw {}", depth.edramBase, targetText(shape));
                    }
                    else if (!matches)
                    {
                        current.light.admitted = false;
                        current.heavy.detail   = std::format("frame_depth_target_mismatch: depth {:03X} {}x{}x{}{} presented depth {} draw {}",
                                                             depth.edramBase,
                                                             depth.width,
                                                             depth.height,
                                                             depth.sampleCount,
                                                             depth.tiled ? " tiled" : "",
                                                             state->mainDepthBase ? std::format("{:03X}", *state->mainDepthBase) : std::string("none"),
                                                             targetText(shape));
                    }
                    else
                        current.light.depthBase = depth.edramBase;
                }
            }
            if (current.light.admitted && undefined && current.light.decoded && !mapped && tiling && !tiling->Active() && !tiling->predicated)
            {
                PresentedWrite write;
                current.heavy.presentedWriteRefusal = boundPresentedWrite(read, g, target, *tiling, write);
                if (current.heavy.presentedWriteRefusal.empty())
                    current.light.presentedWrite = write;
            }
            const bool tiledTarget = mapped && tiling && tiling->Maps() && tilesCoverScreen(*tiling) && current.light.route &&
                                     !current.light.route->extraColorTargets && tiling->screenWidth == current.light.route->width &&
                                     tiling->screenHeight == current.light.route->height;
            if (current.light.admitted && current.light.route && !presentable(*current.light.route) && (!mapped || tiledTarget) && state->config.coverage)
                if (const auto covered = captured ? state->config.coverageWords(draw, g, read) : state->config.coverage(submission, draw))
                {
                    current.light.overwrite = overwrittenRect(draw, *covered);
                    if (current.light.overwrite && mapped)
                        current.light.overwriteTiling = tiling;
                }
        }
    }
    catch (const std::exception& exception)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, exception.what());
    }
    catch (...)
    {
        current.light.admitted = false;
        assign(current.heavy.detail, "frame_draw_builder_failed");
    }
    if (!current.light.admitted)
        current.heavy.dropRecipe();
}

std::optional<NativeDrawReason> NativeFrameAssembler::Admit(const NativeDrawSubmission& submission) const noexcept
{
    const auto& current = draft;
    if (current.Matches(this, submission) && current.light.admitted)
        return std::nullopt;
    return NativeDrawReason::NoNativeRoute;
}

std::uint64_t NativeFrameAssembler::Recorded(const NativeDrawSubmission& submission, std::optional<NativeDrawReason> verdict, std::string* refusal) noexcept
{
    std::uint64_t mark    = 0;
    auto&         current = draft;
    const bool    matched = current.Matches(this, submission);
    const bool    direct  = matched && current.heavy.direct();
    bool          carried = false, sourced = false;
    try
    {
        // Admission reads only the draft's recipe, so it runs outside the lock.
        std::optional<SharedDraw> shared;
        std::exception_ptr        unshared;
        if (matched && !verdict && current.light.admitted && !current.light.endedSetWrite)
        {
            try
            {
                if (direct)
                    shared = SharedDraw{ std::move(current.heavy.admitted), std::move(current.heavy.refused) };
                else
                    shared = shareDraw(std::move(current.heavy.draw));
            }
            catch (...)
            {
                unshared = std::current_exception();
            }
        }
        const auto& drawn = shared ? shared->recipe() : current.heavy.draw;
        const auto  take  = [&]
        {
            if (!shared)
                std::rethrow_exception(unshared);
            return std::move(*shared);
        };
        std::lock_guard lock(state->mutex);
        auto&           epoch = state->epoch;
        ++epoch.coverage.attempted;
        ++state->recorded;
        mark                = submission.operationMark ? submission.operationMark : ++state->opMark;
        state->opMark       = std::max(state->opMark, mark);
        state->recordedMark = std::max(state->recordedMark, mark);
        if (!epoch.firstSequence || mark < epoch.firstSequence)
            epoch.firstSequence = mark;
        epoch.lastSequence  = std::max(epoch.lastSequence, mark);
        const auto describe = [&](const std::string& reason)
        {
            return std::format("{} from {:#010x}: {}{}{}", NativeDrawHookName(submission.hook), submission.caller, reason, matched && !current.heavy.detail.empty() ? "; " : "", matched ? current.heavy.detail : std::string{});
        };
        bool       held = false;
        const auto then = [&]
        {
            return std::format("then {} from {:#010x}", NativeDrawHookName(submission.hook), submission.caller);
        };
        if (epoch.presentedWrites && !(matched && !verdict && current.light.admitted && current.light.presentedWrite))
            state->endPresentedWrites(then());
        const auto thread = submission.thread != std::thread::id{} ? submission.thread : std::this_thread::get_id();
        if (!epoch.thread)
            epoch.thread = thread;
        else if (*epoch.thread != thread && epoch.failure.empty())
            epoch.failure = describe("second_draw_thread: " + threadName(*epoch.thread) + " and " + threadName(thread));
        if (submission.sequence <= state->closedSequence && epoch.failure.empty())
            epoch.failure = describe("draw_crossed_swap");
        if (!verdict)
        {
            ++epoch.coverage.admitted;
            if (matched && current.light.admitted && current.light.endedSetWrite)
            {
                // Dead color writes: a later resolve of this storage finds no
                // modeled source, and presented work after the MRT pass already
                // needs full color and depth clears (tilingUndefined, depthUndefined, stencilUndefined).
                const auto& target = *current.light.decoded;
                if (state->scanoutFrozen(target) && epoch.failure.empty())
                    epoch.failure = describe("tiled_scanout_in_progress: ended set " + targetText(target));
                state->touch(target);
                state->source.partial = true;
            }
            else if (matched && current.light.admitted)
            {
                const auto target = current.light.route.value_or(Target{ kOutputWidth, kOutputHeight, 4, NativeDrawReplayTargetFormat::Rgba8, state->mainBase.value_or(current.light.decoded ? current.light.decoded->edramBase : 0) });
                if (state->config.observeDraw && state->diagnosticDraws < 4)
                {
                    const auto ordinal = ++state->diagnosticDraws;
                    try
                    {
                        state->config.observeDraw(ordinal, submission, drawn);
                    }
                    catch (...)
                    {
                    }
                }
                state->touch(target);
                auto& source = state->source;
                // Tile 0 was already scanned out, so later work on the
                // presented EDRAM, whatever its shape, would change the guest
                // frame after it was copied. Any attachment of a set may alias it.
                if (state->scanoutFrozen(target) && epoch.failure.empty() &&
                    (target.extraColorTargets || state->presented(target) || state->scannedOut(target.edramBase) ||
                     (current.light.depthBase && state->scannedOut(*current.light.depthBase))))
                    epoch.failure = describe("tiled_scanout_in_progress: target " + targetText(target));
                if (presentable(target))
                {
                    // Gamebryo tiled frame begins at 0x8250F988; 0x8250B168
                    // clears tile 0 only for nonzero mode, so prior EDRAM may
                    // show.
                    const auto extras      = std::span(drawn.extraTargets).first(std::min<std::size_t>(drawn.extraTargetCount, drawn.extraTargets.size()));
                    const bool writesColor = (drawn.blend.writeMask & 0xF) != 0 ||
                                             std::ranges::any_of(extras, [](const NativeDrawReplayExtraTarget& extra)
                                                                 {
                                                                     return (extra.blend.writeMask & 0xF) != 0;
                                                                 });
                    if (state->tilingUndefined && writesColor && epoch.failure.empty())
                    {
                        const auto& tiling  = current.light.tiling;
                        auto        failure = describe(!state->colorAliased.empty() && !state->undefinedByScanout ? "presented_edram_aliased: " + state->colorAliased + " target " + targetText(target)
                                                       : !state->undefinedByScanout                               ? "tiled_target_uncleared: target " + targetText(target)
                                                       : !tiling                                                  ? std::string("presented_draw_before_clear: tiling unread")
                                                       : !tiling->Active()                                        ? std::string("presented_draw_before_clear: untiled")
                                                                                                                  : std::format("presented_draw_before_clear: tiles {} predicated {} mask {:#x}", tiling->count, tiling->predicated, tiling->predicateMask));
                        if (current.light.presentedWrite && state->holdPresentedWrite(*current.light.presentedWrite, failure, mark))
                            held = true;
                        else if (epoch.failure.empty())
                            epoch.failure = current.heavy.presentedWriteRefusal.empty() ? failure : failure + "; dead_write_unproven: " + current.heavy.presentedWriteRefusal;
                    }
                    else if (current.light.depthBase && epoch.failure.empty() &&
                             (current.light.decoded ? (drawn.depth.enabled && state->depthUndefined) || (drawn.stencil.enabled && state->stencilUndefined)
                                                    : state->depthUndefined || state->stencilUndefined))
                        epoch.failure = describe(std::format("{}: depth {:03X} target {}", state->depthAliased.empty() ? "tiled_depth_uncleared" : "presented_edram_aliased: " + state->depthAliased, *current.light.depthBase, targetText(target)));
                    if (!held)
                    {
                        if (current.light.decoded)
                            state->adoptBase(target.edramBase);
                        epoch.work.push_back({ mark, take(), state->presentedPass(target) });
                        epoch.work.back().needs = current.light.needs;
                        carried                 = current.light.needs != 0;
                        state->presentedWork    = true;
                    }
                }
                else if (source.initialized)
                {
                    const auto& content = *source.content;
                    if (content.tiling && !content.defined && content.clearedSlots != (1U << (target.extraColorTargets + 1)) - 1)
                    {
                        if (epoch.failure.empty())
                            epoch.failure = describe(std::format("mrt_clear_incomplete: slots {:#x}", content.clearedSlots));
                    }
                    else if (content.tiling && (content.resolvedTile || content.resolvedSlots))
                    {
                        if (epoch.failure.empty())
                            epoch.failure = describe(std::format("tiled_source_resolving: tile {} slots {:#x} target {}", content.resolvedTile, content.resolvedSlots, targetText(target)));
                    }
                    if (source.content.use_count() > 1)
                        source.content = std::make_shared<SourceContent>(*source.content);
                    source.content->draws.push_back(take());
                    source.content->needs = std::max(source.content->needs, current.light.needs);
                    sourced               = current.light.needs != 0;
                }
                else if (current.light.overwrite)
                {
                    SourceContent content;
                    content.lineage = state->newLineage();
                    content.draws.push_back(take());
                    content.needs      = current.light.needs;
                    sourced            = current.light.needs != 0;
                    content.defined    = current.light.overwrite;
                    content.tiling     = current.light.overwriteTiling;
                    source.initialized = true;
                    source.partial     = false;
                    source.content     = std::make_shared<SourceContent>(std::move(content));
                    if (content.tiling)
                    {
                        state->tilingUndefined    = true;
                        state->undefinedByScanout = false;
                        state->colorAliased.clear();
                    }
                }
            }
            else if (epoch.failure.empty())
                epoch.failure = describe("admitted_without_native_draw");
        }
        else
        {
            if (matched && current.light.decoded)
                state->touch(*current.light.decoded);
            state->source.partial = true;
            if (state->config.mode != NativeDrawMode::Strict)
            {
                ++epoch.coverage.skipped[static_cast<std::size_t>(*verdict)];
                if (!rasterOnly(*verdict) && state->config.mode == NativeDrawMode::Skip)
                {
                    if (epoch.failure.empty())
                        epoch.failure = describe(std::string(NativeDrawReasonName(*verdict)) + "_not_skippable");
                }
                else if (epoch.firstRejection.empty())
                    epoch.firstRejection = describe(NativeDrawReasonName(*verdict));
            }
            else
            {
                ++epoch.coverage.rejected[static_cast<std::size_t>(*verdict)];
                if (epoch.failure.empty())
                    epoch.failure = describe(NativeDrawReasonName(*verdict));
            }
        }
        if (!held && epoch.presentedWrites)
            state->endPresentedWrites(then());
    }
    catch (...)
    {
        try
        {
            std::lock_guard lock(state->mutex);
            if (state->epoch.failure.empty())
                state->epoch.failure = "frame_record_failed";
            state->source.partial = true;
        }
        catch (...)
        {
        }
    }
    if (carried)
        state->count(State::ReservedPresented);
    else if (sourced)
        state->count(State::ReservedSource);
    else if (matched && current.light.needs)
    {
        try
        {
            state->count(State::ReserveGuard);
            FlushThrough(current.light.needs);
        }
        catch (...)
        {
        }
    }
    if (matched)
    {
        if (refusal && verdict)
        {
            try
            {
                *refusal = current.heavy.detail;
            }
            catch (...)
            {
            }
        }
        if (direct)
        {
            current.heavy.detail.clear();
            current.heavy.presentedWriteRefusal.clear();
            current.heavy.admitted.reset();
            current.heavy.refused.reset();
            spendDraft(current);
        }
        else
            resetDraft(current);
        draftClean = true;
    }
    return mark;
}

std::uint64_t NativeFrameAssembler::NumberOperation()
{
    std::lock_guard lock(state->mutex);
    return ++state->opMark;
}

std::uint64_t NativeFrameAssembler::Clear(const GuestClear& clear, std::string& error)
{
    std::lock_guard lock(state->mutex);
    const auto&     target = clear.target.native;
    auto&           epoch  = state->epoch;
    // The guest still cleared: a later guest-memory resolve of this target
    // reports partial (held in skip mode) instead of encoding unknown content.
    // Each refusal ends with the clear's form, so one log line names it.
    const auto rejectFormed = [&](std::string detail)
    {
        state->touch(target);
        state->source.partial = true;
        state->skipClear(target, detail);
        error = std::move(detail);
        return std::uint64_t(0);
    };
    const auto reject = [&](std::string detail)
    {
        return rejectFormed(detail + " (" + clearText(clear) + ")");
    };
    const auto refuse = [&](std::string detail)
    {
        detail += " (" + clearText(clear) + ")";
        if (epoch.failure.empty())
            epoch.failure = detail;
        return rejectFormed(std::move(detail));
    };
    if (epoch.presentedWrites)
    {
        if (const auto gap = state->presentedWritesUncovered(clear); gap.empty())
        {
            epoch.presentedWrites.reset();
            epoch.heldFrom = 0;
        }
        else
            state->endPresentedWrites("then clear: " + gap);
    }
    const bool  depthOnly = clear.index == kGuestDepthOnlyClearIndex;
    const auto& rect      = clear.clear.rectangle;
    const bool  ended     = state->endedDepth(clear);
    if (!ended)
        state->endedSet.reset();
    if (state->scanoutFrozen(target) &&
        (target.extraColorTargets || state->presented(target) || (clear.clear.color && state->scannedOut(target.edramBase)) ||
         (clear.depth && (clear.clear.depth || clear.clear.stencil) && state->scannedOut(clear.depth->edramBase))))
        return refuse("tiled_scanout_in_progress");
    if (ended)
    {
        if (clear.predicate || (clear.flags & ~0x30U) || clear.clear.color)
        {
            state->endedSet.reset();
            return reject("clear_form_unsupported: ended_set " +
                          failed({ { clear.predicate != 0, "predicated" }, { (clear.flags & ~0x30U) != 0, "flags" }, { clear.clear.color, "color" } }));
        }
        const auto mark     = ++state->opMark;
        state->recordedMark = std::max(state->recordedMark, mark);
        if (!epoch.firstSequence)
            epoch.firstSequence = mark;
        epoch.lastSequence = mark;
        return mark;
    }
    if (clear.predicate && clear.tiling.Active() && !depthOnly)
    {
        if (const auto form = tiledClearForm(clear); !form.empty())
            return reject("clear_form_unsupported: " + form);
        if (presentable(target) && state->presentedWork)
            return reject("clear_form_unsupported: tiled_clear_after_work");
    }
    else if (clear.predicate && depthOnly)
        return reject(std::format("clear_form_unsupported: depth_clear_predicated {:#x}", clear.tiling.predicateMask));
    else if (clear.predicate)
        return reject(std::format("clear_form_unsupported: predicated_untiled {:#x}", clear.tiling.predicateMask));
    if (!depthOnly && clear.target.colorCount > 1)
    {
        std::uint64_t mark = 0;
        if (auto refusal = state->clearSet(clear, mark); !refusal.empty())
            return reject(std::move(refusal));
        return mark;
    }
    // An off-screen color clear may stop short of the surface's tile-rounded
    // extent, as the Hall of Glory panels' 900x675 clears of their 928x688
    // surface do; only that rectangle then holds modeled content.
    const bool            wholeTarget = !rect.left && !rect.top && rect.right == static_cast<std::int32_t>(target.width) && rect.bottom == static_cast<std::int32_t>(target.height);
    const bool            originRect  = !rect.left && !rect.top && rect.right > 0 && rect.bottom > 0 && rect.right <= static_cast<std::int32_t>(target.width) &&
                                        rect.bottom <= static_cast<std::int32_t>(target.height) && !presentable(target);
    std::optional<Target> work;
    if (depthOnly)
    {
        if (state->failure || (clear.flags & ~0x30U) || clear.clear.color || !clear.depth)
            return reject("clear_form_unsupported: depth_only " + failed({ { state->failure.has_value(), "after_failure" },
                                                                           { (clear.flags & ~0x30U) != 0, "flags" },
                                                                           { clear.clear.color, "color" },
                                                                           { !clear.depth, "no_depth_surface" } }));
        if (!presentable(target) || !state->mainBase || state->mainDepthBase != clear.depth->edramBase)
            return reject(std::format("depth_clear_target_unmodeled: {:03X}", clear.depth->edramBase));
        const bool whole = !rect.left && !rect.top && rect.right == static_cast<std::int32_t>(kOutputWidth) && rect.bottom == static_cast<std::int32_t>(kOutputHeight);
        if (!whole && (clear.clear.depth || !clear.clear.stencil))
            return reject(std::format("clear_form_unsupported: depth_clear_rect {},{},{},{}", rect.left, rect.top, rect.right, rect.bottom));
        work = state->presentedPass(Target{ kOutputWidth, kOutputHeight, 4, NativeDrawReplayTargetFormat::Rgba8, *state->mainBase });
    }
    else if (state->failure || clear.index != 0 || (clear.flags & ~0x3FU) || !clear.clear.color || (!wholeTarget && !originRect))
        return reject("clear_form_unsupported: color " +
                      failed({ { state->failure.has_value(), "after_failure" },
                               { clear.index != 0, "index" },
                               { (clear.flags & ~0x3FU) != 0, "flags" },
                               { !clear.clear.color, "no_color" },
                               { !wholeTarget && !originRect, "rect" } }));
    else if ((clear.clear.depth || clear.clear.stencil) && !clear.depth)
        return reject("clear_form_unsupported: depth_surface_undecoded");
    else if ((clear.clear.depth || clear.clear.stencil) && target.format != NativeDrawReplayTargetFormat::Rgba8)
        return reject("clear_form_unsupported: depth_clear_packed_target");
    else if (presentable(target))
    {
        work = state->presentedPass(target);
        if (clear.depth)
            work->depthEdramBase = clear.depth->edramBase;
    }
    if (depthOnly && state->tilingUndefined)
        return refuse("tiled_target_uncleared");
    const auto            depthBase = clear.depth ? clear.depth->edramBase : kNoDepthEdramBase;
    const auto            value     = hostClear(clear.clear, target.format);
    NativeRenderFrame     validation;
    NativeRenderFramePass pass;
    pass.target                = work.value_or(target);
    pass.target.depthEdramBase = work ? work->depthEdramBase : depthBase;
    pass.presented             = work.has_value();
    pass.clears.push_back(value);
    if (!work && pass.target.format == NativeDrawReplayTargetFormat::Rg16Snorm)
        pass.target.format = NativeDrawReplayTargetFormat::Rgba8;
    validation.passes.push_back(std::move(pass));
    if (!ValidateNativeRenderFramePrefix(validation, error))
        return reject("clear_form_unsupported: " + error);
    const auto mark     = ++state->opMark;
    state->recordedMark = std::max(state->recordedMark, mark);
    if (!epoch.firstSequence)
        epoch.firstSequence = mark;
    epoch.lastSequence = mark;
    auto& source       = state->source;
    if (depthOnly)
    {
        if (!rect.left && !rect.top && rect.right == static_cast<std::int32_t>(kOutputWidth) && rect.bottom == static_cast<std::int32_t>(kOutputHeight))
            state->definePresentedDepth(clear.clear.depth, clear.clear.stencil);
        state->touch(Target{ kOutputWidth, kOutputHeight, 4, NativeDrawReplayTargetFormat::Rgba8, *state->mainBase });
        epoch.work.push_back({ mark, {}, *work, clear.clear });
        state->presentedWork = true;
        return mark;
    }
    state->touch(target);
    source.partial = false;
    if (work)
    {
        source.initialized = false;
        source.content.reset();
        state->adoptBase(target.edramBase);
        if (const auto& range = clear.target.ranges[0]; range.end > range.begin)
            state->mainRange = range;
        if (clear.depth)
        {
            if (state->mainDepthBase != depthBase || clear.depth->range.end <= clear.depth->range.begin)
                state->mainDepthRange.reset();
            if (clear.depth->range.end > clear.depth->range.begin)
                state->mainDepthRange = clear.depth->range;
            state->mainDepthBase = depthBase;
        }
        state->tilingUndefined = false;
        state->colorAliased.clear();
        if (clear.depth)
            state->definePresentedDepth(clear.clear.depth, clear.clear.stencil);
        epoch.work.push_back({ mark, {}, *work, clear.clear });
        state->presentedWork = true;
        if (clear.predicate)
        {
            epoch.tiledClear       = mark;
            epoch.tiledClearTiling = clear.tiling;
        }
    }
    else
    {
        source.initialized             = true;
        source.content                 = std::make_shared<SourceContent>(SourceContent{ { value }, {}, depthBase });
        source.content->lineage        = state->newLineage();
        source.content->depthDefined   = clear.depth && clear.clear.depth;
        source.content->stencilDefined = clear.depth && clear.clear.stencil;
        if (!depthOnly && !wholeTarget)
            source.content->defined = rect;
        const auto cause   = "off-screen clear " + targetText(target);
        const auto touched = [&](const GuestEdramRange& range, std::uint32_t pitch, std::uint32_t samples, bool tiled)
        {
            const auto tiles = tiled ? std::nullopt : GuestEdramRectRange(range, pitch, samples, rect.left, rect.top, rect.right, rect.bottom);
            return tiles.value_or(range);
        };
        if (const auto tiles = touched(clear.target.ranges[0], clear.target.surfacePitch, target.sampleCount, clear.target.tiling.has_value()); tiles.end > tiles.begin || tiles == clear.target.ranges[0])
            state->aliasPresented(target.edramBase, tiles, cause);
        if (clear.depth && (clear.clear.depth || clear.clear.stencil))
            if (const auto tiles = touched(clear.depth->range, clear.depth->pitch, clear.depth->sampleCount, clear.depth->tiled); tiles.end > tiles.begin || tiles == clear.depth->range)
                state->aliasPresented(clear.depth->edramBase, tiles, cause);
    }
    return mark;
}

namespace
{

// Settles the surface registry once the scope's locks are released, so the
// images entries ended owing land before a later resolve's.
struct SettleOnExit
{
    const std::shared_ptr<ResolveSurfaceRegistry>& surfaces;

    ~SettleOnExit()
    {
        if (surfaces)
            surfaces->Settle();
    }
};

} // namespace

std::uint64_t NativeFrameAssembler::Resolve(const GuestTarget& target, const GuestResolveCopy& copy, bool frontbuffer, bool& partial, std::string& error)
{
    const SettleOnExit settled{ state->config.surfaces };
    std::unique_lock   lock(state->mutex);
    const auto&        native = target.native;
    auto&              source = state->source;
    const bool         reads  = source.target && *source.target == native;
    partial                   = !frontbuffer && reads && source.partial;

    state->endPresentedWrites("then resolve");
    state->applyWrites();
    state->dropScanouts(&copy, !(frontbuffer && target.tiling));

    struct SurfaceOverwrite
    {
        NativeFrameAssembler::State& state;
        std::uint64_t                begin, end;

        ~SurfaceOverwrite()
        {
            if (state.config.surfaces && !state.surfaceNoted)
                state.config.surfaces->Overwritten(begin, end);
        }
    } surfaceOverwrite{ *state, copy.destBase, resolveDestEnd(copy) };

    state->surfaceNoted = false;

    // The guest cleared the source whatever the verdict below, so every exit
    // drops it; host replay of a later resolve would read the pre-clear bytes.
    struct ClearAfter
    {
        NativeFrameAssembler::State& state;
        const Target&                target;
        bool                         enabled;

        ~ClearAfter()
        {
            if (enabled)
                state.clearedByResolve(target);
        }
    };

    const bool tiled = frontbuffer && target.tiling;
    ClearAfter clearAfter{ *state, native, !tiled && !(!frontbuffer && target.tiling) && (copy.copyControl & kCopyClearBits) != 0 };

    const bool presentedTiles = !frontbuffer && presentable(native) && target.tiling;
    if (!state->failure && !frontbuffer && presentable(native) && !presentedTiles)
    {
        error = "resolve_presented_unmodeled (" + copyText(target, copy) + ")";
        return 0;
    }
    if (state->failure || (!frontbuffer && (!reads || (!source.initialized && !presentedTiles))))
    {
        error = std::format("resolve_source_unmodeled: {} ({})",
                            failed({ { state->failure.has_value(), "after_failure" },
                                     { !frontbuffer && !reads, "other_source" },
                                     { !frontbuffer && reads && !source.initialized && !presentedTiles, "uninitialized" } }),
                            copyText(target, copy));
        return 0;
    }
    if (partial)
    {
        error = "resolve_source_partial (" + copyText(target, copy) + ")";
        return 0;
    }
    // The swap presents the assembled presented target, so a scanout copy of
    // another base or format would present content the guest never scanned
    // out. The extent is not compared: the presented target is named by base.
    if (frontbuffer && (native.format != NativeDrawReplayTargetFormat::Rgba8 || (state->mainBase && native.edramBase != *state->mainBase)))
    {
        error = std::format("resolve_frontbuffer_source: {}x{}x{} format {} at {:#x}, presented base {:#x}", native.width, native.height, native.sampleCount, static_cast<unsigned>(native.format), native.edramBase, state->mainBase.value_or(native.edramBase));
        return 0;
    }
    auto&      epoch  = state->epoch;
    const auto refuse = [&](std::string detail)
    {
        error = std::move(detail);
        if (epoch.failure.empty())
            epoch.failure = error;
        return std::uint64_t(0);
    };
    if (frontbuffer && state->tilingUndefined && (!tiled || !epoch.tiled))
        return refuse((state->colorAliased.empty() || state->undefinedByScanout ? std::string("tiled_target_uncleared") : "presented_edram_aliased: " + state->colorAliased) + " (" +
                      copyText(target, copy) + ")");
    const auto submitsEagerly = [&](std::uint64_t mark)
    {
        return mark && !frontbuffer && state->config.resolveGraph && state->config.eagerGraphSegments && state->config.completion && !epoch.work.empty() &&
               epoch.work.back().sequence == mark &&
               (state->graphable(epoch.work.back()) || (state->flushThread.joinable() && epoch.work.back().source)) && state->config.completion->ReadyForSegment();
    };
    const auto submitted = [&](std::uint64_t mark)
    {
        if (submitsEagerly(mark))
        {
            const auto epochs   = state->epochs;
            const bool terminal = !state->graphable(epoch.work.back());
            lock.unlock();
            if (state->flushThread.joinable())
            {
                {
                    std::lock_guard post(state->flushMutex);
                    state->flushMark   = std::max(state->flushMark, mark);
                    state->flushEpoch  = epochs;
                    state->postedMark  = state->postedEpoch == epochs ? std::max(state->postedMark, mark) : mark;
                    state->postedEpoch = epochs;
                }
                state->flushWake.notify_one();
                state->count(State::EagerPosted);
                if (terminal)
                    state->count(State::EagerTerminalPosted);
            }
            else
                (void)FlushThrough(mark);
        }
        return mark;
    };
    if (presentedTiles)
        return submitted(state->resolvePresentedTile(target, copy, error));
    if (!frontbuffer && target.tiling)
        return submitted(state->resolveTile(target, copy, error));
    if (frontbuffer && (copy.destInfo & ~kScanoutDestSwap) != kScanoutDestForm)
        return refuse(std::format("resolve_frontbuffer_dest_unsupported: {:08X}", copy.destInfo));
    if (frontbuffer && copy.destPitch != kScanoutDestPitch)
        return refuse(std::format("resolve_frontbuffer_pitch_unsupported: {:08X}", copy.destPitch));
    if (frontbuffer && !tiled &&
        (copy.rectX || copy.rectY || copy.rectWidth != kOutputWidth || copy.rectHeight != kOutputHeight || copy.destX || copy.destY ||
         (copy.copyControl & ~kCopyClearBits) != kScanoutControl))
        return refuse(std::format("resolve_frontbuffer_form: rect {},{},{},{} point {},{} control {:08X}", copy.rectX, copy.rectY, copy.rectX + copy.rectWidth, copy.rectY + copy.rectHeight, copy.destX, copy.destY, copy.copyControl));
    if (tiled)
    {
        if (!epoch.tiled)
        {
            const auto end = resolveDestEnd(copy);
            epoch.tiled    = TiledScanout{ *target.tiling, native, copy.destBase, copy.destInfo, end, state->watch(copy.destBase, end) };
        }
        auto&      scanout = *epoch.tiled;
        const auto index   = scanout.received;
        if (copy.destBase != scanout.destBase || copy.destInfo != scanout.destInfo)
            return refuse(std::format("resolve_frontbuffer_dest_mismatch: tile {} {:08X} at {:08X} after {:08X} at {:08X}", index, copy.destInfo, copy.destBase, scanout.destInfo, scanout.destBase));
        if (scanout.target != native || scanout.tiling.count != target.tiling->count || scanout.tiling.rects != target.tiling->rects ||
            index >= scanout.tiling.count || !tilesCoverScreen(scanout.tiling))
            return refuse(std::format("tiled_scanout_form: tile {} of {}", index, target.tiling->count));
        const auto& rect = scanout.tiling.rects[index];
        const bool  last = index + 1 == scanout.tiling.count;
        if (target.tiling->predicated != 1 || target.tiling->predicateMask != 3U << (2 * index))
            return refuse(std::format("tiled_scanout_form: tile {} predicate {} mask {:#x}", index, target.tiling->predicated, target.tiling->predicateMask));
        if (copy.rectX != rect.x0 || copy.rectY != rect.y0 || copy.rectWidth != rect.x1 - rect.x0 || copy.rectHeight != rect.y1 - rect.y0 ||
            copy.destX != rect.x0 || copy.destY != rect.y0 || (copy.copyControl & ~kCopyClearBits) != kScanoutControl ||
            (copy.copyControl & kCopyClearBits) != (last ? 0 : kCopyClearBits))
            return refuse(std::format("tiled_scanout_form: tile {} rect {},{},{},{} point {},{} control {:08X}", index, copy.rectX, copy.rectY, copy.rectX + copy.rectWidth, copy.rectY + copy.rectHeight, copy.destX, copy.destY, copy.copyControl));
        if (!last)
        {
            const auto& next = scanout.tiling.rects[index + 1];
            if (next.x1 - next.x0 > rect.x1 - rect.x0 || next.y1 - next.y0 > rect.y1 - rect.y0)
                return refuse(std::format("tiled_background_extent: tile {} is {}x{}, tile {} cleared {}x{}", index + 1, next.x1 - next.x0, next.y1 - next.y0, index, rect.x1 - rect.x0, rect.y1 - rect.y0));
            scanout.backgrounds.push_back(scanoutClear(copy, next));
        }
        ++scanout.received;
        state->tilingUndefined = state->depthUndefined = state->stencilUndefined = true;
        state->undefinedByScanout                                                = true;
        state->depthAliased.clear();
    }
    auto resolved = copy;
    if (!frontbuffer)
    {
        std::string form;
        const auto  select  = (copy.copyControl >> 4) & 7;
        const auto  defined = source.content && source.content->defined ? *source.content->defined
                                                                        : NativeDrawReplayScissor{ 0, 0, static_cast<std::int32_t>(native.width), static_cast<std::int32_t>(native.height) };
        if (native.extraColorTargets)
            form = std::format("resolve_form_unsupported: format {} targets {}", static_cast<unsigned>(native.format), native.extraColorTargets + 1);
        else if (copy.rectX || copy.rectY || copy.destX || copy.destY || defined.left || defined.top || !copy.rectWidth || !copy.rectHeight ||
                 copy.rectWidth > static_cast<std::uint32_t>(defined.right) || copy.rectHeight > static_cast<std::uint32_t>(defined.bottom))
            form = std::format("resolve_form_unsupported: rect {},{},{}x{} point {},{} of {},{},{},{}", copy.rectX, copy.rectY, copy.rectWidth, copy.rectHeight, copy.destX, copy.destY, defined.left, defined.top, defined.right, defined.bottom);
        else if ((copy.copyControl & ~0x70U) != 0x100000 || (select && (native.sampleCount == 1 || (select != 1 && select != 4))))
            form = std::format("resolve_form_unsupported: control {:08X} samples {}", copy.copyControl, native.sampleCount);
        else if (auto full = state->pendingImagesFull())
            form = std::move(*full);
        if (!form.empty())
        {
            error = std::move(form);
            return 0;
        }
        resolved.packing = colorPacking(native.format, false);
    }
    const auto mark     = ++state->opMark;
    state->recordedMark = std::max(state->recordedMark, mark);
    if (!epoch.firstSequence)
        epoch.firstSequence = mark;
    epoch.lastSequence = mark;
    if (!frontbuffer)
    {
        epoch.work.push_back({ mark, {}, native, {}, resolved, source.content });
        state->notePendingImage(mark, resolved);
        if (clearAfter.enabled && submitsEagerly(mark))
        {
            state->clearedByResolve(native);
            clearAfter.enabled = false;
        }
        return submitted(mark);
    }
    else
    {
        state->touch(native);
        if (!tiled || epoch.tiled->received == epoch.tiled->tiling.count)
        {
            epoch.frontbuffer = true;
            ScanoutRecord record{ copy.destBase, resolveDestEnd(copy) };
            if (tiled)
            {
                record.end         = epoch.tiled->end;
                record.watchedFrom = epoch.tiled->watchedFrom;
                record.overwriter  = epoch.tiled->overwriter;
            }
            else
                record.watchedFrom = state->watch(copy.destBase, record.end);
            if (record.overwriter.empty())
                record.destInfo = copy.destInfo;
            epoch.scanout = std::move(record);
        }
        if (!state->mainBase)
            state->adoptBase(native.edramBase);
    }
    return mark;
}

completion::GuestImageTake NativeFrameAssembler::TakeGuestImage(std::uint64_t mark)
{
    if (!state->config.completion)
        return { std::nullopt, "no_completion_source", false };
    if (state->config.surfaces && state->writesGate())
        return takeHeld(mark);
    const auto pending = [&](auto&& apply)
    {
        std::lock_guard lock(state->mutex);
        if (const auto found = std::ranges::find(state->pendingImages, mark, &PendingImage::mark); found != state->pendingImages.end())
            apply(*found);
    };
    pending([](PendingImage& image)
            {
                image.taking = true;
            });
    completion::GuestImageTake take;
    try
    {
        take = state->config.completion->TakeGuestImage(mark);
    }
    catch (...)
    {
        pending([](PendingImage& image)
                {
                    image.taking = false;
                });
        state->imageTaken.notify_all();
        throw;
    }
    pending([&](PendingImage& image)
            {
                if (!image.image && take.image)
                    image.image = std::make_shared<const GuestResolveImage>(*take.image);
                image.taking = false;
            });
    state->imageTaken.notify_all();
    return take;
}

completion::GuestImageTake NativeFrameAssembler::takeHeld(std::uint64_t mark)
{
    auto&                                  surfaces = *state->config.surfaces;
    completion::GuestImageTake             take;
    std::shared_ptr<const IHeldGuestImage> held;
    const auto                             find = [&]
    {
        return std::ranges::find(state->pendingImages, mark, &PendingImage::mark);
    };
    {
        std::lock_guard lock(state->mutex);
        if (const auto found = find(); found != state->pendingImages.end())
            found->taking = true;
    }
    PendingImage writing;
    auto         decision = ResolveSurfaceHold::Write;
    try
    {
        take = state->config.completion->HoldGuestImage(mark, held);
        {
            std::lock_guard lock(state->mutex);
            const auto      found = find();
            decision              = surfaces.Holds(mark);
            const auto bytes      = held ? held->Bytes() : 0;
            const auto dropping   = surfaces.PendingDrops();
            const bool dropped    = found != state->pendingImages.end() && (found->dropped || std::ranges::find(dropping, mark) != dropping.end());
            if (dropped && !take.closing && take.error.empty())
            {
                state->pendingImageEnded(*found);
                state->pendingImages.erase(found);
                take      = {};
                take.held = true;
            }
            else if (found != state->pendingImages.end())
            {
                if (held && decision == ResolveSurfaceHold::Hold && state->heldImages < state->config.heldImageLimit)
                {
                    found->held      = std::move(held);
                    found->heldBytes = bytes;
                    found->taking    = false;
                    ++state->heldImages;
                    state->heldBytes += bytes;
                    surfaces.SetHeldBytes(state->heldBytes);
                    take.held = true;
                }
                else
                    writing = *found;
            }
        }
        if (take.held)
        {
            state->imageTaken.notify_all();
            return take;
        }
        if (held)
            take = held->Encode();
        if (take.image)
            decision == ResolveSurfaceHold::Locked ? surfaces.CountLockReadbacks(1) : surfaces.CountFlushes(1);
        // Older held images this one overwrites land first.
        if (take.image && writing.mark)
        {
            std::vector<ClaimedImage> claimed;
            {
                std::lock_guard lock(state->mutex);
                writing.image = nullptr;
                claimed       = state->claimHeld([](const PendingImage&)
                                                 {
                                               return false;
                                                 },
                                                 writing);
            }
            auto takes = state->encodeClaimed(claimed);
            for (std::size_t i = 0; i < claimed.size(); ++i)
            {
                if (takes[i].image)
                {
                    take.before.emplace_back(claimed[i].mark, std::move(*takes[i].image));
                    continue;
                }
                {
                    state->failImage(claimed[i].mark);
                    std::lock_guard lock(state->mutex);
                    if (!state->failure && state->config.mode != NativeDrawMode::Census)
                        state->failure = std::format("held_image_unwritten: op mark {}: {}", claimed[i].mark, takes[i].error);
                }
                state->imageEnded(claimed[i].mark, false);
            }
            surfaces.CountFlushes(take.before.size());
        }
    }
    catch (...)
    {
        {
            std::lock_guard lock(state->mutex);
            if (const auto found = find(); found != state->pendingImages.end())
                found->taking = false;
        }
        state->imageTaken.notify_all();
        throw;
    }
    {
        std::lock_guard lock(state->mutex);
        if (const auto found = find(); found != state->pendingImages.end())
        {
            if (!found->image && take.image)
                found->image = std::make_shared<const GuestResolveImage>(*take.image);
            found->taking = false;
        }
    }
    state->imageTaken.notify_all();
    return take;
}

void NativeFrameAssembler::GuestImageWritten(std::uint64_t mark)
{
    state->imageEnded(mark, true);
}

void NativeFrameAssembler::BindGuestImageDebt(std::shared_ptr<completion::GuestImageDebt> debt)
{
    // Start allows one ledger per service, so a live binding is kept and a second is refused.
    std::lock_guard lock(state->imageDebtMutex);
    if (state->imageDebt.expired())
        state->imageDebt = debt;
}

void NativeFrameAssembler::GuestImageSkipped(std::uint64_t mark)
{
    state->imageEnded(mark, false);
}

NativeResolveGraphStats NativeFrameAssembler::ResolveGraphStats() const noexcept
{
    const auto read = [&](State::GraphCount which)
    {
        return state->graphCounts[which].load(std::memory_order_relaxed);
    };
    NativeResolveGraphStats stats;
    stats.continuations                 = read(State::Continuation);
    stats.replays                       = read(State::Replay);
    stats.notReady                      = read(State::NotReady);
    stats.signed16                      = read(State::Signed16);
    stats.noSource                      = read(State::NoSource);
    stats.swapBatch                     = read(State::SwapBatch);
    stats.eagerPosted                   = read(State::EagerPosted);
    stats.eagerFlushes                  = read(State::EagerFlushes);
    stats.lookupFlushUnposted           = read(State::LookupFlushUnposted);
    stats.lookupFlushPosted             = read(State::LookupFlushPosted);
    stats.lookupFlushNs                 = read(State::LookupFlushNs);
    stats.eagerTerminalPosted           = read(State::EagerTerminalPosted);
    stats.lookupFlushPresentedSingle    = read(State::LookupFlushPresentedSingle);
    stats.lookupFlushPresentedAssembled = read(State::LookupFlushPresentedAssembled);
    stats.lookupFlushOtherSingle        = read(State::LookupFlushOtherSingle);
    stats.lookupFlushOtherAssembled     = read(State::LookupFlushOtherAssembled);
    stats.reserved                      = read(State::Reserved);
    stats.reservedPresented             = read(State::ReservedPresented);
    stats.reservedSource                = read(State::ReservedSource);
    stats.reserveCuts                   = read(State::ReserveCut);
    stats.reserveGuards                 = read(State::ReserveGuard);
    stats.reserveSwapSplits             = read(State::ReserveSwapSplit);
    stats.reserveRefusedCensus          = read(State::ReserveRefusedCensus);
    stats.reserveRefusedAssembled       = read(State::ReserveRefusedAssembled);
    stats.reserveRefusedNotPosted       = read(State::ReserveRefusedNotPosted);
    stats.reserveRefusedTiledClear      = read(State::ReserveRefusedTiledClear);
    stats.reservedAssembled             = read(State::ReservedAssembled);
    stats.reservedAssembledRefused      = read(State::ReservedAssembledRefused);
    for (std::size_t which = 0; which < stats.aliasMisses.size(); ++which)
        stats.aliasMisses[which] = state->aliasMisses[which].Read();
    for (std::size_t which = 0; which < stats.aliasForms.size(); ++which)
        stats.aliasForms[which] = state->aliasForms[which].Read();
    stats.castable = state->config.castableGuestWords;
    return stats;
}

#if REREVVED_DEVELOPER
bool NativeFrameAssembler::HostStampsFor(std::uint64_t target, completion::HostStamps& out) const
{
    return state->config.completion && state->config.completion->HostStampsFor(target, out);
}

#endif

std::uint64_t NativeFrameAssembler::LastSubmitted() const
{
    std::lock_guard serialized(state->swapMutex);
    return state->lastFence;
}

void NativeFrameAssembler::DiscardGuestImagesThrough(std::uint64_t mark)
{
    {
        std::lock_guard lock(state->mutex);
        std::erase_if(state->pendingImages, [&](const PendingImage& image)
                      {
                          if (image.mark > mark || image.held)
                              return false;
                          state->pendingImageEnded(image);
                          return true;
                      });
    }
    if (state->config.completion)
        state->config.completion->DiscardGuestImagesThrough(mark);
}

bool NativeFrameAssembler::ReadResolved(std::uint32_t                                     address,
                                        std::uint32_t                                     size,
                                        const std::function<std::vector<std::uint8_t>()>& read,
                                        std::vector<std::uint8_t>&                        bytes,
                                        std::string&                                      error,
                                        ReadResolvedTrace*                                trace)
{
    error.clear();
    const std::uint64_t begin = address, end = begin + size;
    const auto          overlapping = [&]
    {
        std::vector<std::pair<std::uint64_t, std::shared_ptr<const GuestResolveImage>>> found;
        std::lock_guard                                                                 lock(state->mutex);
        for (const auto& image : state->pendingImages)
            if (image.begin < end && begin < image.end)
                found.emplace_back(image.mark, image.image);
        return found;
    };
    try
    {
        state->flushHeld(begin, end);
        for (const auto& [mark, image] : overlapping())
        {
            if (trace && !trace->overlapped)
            {
                trace->overlapped = true;
                trace->mark       = mark;
            }
            if (image)
                continue;
            if (state->droppingAt(mark))
                continue;
            if (state->heldAt(mark))
            {
                state->flushHeld(begin, end);
                continue;
            }
            if (trace)
                trace->flushed = true;
            if (!state->config.completion)
            {
                error = "resolve_image_unavailable: no_completion_source";
                return false;
            }
            completion::DrawFlush flush;
            const auto            deadline = std::chrono::steady_clock::now() + kResolvedWait;
            while (!(flush = FlushThrough(mark)).fence && flush.retry && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (!flush.fence)
            {
                error = std::format("resolve_image_unsubmitted: op mark {}{}", mark, flush.error.empty() ? "" : ": " + flush.error);
                return false;
            }
            auto             take = state->config.completion->PeekGuestImage(mark, kResolvedWait);
            std::unique_lock lock(state->mutex);
            const auto       find = [&]
            {
                return std::ranges::find(state->pendingImages, mark, &PendingImage::mark);
            };
            if (!take.image)
                state->imageTaken.wait_until(lock, deadline + kResolvedWait, [&]
                                             {
                                                 const auto found = find();
                                                 return found == state->pendingImages.end() || !found->taking;
                                             });
            const auto found = find();
            if (found == state->pendingImages.end() || found->image)
                continue;
            if (found->held)
            {
                lock.unlock();
                state->flushHeld(begin, end);
                continue;
            }
            if (!take.image)
            {
                if (take.closing)
                    state->stopped = true;
                error = std::format("resolve_image_unavailable: op mark {}: {}", mark, take.closing ? std::string(kNativeCompletionClosing) : take.error);
                return false;
            }
            found->image = std::make_shared<const GuestResolveImage>(std::move(*take.image));
        }
        // A retirement before snapshot is written before the read; a concurrent
        // retirement triggers another guest-memory read.
        auto images = overlapping();
        for (;;)
        {
            bytes = read();
            std::lock_guard lock(state->mutex);
            const auto      pending = [&](const auto& entry)
            {
                return std::ranges::find(state->pendingImages, entry.first, &PendingImage::mark) != state->pendingImages.end();
            };
            if (std::ranges::all_of(images, pending))
                break;
            std::erase_if(images, [&](const auto& entry)
                          {
                              return !pending(entry);
                          });
        }
        for (const auto& [mark, image] : images)
        {
            if (state->droppingAt(mark))
                continue;
            if (!image)
            {
                error = std::format("resolve_image_unavailable: op mark {}", mark);
                return false;
            }
            overlayImage(*image, begin, bytes);
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = std::string("resolve_image_unavailable: ") + exception.what();
        return false;
    }
}

bool NativeFrameAssembler::ReadResolved(std::uint32_t                                         address,
                                        std::uint32_t                                         size,
                                        const std::function<std::span<const std::uint8_t>()>& view,
                                        GuestBytes&                                           bytes,
                                        std::string&                                          error,
                                        ReadResolvedTrace*                                    trace)
{
    error.clear();
    const std::uint64_t                        begin = address, end = begin + size;
    const auto                                 key        = std::pair{ address, size };
    const bool                                 mirrored   = size != 0 && size >= state->config.mirroredReadMinBytes;
    bool                                       overlapped = false;
    std::shared_ptr<std::vector<std::uint8_t>> watched;
    {
        const auto      locking = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::lock_guard lock(state->mutex);
        if (trace)
            trace->lockNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - locking).count());
        const auto found = std::ranges::find_if(state->pendingImages, [&](const PendingImage& image)
                                                {
                                                    return image.begin < end && begin < image.end;
                                                });
        overlapped       = found != state->pendingImages.end();
        if (trace && overlapped)
        {
            trace->overlapped = true;
            trace->mark       = found->mark;
            trace->begin      = found->begin;
            trace->end        = found->end;
        }
        if (!overlapped && !mirrored && size < kMirroredReadBytes && state->config.timing)
        {
            const auto& limits = ReadMirrorStats::kSmallReadLimits;
            const auto  slot   = std::size_t(std::ranges::upper_bound(limits, size) - limits.begin());
            ++state->smallReads[slot];
            state->smallBytes[slot] += size;
        }
        if (!overlapped && mirrored)
        {
            std::lock_guard mirror(state->readMirrorMutex);
            if (const auto found = state->readMirror.find(key); found != state->readMirror.end() && found->second.watched)
            {
                watched = found->second.bytes;
                state->touchMirror(found->second);
            }
        }
    }
    if (overlapped)
    {
        std::vector<std::uint8_t> copy;
        if (!ReadResolved(address, size, [&]
                          {
                              const auto source = view();
                              return std::vector<std::uint8_t>(source.begin(), source.end());
                          },
                          copy,
                          error,
                          trace))
            return false;
        bytes = std::move(copy);
        return true;
    }
    try
    {
        const auto source = view();
        if (!mirrored || source.size() != size)
        {
            bytes = std::vector<std::uint8_t>(source.begin(), source.end());
            return true;
        }
        if (watched && watched->size() == source.size())
        {
            if (state->config.timing)
            {
                std::lock_guard lock(state->readMirrorMutex);
                ++state->readMirrorStats.hits;
                ++state->readMirrorStats.watchedHits;
                state->readMirrorStats.hitBytes += size;
                state->readMirrorStats.watchedHitBytes += size;
            }
            bytes = GuestBytes::Shared(std::move(watched));
            return true;
        }
        watched.reset();
        std::shared_ptr<std::vector<std::uint8_t>> held;
        std::uint64_t                              id = 0, writes = 0;
        bool                                       arm = false;
        {
            std::lock_guard lock(state->readMirrorMutex);
            if (const auto found = state->readMirror.find(key); found != state->readMirror.end())
            {
                held = found->second.bytes;
                state->touchMirror(found->second);
                id     = found->second.id;
                writes = found->second.writes;
                arm    = held && state->config.watchMirror && found->second.equalRun + 1 >= found->second.armAfter;
            }
        }
        // Armed before the compare, so a write after it is reported and one
        // before it is in the bytes compared.
        const bool covered = arm && state->config.watchMirror(address, size);
        if (held && held->size() == source.size() && std::memcmp(held->data(), source.data(), source.size()) == 0)
        {
            std::lock_guard lock(state->readMirrorMutex);
            if (state->config.timing)
            {
                ++state->readMirrorStats.hits;
                state->readMirrorStats.hitBytes += size;
            }
            if (const auto found = state->readMirror.find(key); found != state->readMirror.end() && found->second.id == id && found->second.writes == writes)
            {
                if (covered && state->hostWritesInFlight == 0)
                    found->second.watched = true;
                else
                    ++found->second.equalRun;
            }
            bytes = GuestBytes::Shared(std::move(held));
            return true;
        }
        held.reset();
        std::lock_guard lock(state->readMirrorMutex);
        if (state->config.timing)
        {
            ++state->readMirrorStats.misses;
            state->readMirrorStats.missBytes += size;
        }
        auto& live  = *state->readMirrorLive;
        auto  found = state->readMirror.find(key);
        // Mirror copies come only from locked map or holder GuestBytes. count 1
        // under lock means no holder can exist/appear before unlock. Acquire
        // fence orders former holder's release/last reads before refresh.
        if (found != state->readMirror.end() && found->second.bytes.use_count() == 1)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            std::memcpy(found->second.bytes->data(), source.data(), source.size());
            state->touchMirror(found->second);
            found->second.equalRun = 0;
            found->second.watched  = false;
            bytes                  = GuestBytes::Shared(found->second.bytes);
            return true;
        }
        const auto armAfter = found != state->readMirror.end() ? found->second.armAfter : 1;
        if (found != state->readMirror.end())
        {
            state->readMirrorOrder.erase(found->second.order);
            state->readMirror.erase(found);
        }
        std::unique_ptr<std::vector<std::uint8_t>> copy(new std::vector<std::uint8_t>(source.begin(), source.end()));
        live.fetch_add(size, std::memory_order_relaxed);
        std::shared_ptr<std::vector<std::uint8_t>> buffer(copy.release(), [counter = state->readMirrorLive, size](std::vector<std::uint8_t>* released)
                                                          {
                                                              delete released;
                                                              counter->fetch_sub(size, std::memory_order_relaxed);
                                                          });
        // The map first, the order second; if the order cannot grow the map entry goes too, so the two stay one set.
        auto& slot = state->readMirror[key];
        try
        {
            if (state->failMirrorOrderInsert)
                throw std::bad_alloc();
            state->readMirrorOrder.push_back(key);
        }
        catch (...)
        {
            state->readMirror.erase(key);
            throw;
        }
        slot                     = { .bytes = buffer, .order = std::prev(state->readMirrorOrder.end()), .id = ++state->readMirrorIds, .swap = state->readMirrorSwaps, .armAfter = armAfter };
        state->readMirrorLongest = std::max<std::size_t>(state->readMirrorLongest, size);
        bytes                    = GuestBytes::Shared(std::move(buffer));
        return true;
    }
    catch (const std::exception& exception)
    {
        error = std::string("resolve_image_unavailable: ") + exception.what();
        return false;
    }
}

std::optional<NativeResolvedTexture> NativeFrameAssembler::ResolvedTexture(const std::array<std::uint32_t, 6>& fetch, std::uint64_t opMark, NativeResolvedTextureMiss& miss) noexcept
{
    static_cast<void>(opMark);
    miss        = NativeResolvedTextureMiss::Unmodeled;
    auto& notes = CurrentSceneQueryNotes();
    if (notes.armed)
        ++notes.asked;
    if (const auto& surfaces = state->config.surfaces)
    {
        const bool                          building    = draft.light.owner == this && draft.light.building && draft.light.decoded;
        std::size_t                         formRefusal = kNativeAliasFormNames.size();
        ResolveSurfaceFormPair              pair;
        bool                                pending     = false;
        std::uint64_t                       unsubmitted = 0, reserved = 0;
        std::optional<ResolveSurfaceLookup> lookup;
        const bool                          optioned   = building && state->config.reserveSurfaceBinding;
        const bool                          reservable = optioned && state->config.mode != NativeDrawMode::Census && state->flushThread.joinable();
        try
        {
            lookup = surfaces->Find(fetch, state->config.castableGuestWords, &formRefusal, &pair, &pending, building ? &unsubmitted : nullptr, reservable ? &reserved : nullptr, state->config.reserveAssembledSurfaces);
            if (notes.armed && (unsubmitted || reserved))
                notes.impure = true;
            if (unsubmitted && optioned && !reservable)
            {
                if (state->config.mode == NativeDrawMode::Census)
                    state->count(State::ReserveRefusedCensus);
            }
            else if (unsubmitted && reservable && !reserved)
                state->count(State::ReserveRefusedAssembled);
            bool bound = false;
            if (reserved && lookup && std::holds_alternative<ResolveSurfaceBinding>(*lookup))
            {
                std::uint64_t epochs = 0;
                bool          open   = false;
                {
                    std::lock_guard lock(state->mutex);
                    epochs = state->epochs;
                    open   = state->epoch.tiledClear && !state->epoch.tiled && reserved > *state->epoch.tiledClear;
                }
                bool posted = false;
                {
                    std::lock_guard post(state->flushMutex);
                    posted = state->postedEpoch == epochs && reserved <= state->postedMark;
                }
                const bool assembled = state->config.reserveAssembledSurfaces && [&]
                {
                    const auto view = surfaces->View(reserved);
                    return view && view->width != 0;
                }();
                if (open)
                    state->count(State::ReserveRefusedTiledClear);
                else if (!posted)
                    state->count(State::ReserveRefusedNotPosted);
                else
                {
                    bound             = true;
                    draft.light.needs = std::max(draft.light.needs, reserved);
                    state->count(State::Reserved);
                }
                if (assembled)
                    state->count(bound ? State::ReservedAssembled : State::ReservedAssembledRefused);
            }
            if (unsubmitted && !bound)
            {
                const bool timing = state->config.timing;
                bool       posted = false;
                if (timing)
                {
                    std::uint64_t epochs = 0;
                    {
                        std::lock_guard lock(state->mutex);
                        epochs = state->epochs;
                    }
                    std::lock_guard post(state->flushMutex);
                    posted = state->postedEpoch == epochs && unsubmitted <= state->postedMark;
                }
                bool       assembled = false;
                const bool presented = timing && building && presentable(*draft.light.decoded);
                if (timing)
                    if (const auto view = surfaces->View(unsubmitted))
                        assembled = view->width != 0;
                const auto began = timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                FlushThrough(unsubmitted);
                if (timing)
                {
                    state->count(posted ? State::LookupFlushPosted : State::LookupFlushUnposted);
                    state->count(presented ? (assembled ? State::LookupFlushPresentedAssembled : State::LookupFlushPresentedSingle) : (assembled ? State::LookupFlushOtherAssembled : State::LookupFlushOtherSingle));
                    state->count(State::LookupFlushNs, std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
                }
                lookup = surfaces->Find(fetch, state->config.castableGuestWords, &formRefusal, &pair, &pending);
                if (lookup && std::holds_alternative<ResolveSurfaceBinding>(*lookup))
                    surfaces->CountSubmit();
            }
            if (lookup && std::holds_alternative<NativeResolvedTextureMiss>(*lookup) && std::get<NativeResolvedTextureMiss>(*lookup) == NativeResolvedTextureMiss::Form)
            {
                surfaces->NoteFormPair(pair);
                notes.impure |= notes.armed;
            }
        }
        catch (...)
        {
            notes.impure |= notes.armed;
            return std::nullopt;
        }
        if (!lookup)
        {
            if (pending)
            {
                surfaces->CountPending();
                notes.counts.pending += notes.armed;
            }
            return std::nullopt;
        }
        const auto* binding = std::get_if<ResolveSurfaceBinding>(&*lookup);
        if (binding && building)
        {
            surfaces->CountLookup(true);
            notes.counts.hits += notes.armed;
            if (binding->texture.frameTextureId & kResolveSurfaceDepthTag)
            {
                surfaces->CountDepthView();
                draft.light.depthView = true;
                notes.counts.depthViews += notes.armed;
            }
            return binding->texture;
        }
        miss = binding ? NativeResolvedTextureMiss::Offscreen : std::get<NativeResolvedTextureMiss>(*lookup);
        surfaces->CountLookup(false);
        surfaces->CountMiss(miss);
        if (notes.armed)
        {
            ++notes.counts.misses;
            if (const auto kind = static_cast<std::size_t>(miss); kind < notes.counts.missKinds.size())
                ++notes.counts.missKinds[kind];
            else
                notes.impure = true;
        }
        if (const auto which = static_cast<std::size_t>(miss); state->config.timing && which < state->aliasMisses.size())
            LeanAdd(state->aliasMisses[which], 1);
        if (state->config.timing && miss == NativeResolvedTextureMiss::Form && formRefusal < state->aliasForms.size())
            LeanAdd(state->aliasForms[formRefusal], 1);
        return std::nullopt;
    }
    return std::nullopt;
}

void NativeFrameAssembler::BeganSequenced(const NativeDrawSubmission& submission, const GuestReadSnapshot* snapshot) noexcept
{
    GuestReadSet  reads, dynamic;
    std::uint64_t late = 0;
    {
        GuestReadSnapshotScope scope(snapshot, &reads);
        Began(submission);
        try
        {
            if (const auto& read = state->config.readTarget)
                dynamic = GuestReadTemplates::DynamicReads(submission, read);
        }
        catch (...)
        {
        }
        late = scope.Late();
    }
    const bool refused = snapshot && late;
    try
    {
        auto& templates = ReadTemplates();
        templates.Learn(submission, reads, late, dynamic);
        if (refused)
            templates.Exclude(submission);
    }
    catch (...)
    {
    }
    auto& current = draft;
    if (!refused || !current.Matches(this, submission))
        return;
    current.light.admitted = false;
    try
    {
        current.heavy.detail = std::format("deferred_snapshot_incomplete: {} reads outside the snapshot", late);
    }
    catch (...)
    {
    }
}

GuestReadTemplates& NativeFrameAssembler::ReadTemplates() const noexcept
{
    return *state->readTemplates;
}

NativeFrameAssembler::ReadResolvedTrace NativeFrameAssembler::ProbeResolved(std::uint32_t address, std::uint32_t size) const
{
    const std::uint64_t begin = address, end = begin + size;
    ReadResolvedTrace   trace;
    std::lock_guard     lock(state->mutex);
    for (const auto& image : state->pendingImages)
        if (image.begin < end && begin < image.end)
        {
            if (!trace.overlapped)
                trace = { true, false, image.mark, image.begin, image.end, 0 };
            trace.flushed = trace.flushed || (!image.image && !image.held);
        }
    return trace;
}

std::span<const std::uint8_t> NativeFrameAssembler::ViewResolved(std::uint32_t address, std::uint32_t size, const std::function<std::span<const std::uint8_t>()>& view) const
{
    const std::uint64_t begin = address, end = begin + size;
    {
        std::lock_guard lock(state->mutex);
        if (std::ranges::any_of(state->pendingImages, [&](const PendingImage& image)
                                {
                                    return image.begin < end && begin < image.end;
                                }))
            return {};
    }
    return view();
}

GuestMemoryView MakeResolvedGuestView(std::function<const NativeFrameAssembler*()> assembler, GuestMemoryView raw)
{
    return [assembler = std::move(assembler), raw = std::move(raw)](std::uint64_t address, std::uint64_t size, bool physical) -> std::span<const std::uint8_t>
    {
        try
        {
            const auto view = [&]
            {
                return raw(address, size, physical);
            };
            const auto* frames = assembler ? assembler() : nullptr;
            if (!frames || !physical || address > UINT32_MAX || size > UINT32_MAX)
                return view();
            return frames->ViewResolved(static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(size), view);
        }
        catch (const std::exception&)
        {
            return {};
        }
    };
}

NativeFrameAssembler::ReadMirrorStats NativeFrameAssembler::ReadMirror() const
{
    std::lock_guard lock(state->mutex);
    std::lock_guard mirror(state->readMirrorMutex);
    auto            stats = state->readMirrorStats;
    stats.retainedBytes   = state->readMirrorLive->load(std::memory_order_relaxed);
    stats.mapped          = state->readMirror.size();
    stats.ordered         = state->readMirrorOrder.size();
    stats.smallReads      = state->smallReads;
    stats.smallBytes      = state->smallBytes;
    return stats;
}

void NativeFrameAssembler::SeamFailMirrorOrderInsert(bool fail) noexcept
{
    std::lock_guard lock(state->readMirrorMutex);
    state->failMirrorOrderInsert = fail;
}

void NativeFrameAssembler::SeamReadMirror(std::size_t bytes) noexcept
{
    state->readMirrorLive->fetch_add(bytes, std::memory_order_relaxed);
}

bool NativeFrameAssembler::ScanoutCandidate(const GuestTarget& target, const GuestResolveCopy& copy) const
{
    if (!GuestScanoutShape(target, copy))
        return false;
    std::lock_guard lock(state->mutex);
    const auto&     source = state->source;
    return !(target.tiling && source.initialized && source.target && *source.target == target.native && source.content && source.content->tiling);
}

void NativeFrameAssembler::ResolveUnmodeled(const std::optional<GuestResolveCopy>& copy)
{
    const SettleOnExit settled{ state->config.surfaces };
    std::lock_guard    lock(state->mutex);
    state->endPresentedWrites("then resolve_unmodeled");
    state->applyWrites();
    state->dropScanouts(copy ? &*copy : nullptr);
    if (state->config.surfaces)
        state->config.surfaces->Overwritten(copy ? copy->destBase : 0, copy ? resolveDestEnd(*copy) : UINT64_MAX);
}

void NativeFrameAssembler::GuestWrote(std::uint32_t physical, std::uint32_t length) noexcept
{
    {
        std::lock_guard lock(state->writesMutex);
        const auto      number = ++state->writeCount;
        try
        {
            state->writes.push_back({ number, physical, std::uint64_t(physical) + length });
        }
        catch (...)
        {
            state->writesLost = true;
        }
        if (state->config.surfaces)
            state->config.surfaces->Written(physical, std::uint64_t(physical) + length, number);
    }
    std::lock_guard lock(state->readMirrorMutex);
    state->mirrorWritten(physical, std::uint64_t(physical) + length);
}

void NativeFrameAssembler::HostWriting(std::uint32_t physical, std::uint32_t length) noexcept
{
    if (state->config.surfaces)
        state->config.surfaces->Overwritten(physical, std::uint64_t(physical) + length, false);
    {
        std::lock_guard lock(state->readMirrorMutex);
        ++state->hostWritesInFlight;
        state->mirrorWritten(physical, std::uint64_t(physical) + length);
    }
    if (state->config.resourceWritten)
        state->config.resourceWritten(physical, std::uint64_t(physical) + length, false);
}

void NativeFrameAssembler::HostWrote(std::uint32_t physical, std::uint32_t length) noexcept
{
    {
        std::lock_guard lock(state->readMirrorMutex);
        if (state->hostWritesInFlight)
            --state->hostWritesInFlight;
        state->mirrorWritten(physical, std::uint64_t(physical) + length);
    }
    if (state->config.resourceWritten)
        state->config.resourceWritten(physical, std::uint64_t(physical) + length, false);
}

std::pair<std::uint32_t, std::uint32_t> NativeFrameAssembler::WriteNotice(void* context, std::uint32_t physical, std::uint32_t length, bool) noexcept
{
    static_cast<NativeFrameAssembler*>(context)->GuestWrote(physical, length);
    return { physical, length };
}

void NativeFrameAssembler::ClearUnreadable(const std::optional<GuestTarget>& decoded)
{
    std::lock_guard lock(state->mutex);
    state->endPresentedWrites("then clear_state_unreadable");
    if (decoded)
    {
        state->touch(decoded->native);
        state->skipClear(decoded->native, "clear_state_unreadable");
    }
    else
        state->skipUndecodedClear("clear_state_unreadable");
    state->source.partial = true;
}

void NativeFrameAssembler::DeviceAcquired() noexcept
{
    try
    {
        std::lock_guard lock(state->mutex);
        if (state->epoch.thread)
            state->epoch.thread = std::this_thread::get_id();
    }
    catch (...)
    {
    }
}

NativeAssembledFrame NativeFrameAssembler::Swap(const NativeFrameSwap& swap) noexcept
{
    // Settle never throws, and nothing may unwind into the VdSwap delegate's guest thread.
    const SettleOnExit settled{ state->config.surfaces };
    try
    {
        return assemble(swap);
    }
    catch (...)
    {
    }
    NativeAssembledFrame result;
    result.swapSequence = swap.sequence;
    assign(result.detail, "swap_failed");
    try
    {
        std::lock_guard lock(state->mutex);
        if (!state->failure && state->config.mode != NativeDrawMode::Census)
            state->failure = "swap_failed";
    }
    catch (...)
    {
    }
    return result;
}

std::uint64_t NativeFrameAssembler::submit(NativeCompletionSpan span, std::uint64_t work, std::string& error)
{
    const Submitted       entry{ work, span.firstSequence, span.lastSequence };
    std::uint64_t         fence  = 0;
    const bool            census = state->config.mode == NativeDrawMode::Census;
    const bool            ending = span.frame && !span.segment;
    std::optional<Target> segmentEnd;
    if (census && span.segment && span.frame && !span.frame->passes.empty())
        segmentEnd = span.frame->passes.back().target;
    try
    {
        fence = state->config.completion->Submit(std::move(span), error);
    }
    catch (const std::exception& exception)
    {
        assign(error, exception.what());
    }
    catch (...)
    {
        assign(error, "completion_submit_threw");
    }
    if (!fence && error == kNativeCompletionClosing)
    {
        state->stopped = true;
        return 0;
    }
    if (!fence || fence <= state->lastFence)
    {
        error = "completion_submit_failed: " + (error.empty() ? std::string("fence_not_increasing") : error);
        return 0;
    }
    state->lastFence = fence;
    if (segmentEnd)
    {
        state->openSegments = segmentEnd;
        state->openGraph    = state->graph;
    }
    else if (census && ending)
    {
        state->openSegments.reset();
        state->openGraph = {};
    }
    if (entry.last)
    {
        state->submitted.push_back(entry);
        state->submitted.back().fence = fence;
        if (state->submitted.size() > kSubmittedHistory)
            state->submitted.pop_front();
    }
    return fence;
}

void NativeFrameAssembler::abandonEpoch(std::uint64_t epoch)
{
    state->graph     = {};
    const auto graph = state->openGraph;
    {
        std::lock_guard lock(state->mutex);
        state->chain.reset();
        state->lastTarget.reset();
    }
    if (!state->openSegments || !state->config.completion || state->stopped)
        return;
    NativeRenderFrame frame;
    std::string       error;
    const bool        identity = state->config.resolveGraph;
    if (identity && !graph.presented)
    {
        const auto saved = std::exchange(state->graph, graph);
        const bool ended = state->chainEnd(frame, error);
        state->graph     = saved;
        if (!ended)
            return;
        NativeCompletionSpan span;
        span.epoch  = epoch;
        span.status = NativeFrameStatus::Partial;
        span.frame  = std::move(frame);
        submit(std::move(span), 0, error);
        return;
    }
    frame.identityAttachments = identity;
    frame.textures.push_back({ kOutputTexture, kOutputWidth, kOutputHeight, NativeDrawReplayTextureFormat::Rgba8 });
    frame.passes.emplace_back();
    frame.passes.back().presented = true;
    frame.passes.back().target    = identity ? *graph.presented : *state->openSegments;
    NativeRenderFrameResolve resolve;
    resolve.textureId = kOutputTexture;
    resolve.width     = kOutputWidth;
    resolve.height    = kOutputHeight;
    resolve.samples   = { 0, 3 };
    frame.passes.back().resolves.push_back(resolve);
    frame.outputTextureId      = kOutputTexture;
    frame.gammaTable           = state->censusGamma;
    frame.returnGpuOutput      = !state->config.readback;
    frame.returnResolvedOutput = state->config.readback;
    if (!BatchNativeRenderFrame(frame, error) || !ValidateNativeRenderFrame(frame, error))
        return;
    if (identity && !graph.lastPresented)
        frame.passes.front().resumeAttachments = true;
    else
        frame.passes.front().preservePreviousAttachments = true;
    NativeCompletionSpan span;
    span.epoch  = epoch;
    span.status = NativeFrameStatus::Partial;
    span.frame  = std::move(frame);
    submit(std::move(span), 0, error);
}

NativeAssembledFrame NativeFrameAssembler::assemble(const NativeFrameSwap& swap)
{
    std::lock_guard      serialized(state->swapMutex);
    NativeAssembledFrame result;
    Epoch                epoch;
    {
        std::lock_guard lock(state->mutex);
        state->applyWrites();
        state->endPresentedWrites("then swap");
        epoch        = std::exchange(state->epoch, {});
        result.epoch = ++state->epochs;
        if (epoch.scanout)
            state->displayed = DisplayedImage{ *epoch.scanout };
        state->endedSet.reset();
        state->presentedWork  = false;
        state->closedSequence = swap.numberedThrough;
        // A draw numbered before the swap but not yet recorded would silently
        // move to the next epoch; one numbered after it does not belong here.
        if (epoch.failure.empty() && (state->recorded != swap.numberedThrough))
            epoch.failure = std::format("draw_numbered_not_recorded: recorded {}, numbered through {}", state->recorded, swap.numberedThrough);
        if (state->failure)
            epoch.failure = "session_failed: " + *state->failure;
    }

    auto submittedMain = std::exchange(state->mainSubmitted, {});
    if (state->config.mode == NativeDrawMode::Census)
        state->censusGamma = swap.gammaTable;
    result.swapSequence  = swap.sequence;
    result.coverage      = epoch.coverage;
    result.firstSequence = epoch.firstSequence;
    result.lastSequence  = epoch.lastSequence;
    const auto stop      = [&]
    {
        result.status = NativeFrameStatus::Stopped;
        result.detail = std::string(kNativeCompletionClosing);
        return std::move(result);
    };
    if (state->stopped)
        return stop();
    std::sort(epoch.work.begin(), epoch.work.end(), [](const Work& left, const Work& right)
              {
                  return left.sequence < right.sequence;
              });
    const auto fail = [&](std::string error)
    {
        if (state->config.mode == NativeDrawMode::Census)
            abandonEpoch(result.epoch);
        std::lock_guard lock(state->mutex);
        if (!state->failure && state->config.mode != NativeDrawMode::Census)
            state->failure = std::format("epoch {}: {}", result.epoch, error);
        result.status = NativeFrameStatus::Failed;
        result.detail = std::move(error);
        return std::move(result);
    };
    if (!epoch.failure.empty())
        return fail(std::move(epoch.failure));
    if (epoch.tiled && epoch.tiled->received != epoch.tiled->tiling.count)
        return fail(std::format("tiled_scanout_incomplete: {} of {} tiles", epoch.tiled->received, epoch.tiled->tiling.count));
    if (swap.sequence <= state->lastSwap)
        return fail("swap_sequence_not_increasing");
    state->lastSwap = swap.sequence;
    // A swap that is not refused is a presented frame: the idle caches age by it, with no read or decode
    // needed. Called at the two returns that accept; every refusal returns before them.
    const auto age = [&]
    {
        state->sweepReadMirror();
        LeaderTextureCache::TickAll();
    };

    std::string error;
    const bool  skipped = epoch.Skipped();
    const bool  graph   = state->config.resolveGraph;
    if (graph && state->config.completion && std::any_of(epoch.work.begin(), epoch.work.end(), [](const Work& item)
                                                         {
                                                             return item.resolve.has_value();
                                                         }))
    {
        const bool all   = std::all_of(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                       {
                                         return !item.resolve || state->graphable(item);
                                       });
        const bool ready = all && state->config.completion->ReadyForSegment();
        if (!ready && state->config.timing)
        {
            // Each open resolve falls back below; count why before the loop
            // resets the chain the refusal reads.
            for (const auto& item : epoch.work)
                if (item.resolve)
                {
                    const auto refusal = state->graphRefusal(item);
                    state->count(refusal != State::GraphCounts ? refusal : all ? State::NotReady
                                                                               : State::SwapBatch);
                }
        }
        const auto firstOpen = std::find_if(epoch.work.begin(), epoch.work.end(), [](const Work& item)
                                            {
                                                return item.resolve.has_value();
                                            });
        const bool split     = ready && std::any_of(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                                    {
                                                    return item.resolve && needsOf(item) >= firstOpen->sequence;
                                                    });
        if (split)
            state->count(State::ReserveSwapSplit);
        if (ready && !split)
        {
            std::vector<Work> resolves, kept;
            for (auto item = epoch.work.begin(); item != epoch.work.end();)
                if (item->resolve)
                {
                    resolves.push_back(std::move(*item));
                    item = epoch.work.erase(item);
                }
                else
                    ++item;
            NativeCompletionSpan span;
            span.epoch      = result.epoch;
            span.status     = skipped ? NativeFrameStatus::Partial : NativeFrameStatus::Provisional;
            const auto from = resolves.front().sequence;
            if (!state->graphSegment(std::move(resolves), submittedMain, span, kept, error))
                return fail("segment_invalid: " + error);
            if (!submit(std::move(span), from, error))
                return state->stopped ? stop() : fail(std::move(error));
            state->admitResolves();
        }
    }
    for (auto item = epoch.work.begin(); item != epoch.work.end();)
    {
        if (!item->resolve)
        {
            ++item;
            continue;
        }
        if (!state->config.completion)
            return fail("no_completion_source");
        state->chain.reset();
        state->lastTarget.reset();
        state->graph = {};
        NativeCompletionSpan span;
        span.epoch         = result.epoch;
        span.firstSequence = span.lastSequence = item->sequence;
        span.status                            = NativeFrameStatus::Provisional;
        span.resolveMark                       = item->sequence;
        span.guestResolve                      = item->resolve;
        span.coverage.attempted = span.coverage.admitted = item->source->draws.size();
        span.frame.emplace();
        if (!resolveFrame(*item, *span.frame, graph, error, state->config.surfaces.get()))
            return fail("resolve_frame_invalid: " + error);
        if (!submit(std::move(span), item->sequence, error))
            return state->stopped ? stop() : fail(std::move(error));
        if (state->config.surfaces)
            state->config.surfaces->Admit(item->sequence, surfaceImport(*item));
        item = epoch.work.erase(item);
    }
    const auto isTiledClear = [&](const Work& item)
    {
        return item.clear && item.sequence == epoch.tiledClear;
    };
    std::vector<NativeRenderFramePass::Clear> backgrounds;
    bool                                      replay     = false;
    const Work*                               tiledClear = nullptr;
    for (auto* list : { &epoch.work, &submittedMain })
        if (const auto found = std::find_if(list->begin(), list->end(), isTiledClear); epoch.tiled && found != list->end())
        {
            tiledClear = &*found;
            replay     = list == &submittedMain;
            break;
        }
    if (tiledClear)
    {
        const auto& value   = *tiledClear->clear;
        const bool  depth   = tiledClear->target.depthEdramBase != kNoDepthEdramBase;
        bool        differs = false;
        for (auto background : epoch.tiled->backgrounds)
        {
            background.depth = background.stencil = depth;
            differs |= background.colorValue != value.colorValue ||
                       (depth && (!value.depth || !value.stencil || background.depthValue != value.depthValue || background.stencilValue != value.stencilValue));
            backgrounds.push_back(background);
        }
        if (!differs)
            backgrounds.clear();
        replay = replay && differs;
    }
    auto segmentTarget = std::exchange(state->lastTarget, std::nullopt);
    if (replay)
        segmentTarget.reset();
    const auto first = epoch.work.empty() ? 0 : epoch.work.front().sequence;
    if ((!state->chain || replay) && !submittedMain.empty())
    {
        epoch.work.insert(epoch.work.begin(), std::make_move_iterator(submittedMain.begin()), std::make_move_iterator(submittedMain.end()));
        std::stable_sort(epoch.work.begin(), epoch.work.end(), [](const Work& left, const Work& right)
                         {
                             return left.sequence < right.sequence;
                         });
    }
    const bool chainOpen = state->chain.has_value();
    const auto context   = chainOpen && !replay ? std::exchange(state->graph, {}) : State::GraphChain{};
    state->graph         = {};
    state->chain.reset();
    if (const auto clear = std::find_if(epoch.work.begin(), epoch.work.end(), isTiledClear); !backgrounds.empty() && clear != epoch.work.end())
    {
        clear->clear->rectangle = scissorOf(epoch.tiled->tiling.rects[0]);
        std::vector<Work> later;
        for (const auto& background : backgrounds)
            later.push_back({ clear->sequence, {}, clear->target, background });
        epoch.work.insert(clear + 1, later.begin(), later.end());
    }

    std::optional<NativeRenderFrame> output;
    if (epoch.work.empty() && !epoch.frontbuffer && !(graph ? context.presented : segmentTarget))
    {
        if (graph && chainOpen)
        {
            NativeRenderFrame ending;
            state->graph     = context;
            const bool ended = state->chainEnd(ending, error);
            state->graph     = {};
            if (!ended)
                return fail("frame_invalid: " + error);
            output = std::move(ending);
        }
        std::optional<DisplayedImage> shown;
        {
            std::lock_guard lock(state->mutex);
            shown = state->displayed;
        }
        if (shown)
        {
            std::array<std::uint8_t, 4> swizzle{};
            if (!selectOutput(swap, swizzle, error))
                return fail(std::move(error));
            const auto& record = shown->scanout;
            if (record.base != swap.frontbufferPhysical)
                return fail(std::format("swap_display_mismatch: {:#010x} is not swap {:#010x}", record.base, swap.frontbufferPhysical));
            if (!record.destInfo)
                return fail(std::format("swap_display_overwritten: {:#010x} by {}", swap.frontbufferPhysical, record.overwriter));
            composeScanoutSwap(*record.destInfo, swizzle);
            if (shown->swizzle != swizzle || (shown->gamma != swap.gammaTable && !state->config.adoptGammaWithoutWork))
                return fail(std::format("swap_display_form_changed: {:#010x}", swap.frontbufferPhysical));
        }
        result.status = skipped ? NativeFrameStatus::Partial : NativeFrameStatus::Empty;
    }
    else
    {
        NativeRenderFrame frame;
        if (!selectOutput(swap, frame.outputSwizzle, error))
            return fail(std::move(error));
        const auto& scanout = epoch.scanout;
        if (scanout && scanout->base != swap.frontbufferPhysical)
            return fail(std::format("swap_scanout_destination_mismatch: {:#010x} is not swap {:#010x}", scanout->base, swap.frontbufferPhysical));
        if (!scanout)
            return fail(std::format("swap_scanout_unmodeled: {:#010x}", swap.frontbufferPhysical));
        if (!scanout->destInfo)
            return fail(std::format("swap_scanout_overwritten: {:#010x} by {}", swap.frontbufferPhysical, scanout->overwriter));
        composeScanoutSwap(*scanout->destInfo, frame.outputSwizzle);
        if (std::lock_guard lock(state->mutex); state->displayed)
        {
            state->displayed->swizzle = frame.outputSwizzle;
            state->displayed->gamma   = swap.gammaTable;
        }
        result.assumptions = { true, true, swap.gammaAssumed };
        result.status      = skipped ? NativeFrameStatus::Partial : NativeFrameStatus::Provisional;
        frame.textures.push_back({ kOutputTexture, kOutputWidth, kOutputHeight, NativeDrawReplayTextureFormat::Rgba8 });
        frame.identityAttachments = graph;
        for (auto& work : epoch.work)
        {
            if (!presentable(work.target))
                return fail("swap_target_unresolved");
            if (graph)
                state->appendGraph(frame, work, nullptr);
            else
                appendWork(frame.passes, work);
        }
        state->graph = {};
        if (frame.passes.empty())
        {
            frame.passes.emplace_back();
            frame.passes.back().presented = true;
            std::lock_guard lock(state->mutex);
            frame.passes.back().target = (graph ? context.presented : segmentTarget).value_or(state->presentedPass(Target{ kOutputWidth, kOutputHeight, 4, NativeDrawReplayTargetFormat::Rgba8, state->mainBase.value_or(0) }));
        }
        // Guest 2x MSAA maps to host samples 0 and 3, as the native resolves do.
        NativeRenderFrameResolve resolve;
        resolve.textureId = kOutputTexture;
        resolve.width     = kOutputWidth;
        resolve.height    = kOutputHeight;
        resolve.samples   = { 0, 3 };
        frame.passes.back().resolves.push_back(resolve);
        frame.outputTextureId      = kOutputTexture;
        frame.gammaTable           = swap.gammaTable;
        frame.returnGpuOutput      = !state->config.readback;
        frame.returnResolvedOutput = state->config.readback;
        declareSurfaces(frame, state->config.surfaces.get());
        if (!BatchNativeRenderFrame(frame, error) || !ValidateNativeRenderFrame(frame, error))
            return fail("frame_invalid: " + error);
        auto&      front = frame.passes.front();
        const auto start = GetNativeRenderFrameTarget(front);
        if (graph)
        {
            front.preservePreviousAttachments = context.last && context.lastPresented && *context.last == start;
            front.resumeAttachments           = context.last && !context.lastPresented && context.presented && *context.presented == start;
        }
        else if (segmentTarget && *segmentTarget == start)
            front.preservePreviousAttachments = true;
        output = std::move(frame);
    }
    if (result.status == NativeFrameStatus::Partial)
        result.detail = std::move(epoch.firstRejection);
    if (!state->config.completion)
    {
        result.frame = std::move(output);
        age();
        return result;
    }
    if (output)
        state->releaseSurfaces(*output);
    const auto fence = submit({ result.epoch, result.firstSequence, result.lastSequence, result.status, result.coverage, result.assumptions, std::move(output) }, first, error);
    if (!fence)
        return state->stopped ? stop() : fail(std::move(error));
    result.hostFence = fence;
    age();
    return result;
}

std::optional<std::string> NativeFrameAssembler::Failure() const
{
    std::lock_guard lock(state->mutex);
    return state->failure;
}

bool NativeFrameAssembler::Stopped() const
{
    return state->stopped.load();
}

std::uint64_t NativeFrameAssembler::Completed() const
{
    return state->config.completion ? state->config.completion->Completed() : 0;
}

completion::DrawFlush NativeFrameAssembler::FlushThrough(std::uint64_t sequence)
{
    completion::DrawFlush result;
    bool                  resolveOwed = false;
    do
    {
        result       = {};
        resolveOwed  = false;
        result.fence = flush(sequence, result.error, result.retry, resolveOwed);
    } while (resolveOwed);
    return result;
}

std::uint64_t NativeFrameAssembler::flush(std::uint64_t sequence, std::string& error, bool& retry, bool& resolveOwed, const std::uint64_t* onlyEpoch)
{
    try
    {
        std::lock_guard   serialized(state->swapMutex);
        std::vector<Work> work;
        std::uint64_t     epochNumber = 0;
        bool              skipped = false, terminal = false, more = false, nextResolve = false, graphCut = false;
        {
            std::lock_guard lock(state->mutex);
            auto&           epoch = state->epoch;
            const auto      owed  = [&]
            {
                return std::any_of(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                   {
                                       return item.sequence <= sequence;
                                   });
            };
            if (onlyEpoch && (state->epochs != *onlyEpoch || !owed()))
                return 0;
            if (epoch.heldFrom && epoch.heldFrom <= sequence && !epoch.failure.empty())
            {
                error = epoch.failure;
                return 0;
            }
            if (!owed() && state->recordedMark >= sequence)
            {
                // Every span holding work at or below `sequence` was submitted,
                // so the newest of them completes it. Operations without host
                // work need only some submitted fence.
                std::uint64_t fence = 0;
                bool          exact = false;
                for (const auto& entry : state->submitted)
                {
                    if (entry.work && entry.work <= sequence)
                        fence = std::max(fence, entry.fence);
                    exact |= entry.first <= sequence && sequence <= entry.last;
                }
                if ((exact || !state->failure) && (fence || state->lastFence))
                    return fence ? fence : state->lastFence;
            }
            if (!state->config.completion)
            {
                error = "no_completion_source";
                return 0;
            }
            if (state->stopped)
            {
                retry = true;
                error = std::string(kNativeCompletionClosing);
                return 0;
            }
            if (state->failure)
            {
                error = "session_failed: " + *state->failure;
                return 0;
            }
            if (!epoch.failure.empty())
            {
                error = epoch.failure;
                return 0;
            }
            // Dispatcher sequences are dense, so every draw through `sequence` is recorded.
            if (state->recordedMark < sequence)
            {
                retry = true;
                error = std::format("flush_draw_not_recorded: recorded {}, flush through {}", state->opMark, sequence);
                return 0;
            }
            std::sort(epoch.work.begin(), epoch.work.end(), [](const Work& left, const Work& right)
                      {
                          return left.sequence < right.sequence;
                      });
            epochNumber        = state->epochs + 1;
            skipped            = epoch.Skipped();
            const auto resolve = std::find_if(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                              {
                                                  return item.resolve && item.sequence <= sequence;
                                              });
            if (state->config.resolveGraph && owed() && state->config.completion->ReadyForSegment())
            {
                const auto    cut          = std::find_if(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                                          {
                                                  return item.sequence > sequence;
                                                          });
                std::uint64_t firstResolve = 0;
                const auto    stop         = std::find_if(epoch.work.begin(), cut, [&](const Work& item)
                                                          {
                                                   if (item.resolve && !state->graphable(item))
                                                       return true;
                                                   if (firstResolve && needsOf(item) >= firstResolve)
                                                   {
                                                       state->count(State::ReserveCut);
                                                       return true;
                                                   }
                                                   if (item.resolve && !firstResolve)
                                                       firstResolve = item.sequence;
                                                   return false;
                                                          });
                if (stop != epoch.work.begin())
                {
                    work.assign(std::make_move_iterator(epoch.work.begin()), std::make_move_iterator(stop));
                    epoch.work.erase(epoch.work.begin(), stop);
                    graphCut    = true;
                    more        = owed();
                    nextResolve = more;
                }
            }
            if (!graphCut && resolve != epoch.work.end())
            {
                if (state->config.resolveGraph && state->config.timing)
                {
                    const auto refusal = state->graphRefusal(*resolve);
                    state->count(refusal != State::GraphCounts ? refusal : State::NotReady);
                }
                work.push_back(std::move(*resolve));
                epoch.work.erase(resolve);
                terminal    = true;
                more        = owed();
                nextResolve = std::any_of(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                          {
                                              return item.resolve && item.sequence <= sequence;
                                          });
            }
            else if (!graphCut && owed())
            {
                if (!state->config.completion->ReadyForSegment())
                {
                    retry = true;
                    error = "segment_not_ready";
                    return 0;
                }
                const auto cut = std::find_if(epoch.work.begin(), epoch.work.end(), [&](const Work& item)
                                              {
                                                  return item.sequence > sequence;
                                              });
                work.assign(std::make_move_iterator(epoch.work.begin()), std::make_move_iterator(cut));
                epoch.work.erase(epoch.work.begin(), cut);
            }
        }
        const auto fail = [&](std::string detail)
        {
            if (state->config.mode == NativeDrawMode::Census)
                abandonEpoch(epochNumber);
            std::lock_guard lock(state->mutex);
            if (!state->failure && state->config.mode != NativeDrawMode::Census)
                state->failure = std::format("epoch {} segment: {}", epochNumber, detail);
            error = std::move(detail);
            return std::uint64_t(0);
        };

        NativeCompletionSpan span;
        span.epoch              = epochNumber;
        span.status             = skipped ? NativeFrameStatus::Partial : NativeFrameStatus::Provisional;
        std::uint64_t     first = 0;
        std::vector<Work> kept;
        if (terminal)
        {
            const auto& item   = work.front();
            span.firstSequence = span.lastSequence = first = item.sequence;
            span.resolveMark                               = item.sequence;
            span.guestResolve                              = item.resolve;
            span.coverage.attempted = span.coverage.admitted = item.source->draws.size();
            span.frame.emplace();
            if (!resolveFrame(item, *span.frame, state->config.resolveGraph, error, state->config.surfaces.get()))
                return fail("resolve_frame_invalid: " + error);
            state->chain.reset();
            state->lastTarget.reset();
            state->graph = {};
        }
        else if (graphCut)
        {
            first = work.front().sequence;
            if (!state->graphSegment(std::move(work), state->mainSubmitted, span, kept, error))
                return fail("segment_invalid: " + error);
        }
        else if (!work.empty())
        {
            span.segment       = true;
            span.firstSequence = first = work.front().sequence;
            span.lastSequence          = work.back().sequence;
            NativeRenderFrame frame;
            if (!state->chain)
                for (auto item : state->mainSubmitted)
                    appendWork(frame.passes, item);
            kept = work;
            for (auto& item : work)
            {
                if (!item.clear)
                {
                    ++span.coverage.attempted;
                    ++span.coverage.admitted;
                }
                appendWork(frame.passes, item);
            }
            frame.passes.front().preservePreviousAttachments = state->lastTarget && *state->lastTarget == frame.passes.front().target;
            span.assumptions.clearAssumed                    = !frame.passes.front().preservePreviousAttachments && frame.passes.front().clears.empty();
            declareSurfaces(frame, state->config.surfaces.get());
            if (!state->chain)
                state->chain.emplace();
            if (!state->chain->Append(frame, error))
                return fail("segment_invalid: " + error);
            state->lastTarget = frame.passes.back().target;
            span.frame        = std::move(frame);
        }
        else
        {
            span.status        = NativeFrameStatus::Empty;
            span.firstSequence = span.lastSequence = sequence;
        }
        const auto fence = submit(std::move(span), first, error);
        if (!fence)
        {
            if (state->stopped)
            {
                retry = true;
                return 0;
            }
            return fail(std::move(error));
        }
        state->mainSubmitted.insert(state->mainSubmitted.end(), std::make_move_iterator(kept.begin()), std::make_move_iterator(kept.end()));
        if (graphCut)
            state->admitResolves();
        if (terminal && state->config.surfaces)
            state->config.surfaces->Admit(work.front().sequence, surfaceImport(work.front()));
        if (more)
        {
            resolveOwed = nextResolve;
            retry       = true;
            error       = "flush_continues_after_resolve";
            return 0;
        }
        return fence;
    }
    catch (...)
    {
        assign(error, "flush_failed");
        if (state->config.reserveSurfaceBinding && state->config.mode != NativeDrawMode::Census)
        {
            std::lock_guard lock(state->mutex);
            if (!state->failure)
                state->failure = "flush_failed";
        }
        return 0;
    }
}

bool ReadSolidPanelInputs(const NativeDrawSubmission& submission, const ReadMemory& read, SolidDrawInputs& inputs, std::string& error)
{
    inputs = {};
    error.clear();
    if (submission.hook != NativeDrawHook::IndexedUp || (submission.caller != 0x82303E40 && submission.caller != 0x82303E90))
        return false;
    std::uint32_t stride = 0;
    try
    {
        // Indexed-UP passes its vertex stride at r1+84, read at entry.
        stride = word(read(std::uint64_t(submission.stack) + 84, 4, false));
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
    const auto&              r = submission.arguments;
    const IndexedUpArguments arguments{ r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], stride, submission.caller };
    return ReadSolidDrawInputs(arguments, read, inputs, error);
}

bool BuildSolidPanelDraw(const SolidDrawInputs& inputs, const NativeGameplayShaderInterface& shader, NativeDrawReplayRecipe& draw, std::string& detail)
{
    detail.clear();
    SolidDrawRecipe recipe;
    if (!inputs.solidCandidate)
        return false;
    if (!inputs.inputsComplete)
    {
        detail = "solid_panel_inputs_incomplete";
        return false;
    }
    if (!BuildSolidDrawRecipe(inputs, shader, recipe, detail))
    {
        if (detail.empty())
            detail = "solid_panel_recipe_rejected";
        return false;
    }
    draw = std::move(recipe.native);
    return true;
}

NativeFrameDrawBuilder MakeSolidPanelDrawBuilder(ReadMemory read, std::shared_ptr<const NativeGameplayShaderInterface> shader)
{
    return [read = std::move(read), shader = std::move(shader)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        SolidDrawInputs inputs;
        if (!ReadSolidPanelInputs(submission, read, inputs, detail))
            return false;
        if (!shader)
        {
            detail = "solid_panel_shader_unavailable";
            return false;
        }
        return BuildSolidPanelDraw(inputs, *shader, draw, detail);
    };
}

std::string DescribeNativeDrawVisibility(const NativeDrawSubmission& submission, const NativeDrawReplayRecipe& draw)
{
    const auto scalar = [](std::span<const std::uint8_t> bytes, std::size_t offset)
    {
        if (offset > bytes.size() || bytes.size() - offset < 4)
            throw std::runtime_error("visibility_input_extent");
        const auto bits = std::uint32_t(bytes[offset]) | (std::uint32_t(bytes[offset + 1]) << 8) |
                          (std::uint32_t(bytes[offset + 2]) << 16) | (std::uint32_t(bytes[offset + 3]) << 24);
        return std::bit_cast<float>(bits);
    };
    std::array<float, 4> minimum{}, maximum{};
    bool                 first = true;
    for (const auto index : draw.indexSpan())
    {
        for (std::size_t component = 0; component < 4; ++component)
        {
            const auto value = scalar(draw.vertexBytes(), std::size_t(index) * draw.vertexStrideBytes + component * 4);
            if (!std::isfinite(value))
                throw std::runtime_error("visibility_nonfinite_position");
            minimum[component] = first ? value : std::min(minimum[component], value);
            maximum[component] = first ? value : std::max(maximum[component], value);
        }
        first = false;
    }
    const auto vector = [](const std::array<float, 4>& v)
    {
        return std::format("[{},{},{},{}]", v[0], v[1], v[2], v[3]);
    };
    std::string constants;
    for (std::size_t offset = 0; offset + 16 <= draw.pixelConstants.size(); offset += 16)
    {
        std::array<float, 4> value;
        for (std::size_t component = 0; component < 4; ++component)
            value[component] = scalar(draw.pixelConstants, offset + component * 4);
        if (!offset || std::any_of(value.begin(), value.end(), [](float v)
                                   {
                                       return v != 0;
                                   }))
            constants += std::format("{}c{}={}", constants.empty() ? "" : " ", offset / 16, vector(value));
    }
    const auto& viewport = draw.viewport;
    return std::format("{} from {:#010x} seq={} viewport=[{},{},{},{},{},{}] raw_position_min={} raw_position_max={} primitives={} ps_constants=[{}] ps_omitted=zero",
                       NativeDrawHookName(submission.hook),
                       submission.caller,
                       submission.sequence,
                       viewport.x,
                       viewport.y,
                       viewport.width,
                       viewport.height,
                       viewport.minDepth,
                       viewport.maxDepth,
                       vector(minimum),
                       vector(maximum),
                       draw.indexCount / 3,
                       constants);
}

std::string DescribeNativeDrawSubmission(const NativeDrawSubmission& submission, const ReadMemory& read)
{
    const auto field = [&read](const auto& value)
    {
        if (!read)
            return std::string("not_read");
        try
        {
            return value();
        }
        catch (const std::exception& exception)
        {
            return std::string("unreadable(") + exception.what() + ")";
        }
        catch (...)
        {
            return std::string("unreadable");
        }
    };
    const auto  stride  = submission.hook == NativeDrawHook::IndexedUp      ? field([&]
                                                                                    {
                                                                                 return std::to_string(word(read(std::uint64_t(submission.stack) + 84, 4, false)));
                                                                                    })
                          : submission.hook == NativeDrawHook::NonindexedUp ? std::to_string(submission.arguments[4])
                                                                            : std::string("n/a");
    std::string shaders = "unread", pixelWords = "unread";
    if (submission.stateRead)
    {
        shaders = std::format("vs={:#010x} ps={:#010x}", submission.vertexShader, submission.pixelShader);
        if (submission.pixelShader)
            pixelWords = field([&]
                               {
                                   return PixelShaderWordDigest(submission.pixelShader, read);
                               });
    }
    const auto fetch = field([&]
                             {
                                 // 0x826ACEA0 emits the fetch constants from G+0x480 in six-word groups.
                                 const auto  bytes = read(std::uint64_t(submission.Graphics()) + 0x480, 24, false);
                                 std::string text;
                                 for (std::size_t offset = 0; offset < 24; offset += 4)
                                     text += std::format("{}{:08X}", offset ? " " : "", word(std::span(bytes).subspan(offset, 4)));
                                 return text;
                             });
    return std::format("{} from {:#010x} seq={} stride={} {} ps_words={} fetch0=[{}]", NativeDrawHookName(submission.hook), submission.caller, submission.sequence, stride, shaders, pixelWords, fetch);
}

std::span<const std::uint8_t> GuestReadSnapshot::Find(std::uint64_t address, std::uint64_t size) const noexcept
{
    const auto after = std::ranges::upper_bound(ranges, address, {}, [](const Range& range)
                                                {
                                                    return std::uint64_t(range.address);
                                                });
    if (after == ranges.begin())
        return {};
    const auto& range  = *std::prev(after);
    const auto  offset = address - range.address;
    if (offset > range.bytes.size() || range.bytes.size() - offset < size)
        return {};
    return std::span(range.bytes).subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
}

std::uint64_t GuestReadSnapshot::Bytes() const noexcept
{
    std::uint64_t total = 0;
    for (const auto& range : ranges)
        total += range.bytes.size();
    return total;
}

namespace
{

thread_local GuestReadSnapshotScope* snapshotScope = nullptr;

using GuestSpans = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

} // namespace

GuestReadSnapshotScope::GuestReadSnapshotScope(const GuestReadSnapshot* snapshot, GuestReadSet* reads) noexcept
: snapshot(snapshot)
, reads(reads)
, outer(snapshotScope)
{
    snapshotScope = this;
}

GuestReadSnapshotScope::~GuestReadSnapshotScope()
{
    snapshotScope = outer;
}

std::optional<std::span<const std::uint8_t>> GuestReadSnapshotScope::View(std::uint64_t address, std::uint64_t size) noexcept
{
    auto* scope = snapshotScope;
    if (!scope || address > UINT32_MAX || size > UINT32_MAX - address)
        return std::nullopt;
    if (scope->reads)
        try
        {
            scope->reads->emplace_back(static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(size));
        }
        catch (...)
        {
        }
    if (!scope->snapshot)
        return std::nullopt;
    if (const auto held = scope->snapshot->Find(address, size); held.size() == size)
        return held;
    ++scope->late;
    return std::nullopt;
}

std::optional<std::span<const std::uint8_t>> GuestReadSnapshotScope::Held(std::uint64_t address, std::uint64_t size) noexcept
{
    auto* scope = snapshotScope;
    if (!scope || address > UINT32_MAX || size > UINT32_MAX - address)
        return std::nullopt;
    if (scope->reads)
        try
        {
            scope->reads->emplace_back(static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(size));
        }
        catch (...)
        {
        }
    if (!scope->snapshot)
        return std::nullopt;
    if (const auto held = scope->snapshot->Find(address, size); held.size() == size)
        return held;
    return std::nullopt;
}

std::optional<std::uint64_t> GuestReadSnapshotScope::CleanEpoch() noexcept
{
    const auto* scope = snapshotScope;
    if (!scope || !scope->snapshot || scope->late)
        return std::nullopt;
    return scope->snapshot->shaderEpoch;
}

ReadMemory HeldReads(ReadMemory read)
{
    auto held                           = read;
    static_cast<GuestMemoryRead&>(held) = [inner = static_cast<const GuestMemoryRead&>(read)](std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (physical)
            return inner(address, size, physical);
        if (const auto bytes = GuestReadSnapshotScope::Held(address, size))
            return GuestBytes(std::vector<std::uint8_t>(bytes->begin(), bytes->end()));
        return GuestBytes{};
    };
    if (read.view)
        held.view = [inner = read.view](std::uint64_t address, std::uint64_t size, bool physical) -> std::span<const std::uint8_t>
        {
            if (physical)
                return inner(address, size, physical);
            return GuestReadSnapshotScope::Held(address, size).value_or(std::span<const std::uint8_t>{});
        };
    return held;
}

ReadMemory SnapshotReads(ReadMemory read)
{
    auto wrapped                           = read;
    static_cast<GuestMemoryRead&>(wrapped) = [inner = static_cast<const GuestMemoryRead&>(read)](std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (!physical)
            if (const auto held = GuestReadSnapshotScope::View(address, size))
                return GuestBytes(std::vector<std::uint8_t>(held->begin(), held->end()));
        return inner(address, size, physical);
    };
    if (read.view)
        wrapped.view = [inner = read.view](std::uint64_t address, std::uint64_t size, bool physical)
        {
            if (!physical)
                if (const auto held = GuestReadSnapshotScope::View(address, size))
                    return *held;
            return inner(address, size, physical);
        };
    return wrapped;
}

struct GuestReadTemplates::Impl
{
    struct Key
    {
        NativeDrawHook hook   = NativeDrawHook::IndexedBuffer;
        std::uint32_t  caller = 0, vertexShader = 0, pixelShader = 0, declaration = 0;
        bool           operator==(const Key&) const = default;
    };

    struct KeyHash
    {
        std::size_t operator()(const Key& key) const noexcept
        {
            const auto shaders = (std::uint64_t(key.vertexShader) << 32) | key.pixelShader;
            const auto rest    = (std::uint64_t(key.declaration) << 32) | (std::uint64_t(key.caller) ^ (std::uint64_t(key.hook) << 24));
            return std::hash<std::uint64_t>{}(shaders ^ (rest * 0x9E3779B97F4A7C15ULL));
        }
    };

    struct Entry
    {
        GuestSpans ranges;
        bool       overgrown = false;
    };

    static Key keyOf(const NativeDrawSubmission& submission) noexcept
    {
        return { submission.hook, submission.caller, submission.vertexShader, submission.pixelShader, submission.declaration };
    }

    mutable std::mutex                                             mutex;
    std::unordered_map<Key, std::shared_ptr<const Entry>, KeyHash> entries;
    std::atomic<std::uint64_t>                                     late{ 0 };
};

GuestReadTemplates::GuestReadTemplates()
: impl(std::make_unique<Impl>())
{
}

GuestReadTemplates::~GuestReadTemplates() = default;

std::uint64_t GuestReadTemplates::LateReads() const noexcept
{
    return impl->late.load(std::memory_order_relaxed);
}

GuestReadSet GuestReadTemplates::DynamicReads(const NativeDrawSubmission& submission, const std::function<bool(std::uint32_t, std::uint32_t&)>& read)
{
    GuestReadSet  dynamic;
    const auto    g           = submission.Graphics();
    std::uint32_t indexBuffer = 0;
    if (submission.hook == NativeDrawHook::IndexedBuffer && read && g <= UINT32_MAX - 0x3098 && read(g + 0x3094, indexBuffer) && indexBuffer && indexBuffer <= UINT32_MAX - 32)
        dynamic.emplace_back(indexBuffer, 32);
    return dynamic;
}

void GuestReadTemplates::Exclude(const NativeDrawSubmission& submission)
{
    auto entry          = std::make_shared<Impl::Entry>();
    entry->overgrown    = true;
    const auto      key = Impl::keyOf(submission);
    std::lock_guard lock(impl->mutex);
    if (impl->entries.size() >= kMaxEntries && !impl->entries.contains(key))
        impl->entries.clear();
    impl->entries[key] = std::move(entry);
}

void GuestReadTemplates::Learn(const NativeDrawSubmission& submission, const GuestReadSet& reads, std::uint64_t late, const GuestReadSet& dynamic)
{
    if (late)
        impl->late.fetch_add(late, std::memory_order_relaxed);
    const auto                         key = Impl::keyOf(submission);
    std::shared_ptr<const Impl::Entry> known;
    {
        std::lock_guard lock(impl->mutex);
        if (const auto found = impl->entries.find(key); found != impl->entries.end())
            known = found->second;
    }
    if (known && known->overgrown)
        return;
    GuestSpans spans = known ? known->ranges : GuestSpans{};
    bool       grown = !known;
    for (const auto& [address, size] : reads)
    {
        const std::uint64_t begin = address, end = begin + size;
        if (std::ranges::any_of(dynamic, [&](const auto& range)
                                {
                                    return range.first <= begin && end <= std::uint64_t(range.first) + range.second;
                                }))
            continue;
        const auto after = std::ranges::upper_bound(spans, begin, {}, &GuestSpans::value_type::first);
        if (after != spans.begin() && end <= std::prev(after)->second)
            continue;
        spans.insert(after, { begin, end });
        GuestSpans merged;
        for (const auto& span : spans)
            if (!merged.empty() && span.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, span.second);
            else
                merged.push_back(span);
        spans = std::move(merged);
        grown = true;
    }
    if (!grown)
        return;
    auto          entry = std::make_shared<Impl::Entry>();
    std::uint64_t bytes = 0;
    for (const auto& [begin, end] : spans)
        bytes += end - begin;
    entry->overgrown = spans.size() > kMaxRanges || bytes > kMaxBytes;
    if (!entry->overgrown)
        entry->ranges = std::move(spans);
    std::lock_guard lock(impl->mutex);
    if (impl->entries.size() >= kMaxEntries && !impl->entries.contains(key))
        impl->entries.clear();
    impl->entries[key] = std::move(entry);
}

bool GuestReadTemplates::Capture(const NativeDrawSubmission& submission, const GuestMemoryView& view, GuestReadSnapshot& snapshot) const
{
    std::shared_ptr<const Impl::Entry> entry;
    {
        std::lock_guard lock(impl->mutex);
        if (const auto found = impl->entries.find(Impl::keyOf(submission)); found != impl->entries.end())
            entry = found->second;
    }
    if (!entry || entry->overgrown || entry->ranges.empty() || !view || submission.hook == NativeDrawHook::IndexedUp || submission.hook == NativeDrawHook::NonindexedUp)
        return false;
    GuestSpans spans   = entry->ranges;
    const auto dynamic = DynamicReads(submission, [&](std::uint32_t address, std::uint32_t& word)
                                      {
                                          const auto bytes = view(address, 4, false);
                                          if (bytes.size() != 4)
                                              return false;
                                          word = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
                                          return true;
                                      });
    for (const auto& [address, size] : dynamic)
        spans.emplace_back(address, std::uint64_t(address) + size);
    std::ranges::sort(spans);
    GuestSpans merged;
    for (const auto& span : spans)
        if (!merged.empty() && span.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, span.second);
        else
            merged.push_back(span);
    snapshot.shaderEpoch = GuestShaderEpoch();
    snapshot.ranges.resize(merged.size());
    for (std::size_t i = 0; i < merged.size(); ++i)
    {
        const auto [begin, end] = merged[i];
        const auto bytes        = view(begin, end - begin, false);
        if (bytes.size() != end - begin)
            return false;
        snapshot.ranges[i].address = static_cast<std::uint32_t>(begin);
        snapshot.ranges[i].bytes.assign(bytes.begin(), bytes.end());
    }
    return true;
}

} // namespace rerevved::gpu::guest_d3d
