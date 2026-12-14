#include "gfx_draw_adapter.h"

#include "gpu/d3d12/native_texture_upload.h"
#include "leader_draw_adapter.h"
#include "ui_draw_fast.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <memory>
#include <stdexcept>

#include <rex/graphics/xenos.h>

namespace rerevved::gpu::guest_d3d
{
namespace
{

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("gfx_adapter_input_extent");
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
    require(raw <= UINT32_MAX, "gfx_vertex_address_overflow");
    return (raw & 0x1FFFFFFFULL) + (((raw >> 20) + 512) & 0x1000);
}

std::vector<std::uint32_t> microcode(std::span<const std::uint8_t> bytes)
{
    require(!bytes.empty() && bytes.size() % 4 == 0, "gfx_microcode_extent");
    std::vector<std::uint32_t> words;
    for (std::size_t i = 0; i < bytes.size(); i += 4)
        words.push_back(word(bytes, i));
    return words;
}

std::string unpinned(std::span<const std::uint8_t> pixelCode, std::span<const std::uint8_t> vertexCode, std::uint32_t stride)
{
    const auto digest = [](std::span<const std::uint8_t> code)
    {
        return code.empty() || code.size() % 4 ? std::string("unreadable") : GfxMicrocodeWordDigest(code);
    };
    return std::format("gfx_shader_unpinned ps={} vs={} stride={}", digest(pixelCode), digest(vertexCode), stride);
}

template <std::size_t N>
bool admitted(const std::array<std::uint32_t, N>& values, std::uint32_t value)
{
    return std::ranges::find(values, value) != values.end();
}

} // namespace

