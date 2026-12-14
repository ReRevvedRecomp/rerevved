#pragma once

#include "label_draw_adapter.h"
#include "movie_draw_inputs.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::array<std::uint32_t, 2> kMovieAttributeOffsets{ 0, 12 };

// Movie contract native_menu_draw.cpp:43 plus GFx state: screen-space, clipping
// off, no blend, full viewport.0x2200 stencil compare irrelevant when disabled;
// 0x2202 ALPHA_FUNC0..2 varies only with enable bit 3 clear(boot 7, start 4).
inline constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 30> kMovieFixedState{ {
    { 0x2000, 0x0A010280 },
    { 0x2001, 0 },
    { 0x2002, 0x530 },
    { 0x200E, 0 },
    { 0x200F, 0x20002000 },
    { 0x2080, 0 },
    { 0x2081, 0 },
    { 0x2082, 0x02D00500 },
    { 0x2100, 0xFFFFFF },
    { 0x2101, 0 },
    { 0x2102, 0 },
    { 0x2104, 15 },
    { 0x210F, 0x44200000 },
    { 0x2110, 0x44200000 },
    { 0x2111, 0xC3B40000 },
    { 0x2112, 0x43B40000 },
    { 0x2113, 0x3F800000 },
    { 0x2114, 0 },
    { 0x2180, 0x10010101 },
    { 0x2181, 4 },
    { 0x2182, 0x10001 },
    { 0x2201, 0x00010001 },
    { 0x2202, 0x87000007 },
    { 0x2204, 0x90000 },
    { 0x2205, 0x18000 },
    { 0x2206, 0x400 },
    { 0x2208, 4 },
    { 0x2302, 4 },
    { 0x2307, 0xFF000 },
    { 0x2308, 0xFF100 },
} };

struct MovieTextureCache
{
    std::array<LabelTextureCache, 3> planes;
};

struct MovieDrawRecipe
{
    NativeDrawReplayRecipe                 native;
    std::vector<std::uint8_t>              patchedVertexCode, effectiveState;
    std::array<NativeDrawReplayTexture, 3> textures;
    std::array<NativeDrawReplaySampler, 3> samplers;
};

bool LoadMovieDrawShader(const std::filesystem::path& directory, NativeGameplayShaderInterface& shader, std::string& error);
bool DecodeMovieSampler(const std::array<std::uint32_t, 6>& fetch, NativeDrawReplaySampler& sampler, std::string& error);
bool BuildMovieDrawRecipe(const MovieDrawInputs& inputs, const NativeGameplayShaderInterface& shader, MovieDrawRecipe& recipe, std::string& error, MovieTextureCache* cache = nullptr);
bool BuildMovieDraw(const MovieDrawInputs& inputs, const NativeGameplayShaderInterface& shader, NativeDrawReplayRecipe& draw, std::string& detail, MovieTextureCache* cache = nullptr);

inline constexpr std::string_view kMovieFamilyContract = "movie.corpus.v1";

// The movie catalog draw with its VS and PS resolved by MakeNativeCorpusDraw: the layout is the quad's
// (position float3, UV float2, stride 20) and the VS wrapper is the screen-space one the live clipping
// selects. The pixel stage must export RT0. `identitySource` reads the VS after the fold and fetch patch.
bool BuildMovieCorpusDraw(const MovieDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& error, MovieTextureCache& cache);

// Admission of the movie family for the movie PS `pixelDigest`: the form (2D textures 0..2, two
// fetches), an RT0 export and a screen-space VS variant for each matching pair.
bool AdmitMovieCorpusFamily(const NativeCorpusPack& pack, std::string_view pixelDigest, std::string& summary, std::string& error);

// Served from a corpus pack that holds a "movie" family manifest stating kMovieFamilyContract.
NativeDrawFamily MakeMovieCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest = kMoviePixelWordDigest);

NativeDrawFamily             MakeMovieDrawFamily(ReadMemory read, NativeDrawFamilyShader shader);
NativeDrawFamilyRegistration MovieDrawFamily();

} // namespace rerevved::gpu::guest_d3d
