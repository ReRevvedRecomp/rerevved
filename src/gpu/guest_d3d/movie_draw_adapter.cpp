#include "movie_draw_adapter.h"

#include "gfx_draw_adapter.h"
#include "gpu/d3d12/native_texture_upload.h"

#include <algorithm>
#include <bit>
#include <format>
#include <memory>
#include <stdexcept>

namespace rerevved::gpu::guest_d3d
{
namespace
{

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("movie_adapter_input_extent");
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
    require(raw <= UINT32_MAX, "movie_vertex_address_overflow");
    return (raw & 0x1FFFFFFFULL) + (((raw >> 20) + 512) & 0x1000);
}

std::vector<std::uint32_t> microcode(std::span<const std::uint8_t> bytes)
{
    require(!bytes.empty() && bytes.size() % 4 == 0, "movie_microcode_extent");
    std::vector<std::uint32_t> words;
    for (std::size_t i = 0; i < bytes.size(); i += 4)
        words.push_back(word(bytes, i));
    return words;
}

bool isMovieEntry(const NativeGameplayShaderInterface& entry)
{
    return entry.vertexShaderHash == kMovieVertexShaderHash && entry.pixelShaderHash == kMoviePixelShaderHash;
}

const std::vector<std::uint32_t> kMovieSlots{ 0, 1, 2 };

} // namespace