bool LoadGfxDrawCatalog(const std::filesystem::path& directory, GfxDrawCatalog& catalog, std::string& error)
{
    catalog = {};
    error.clear();
    try
    {
        std::vector<NativeGameplayShaderInterface> shaders;
        if (!LoadNativeGameplayShaders(directory, shaders, error))
            return false;
        std::optional<NativeGameplayShaderInterface> offscreen;
        for (auto& shader : shaders)
        {
            const auto form = std::ranges::find_if(kGfxPairs, [&](const GfxPairForm& pair)
                                                   {
                                                       return pair.vertexHash == shader.vertexShaderHash && pair.pixelHash == shader.pixelShaderHash;
                                                   });
            if (form == kGfxPairs.end())
                continue;
            require(shader.vertexGuestWordDigest == form->vertexWords && shader.pixelGuestWordDigest == form->pixelWords, "gfx_catalog_word_digest");
            std::vector<std::uint32_t> slots(form->textures);
            for (std::uint32_t i = 0; i < form->textures; ++i)
                slots[i] = i;
            const bool single = form == kGfxPairs.begin() && shader.sampleCount == 1 && shader.sampleMask == 1;
            require(shader.textureFetchSlots == slots &&
                        std::ranges::all_of(shader.textureDimensions, [](auto dimension)
                                            {
                                                return dimension == NativeDrawReplayTextureDimension::Texture2D;
                                            }) &&
                        !shader.alphaTestEnabled && !shader.screenSpacePosition && !shader.generatedPixelParameters && shader.colorTargetCount == 1 && shader.colorTargetFormat == 0 && (single || (shader.sampleCount == 4 && shader.sampleMask == 9)),
                    "gfx_catalog_interface");
            // XY16i position (k_16_16 integer), then normalized k_8_8_8_8 color words up to the stride (declarations
            // 0x82F6E7AC, 0x82F6E7F4 and 0x82F6E818).
            const auto stride = form->stride;
            require(shader.vertexAttributes.size() == stride / 4, "gfx_catalog_layout");
            GfxDrawShader entry;
            for (std::uint32_t i = 0; i < stride / 4; ++i)
            {
                const auto& attribute = shader.vertexAttributes[i];
                const bool  position  = i == 0;
                require(attribute.fetchConstant == 95 && attribute.strideBytes == stride && attribute.offsetBytes == std::int32_t(i * 4) &&
                            attribute.format == (position ? 25U : 6U) && attribute.normalized == !position && attribute.isSigned == position,
                        "gfx_catalog_layout");
                entry.attributeOffsets.push_back(i * 4);
            }
            if (single)
            {
                require(!offscreen, "gfx_catalog_duplicate_pixel");
                offscreen = std::move(shader);
                continue;
            }
            require(!catalog.Find(shader.pixelGuestWordDigest), "gfx_catalog_duplicate_pixel");
            entry.stride   = stride;
            entry.textures = form->textures;
            entry.shader   = std::move(shader);
            catalog.entries.push_back(std::move(entry));
        }
        require(!catalog.entries.empty(), "gfx_catalog_entry");
        if (offscreen)
        {
            const auto loading = std::ranges::find_if(catalog.entries, [](const GfxDrawShader& entry)
                                                      {
                                                          return entry.shader.pixelGuestWordDigest == kGfxPixelWordDigest;
                                                      });
            require(loading != catalog.entries.end(), "gfx_catalog_entry");
            loading->offscreen = std::move(offscreen);
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        catalog = {};
        error   = exception.what();
        return false;
    }
}

bool DecodeGfxSampler(const std::array<std::uint32_t, 6>& words, NativeDrawReplaySampler& sampler, std::string& error)
{
    error.clear();
    if (!DecodeLabelSampler(words, sampler, error))
    {
        error = error == "label_texture_mip_levels" ? "gfx_texture_mipmapped" : "gfx_sampler_unsupported";
        return false;
    }
    namespace xenos = rex::graphics::xenos;
    xenos::xe_gpu_texture_fetch_t fetch{};
    static_assert(sizeof(fetch) == sizeof(words));
    std::memcpy(&fetch, words.data(), sizeof(fetch));
    const auto refuse = [&](const char* code)
    {
        sampler = {};
        error   = code;
        return false;
    };
    if (fetch.border_size)
        return refuse("gfx_sampler_border_size");
    if (fetch.nearest_clamp_policy)
        return refuse("gfx_sampler_nearest_clamp_policy");
    // Only repeat, mirror, clamp-to-edge and mirror-clamp-to-edge map exactly: the label mapping approximates the
    // halfway modes by their edge forms, and the border modes need a border alpha the guest does not define.
    for (const auto clamp : { fetch.clamp_x, fetch.clamp_y })
        if (static_cast<unsigned>(clamp) > static_cast<unsigned>(xenos::ClampMode::kMirrorClampToEdge))
            return refuse("gfx_sampler_clamp_mode");
    if (fetch.mag_filter != fetch.min_filter)
    {
        if (fetch.lod_bias)
            return refuse("gfx_sampler_lod_bias");
        if (fetch.grad_exp_adjust_h || fetch.grad_exp_adjust_v)
            return refuse("gfx_sampler_gradient_adjust");
    }
    return true;
}

namespace
{

bool DecodeGfxTextureFrom(const std::array<std::uint32_t, 6>& fetch, std::span<const std::uint8_t> base, std::span<const std::uint8_t> mips, const GuestBytes* sharedBase, const GuestBytes* sharedMips, NativeDrawReplayTexture& texture, NativeDrawReplaySampler& sampler, std::string& error, LabelTextureCache* cache)
{
    texture = {};
    sampler = {};
    error.clear();
    const auto refuse = [&](std::string code)
    {
        texture = {};
        sampler = {};
        error   = std::move(code);
        return false;
    };
    using Format = NativeDrawReplayTextureFormat;
    std::string textureError;
    if (mips.empty())
    {
        if (!DecodeGfxSampler(fetch, sampler, error))
            return false;
        if (!(cache ? (sharedBase ? cache->DecodeShared(fetch, *sharedBase, *sharedMips, texture, textureError) : cache->Decode(fetch, base, texture, textureError)) : DecodeNativeTextureVersioned(fetch, base, {}, texture, textureError)))
            return refuse("gfx_texture_decode: " + textureError);
        const auto format = texture.format;
        if (!(format == Format::Rgba8 || format == Format::Bc1 || format == Format::Bc2 || format == Format::Bc3) || texture.mipLevels != 1 ||
            texture.dimension != NativeDrawReplayTextureDimension::Texture2D)
            return refuse(std::format("gfx_texture_form {}", static_cast<unsigned>(format)));
        return true;
    }

    namespace xenos = rex::graphics::xenos;
    xenos::xe_gpu_texture_fetch_t words{};
    static_assert(sizeof(words) == sizeof(fetch));
    std::memcpy(&words, fetch.data(), sizeof(words));
    if (words.format != xenos::TextureFormat::k_DXT1 || words.tiled || !words.packed_mips || words.mag_filter != words.min_filter)
        return refuse("gfx_texture_mipmapped");
    // The SDK scales the computed gradients by exp2(fetch LOD bias / 32)
    // before sample_d; with equal filters a host mip bias is the same LOD.
    auto sampled = fetch;
    sampled[4] &= ~(0x3FFU << 12);
    if (!DecodeLeaderSampler(sampled, NativeDrawReplayTextureDimension::Texture2D, sampler, error, kLeaderAnisotropicOverride))
        return refuse(error.starts_with("leader_") ? "gfx_" + error.substr(7) : error);
    sampler.mipBias = float(words.lod_bias) / 32.0F;
    if (!(cache ? (sharedBase ? cache->DecodeShared(fetch, *sharedBase, *sharedMips, texture, textureError) : cache->Decode(fetch, base, texture, textureError, mips)) : DecodeNativeTextureVersioned(fetch, base, mips, texture, textureError)))
        return refuse("gfx_texture_decode: " + textureError);
    if (texture.format != Format::Bc1 || texture.mipLevels != words.mip_max_level + 1U || texture.dimension != NativeDrawReplayTextureDimension::Texture2D)
        return refuse(std::format("gfx_texture_form {}", static_cast<unsigned>(texture.format)));
    return true;
}

} // namespace

bool DecodeGfxTexture(const std::array<std::uint32_t, 6>& fetch, std::span<const std::uint8_t> base, std::span<const std::uint8_t> mips, NativeDrawReplayTexture& texture, NativeDrawReplaySampler& sampler, std::string& error, LabelTextureCache* cache)
{
    return DecodeGfxTextureFrom(fetch, base, mips, nullptr, nullptr, texture, sampler, error, cache);
}

bool DecodeGfxTextureShared(const std::array<std::uint32_t, 6>& fetch, const GuestBytes& base, const GuestBytes& mips, NativeDrawReplayTexture& texture, NativeDrawReplaySampler& sampler, std::string& error, LabelTextureCache* cache)
{
    return DecodeGfxTextureFrom(fetch, base, mips, &base, &mips, texture, sampler, error, cache);
}

bool BuildGfxDrawRecipe(const GfxDrawInputs& inputs, const GfxDrawCatalog& catalog, GfxDrawRecipe& recipe, std::string& error, LabelTextureCache* cache)
{
    recipe = {};
    error.clear();
    try
    {
        const auto* entry = inputs.pixelCode.empty() || inputs.pixelCode.size() % 4 ? nullptr : catalog.Find(GfxMicrocodeWordDigest(inputs.pixelCode));
        if (!entry)
        {
            error = unpinned(inputs.pixelCode, inputs.vertexCode, inputs.arguments.stride);
            return false;
        }
        require(inputs.inputsComplete, "gfx_inputs_incomplete");
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "gfx_conditional_or_recorded_shader");
        require(word(inputs.vertexMetadata, 28) == entry->attributeOffsets.size() && inputs.declaration.size() == entry->attributeOffsets.size() * 12,
                "gfx_fetch_count");
        for (const auto* literals : { &inputs.vertexLiterals, &inputs.pixelLiterals })
            require(literals->size() <= 20 || (word(*literals, 20) & 0xFFFF) == 0, "gfx_shader_resource_literals");

        std::vector<std::uint8_t> code = inputs.vertexCode, state, patched;
        if (!FoldSolidShaderMetadata(inputs, code, state, error))
            return false;
        SolidDrawInputs linked = inputs;
        linked.vertexCode      = code;
        if (!PatchVertexFetch(linked, entry->attributeOffsets, patched, error))
            return false;
        return BuildGfxEffectiveDrawRecipe(inputs, *entry, std::move(patched), std::move(state), recipe, error, cache);
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool BuildGfxEffectiveDrawRecipe(const GfxDrawInputs& inputs, const GfxDrawShader& entry, std::vector<std::uint8_t> vertexCode, std::vector<std::uint8_t> effectiveState, GfxDrawRecipe& recipe, std::string& error, LabelTextureCache* cache)
{
    recipe = {};
    error.clear();
    try
    {
        const auto& a = inputs.arguments;
        require(a.caller == kGfxDrawCaller && a.primitive == 4 && a.stride == entry.stride && !a.minimumVertex && a.indexFormat == 1 &&
                    a.vertexCount && a.indexCount && a.indexCount % 3 == 0 && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(a.vertexCount) * entry.stride &&
                    inputs.indices.size() == std::uint64_t(a.indexCount) * 2,
                "gfx_unsupported_indexed_up_tuple");
        require(GfxMicrocodeWordDigest(inputs.pixelCode) == entry.shader.pixelGuestWordDigest, "gfx_shader_unpinned");
        recipe.patchedVertexCode = std::move(vertexCode);
        recipe.effectiveState    = std::move(effectiveState);
        require(recipe.effectiveState.size() == 0x3500, "gfx_adapter_input_extent");
        require(GfxMicrocodeWordDigest(recipe.patchedVertexCode) == entry.shader.vertexGuestWordDigest, "gfx_patched_vs_identity");

        auto       registers = GuestDrawRegisters(recipe.effectiveState);
        const auto refuse    = [&](std::string_view field, std::uint32_t index)
        {
            error = std::format("gfx_{} {:#x}: {:#x}", field, index, registers[index]);
            return false;
        };
        const auto& form = entry.shader.pixelGuestWordDigest == kGfxPixelWordDigest && registers[0x2000] == kGfxOffscreenForm.surfaceInfo ? kGfxOffscreenForm
                                                                                                                                          : kGfxPresentedForm;
        for (const auto [index, value] : kGfxFixedState)
            if (registers[index] != (index == 0x2000 ? form.surfaceInfo : index == 0x2002 ? form.depthInfo
                                                                                          : value))
                return refuse("fixed_state", index);
        if (&form == &kGfxOffscreenForm && !entry.offscreen)
        {
            error = "gfx_offscreen_unpinned";
            return false;
        }
        const auto& shader = &form == &kGfxOffscreenForm ? *entry.offscreen : entry.shader;
        if (registers[0x2180] != shader.shaderProgram)
            return refuse("program_state", 0x2180);
        if (registers[0x2181] != shader.shaderContext)
            return refuse("program_state", 0x2181);
        if (registers[0x2182] != shader.shaderInterpolators)
            return refuse("program_state", 0x2182);
        if (admitted(kGfxAlphaCompositeBlendControls, registers[0x2201]))
            return refuse("blend_alpha_composite", 0x2201);
        if (!admitted(kGfxBlendControls, registers[0x2201]))
            return refuse("blend_control", 0x2201);
        if (!admitted(kGfxColorMasks, registers[0x2104]))
            return refuse("color_mask", 0x2104);
        if (!admitted(kGfxDepthControls, registers[0x2200]))
            return refuse("depth_control", 0x2200);
        if (!admitted(kGfxColorControls, registers[0x2202]))
            return refuse("color_control", 0x2202);
        if ((registers[0x2200] & 1U) && (registers[0x210D] & ~0xFFU) != kGfxStencilMasks)
            return refuse("stencil_mask", 0x210D);

        std::vector<NativeGameplayTextureBinding> bindings;
        const auto                                bind = [&](std::uint32_t slot, const std::array<std::uint32_t, 6>& fetch, const GuestBytes& bytes, const GuestBytes& mips, NativeDrawReplayTexture& texture, NativeDrawReplaySampler& sampler)
        {
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(recipe.effectiveState, 0x480 + (slot * 6 + i) * 4) == fetch[i], "gfx_texture_fetch_mismatch");
            if (!DecodeGfxTextureShared(fetch, bytes, mips, texture, sampler, error, cache))
                return false;
            bindings.push_back({ slot, &texture, &sampler });
            return true;
        };
        if (entry.textures > 0 && !bind(0, inputs.textureFetch, inputs.textureBytes, inputs.textureMipBytes, recipe.texture, recipe.sampler))
            return false;
        if (entry.textures > 1 &&
            !bind(1, inputs.secondTextureFetch, inputs.secondTextureBytes, inputs.secondTextureMipBytes, recipe.secondTexture, recipe.secondSampler))
            return false;

        // The fetch descriptor describes the CPU source span, not the ring copy.
        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(recipe.patchedVertexCode), ps = microcode(inputs.pixelCode);
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.indexBytes      = inputs.indices;
        view.primitive       = a.primitive;
        view.indexCount      = a.indexCount;
        view.indexFormat     = 0;
        NativeGameplayDrawTarget target;
        if (&form == &kGfxPresentedForm)
        {
            target.fullViewportTarget = true;
            if (!DecodeNativeOverlayDisplayRectangle(registers, "gfx", target, error))
                return false;
        }
        else
        {
            target.width       = form.width;
            target.height      = form.height;
            target.sampleCount = 1;
            target.sampleMask  = 1;
            if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
                return false;
            const auto& v = target.viewport;
            if (registers[0x2081] || registers[0x2082] != form.scissor || v.x != 0 || v.y != 0 || v.width != float(form.viewportWidth) ||
                v.height != float(form.viewportHeight))
            {
                error = std::format("gfx_offscreen_viewport: scissor {:#x} {:#x} viewport {},{} {}x{}", registers[0x2081], registers[0x2082], v.x, v.y, v.width, v.height);
                return false;
            }
        }
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(recipe.effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "gfx_viewport_shadow_scale_mismatch");
        if (!BuildNativeGameplayDrawRecipe(view, shader, target, recipe.native, error))
        {
            error = "gfx_recipe_rejected: " + error;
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

bool BuildGfxDraw(const GfxDrawInputs& inputs, const GfxDrawCatalog& catalog, NativeDrawReplayRecipe& draw, std::string& detail, LabelTextureCache* cache)
{
    detail.clear();
    if (!inputs.gfxCandidate)
        return false;
    GfxDrawRecipe recipe;
    if (!BuildGfxDrawRecipe(inputs, catalog, recipe, detail, cache))
    {
        if (detail.empty())
            detail = "gfx_recipe_rejected";
        return false;
    }
    draw = std::move(recipe.native);
    return true;
}

namespace
{

std::vector<NativeGameplayVertexAttribute> gfxAttributes(std::uint32_t stride)
{
    std::vector<NativeGameplayVertexAttribute> attributes;
    for (std::uint32_t i = 0; i < stride / 4; ++i)
    {
        const bool position = i == 0;
        attributes.push_back({ 95, stride, std::int32_t(i * 4), position ? 25U : 6U, position, !position });
    }
    return attributes;
}

std::array<NativeCorpusForm, kGfxPairs.size()> gfxForms()
{
    std::array<NativeCorpusForm, kGfxPairs.size()> forms{};
    for (std::size_t i = 0; i < forms.size(); ++i)
        forms[i] = { kGfxPairs[i].pixelWords, kGfxPairs[i].textures, kGfxPairs[i].stride / 4 };
    return forms;
}

std::shared_ptr<const GfxDrawCatalog> gfxFormCatalog()
{
    auto catalog = std::make_shared<GfxDrawCatalog>();
    for (const auto& pair : kGfxPairs)
    {
        GfxDrawShader entry;
        entry.shader.pixelGuestWordDigest = std::string(pair.pixelWords);
        entry.stride                      = pair.stride;
        entry.textures                    = pair.textures;
        for (std::uint32_t i = 0; i < pair.stride / 4; ++i)
            entry.attributeOffsets.push_back(i * 4);
        catalog->entries.push_back(std::move(entry));
    }
    return catalog;
}

class GfxStateRederive final : public UiStateRederive
{
public:
    GfxStateRederive(const GfxDrawInputs& source, CorpusVertexIdentity identity, std::shared_ptr<const NativeCorpusPack> pack, std::shared_ptr<const GfxDrawCatalog> forms, std::shared_ptr<LabelTextureCache> cache, std::uint32_t textures)
    : inputs(source)
    , identity(std::move(identity))
    , pack(std::move(pack))
    , family(this->pack->FindFamily("gfx"))
    , forms(std::move(forms))
    , cache(std::move(cache))
    {
        inputs.state       = {};
        inputs.shadowReads = nullptr;
        for (const std::size_t offset : { 0x3198, 0x3194, 0x2E2C })
            fixed.MarkWord(offset);
        for (std::uint32_t slot = 0; slot < textures; ++slot)
            fixed.MarkBytes(0x480 + slot * 24, 24);
    }

    const ShadowReadSet& Fixed() const noexcept override
    {
        return fixed;
    }

    bool Build(std::vector<std::uint8_t>& state, NativeDrawReplayRecipe& draw, std::string& detail) const override
    {
        struct Lend
        {
            std::vector<std::uint8_t>& held;
            std::vector<std::uint8_t>& state;

            ~Lend()
            {
                held.swap(state);
            }
        } lend{ inputs.state, state };

        inputs.state.swap(state);
        const NativeCorpusIdentitySource held = [this](CorpusVertexIdentity& out, std::string&)
        {
            out = identity;
            return true;
        };
        NativeDrawReplayRecipe built;
        if (!family || !BuildGfxCorpusDraw(inputs, held, *pack, *family, *forms, built, detail, cache.get()))
            return false;
        draw = std::move(built);
        return true;
    }

private:
    mutable GfxDrawInputs                   inputs;
    CorpusVertexIdentity                    identity;
    std::shared_ptr<const NativeCorpusPack> pack;
    const NativeCorpusFamily*               family;
    std::shared_ptr<const GfxDrawCatalog>   forms;
    std::shared_ptr<LabelTextureCache>      cache;
    ShadowReadSet                           fixed;
};

constexpr std::size_t kRederiveMaxOwnedBytes = 64 * 1024;

void offerGfxRederive(const ReadMemory& read, const GfxDrawInputs& inputs, const std::shared_ptr<const NativeCorpusPack>& pack, const std::shared_ptr<const GfxDrawCatalog>& forms, const std::shared_ptr<LabelTextureCache>& cache)
{
    try
    {
        std::size_t owned = 0;
        for (const auto* bytes : { &inputs.textureBytes, &inputs.textureMipBytes, &inputs.secondTextureBytes, &inputs.secondTextureMipBytes })
            if (!bytes->IsShared())
                owned += bytes->size();
        for (const auto* bytes : { &inputs.vertexCode, &inputs.pixelCode, &inputs.vertexMetadata, &inputs.pixelMetadata, &inputs.vertexHeader, &inputs.pixelHeader, &inputs.declarationHeader, &inputs.vertexLiterals, &inputs.pixelLiterals, &inputs.fetchTemplates, &inputs.fetchRecords, &inputs.declaration, &inputs.vertices, &inputs.indices })
            owned += bytes->size();
        const auto* form = forms->Find(GfxMicrocodeWordDigest(inputs.pixelCode));
        if (!form || owned > kRederiveMaxOwnedBytes)
            return;
        CorpusVertexIdentity identity;
        std::string          error;
        if (!ReadDrawCorpusIdentity(read, inputs, identity, error))
            return;
        OfferUiStateRederive(std::make_shared<const GfxStateRederive>(inputs, std::move(identity), pack, forms, cache, form->textures));
    }
    catch (const std::exception&)
    {
    }
}

} // namespace

bool BuildGfxCorpusDraw(const GfxDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, const GfxDrawCatalog& forms, NativeDrawReplayRecipe& native, std::string& error, LabelTextureCache* cache)
{
    error.clear();
    try
    {
        const auto* form = inputs.pixelCode.empty() || inputs.pixelCode.size() % 4 ? nullptr : forms.Find(GfxMicrocodeWordDigest(inputs.pixelCode));
        if (!form)
        {
            error = unpinned(inputs.pixelCode, inputs.vertexCode, inputs.arguments.stride);
            return false;
        }
        const bool loading = form == &forms.entries.front();
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "gfx_conditional_or_recorded_shader");
        const auto fetches = form->attributeOffsets.size();
        require(word(inputs.vertexMetadata, 28) == fetches && inputs.declaration.size() == fetches * 12, "gfx_fetch_count");
        for (const auto* literals : { &inputs.vertexLiterals, &inputs.pixelLiterals })
            require(literals->size() <= 20 || (word(*literals, 20) & 0xFFFF) == 0, "gfx_shader_resource_literals");

        if (!CheckFetchDeclarationOffsets(inputs, form->attributeOffsets, error))
            return false;
        const auto& a = inputs.arguments;
        require(a.caller == kGfxDrawCaller && a.primitive == 4 && a.stride == form->stride && !a.minimumVertex && a.indexFormat == 1 &&
                    a.vertexCount && a.indexCount && a.indexCount % 3 == 0 && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(a.vertexCount) * form->stride &&
                    inputs.indices.size() == std::uint64_t(a.indexCount) * 2,
                "gfx_unsupported_indexed_up_tuple");
        CorpusVertexIdentity identity;
        if (!identitySource(identity, error))
            return false;
        if (!CorpusIdentityMatchesInputs(inputs, identity))
        {
            error = "gfx_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, error))
            return false;
        const auto* vertex = corpus.vertex();
        const auto* pixel  = corpus.pixel();
        if (!vertex || !pixel || !NativeCorpusPairListed(family, *vertex, *pixel))
        {
            error = "gfx_corpus_pair_unlisted";
            return false;
        }

        require(NativeCorpusAttributesEqual(corpus.attributes(), gfxAttributes(form->stride)), "gfx_vertex_fetch_layout");

        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, error))
            return false;
        require(effectiveState.size() == 0x3500, "gfx_adapter_input_extent");

        auto       registers = GuestDrawRegisters(effectiveState);
        const auto refuse    = [&](std::string_view field, std::uint32_t index)
        {
            error = std::format("gfx_{} {:#x}: {:#x}", field, index, registers[index]);
            return false;
        };
        const auto& target_form = loading && registers[0x2000] == kGfxOffscreenForm.surfaceInfo ? kGfxOffscreenForm : kGfxPresentedForm;
        for (const auto [index, value] : kGfxFixedState)
            if (registers[index] != (index == 0x2000 ? target_form.surfaceInfo : index == 0x2002 ? target_form.depthInfo
                                                                                                 : value))
                return refuse("fixed_state", index);
        if (registers[0x2180] != corpus.program())
            return refuse("program_state", 0x2180);
        if (registers[0x2181] != corpus.context())
            return refuse("program_state", 0x2181);
        if (registers[0x2182] != corpus.interpolators())
            return refuse("program_state", 0x2182);
        if (admitted(kGfxAlphaCompositeBlendControls, registers[0x2201]))
            return refuse("blend_alpha_composite", 0x2201);
        if (!admitted(kGfxBlendControls, registers[0x2201]))
            return refuse("blend_control", 0x2201);
        if (!admitted(kGfxColorMasks, registers[0x2104]))
            return refuse("color_mask", 0x2104);
        if (!admitted(kGfxDepthControls, registers[0x2200]))
            return refuse("depth_control", 0x2200);
        if (!admitted(kGfxColorControls, registers[0x2202]))
            return refuse("color_control", 0x2202);
        if ((registers[0x2200] & 1U) && (registers[0x210D] & ~0xFFU) != kGfxStencilMasks)
            return refuse("stencil_mask", 0x210D);

        std::array<NativeDrawReplayTexture, 2>    textures;
        std::array<NativeDrawReplaySampler, 2>    samplers;
        std::vector<NativeGameplayTextureBinding> bindings;
        const auto                                bind = [&](std::uint32_t slot, const std::array<std::uint32_t, 6>& fetch, const GuestBytes& bytes, const GuestBytes& mips)
        {
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(effectiveState, 0x480 + (slot * 6 + i) * 4) == fetch[i], "gfx_texture_fetch_mismatch");
            if (!DecodeGfxTextureShared(fetch, bytes, mips, textures[slot], samplers[slot], error, cache))
                return false;
            bindings.push_back({ slot, &textures[slot], &samplers[slot] });
            for (std::size_t i = 0; i < fetch.size(); ++i)
                registers[0x4800 + slot * 6 + i] = fetch[i];
            return true;
        };
        if (form->textures > 0 && !bind(0, inputs.textureFetch, inputs.textureBytes, inputs.textureMipBytes))
            return false;
        if (form->textures > 1 && !bind(1, inputs.secondTextureFetch, inputs.secondTextureBytes, inputs.secondTextureMipBytes))
            return false;

        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> spans{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(corpus.effectiveCode()), ps = microcode(inputs.pixelCode);
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = spans;
        view.textureBindings = bindings;
        view.indexBytes      = inputs.indices;
        view.primitive       = a.primitive;
        view.indexCount      = a.indexCount;
        view.indexFormat     = 0;
        NativeGameplayDrawTarget target;
        if (&target_form == &kGfxPresentedForm)
        {
            target.fullViewportTarget = true;
            if (!DecodeNativeOverlayDisplayRectangle(registers, "gfx", target, error))
                return false;
        }
        else
        {
            target.width       = target_form.width;
            target.height      = target_form.height;
            target.sampleCount = 1;
            target.sampleMask  = 1;
            if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
                return false;
            const auto& v = target.viewport;
            if (registers[0x2081] || registers[0x2082] != target_form.scissor || v.x != 0 || v.y != 0 || v.width != float(target_form.viewportWidth) ||
                v.height != float(target_form.viewportHeight))
            {
                error = std::format("gfx_offscreen_viewport: scissor {:#x} {:#x} viewport {},{} {}x{}", registers[0x2081], registers[0x2082], v.x, v.y, v.width, v.height);
                return false;
            }
        }
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "gfx_viewport_shadow_scale_mismatch");
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, native, error))
        {
            error = "gfx_recipe_rejected: " + error;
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

NativeDrawFamily MakeGfxCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::shared_ptr<const GfxDrawCatalog> forms)
{
    const auto* manifest = pack ? pack->FindFamily("gfx") : nullptr;
    if (!manifest)
        throw std::invalid_argument("gfx_family_missing");
    if (!forms)
        forms = gfxFormCatalog();
    if (forms->entries.empty())
        throw std::invalid_argument("gfx_forms_empty");
    return MakeReaderDrawFamily<GfxDrawInputs>(
        [read, forms](const NativeDrawSubmission& submission, GfxDrawInputs& inputs, std::string& detail)
        {
            return ReadGfxDrawInputs(submission, read, *forms, inputs, detail, true);
        },
        [read, pack, forms, family = *manifest, cache = std::make_shared<LabelTextureCache>(LabelTextureCache::kUiEntries)](const GfxDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            detail.clear();
            const NativeCorpusIdentitySource identitySource = [&](CorpusVertexIdentity& identity, std::string& error)
            {
                return ReadDrawCorpusIdentity(read, inputs, identity, error);
            };
            NativeDrawReplayRecipe built;
            if (!BuildGfxCorpusDraw(inputs, identitySource, *pack, family, *forms, built, detail, cache.get()))
            {
                if (detail.empty())
                    detail = "gfx_recipe_rejected";
                return false;
            }
            draw = std::move(built);
            if (UiStateRederiveWanted()) [[unlikely]]
                offerGfxRederive(read, inputs, pack, forms, cache);
            return true;
        });
}

NativeDrawFamily MakeGfxDrawFamily(ReadMemory read, std::shared_ptr<const GfxDrawCatalog> catalog)
{
    return MakeReaderDrawFamily<GfxDrawInputs>([read = std::move(read), catalog](const NativeDrawSubmission& submission, GfxDrawInputs& inputs, std::string& detail)
                                               {
                                                   return ReadGfxDrawInputs(submission, read, *catalog, inputs, detail);
                                               },
                                               [catalog, cache = std::make_shared<LabelTextureCache>(LabelTextureCache::kUiEntries)](const GfxDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
                                               {
                                                   return BuildGfxDraw(inputs, *catalog, draw, detail, cache.get());
                                               });
}

NativeDrawFamilyRegistration GfxDrawFamily()
{
    return { "GFx", "gfx", "GFx shader catalog", [](const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 auto catalog = std::make_shared<GfxDrawCatalog>();
                 if (!LoadGfxDrawCatalog(source, *catalog, error))
                     return false;
                 summary = std::format("({} pairs)", catalog->entries.size());
                 family  = MakeGfxDrawFamily(std::move(read), std::move(catalog));
                 return true;
             },
             [](std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 const auto forms = gfxForms();
                 if (!CheckNativeCorpusFamily(*pack, "gfx", kGfxFamilyContract, forms, summary, error))
                     return false;
                 family = MakeGfxCorpusDrawFamily(std::move(read), std::move(pack));
                 return true;
             } };
}

} // namespace rerevved::gpu::guest_d3d
