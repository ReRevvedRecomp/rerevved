#pragma once

#include "native_draw_dispatch.h"
#include "shader_resource_literals.h"
#include "solid_draw_adapter.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// The intro movie quad: DrawPrimitiveUP 0x826A3000 from 0x82E39878; its nested NonindexedSink call is
// folded into this root submission.
inline constexpr std::uint32_t kMovieDrawCaller = 0x82E3987C;
inline constexpr std::uint32_t kMovieStride     = 20;
inline constexpr std::uint32_t kMoviePrimitive  = 6; // triangle strip
inline constexpr std::uint32_t kMovieVertices   = 4;

// Translator identity of the movie pair. The word digests serialize numeric
// microcode words in little endian; the vertex digest is of the words after
// the guest's linkage and fetch patch.
inline constexpr std::uint64_t    kMovieVertexShaderHash = 0xC33871A8CFA8967AULL;
inline constexpr std::uint64_t    kMoviePixelShaderHash  = 0xA8D1E41B3FBB2D15ULL;
inline constexpr std::string_view kMovieVertexWordDigest = "e610becd7e1f7e103fb68e444ac8ddee22b14278b13ea214808182bd3c3b110c";
inline constexpr std::string_view kMoviePixelWordDigest  = "5e1c86b144a49960dba3d0cd0f86727bd268859df562dc64bb28188eca99dcce";

inline constexpr std::array<std::uint32_t, 3> kMovieFetchShadows{ 0x480, 0x498, 0x4B0 };

inline constexpr std::uint16_t kMovieLiteralFirst = 508;
inline constexpr std::uint16_t kMovieLiteralCount = 16;

struct MoviePlane
{
    std::array<std::uint32_t, 6> fetch{};
    std::uint32_t                address = 0;
    GuestBytes                   bytes;
};

struct MovieDrawInputs : SolidDrawInputs
{
    bool                                                 movieCandidate = false;
    std::array<MoviePlane, 3>                            planes;
    std::vector<ShaderLiteralRange>                      literalRanges;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> literals; // registers 0x47F0..0x47FF
};

std::string MovieMicrocodeWordDigest(std::span<const std::uint8_t> bytes);
bool        IsMoviePixelShader(std::span<const std::uint8_t> pixelCode);

// `pixelDigest` selects the recognized movie PS and defaults to kMoviePixelWordDigest. With `corpusInterface`
// it also reads, in the same pass as the code, the VS literal table, the pixel interface words and the linkage
// lists of an unlinked draw, and refuses a short pixel metadata read.
bool ReadMovieDrawInputs(const NativeDrawSubmission& submission, const ReadMemory& read, MovieDrawInputs& inputs, std::string& error, std::string_view pixelDigest = kMoviePixelWordDigest, bool corpusInterface = false);

} // namespace rerevved::gpu::guest_d3d