bool LoadMovieDrawShader(const std::filesystem::path& directory, NativeGameplayShaderInterface& shader, std::string& error)
{
    shader = {};
    error.clear();
    try
    {
        std::vector<NativeGameplayShaderInterface> catalog;
        if (!LoadNativeGameplayShaders(directory, catalog, error))
            return false;
        require(std::ranges::count_if(catalog, isMovieEntry) == 1, "movie_catalog_entry");
        shader = *std::ranges::find_if(catalog, isMovieEntry);
        require(shader.vertexGuestWordDigest == kMovieVertexWordDigest && shader.pixelGuestWordDigest == kMoviePixelWordDigest,
                "movie_catalog_word_digest");
        require(shader.textureFetchSlots == kMovieSlots &&
                    shader.textureDimensions == std::vector<NativeDrawReplayTextureDimension>(3, NativeDrawReplayTextureDimension::Texture2D) &&
                    !shader.alphaTestEnabled && shader.screenSpacePosition &&
                    shader.shaderProgram == 0x10010101 && shader.shaderContext == 4 && shader.shaderInterpolators == 0x10001 &&
                    shader.vertexAttributes.size() == kMovieAttributeOffsets.size(),
                "movie_catalog_interface");
        constexpr std::array<std::uint32_t, 2> formats{ 57, 37 };
        for (std::size_t i = 0; i < formats.size(); ++i)
        {
            const auto& attribute = shader.vertexAttributes[i];
            require(attribute.fetchConstant == 95 && attribute.strideBytes == kMovieStride &&
                        attribute.offsetBytes == std::int32_t(kMovieAttributeOffsets[i]) && attribute.format == formats[i] &&
                        !attribute.normalized && attribute.isSigned,
                    "movie_catalog_layout");
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        shader = {};
        error  = exception.what();
        return false;
    }
}

bool DecodeMovieSampler(const std::array<std::uint32_t, 6>& fetch, NativeDrawReplaySampler& sampler, std::string& error)
{
    // The GFx exactness rules apply unchanged: with one level and equal
    // filters, a LOD bias or gradient adjust cannot change the result.
    if (DecodeGfxSampler(fetch, sampler, error))
        return true;
    if (error.starts_with("gfx_"))
        error = "movie_" + error.substr(4);
    return false;
}

bool BuildMovieDrawRecipe(const MovieDrawInputs& inputs, const NativeGameplayShaderInterface& shader, MovieDrawRecipe& recipe, std::string& error, MovieTextureCache* cache)
{
    recipe = {};
    error.clear();
    if (!IsMoviePixelShader(inputs.pixelCode))
        return false;
    try
    {
        require(inputs.inputsComplete, "movie_inputs_incomplete");
        const auto& a = inputs.arguments;
        require(a.caller == kMovieDrawCaller && a.primitive == kMoviePrimitive && a.stride == kMovieStride && a.vertexCount == kMovieVertices &&
                    !a.minimumVertex && !a.indexCount && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(kMovieVertices) * kMovieStride,
                "movie_unsupported_nonindexed_up_tuple");
        // Guest clipping is off (0x2204 = 0x90000) but the host pipeline clips
        // depth, so only the captured Z of +0.0 is known to rasterize the same.
        for (std::uint32_t i = 0; i < kMovieVertices; ++i)
            require(word(inputs.vertices, i * kMovieStride + 8) == 0, "movie_vertex_depth");
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "movie_conditional_or_recorded_shader");
        require(word(inputs.vertexMetadata, 28) == 2 && inputs.declaration.size() == 24, "movie_fetch_count");
        bool literalShape = inputs.literalRanges.size() == 1 && inputs.literalRanges[0].firstFloat4 == kMovieLiteralFirst &&
                            inputs.literalRanges[0].dwordCount == kMovieLiteralCount && inputs.literals.size() == kMovieLiteralCount &&
                            inputs.vertexLiterals.empty() && inputs.pixelLiterals.empty();
        for (std::size_t i = 0; literalShape && i < inputs.literals.size(); ++i)
            literalShape = inputs.literals[i].first == 0x47F0 + i;
        require(literalShape, "movie_literal_shape");
        require(shader.textureFetchSlots == kMovieSlots && shader.screenSpacePosition, "movie_shader_interface");

        recipe.patchedVertexCode = inputs.vertexCode;
        if (!FoldSolidShaderMetadata(inputs, recipe.patchedVertexCode, recipe.effectiveState, error))
            return false;
        SolidDrawInputs linked = inputs;
        linked.vertexCode      = recipe.patchedVertexCode;
        if (!PatchVertexFetch(linked, kMovieAttributeOffsets, recipe.patchedVertexCode, error))
            return false;
        require(MovieMicrocodeWordDigest(recipe.patchedVertexCode) == kMovieVertexWordDigest, "movie_patched_vs_identity");

        auto registers = GuestDrawRegisters(recipe.effectiveState);
        for (const auto [index, value] : kMovieFixedState)
            if (index == 0x2202 ? ((registers[index] ^ value) & ~7U) != 0 : registers[index] != value)
            {
                error = std::format("movie_state {:#x}: {:#x}", index, registers[index]);
                return false;
            }
        if (registers[0x2200] != 0x24F00770 && registers[0x2200] != 0x24F00270)
        {
            error = std::format("movie_state {:#x}: {:#x}", 0x2200, registers[0x2200]);
            return false;
        }
        for (const auto [index, value] : inputs.literals)
            registers[index] = value;

        for (std::size_t slot = 0; slot < inputs.planes.size(); ++slot)
        {
            const auto& plane = inputs.planes[slot];
            for (std::size_t i = 0; i < plane.fetch.size(); ++i)
                require(word(inputs.state, kMovieFetchShadows[slot] + i * 4) == plane.fetch[i], "movie_texture_fetch_mismatch");
            if (!DecodeMovieSampler(plane.fetch, recipe.samplers[slot], error))
                return false;
            auto&       texture = recipe.textures[slot];
            std::string textureError;
            if (!(cache ? cache->planes[slot].Decode(plane.fetch, plane.bytes, texture, textureError)
                        : DecodeNativeTextureVersioned(plane.fetch, plane.bytes, {}, texture, textureError)))
            {
                error = "movie_texture_decode: " + textureError;
                return false;
            }
            require(texture.format == NativeDrawReplayTextureFormat::R8 && texture.mipLevels == 1 && texture.width == (slot ? 640U : 1280U) &&
                        texture.height == (slot ? 360U : 720U) && texture.swizzle == std::array<std::uint8_t, 4>{ 4, 4, 4, 0 },
                    "movie_texture_form");
        }

        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(recipe.patchedVertexCode), ps = microcode(inputs.pixelCode);
        const std::array<NativeGameplayTextureBinding, 3>  bindings{ {
            { 0, &recipe.textures[0], &recipe.samplers[0] },
            { 1, &recipe.textures[1], &recipe.samplers[1] },
            { 2, &recipe.textures[2], &recipe.samplers[2] },
        } };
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
        target.fullViewportTarget = true;
        target.width              = 1280;
        target.height             = 720;
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(recipe.effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "movie_viewport_shadow_scale_mismatch");
        if (!BuildNativeGameplayDrawRecipe(view, shader, target, recipe.native, error))
        {
            error = "movie_recipe_rejected: " + error;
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

bool BuildMovieDraw(const MovieDrawInputs& inputs, const NativeGameplayShaderInterface& shader, NativeDrawReplayRecipe& draw, std::string& detail, MovieTextureCache* cache)
{
    detail.clear();
    if (!inputs.movieCandidate)
        return false;
    MovieDrawRecipe recipe;
    if (!BuildMovieDrawRecipe(inputs, shader, recipe, detail, cache))
    {
        if (detail.empty())
            detail = "movie_recipe_rejected";
        return false;
    }
    draw = std::move(recipe.native);
    return true;
}

NativeDrawFamily MakeMovieDrawFamily(ReadMemory read, NativeDrawFamilyShader shader)
{
    return MakeReaderDrawFamily<MovieDrawInputs>([read = std::move(read)](const NativeDrawSubmission& submission, MovieDrawInputs& inputs, std::string& detail)
                                                 {
                                                     return ReadMovieDrawInputs(submission, read, inputs, detail);
                                                 },
                                                 [shader = std::move(shader), cache = std::make_shared<MovieTextureCache>()](const MovieDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
                                                 {
                                                     return BuildMovieDraw(inputs, *shader, draw, detail, cache.get());
                                                 });
}

namespace
{

// The quad's layout, as the catalog pins it: position k_32_32_32_FLOAT at 0 and
// UV k_32_32_FLOAT at 12 of fetch 95, signed, not normalized.
constexpr std::array<NativeGameplayVertexAttribute, 2> kMovieAttributes{ { { 95, kMovieStride, 0, 57, true, false }, { 95, kMovieStride, 12, 37, true, false } } };

} // namespace

bool AdmitMovieCorpusFamily(const NativeCorpusPack& pack, std::string_view pixelDigest, std::string& summary, std::string& error)
{
    const std::array<NativeCorpusForm, 1> forms{ { { pixelDigest, 3, 2 } } };
    if (!CheckNativeCorpusFamily(pack, "movie", kMovieFamilyContract, forms, summary, error))
        return false;
    const auto& family = *pack.FindFamily("movie");
    const auto* pixel  = pack.FindPixelStage(pixelDigest, nullptr);
    // The movie VS maps pixels to NDC itself: the live clipping state selects its screen-space wrapper.
    for (const auto& pair : family.pairs)
        if (pair.pixel == pixel->id)
        {
            const auto gap = NativeCorpusPairVariantGap(*pack.FindStage(pair.vertex), *pixel, true);
            if (!gap.empty())
            {
                error = (gap == "vertex_variant" ? "movie_family_screen_space: " : "movie_family_texture_binding: ") + pair.vertex;
                return false;
            }
        }
    return true;
}

bool BuildMovieCorpusDraw(const MovieDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& error, MovieTextureCache& cache)
{
    error.clear();
    if (!inputs.movieCandidate)
        return false;
    try
    {
        require(inputs.inputsComplete, "movie_inputs_incomplete");
        const auto& a = inputs.arguments;
        require(a.caller == kMovieDrawCaller && a.primitive == kMoviePrimitive && a.stride == kMovieStride && a.vertexCount == kMovieVertices &&
                    !a.minimumVertex && !a.indexCount && !(a.vertices & 3U) &&
                    inputs.vertices.size() == std::uint64_t(kMovieVertices) * kMovieStride,
                "movie_unsupported_nonindexed_up_tuple");
        for (std::uint32_t i = 0; i < kMovieVertices; ++i)
            require(word(inputs.vertices, i * kMovieStride + 8) == 0, "movie_vertex_depth");
        require(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40),
                "movie_conditional_or_recorded_shader");
        require(word(inputs.vertexMetadata, 28) == 2 && inputs.declaration.size() == 24, "movie_fetch_count");
        bool literalShape = inputs.literalRanges.size() == 1 && inputs.literalRanges[0].firstFloat4 == kMovieLiteralFirst &&
                            inputs.literalRanges[0].dwordCount == kMovieLiteralCount && inputs.literals.size() == kMovieLiteralCount &&
                            inputs.pixelLiterals.empty();
        for (std::size_t i = 0; literalShape && i < inputs.literals.size(); ++i)
            literalShape = inputs.literals[i].first == 0x47F0 + i;
        require(literalShape, "movie_literal_shape");

        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, error))
            return false;
        // The catalog's own patch, so the input extent and the exact offsets are refused in its order.
        std::vector<std::uint8_t> patched;
        if (!PatchVertexFetch(inputs, folded, kMovieAttributeOffsets, patched, error))
            return false;

        // Read only now, so an earlier refusal keeps the catalog order.
        CorpusVertexIdentity identity;
        if (!identitySource(identity, error))
            return false;
        if (!CorpusIdentityMatchesInputs(inputs, identity))
        {
            error = "movie_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, error))
            return false;
        const auto* vertex = corpus.vertex();
        const auto* pixel  = corpus.pixel();
        if (!vertex || !pixel || !NativeCorpusPairListed(family, *vertex, *pixel))
        {
            error = "movie_corpus_pair_unlisted";
            return false;
        }
        // A declaration format the pinned layout lacks patches other words: the catalog names the patched VS.
        require(NativeCorpusAttributesEqual(corpus.attributes(), kMovieAttributes), "movie_patched_vs_identity");
        require(NativeCorpusExportsBoundTargets(*pixel, 1), "movie_color_targets");

        auto registers = GuestDrawRegisters(effectiveState);
        for (const auto [index, value] : kMovieFixedState)
            if (index == 0x2202 ? ((registers[index] ^ value) & ~7U) != 0 : registers[index] != value)
            {
                error = std::format("movie_state {:#x}: {:#x}", index, registers[index]);
                return false;
            }
        if (registers[0x2200] != 0x24F00770 && registers[0x2200] != 0x24F00270)
        {
            error = std::format("movie_state {:#x}: {:#x}", 0x2200, registers[0x2200]);
            return false;
        }
        if (!OverlayShaderLiterals(registers, {}, inputs.literals, error))
            return false;

        std::array<NativeDrawReplayTexture, 3> textures;
        std::array<NativeDrawReplaySampler, 3> samplers;
        for (std::size_t slot = 0; slot < inputs.planes.size(); ++slot)
        {
            const auto& plane = inputs.planes[slot];
            for (std::size_t i = 0; i < plane.fetch.size(); ++i)
                require(word(inputs.state, kMovieFetchShadows[slot] + i * 4) == plane.fetch[i], "movie_texture_fetch_mismatch");
            if (!DecodeMovieSampler(plane.fetch, samplers[slot], error))
                return false;
            auto&       texture = textures[slot];
            std::string textureError;
            if (!cache.planes[slot].Decode(plane.fetch, plane.bytes, texture, textureError))
            {
                error = "movie_texture_decode: " + textureError;
                return false;
            }
            require(texture.format == NativeDrawReplayTextureFormat::R8 && texture.mipLevels == 1 && texture.width == (slot ? 640U : 1280U) &&
                        texture.height == (slot ? 360U : 720U) && texture.swizzle == std::array<std::uint8_t, 4>{ 4, 4, 4, 0 },
                    "movie_texture_form");
            for (std::size_t i = 0; i < plane.fetch.size(); ++i)
                registers[0x4800 + 6 * slot + i] = plane.fetch[i];
        }

        // The fetch descriptor describes the CPU source span, not the ring copy.
        const auto base   = static_cast<std::uint32_t>(physical(a.vertices));
        registers[0x48BE] = base | 3U;
        registers[0x48BF] = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        const auto                                         vs = microcode(corpus.effectiveCode()), ps = microcode(inputs.pixelCode);
        const std::array<NativeGameplayTextureBinding, 3>  bindings{ {
            { 0, &textures[0], &samplers[0] },
            { 1, &textures[1], &samplers[1] },
            { 2, &textures[2], &samplers[2] },
        } };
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
        target.fullViewportTarget = true;
        target.width              = 1280;
        target.height             = 720;
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "movie_viewport_shadow_scale_mismatch");
        NativeDrawReplayRecipe built;
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, built, error))
        {
            error = "movie_recipe_rejected: " + error;
            return false;
        }
        draw = std::move(built);
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

NativeDrawFamily MakeMovieCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest)
{
    const auto* manifest = pack ? pack->FindFamily("movie") : nullptr;
    if (!manifest)
        throw std::invalid_argument("movie_family_missing");
    return MakeReaderDrawFamily<MovieDrawInputs>(
        [read, pixelDigest = std::string(pixelDigest)](const NativeDrawSubmission& submission, MovieDrawInputs& inputs, std::string& detail)
        {
            return ReadMovieDrawInputs(submission, read, inputs, detail, pixelDigest, true);
        },
        [read, pack, family = *manifest, cache = std::make_shared<MovieTextureCache>()](const MovieDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            detail.clear();
            if (!inputs.movieCandidate)
                return false;
            // Through this draw's own object pair, so the live binding cannot answer for another draw's stage.
            const NativeCorpusIdentitySource identitySource = [&](CorpusVertexIdentity& identity, std::string& error)
            {
                return ReadDrawCorpusIdentity(read, inputs, identity, error);
            };
            if (!BuildMovieCorpusDraw(inputs, identitySource, *pack, family, draw, detail, *cache))
            {
                if (detail.empty())
                    detail = "movie_recipe_rejected";
                return false;
            }
            return true;
        });
}

NativeDrawFamilyRegistration MovieDrawFamily()
{
    return { "intro movie", "movie", "movie shader catalog", AdmitShaderDrawFamily<LoadMovieDrawShader, MakeMovieDrawFamily>, [](std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 if (!AdmitMovieCorpusFamily(*pack, kMoviePixelWordDigest, summary, error))
                     return false;
                 family = MakeMovieCorpusDrawFamily(std::move(read), std::move(pack));
                 return true;
             } };
}

} // namespace rerevved::gpu::guest_d3d
