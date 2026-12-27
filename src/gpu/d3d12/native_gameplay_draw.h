#pragma once

#include "native_draw_replay.h"
#include "native_gameplay_preparation.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::gpu
{

struct NativeGameplayVertexFetchSpan
{
    std::uint32_t                 fetchConstant = 0;
    std::uint32_t                 guestBase     = 0;
    std::span<const std::uint8_t> bytes;
};

struct NativeGameplayVertexAttribute
{
    std::uint32_t fetchConstant = 0;
    std::uint32_t strideBytes   = 0;
    std::int32_t  offsetBytes   = 0;
    std::uint32_t format        = 0;
    bool          isSigned      = false;
    bool          normalized    = false;
};

struct NativeGameplayTextureBinding
{
    std::uint32_t                  guestTextureSlot = 0;
    const NativeDrawReplayTexture* texture          = nullptr;
    const NativeDrawReplaySampler* sampler          = nullptr;
};

struct NativeGameplayShaderInterface
{
    std::uint64_t vertexShaderHash = 0;
    std::uint64_t pixelShaderHash  = 0;

    std::vector<std::uint8_t> vertexShaderDxil;
    std::vector<std::uint8_t> pixelShaderDxil;
    std::string               vertexGuestWordDigest;
    std::string               pixelGuestWordDigest;
    std::string               vertexDxilDigest;
    std::string               pixelDxilDigest;
    std::vector<std::uint8_t> vertexShaderSpirv;
    std::vector<std::uint8_t> pixelShaderSpirv;
    std::string               vertexSpirvDigest;
    std::string               pixelSpirvDigest;

    std::vector<NativeGameplayVertexAttribute>    vertexAttributes;
    std::vector<std::uint32_t>                    textureFetchSlots;
    std::vector<NativeDrawReplayTextureDimension> textureDimensions;

    // The translator must specialize alpha testing and depth export from this
    // explicit state. A false value is meaningful and rejects an enabled guest
    // alpha test rather than silently dropping it.
    bool          alphaTestEnabled         = false;
    std::uint32_t alphaTestCompare         = 0;
    bool          rasterizedDepth          = false;
    bool          independentSamplers      = false;
    bool          generatedPixelParameters = false;
    // The translated VS maps pretransformed pixel positions to NDC itself.
    // Admits only guest clipping off with the viewport transform disabled
    // (PA_CL_CLIP_CNTL 0x90000, PA_CL_VTE_CNTL 0x400), and requires that state.
    bool screenSpacePosition = false;
    // The translated VS writes SV_ClipDistance0 = dot(guest position, plane)
    // from shared constant c29. Admits and requires PA_CL_CLIP_CNTL 0x80001.
    bool userClipPlane = false;

    // Render-target specialization inputs from RB_COLOR_INFO and
    // RB_SURFACE_INFO. Legacy catalog entries use format 0, bias 0, and the
    // native four-sample coverage mask 0x9.
    std::uint32_t colorTargetFormat = 0;
    std::int32_t  colorExpBias      = 0;
    std::uint32_t sampleCount       = 4;
    std::uint32_t sampleMask        = 9;
    // Render targets the pixel shader writes and RB_COLOR1_INFO's format for
    // a second one. The draw conversion itself binds RT0 only.
    std::uint32_t colorTargetCount = 1;
    std::uint32_t color1Format     = 0;

    std::uint32_t shaderProgram       = 0;
    std::uint32_t shaderContext       = 0;
    std::uint32_t shaderInterpolators = 0;

    bool depthOnly = false;
};

inline constexpr std::uint32_t kNativeCorpusControlAbi = 1;

// SharedConstants (cbuffer b2, space4) of a corpus pair: the c0..c56 registers
// of control ABI 1, whatever the stage's own constants use.
inline constexpr std::size_t kNativeCorpusSharedConstantBytes = 912;
inline constexpr std::size_t kNativeCorpusPixelControlOffset  = 496;
inline constexpr std::size_t kNativeCorpusOutputControlOffset = 512;
inline constexpr std::size_t kNativeCorpusFetchControlOffset  = 528;
inline constexpr std::size_t kNativeCorpusExportControlOffset = 784;
inline constexpr std::size_t kNativeCorpusMaxFetchSites       = 16;
inline constexpr std::size_t kNativeCorpusMaxExportSites      = 32;

struct NativeCorpusTexture
{
    std::uint32_t                    slot                                         = 0;
    NativeDrawReplayTextureDimension dimension                                    = NativeDrawReplayTextureDimension::Texture2D;
    bool                             operator==(const NativeCorpusTexture&) const = default;
};

// One slot of a pair's descriptor table: the rank of the slot among the sorted
// union of both stages' slots names its texture and sampler descriptor.
struct NativeCorpusTextureBinding
{
    std::uint32_t                    slot                                                = 0;
    std::uint32_t                    descriptorIndex                                     = 0;
    NativeDrawReplayTextureDimension dimension                                           = NativeDrawReplayTextureDimension::Texture2D;
    bool                             operator==(const NativeCorpusTextureBinding&) const = default;
};

struct NativeCorpusFetchSite
{
    std::uint32_t slot                = 0;
    std::uint32_t destinationRegister = 0;
    bool          miniFetch           = false;
    bool          predicated          = false;
    bool          predicateCondition  = false;
};

struct NativeCorpusExportSite
{
    std::uint32_t slot                = 0;
    std::uint32_t originalDestination = 0;
};

struct NativeCorpusRequirements
{
    bool                             usesLoops = false;
    std::vector<NativeCorpusTexture> textures;
    // Slots sampled as 3D textures, which the replay has no descriptor for: the
    // stage stays in the pack and a draw that uses it refuses.
    std::vector<std::uint32_t>          volumeTextureSlots;
    std::vector<std::uint32_t>          zeroDescriptorBiasSlots;
    std::optional<std::uint32_t>        effectivePsC0xBits;
    std::vector<std::uint32_t>          inputs;
    std::vector<std::uint32_t>          colorTargets;
    bool                                depthExport         = false;
    bool                                alphaTestApplicable = false;
    std::vector<std::uint32_t>          supportedAlphaFunctions;
    bool                                vertexTextureFetch = false;
    std::vector<NativeCorpusFetchSite>  fetchSites;
    std::vector<std::uint32_t>          fetchDestinationRegisters;
    std::vector<NativeCorpusExportSite> exportSites;
};

struct NativeCorpusVariant
{
    std::vector<std::uint32_t>                       centroidInputs;
    bool                                             screenSpacePosition = false;
    bool                                             userClipPlane       = false;
    std::vector<NativeCorpusTextureBinding>          textureBindings;
    std::shared_ptr<const std::vector<std::uint8_t>> dxil;
    std::shared_ptr<const std::vector<std::uint8_t>> spirv;
    std::string                                      dxilDigest;
    std::string                                      spirvDigest;
};

inline constexpr std::size_t kNativeCorpusNoPrepared = static_cast<std::size_t>(-1);

struct NativeCorpusStage
{
    std::string                      id;
    bool                             pixel = false;
    std::string                      wordDigest;
    std::string                      containerDigest;
    std::string                      translationDigest;
    NativeCorpusRequirements         requirements;
    std::vector<NativeCorpusVariant> variants;
    std::size_t                      preparedIndex = kNativeCorpusNoPrepared;
};

// Whether the pixel stage exports each of color targets 0..bound-1. Exports
// past the bound are allowed; a bound target the stage never writes is not.
inline bool NativeCorpusExportsBoundTargets(const NativeCorpusStage& pixel, std::uint32_t bound)
{
    const auto& exported = pixel.requirements.colorTargets;
    for (std::uint32_t index = 0; index < bound; ++index)
        if (std::ranges::find(exported, index) == exported.end())
            return false;
    return bound != 0;
}

// The guest's fetch controls of one executed vertex fetch of the effective
// code, as the resolver reports them (guest_d3d::NativeVertexFetchControl):
// the swizzle components are 0..3 for x..w, 4 zero, 5 one and 7 keep.
struct NativeCorpusFetchControl
{
    std::uint32_t               slot                = 0;
    std::uint32_t               destinationRegister = 0;
    std::uint32_t               attribute           = 0;
    std::array<std::uint8_t, 4> swizzle{};
    bool                        predicated         = false;
    bool                        predicateCondition = false;
    bool                        mini               = false;
};

// What a corpus draw adds to a NativeGameplayDrawView, made only by guest_d3d::MakeNativeCorpusDraw (native_draw_families.h)
// from a loaded pack and the draw's patch inputs. `view.vertexMicrocode` must hold the effective words, `view.pixelMicrocode`
// the live pixel words and `view.registers` the effective constants with the guest-ordered literal overlay applied.
class NativeCorpusDraw
{
public:
    const NativeCorpusStage* vertex() const noexcept
    {
        return vertex_;
    }

    const NativeCorpusStage* pixel() const noexcept
    {
        return pixel_;
    }

    const std::string& effectiveDigest() const noexcept
    {
        return effectiveDigest_;
    }

    std::span<const std::uint8_t> effectiveCode() const noexcept
    {
        return effectiveCode_;
    }

    std::span<const NativeCorpusFetchControl> fetches() const noexcept
    {
        return fetches_;
    }

    std::span<const NativeGameplayVertexAttribute> attributes() const noexcept
    {
        return attributes_;
    }

    // SQ_PROGRAM_CNTL, SQ_CONTEXT_MISC and SQ_INTERPOLATOR_CNTL as the stages'
    // metadata fold to (0x2180..0x2182); the live registers must equal them.
    std::uint32_t program() const noexcept
    {
        return program_;
    }

    std::uint32_t context() const noexcept
    {
        return context_;
    }

    std::uint32_t interpolators() const noexcept
    {
        return interpolators_;
    }

private:
    friend struct NativeCorpusDrawFactory;

    const NativeCorpusStage*                   vertex_ = nullptr;
    const NativeCorpusStage*                   pixel_  = nullptr;
    std::string                                effectiveDigest_;
    std::vector<std::uint8_t>                  effectiveCode_;
    std::vector<NativeCorpusFetchControl>      fetches_;
    std::vector<NativeGameplayVertexAttribute> attributes_;
    std::uint32_t                              program_ = 0, context_ = 0, interpolators_ = 0;
};

struct NativeCorpusSelection
{
    const NativeCorpusVariant*              vertexVariant = nullptr;
    const NativeCorpusVariant*              pixelVariant  = nullptr;
    std::vector<NativeCorpusTextureBinding> textures;
    std::vector<std::uint32_t>              centroidInputs;
    bool                                    screenSpacePosition = false;
    bool                                    userClipPlane       = false;
    bool                                    alphaTestEnabled    = false;
    std::uint32_t                           alphaFunction       = 0;
    // 0 none, else the interpolator register that receives the pixel address
    // and face sign, plus one.
    std::uint32_t generatedPixelParameter = 0;
    float         colorOutputScale        = 1.0F;
};

std::uint64_t NativeCorpusStageHash(const NativeCorpusStage& stage) noexcept;

struct NativeGameplayDecodedGeometry
{
    std::shared_ptr<const NativeDrawReplayIndices>   indices;
    std::shared_ptr<const std::vector<std::uint8_t>> vertices;
};

struct NativeGameplayDrawView
{
    std::span<const std::uint32_t> registers;
    std::span<const std::uint32_t> vertexMicrocode;
    std::span<const std::uint32_t> pixelMicrocode;

    std::span<const NativeGameplayVertexFetchSpan> vertexFetches;
    std::span<const std::uint8_t>                  indexBytes;
    std::span<const NativeGameplayTextureBinding>  textureBindings;

    std::uint32_t primitive   = 0; // Xenos triangle list (4) or strip (6).
    std::uint32_t indexCount  = 0;
    std::uint32_t indexFormat = 0; // Xenos 16-bit index format.
    std::uint32_t indexEndian = 1; // Xenos big-endian index stream.
    bool          indexed     = true;
    // The caller's earlier decode of these exact geometry inputs, which the
    // build takes instead of decoding; every other check still runs.
    const NativeGameplayDecodedGeometry* decodedGeometry = nullptr;
};

class NativeGameplayShaderValidationCache
{
public:
    enum class Hit
    {
        Bytes,
        Digests,
    };

    NativeGameplayShaderValidationCache() noexcept = default;

    explicit NativeGameplayShaderValidationCache(Hit hit) noexcept
    : hit_(hit)
    {
    }

    bool Validate(const NativeGameplayDrawView&        view,
                  const NativeGameplayShaderInterface& shader,
                  std::string&                         error);

    const std::shared_ptr<const std::vector<std::uint8_t>>& VertexBytecode() const noexcept
    {
        return vertexShaderDxil_;
    }

    const std::shared_ptr<const std::vector<std::uint8_t>>& PixelBytecode() const noexcept
    {
        return pixelShaderDxil_;
    }

    const std::shared_ptr<const NativeDrawReplayShaderVersion>& Version() const noexcept
    {
        return version_;
    }

    std::size_t ManagedBytes() const noexcept;

private:
    std::vector<std::uint32_t>                           vertexMicrocode_, pixelMicrocode_;
    std::shared_ptr<const std::vector<std::uint8_t>>     vertexShaderDxil_, pixelShaderDxil_;
    std::shared_ptr<const NativeDrawReplayShaderVersion> version_;
    std::string                                          vertexGuestWordDigest_, pixelGuestWordDigest_;
    std::string                                          vertexDxilDigest_, pixelDxilDigest_;
    Hit                                                  hit_ = Hit::Bytes;
};

struct NativeGameplayDrawTarget
{
    std::uint32_t                width       = 640;
    std::uint32_t                height      = 720;
    std::uint32_t                sampleCount = 4;
    std::uint32_t                sampleMask  = 9;
    NativeDrawReplayTargetFormat format      = NativeDrawReplayTargetFormat::Rgba8;
    NativeDrawReplayViewport     viewport    = { 0, 0, 1280, 720, 0, 1 };
    NativeDrawReplayScissor      scissor     = { 0, 0, 640, 720 };
    // Color targets the draw binds (1 or 2), a corpus draw's own form. The
    // pixel stage may export more, and Xenos discards those writes.
    std::uint32_t colorTargetCount = 1;
    // Guest D3D snapshots describe the full logical menu viewport before the
    // command emitter splits it into EDRAM tiles.
    bool fullViewportTarget = false;
};

class NativeGameplayGeometryCache
{
public:
    // Bytes are counted, never limited: entries leave when a frame goes unused or the entry count is full.
    void        BeginFrame();
    std::size_t ManagedBytes() const noexcept;

    void SeamOwnedBytes(std::size_t bytes) noexcept
    {
        ownedBytes_ += bytes;
    }

    bool LookupIndices(const NativeGameplayDrawView& view, std::vector<std::uint32_t>& indices, std::uint32_t& maximum);
    bool Lookup(std::span<const NativeGameplayVertexAttribute>    attributes,
                std::span<const NativeGameplayVertexFetchSpan>    fetches,
                std::uint64_t                                     vertexCount,
                std::shared_ptr<const std::vector<std::uint8_t>>& decoded,
                const NativeGameplayDrawView&                     view,
                std::span<const std::uint32_t>                    indices);
    void Remember(std::span<const NativeGameplayVertexAttribute> attributes,
                  std::span<const NativeGameplayVertexFetchSpan> fetches,
                  std::uint64_t                                  vertexCount,
                  const std::vector<std::uint8_t>&               decoded,
                  const NativeGameplayDrawView&                  view,
                  std::span<const std::uint32_t>                 indices);

private:
    struct Source
    {
        std::uint32_t             slot, base;
        std::size_t               extent;
        std::vector<std::uint8_t> bytes;
    };

    struct Entry
    {
        std::uint64_t                                    hash, vertexCount;
        std::vector<NativeGameplayVertexAttribute>       attributes;
        std::vector<Source>                              sources;
        std::shared_ptr<const std::vector<std::uint8_t>> decoded;
        std::array<std::uint32_t, 10>                    indexControls{};
        std::vector<std::uint8_t>                        indexSource;
        std::vector<std::uint32_t>                       indices;
        bool                                             used = true;
    };

    static std::array<std::uint32_t, 10> IndexControls(const NativeGameplayDrawView& view);
    void                                 RememberIndices(Entry& entry, const NativeGameplayDrawView& view, std::span<const std::uint32_t> indices);
    static std::size_t                   EntryBytes(const Entry& entry);
    static std::size_t                   EntrySupplements(const Entry& entry) noexcept;
    std::vector<Entry>                   entries_;
    std::size_t                          ownedBytes_ = 0, supplements_ = 0;
};

std::size_t NativeGameplayVertexFormatBytes(std::uint32_t format) noexcept;

// Shared constant bytes a pair's draw binds: 336, or 464 when either stage's
// control flow has loops, whose constants i0..i31 occupy bytes 336..463, or
// 480 with user clip plane 0 at bytes 464..479 (c29).
inline constexpr std::size_t kNativeGameplayUserClipPlaneOffset = 464;
std::size_t                  NativeGameplaySharedConstantBytes(std::span<const std::uint32_t> vertexMicrocode,
                                                               std::span<const std::uint32_t> pixelMicrocode,
                                                               bool                           userClipPlane = false);

bool DecodeNativeGameplayViewportAndScissor(std::span<const std::uint32_t> registers,
                                            NativeDrawReplayViewport&      viewport,
                                            NativeDrawReplayScissor&       scissor,
                                            std::string&                   error);

// On 1280x720 with zero window offset, require integral viewport inside target
// and nonempty scissor inside viewport. Xenos guard-band/scissor and host
// viewport clipping agree only then.
bool DecodeNativeOverlayDisplayRectangle(std::span<const std::uint32_t> registers,
                                         std::string_view               prefix,
                                         NativeGameplayDrawTarget&      target,
                                         std::string&                   error);

bool NativeGameplayInterpolatorsMatch(const NativeGameplayShaderInterface& shader,
                                      std::uint32_t                        interpolators);

bool BuildNativeGameplayDrawRecipe(const NativeGameplayDrawView&        view,
                                   const NativeGameplayShaderInterface& shader,
                                   const NativeGameplayDrawTarget&      target,
                                   NativeDrawReplayRecipe&              recipe,
                                   std::string&                         error,
                                   NativeGameplayShaderValidationCache* shaderValidation = nullptr,
                                   NativeGameplayGeometryCache*         geometryCache    = nullptr);

bool BuildNativeGameplayDrawRecipe(const NativeGameplayDrawView&        view,
                                   const NativeGameplayShaderInterface& shader,
                                   NativeDrawReplayRecipe&              recipe,
                                   std::string&                         error);

bool BuildNativeGameplayDrawAdmission(const NativeGameplayDrawView&                     view,
                                      const NativeGameplayShaderInterface&              shader,
                                      const NativeGameplayDrawTarget&                   target,
                                      std::shared_ptr<const NativeDrawReplayAdmission>& admission,
                                      std::string&                                      error,
                                      NativeGameplayShaderValidationCache*              shaderValidation = nullptr,
                                      NativeGameplayGeometryCache*                      geometryCache    = nullptr);

// Corpus draws. SelectNativeCorpusVariants runs every runtime guard the translator's static requirements moved to the draw,
// before anything is built or submitted; each refusal is named. A draw whose live guest fetch constant is 1D is refused
// earlier, by the guest draw reader (indexed_buffer_texture_range) or by a family's sampler decode.
bool SelectNativeCorpusVariants(const NativeGameplayDrawView&   view,
                                const NativeCorpusDraw&         draw,
                                const NativeGameplayDrawTarget& target,
                                NativeCorpusSelection&          selection,
                                std::string&                    error);

bool BuildNativeCorpusDrawRecipe(const NativeGameplayDrawView&   view,
                                 const NativeCorpusDraw&         draw,
                                 const NativeGameplayDrawTarget& target,
                                 NativeDrawReplayRecipe&         recipe,
                                 std::string&                    error,
                                 NativeGameplayGeometryCache*    geometryCache = nullptr);

struct NativeGameplayGeometryInputs
{
    std::uint32_t primitive = 0, indexCount = 0, indexFormat = 0, indexEndian = 1;
    // Registers 0x2100 to 0x2103 and 0x2205 as the build read them.
    std::uint32_t                                  maximumIndex = 0, minimumIndex = 0, indexOffset = 0, restartIndex = 0, modeControl = 0;
    std::span<const NativeGameplayVertexAttribute> attributes;
    std::span<const std::uint8_t>                  indexBytes;
    NativeGameplayVertexFetchSpan                  fetch;
    std::array<std::uint32_t, 2>                   fetchWords{};
};

bool DecodeNativeGameplayGeometry(const NativeGameplayGeometryInputs& inputs, NativeDrawReplayRecipe& recipe, std::string& error);

// What recipe builds on this thread spent converting indices and vertices while a sink is set:
// nanoseconds, the indices and vertices converted, and the vertex bytes written. A build that
// reuses cached geometry adds nothing.
struct NativeGameplayDecodeTiming
{
    std::uint64_t indexNanoseconds = 0, vertexNanoseconds = 0, indices = 0, vertices = 0, vertexBytes = 0;
};

void SetNativeGameplayDecodeTiming(NativeGameplayDecodeTiming* sink) noexcept;

} // namespace rerevved::gpu
