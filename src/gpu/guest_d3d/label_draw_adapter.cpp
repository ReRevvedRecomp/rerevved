#include "label_draw_adapter.h"

#include "gpu/d3d12/native_texture_upload.h"
#include "ui_draw_fast.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stdexcept>

#include <rex/graphics/xenos.h>
#include <toml++/toml.hpp>

namespace rerevved::gpu::guest_d3d
{
namespace
{

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("label_adapter_input_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) |
           (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

std::uint64_t physical(std::uint64_t raw)
{
    require(raw <= UINT32_MAX, "label_vertex_address_overflow");
    return (raw & 0x1FFFFFFFULL) + (((raw >> 20) + 512) & 0x1000);
}

std::vector<std::uint32_t> microcode(std::span<const std::uint8_t> bytes)
{
    require(!bytes.empty() && bytes.size() % 4 == 0, "label_microcode_extent");
    std::vector<std::uint32_t> words;
    for (std::size_t i = 0; i < bytes.size(); i += 4)
        words.push_back(word(bytes, i));
    return words;
}

std::atomic<std::uint64_t> labelCacheIdentityHits{ 0 }, labelCacheCompareHits{ 0 }, labelCacheCompareBytes{ 0 };

} // namespace

LabelTextureCacheCounters LabelTextureCacheCountersSnapshot() noexcept
{
    return { labelCacheIdentityHits.load(std::memory_order_relaxed), labelCacheCompareHits.load(std::memory_order_relaxed), labelCacheCompareBytes.load(std::memory_order_relaxed) };
}

std::string FormatLabelTextureCacheCounters()
{
    const auto counters = LabelTextureCacheCountersSnapshot();
    return std::format("label_texture_cache identity_hits={} compare_hits={} compare_mb={:.1f}", counters.identityHits, counters.compareHits, double(counters.compareBytes) / 1e6);
}

bool LabelTextureCache::Decode(const std::array<std::uint32_t, 6>& words, std::span<const std::uint8_t> bytes, NativeDrawReplayTexture& texture, std::string& error, std::span<const std::uint8_t> mips)
{
    std::lock_guard lock(mutex);
    return DecodeLocked(words, bytes, mips, nullptr, nullptr, texture, error);
}

bool LabelTextureCache::DecodeShared(const std::array<std::uint32_t, 6>& words, const GuestBytes& bytes, const GuestBytes& mips, NativeDrawReplayTexture& texture, std::string& error)
{
    std::lock_guard lock(mutex);
    return DecodeLocked(words, bytes, mips, &bytes, &mips, texture, error);
}

bool LabelTextureCache::DecodeLocked(const std::array<std::uint32_t, 6>& words, std::span<const std::uint8_t> bytes, std::span<const std::uint8_t> mips, const GuestBytes* sharedBytes, const GuestBytes* sharedMips, NativeDrawReplayTexture& texture, std::string& error)
{
    ++clock;
    const bool fast = UiTextureCacheEnabled();
    if (!fast)
    {
        sharedBytes = sharedMips = nullptr;
        if (entries.size() > 1)
        {
            const auto newest = std::ranges::max_element(entries, {}, &Entry::used);
            Entry      kept   = std::move(*newest);
            entries.clear();
            entries.push_back(std::move(kept));
        }
    }
    const auto identical = [](const GuestBytes& kept, const GuestBytes* held)
    {
        return held && kept.SharesBuffer(*held);
    };
    const auto same = [&](const GuestBytes& kept, std::span<const std::uint8_t> read, const GuestBytes* held)
    {
        if (identical(kept, held))
            return true;
        labelCacheCompareBytes.fetch_add(read.size(), std::memory_order_relaxed);
        return std::ranges::equal(std::span<const std::uint8_t>(kept), read);
    };
    const auto hit = [&](Entry& entry, std::atomic<std::uint64_t>& counter)
    {
        counter.fetch_add(1, std::memory_order_relaxed);
        entry.used = clock;
        // Equal bytes in another retained buffer, as after the read mirror
        // refreshed the range: keep the newer one so the next read shares.
        if (sharedBytes && sharedBytes->IsShared() && !entry.base.SharesBuffer(*sharedBytes))
            entry.base = *sharedBytes;
        if (sharedMips && sharedMips->IsShared() && !entry.mips.SharesBuffer(*sharedMips))
            entry.mips = *sharedMips;
        texture = entry.decoded;
        return true;
    };
    if (sharedBytes)
        for (auto& entry : entries)
            if (entry.fetch == words && identical(entry.base, sharedBytes) && same(entry.mips, mips, sharedMips))
                return hit(entry, labelCacheIdentityHits);
    for (std::uint64_t bound = std::numeric_limits<std::uint64_t>::max();;)
    {
        Entry* newest = nullptr;
        for (auto& entry : entries)
            if (entry.used < bound && entry.fetch == words && (!newest || entry.used > newest->used))
                newest = &entry;
        if (!newest)
            break;
        bound = newest->used;
        if (same(newest->base, bytes, sharedBytes) && same(newest->mips, mips, sharedMips))
            return hit(*newest, labelCacheCompareHits);
    }
    Entry entry;
    if (!DecodeNativeTextureVersioned(words, bytes, mips, entry.decoded, error))
        return false;
    texture          = entry.decoded;
    entry.fetch      = words;
    entry.base       = sharedBytes ? *sharedBytes : GuestBytes(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    entry.mips       = sharedMips ? *sharedMips : GuestBytes(std::vector<std::uint8_t>(mips.begin(), mips.end()));
    entry.used       = clock;
    const auto limit = fast ? maxEntries : 1;
    while (!entries.empty() && entries.size() >= limit)
    {
        const auto oldest = std::ranges::min_element(entries, {}, &Entry::used);
        entries.erase(oldest);
    }
    entries.push_back(std::move(entry));
    return true;
}

bool LoadLabelDrawShaders(const std::filesystem::path& directory, LabelDrawShaders& shaders, std::string& error)
{
    shaders = {};
    error.clear();
    try
    {
        std::vector<NativeGameplayShaderInterface> catalog;
        if (!LoadNativeGameplayShaders(directory, catalog, error))
            return false;
        std::vector<const NativeGameplayShaderInterface*> presented, offscreen;
        for (const auto& shader : catalog)
        {
            if (shader.vertexShaderHash != kLabelVertexShaderHash || shader.pixelShaderHash != kLabelPixelShaderHash)
                continue;
            require(shader.vertexGuestWordDigest == kLabelVertexWordDigest && shader.pixelGuestWordDigest == kLabelPixelWordDigest,
                    "label_catalog_word_digest");
            require(shader.textureFetchSlots == std::vector<std::uint32_t>{ 0 } &&
                        shader.textureDimensions == std::vector<NativeDrawReplayTextureDimension>{ NativeDrawReplayTextureDimension::Texture2D } &&
                        !shader.alphaTestEnabled && shader.shaderProgram == 0x10110201 && shader.shaderContext == 8 &&
                        shader.shaderInterpolators == 0x10003 && shader.vertexAttributes.size() == kLabelAttributeOffsets.size(),
                    "label_catalog_interface");
            constexpr std::array<std::uint32_t, 3> formats{ 38, 37, 6 };
            for (std::size_t i = 0; i < formats.size(); ++i)
            {
                const auto& attribute = shader.vertexAttributes[i];
                require(attribute.fetchConstant == 95 && attribute.strideBytes == kLabelStride &&
                            attribute.offsetBytes == std::int32_t(kLabelAttributeOffsets[i]) && attribute.format == formats[i] &&
                            attribute.normalized == (formats[i] == 6) && attribute.isSigned == (formats[i] != 6),
                        "label_catalog_layout");
            }
            (shader.sampleCount == 4 ? presented : offscreen).push_back(&shader);
        }
        require(presented.size() == 1 && offscreen.size() <= 1, "label_catalog_entry");
        shaders.presented = *presented.front();
        if (!offscreen.empty())
            shaders.offscreen = *offscreen.front();
        return true;
    }
    catch (const std::exception& exception)
    {
        shaders = {};
        error   = exception.what();
        return false;
    }
}

bool DecodeLabelSampler(const std::array<std::uint32_t, 6>& words, NativeDrawReplaySampler& sampler, std::string& error)
{
    sampler         = {};
    namespace xenos = rex::graphics::xenos;
    xenos::xe_gpu_texture_fetch_t fetch{};
    static_assert(sizeof(fetch) == sizeof(words));
    std::memcpy(&fetch, words.data(), sizeof(fetch));
    if (fetch.mip_max_level)
    {
        error = "label_texture_mip_levels";
        return false;
    }
    if (fetch.type != xenos::FetchConstantType::kTexture || fetch.dimension != xenos::DataDimension::k2DOrStacked ||
        fetch.stacked || fetch.mip_min_level || fetch.mip_address || fetch.packed_mips ||
        static_cast<unsigned>(fetch.mag_filter) > 1 || static_cast<unsigned>(fetch.min_filter) > 1 ||
        static_cast<unsigned>(fetch.mip_filter) > static_cast<unsigned>(xenos::TextureFilter::kBaseMap) ||
        static_cast<unsigned>(fetch.aniso_filter) ||
        static_cast<unsigned>(fetch.border_color))
    {
        error = "label_sampler_unsupported";
        return false;
    }
    constexpr std::array<std::uint32_t, 8> addressModes{ 1, 2, 3, 5, 3, 5, 4, 5 };
    sampler.address   = { addressModes[static_cast<unsigned>(fetch.clamp_x)], addressModes[static_cast<unsigned>(fetch.clamp_y)], 3 };
    sampler.magLinear = fetch.mag_filter == xenos::TextureFilter::kLinear;
    sampler.minLinear = fetch.min_filter == xenos::TextureFilter::kLinear;
    sampler.mipLinear = fetch.mip_filter == xenos::TextureFilter::kLinear;
    sampler.maxLod    = std::numeric_limits<float>::max();
    return true;
}

bool LoadLabelDrawShader(const std::filesystem::path& directory, NativeGameplayShaderInterface& shader, std::string& error)
{
    LabelDrawShaders shaders;
    if (!LoadLabelDrawShaders(directory, shaders, error))
    {
        shader = {};
        return false;
    }
    shader = std::move(shaders.presented);
    return true;
}

bool BuildLabelDrawRecipe(const LabelDrawInputs& inputs, const LabelDrawShaders& shaders, LabelDrawRecipe& recipe, std::string& error, LabelTextureCache* cache)
{
    recipe = {};
    error.clear();
    if (!IsLabelPixelShader(inputs.pixelCode))
        return false;
    try
    {
        require(inputs.inputsComplete, "label_inputs_incomplete");
        const auto& a = inputs.arguments;
        require(a.caller == kLabelDrawCaller && a.primitive == 4 && a.stride == kLabelStride && a.vertexCount && a.vertexCount % 3 == 0 &&
                    !a.minimumVertex && !a.indexCount && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(a.vertexCount) * kLabelStride,
                "label_unsupported_nonindexed_up_tuple");
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "label_conditional_or_recorded_shader");
        require(word(inputs.vertexMetadata, 28) == 3 && inputs.declaration.size() == 36, "label_fetch_count");
        for (const auto* literals : { &inputs.vertexLiterals, &inputs.pixelLiterals })
            require(literals->size() <= 20 || (word(*literals, 20) & 0xFFFF) == 0, "label_shader_resource_literals");

        recipe.patchedVertexCode = inputs.vertexCode;
        if (!FoldSolidShaderMetadata(inputs, recipe.patchedVertexCode, recipe.effectiveState, error))
            return false;
        SolidDrawInputs linked = inputs;
        linked.vertexCode      = recipe.patchedVertexCode;
        if (!PatchVertexFetch(linked, kLabelAttributeOffsets, recipe.patchedVertexCode, error))
            return false;
        require(LabelMicrocodeWordDigest(recipe.patchedVertexCode) == kLabelVertexWordDigest, "label_patched_vs_identity");

        auto        registers = GuestDrawRegisters(recipe.effectiveState);
        const auto* form      = LabelTargetFormFor(registers[0x2000]);
        if (!form)
        {
            error = std::format("label_fixed_state 0x2000: {:#x} depth {:#x} scissor {:#x}", registers[0x2000], registers[0x2002], registers[0x2082]);
            return false;
        }
        if (registers[0x2002] != form->depthInfo)
        {
            error = std::format("label_fixed_state 0x2002: {:#x}", registers[0x2002]);
            return false;
        }
        for (const auto [index, value] : kLabelFixedState)
            if (registers[index] != value)
            {
                error = std::format("label_fixed_state {:#x}: {:#x}", index, registers[index]);
                return false;
            }
        const bool masked = registers[0x2200] == kLabelMaskedDepthControl && form == &kLabelPresentedForm;
        if ((registers[0x2200] != 0x24F00770 && registers[0x2200] != 0x24F00270 && !masked) ||
            (registers[0x2202] != 0x87000004 && registers[0x2202] != 0x87000007))
        {
            error = std::format("label_fixed_state depth {:#x} color {:#x}", registers[0x2200], registers[0x2202]);
            return false;
        }
        if (masked && (registers[0x210D] & ~0xFFU) != kLabelStencilMasks)
        {
            error = std::format("label_stencil_mask {:#x}: {:#x}", 0x210D, registers[0x210D]);
            return false;
        }

        for (std::size_t i = 0; i < inputs.textureFetch.size(); ++i)
            require(word(inputs.state, 0x480 + i * 4) == inputs.textureFetch[i], "label_texture_fetch_mismatch");
        if (!DecodeLabelSampler(inputs.textureFetch, recipe.sampler, error))
            return false;
        std::string textureError;
        if (!(cache ? cache->DecodeShared(inputs.textureFetch, inputs.textureBytes, GuestBytes{}, recipe.texture, textureError)
                    : DecodeNativeTextureVersioned(inputs.textureFetch, inputs.textureBytes, {}, recipe.texture, textureError)))
        {
            error = "label_texture_decode: " + textureError;
            return false;
        }
        require(recipe.texture.format == NativeDrawReplayTextureFormat::R8 && recipe.texture.mipLevels == 1 &&
                    recipe.texture.swizzle == std::array<std::uint8_t, 4>{ 4, 4, 4, 0 },
                "label_texture_form");

        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(recipe.patchedVertexCode), ps = microcode(inputs.pixelCode);
        const std::array<NativeGameplayTextureBinding, 1>  bindings{ { { 0, &recipe.texture, &recipe.sampler } } };
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.primitive       = a.primitive;
        view.indexCount      = a.vertexCount;
        view.indexed         = false;
        NativeGameplayDrawTarget             target;
        const NativeGameplayShaderInterface* shader = &shaders.presented;
        if (form == &kLabelPresentedForm)
        {
            target.fullViewportTarget = true;
            if (!DecodeNativeOverlayDisplayRectangle(registers, "label", target, error))
                return false;
        }
        else
        {
            target.width       = form->width;
            target.height      = form->height;
            target.sampleCount = 1;
            target.sampleMask  = 1;
            if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
                return false;
            const auto& v = target.viewport;
            if (registers[0x2081] || registers[0x2082] != form->scissor || v.x != 0 || v.y != 0 || v.width != float(form->width) ||
                v.height != float(form->height))
            {
                error = std::format("label_offscreen_viewport: scissor {:#x} {:#x} viewport {},{} {}x{}", registers[0x2081], registers[0x2082], v.x, v.y, v.width, v.height);
                return false;
            }
            require(shaders.offscreen.has_value(), "label_offscreen_unpinned");
            shader = &*shaders.offscreen;
        }
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(recipe.effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "label_viewport_shadow_scale_mismatch");
        if (!BuildNativeGameplayDrawRecipe(view, *shader, target, recipe.native, error))
        {
            error = "label_recipe_rejected: " + error;
            return false;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool BuildLabelDraw(const LabelDrawInputs& inputs, const LabelDrawShaders& shaders, NativeDrawReplayRecipe& draw, std::string& detail, LabelTextureCache* cache)
{
    detail.clear();
    if (!inputs.labelCandidate)
        return false;
    LabelDrawRecipe recipe;
    if (!BuildLabelDrawRecipe(inputs, shaders, recipe, detail, cache))
    {
        if (detail.empty())
            detail = "label_recipe_rejected";
        return false;
    }
    draw = std::move(recipe.native);
    return true;
}

namespace
{

constexpr std::array<NativeGameplayVertexAttribute, 3> kLabelAttributes{ { { 95, kLabelStride, 0, 38, true, false }, { 95, kLabelStride, 16, 37, true, false }, { 95, kLabelStride, 24, 6, false, true } } };

constexpr std::array<NativeCorpusForm, 1> kLabelForms{ { { kLabelPixelWordDigest, 1, 3 } } };

} // namespace

bool BuildLabelCorpusDraw(const LabelDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& error, LabelTextureCache* cache)
{
    error.clear();
    try
    {
        const auto& a = inputs.arguments;
        require(a.caller == kLabelDrawCaller && a.primitive == 4 && a.stride == kLabelStride && a.vertexCount && a.vertexCount % 3 == 0 &&
                    !a.minimumVertex && !a.indexCount && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(a.vertexCount) * kLabelStride,
                "label_unsupported_nonindexed_up_tuple");
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "label_conditional_or_recorded_shader");
        require(word(inputs.vertexMetadata, 28) == 3 && inputs.declaration.size() == 36, "label_fetch_count");
        for (const auto* literals : { &inputs.vertexLiterals, &inputs.pixelLiterals })
            require(literals->size() <= 20 || (word(*literals, 20) & 0xFFFF) == 0, "label_shader_resource_literals");

        CorpusVertexIdentity identity;
        if (!identitySource(identity, error))
            return false;
        if (!CorpusIdentityMatchesInputs(inputs, identity))
        {
            error = "label_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, error))
            return false;
        const auto* vertex = corpus.vertex();
        const auto* pixel  = corpus.pixel();
        if (!vertex || !pixel || !NativeCorpusPairListed(family, *vertex, *pixel))
        {
            error = "label_corpus_pair_unlisted";
            return false;
        }
        require(NativeCorpusAttributesEqual(corpus.attributes(), kLabelAttributes), "label_vertex_fetch_layout");
        if (!CheckFetchDeclarationOffsets(inputs, kLabelAttributeOffsets, error))
            return false;

        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, error))
            return false;
        auto        registers = GuestDrawRegisters(effectiveState);
        const auto* form      = LabelTargetFormFor(registers[0x2000]);
        if (!form)
        {
            error = std::format("label_fixed_state 0x2000: {:#x} depth {:#x} scissor {:#x}", registers[0x2000], registers[0x2002], registers[0x2082]);
            return false;
        }
        if (registers[0x2002] != form->depthInfo)
        {
            error = std::format("label_fixed_state 0x2002: {:#x}", registers[0x2002]);
            return false;
        }
        for (const auto [index, value] : kLabelFixedState)
            if (registers[index] != value)
            {
                error = std::format("label_fixed_state {:#x}: {:#x}", index, registers[index]);
                return false;
            }
        const bool masked = registers[0x2200] == kLabelMaskedDepthControl && form == &kLabelPresentedForm;
        if ((registers[0x2200] != 0x24F00770 && registers[0x2200] != 0x24F00270 && !masked) ||
            (registers[0x2202] != 0x87000004 && registers[0x2202] != 0x87000007))
        {
            error = std::format("label_fixed_state depth {:#x} color {:#x}", registers[0x2200], registers[0x2202]);
            return false;
        }
        if (masked && (registers[0x210D] & ~0xFFU) != kLabelStencilMasks)
        {
            error = std::format("label_stencil_mask {:#x}: {:#x}", 0x210D, registers[0x210D]);
            return false;
        }

        for (std::size_t i = 0; i < inputs.textureFetch.size(); ++i)
            require(word(inputs.state, 0x480 + i * 4) == inputs.textureFetch[i], "label_texture_fetch_mismatch");
        NativeDrawReplaySampler sampler;
        if (!DecodeLabelSampler(inputs.textureFetch, sampler, error))
            return false;
        NativeDrawReplayTexture texture;
        std::string             textureError;
        if (!(cache ? cache->DecodeShared(inputs.textureFetch, inputs.textureBytes, GuestBytes{}, texture, textureError)
                    : DecodeNativeTextureVersioned(inputs.textureFetch, inputs.textureBytes, {}, texture, textureError)))
        {
            error = "label_texture_decode: " + textureError;
            return false;
        }
        require(texture.format == NativeDrawReplayTextureFormat::R8 && texture.mipLevels == 1 &&
                    texture.swizzle == std::array<std::uint8_t, 4>{ 4, 4, 4, 0 },
                "label_texture_form");
        for (std::size_t i = 0; i < inputs.textureFetch.size(); ++i)
            registers[0x4800 + i] = inputs.textureFetch[i];

        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(corpus.effectiveCode()), ps = microcode(inputs.pixelCode);
        const std::array<NativeGameplayTextureBinding, 1>  bindings{ { { 0, &texture, &sampler } } };
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.primitive       = a.primitive;
        view.indexCount      = a.vertexCount;
        view.indexed         = false;
        NativeGameplayDrawTarget target;
        if (form == &kLabelPresentedForm)
        {
            target.fullViewportTarget = true;
            if (!DecodeNativeOverlayDisplayRectangle(registers, "label", target, error))
                return false;
        }
        else
        {
            target.width       = form->width;
            target.height      = form->height;
            target.sampleCount = 1;
            target.sampleMask  = 1;
            if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
                return false;
            const auto& v = target.viewport;
            if (registers[0x2081] || registers[0x2082] != form->scissor || v.x != 0 || v.y != 0 || v.width != float(form->width) ||
                v.height != float(form->height))
            {
                error = std::format("label_offscreen_viewport: scissor {:#x} {:#x} viewport {},{} {}x{}", registers[0x2081], registers[0x2082], v.x, v.y, v.width, v.height);
                return false;
            }
        }
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "label_viewport_shadow_scale_mismatch");
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, native, error))
        {
            error = "label_recipe_rejected: " + error;
            return false;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

NativeDrawFamily MakeLabelCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest)
{
    const auto* manifest = pack ? pack->FindFamily("label") : nullptr;
    if (!manifest)
        throw std::invalid_argument("label_family_missing");
    return MakeReaderDrawFamily<LabelDrawInputs>(
        [read, pixelDigest = std::string(pixelDigest)](const NativeDrawSubmission& submission, LabelDrawInputs& inputs, std::string& detail)
        {
            return ReadLabelDrawInputsForDigest(pixelDigest, submission, read, inputs, detail, true);
        },
        [read, pack, family = *manifest, cache = std::make_shared<LabelTextureCache>(LabelTextureCache::kUiEntries)](const LabelDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            detail.clear();
            const NativeCorpusIdentitySource identitySource = [&](CorpusVertexIdentity& identity, std::string& error)
            {
                return ReadDrawCorpusIdentity(read, inputs, identity, error);
            };
            NativeDrawReplayRecipe built;
            if (!BuildLabelCorpusDraw(inputs, identitySource, *pack, family, built, detail, cache.get()))
            {
                if (detail.empty())
                    detail = "label_recipe_rejected";
                return false;
            }
            draw = std::move(built);
            return true;
        });
}

NativeDrawFamily MakeLabelDrawFamily(ReadMemory read, std::shared_ptr<const LabelDrawShaders> shaders)
{
    return MakeReaderDrawFamily<LabelDrawInputs>([read = std::move(read)](const NativeDrawSubmission& submission, LabelDrawInputs& inputs, std::string& detail)
                                                 {
                                                     return ReadLabelDrawInputs(submission, read, inputs, detail);
                                                 },
                                                 [shaders = std::move(shaders), cache = std::make_shared<LabelTextureCache>(LabelTextureCache::kUiEntries)](const LabelDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
                                                 {
                                                     return BuildLabelDraw(inputs, *shaders, draw, detail, cache.get());
                                                 });
}

NativeDrawFamilyRegistration LabelDrawFamily()
{
    return { "label", "label", "label shader catalog", [](const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 auto shaders = std::make_shared<LabelDrawShaders>();
                 if (!LoadLabelDrawShaders(source, *shaders, error))
                     return false;
                 if (shaders->offscreen)
                     summary = "(with the 256x32 off-screen form)";
                 family = MakeLabelDrawFamily(std::move(read), std::move(shaders));
                 return true;
             },
             [](std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 if (!CheckNativeCorpusFamily(*pack, "label", kLabelFamilyContract, kLabelForms, summary, error))
                     return false;
                 family = MakeLabelCorpusDrawFamily(std::move(read), std::move(pack));
                 return true;
             } };
}

} // namespace rerevved::gpu::guest_d3d
