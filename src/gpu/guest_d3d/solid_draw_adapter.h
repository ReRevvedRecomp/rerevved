#pragma once

#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/guest_d3d/guest_bytes.h"
#include "gpu/guest_d3d/guest_resource_read.h"
#include "gpu/guest_d3d/shadow_reads.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// The first eight name the counted form refusals; Unmodeled means no resolve surface is modeled for
// the fetch: no registry, or its resolve was not admitted.
enum class NativeResolvedTextureMiss : std::uint8_t
{
    Form,
    Coverage,
    Written,
    Superseded,
    Retired,
    Packing,
    Reset,
    Offscreen,
    Unmodeled,
};

struct NativeResolvedTexture
{
    std::uint64_t                 frameTextureId = 0;
    NativeDrawReplayTextureLayout layout;
    std::array<std::uint8_t, 4>   swizzle = { 0, 1, 2, 3 };
};

// Queries a six-word fetch at an operation mark; 0 follows all recorded operations. Never waits or
// takes a reader-held lock; may submit producer resolves as a bytes read would.
using ResolvedTextureFunction = std::function<std::optional<NativeResolvedTexture>(const std::array<std::uint32_t, 6>&, std::uint64_t, NativeResolvedTextureMiss&)>;

// May carry a plain function and context that make the same call without the function object, for
// the scene lane's own calls (SetDirect). Assigning another function drops them, so a wrapper that
// replaces the query cannot be bypassed through the old one.
class ResolvedTextureQuery : public ResolvedTextureFunction
{
public:
    using Direct = std::optional<NativeResolvedTexture> (*)(const void* context, const std::array<std::uint32_t, 6>&, std::uint64_t, NativeResolvedTextureMiss&);

    using ResolvedTextureFunction::ResolvedTextureFunction;

    template <class F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, ResolvedTextureQuery> && std::is_assignable_v<ResolvedTextureFunction&, F>)
    ResolvedTextureQuery& operator=(F&& function)
    {
        ResolvedTextureFunction::operator=(std::forward<F>(function));
        direct  = nullptr;
        context = nullptr;
        return *this;
    }

    // `call(context, ...)` must answer as this query's function does, for as long as this query or a copy holds it.
    void SetDirect(Direct call, const void* with) noexcept
    {
        direct  = call;
        context = with;
    }

    bool HasDirect() const noexcept
    {
        return direct != nullptr;
    }

    std::optional<NativeResolvedTexture> CallDirect(const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark, NativeResolvedTextureMiss& miss) const
    {
        return direct(context, fetch, mark, miss);
    }

private:
    Direct      direct  = nullptr;
    const void* context = nullptr;
};

using GuestMemoryRead = std::function<GuestBytes(std::uint64_t, std::uint64_t, bool)>;
// A guest byte view (address, size, physical) lasts until the next guest write; empty if unreadable
// or a paired read returns different bytes, such as under an unwritten resolve image.
using GuestMemoryView = std::function<std::span<const std::uint8_t>(std::uint64_t, std::uint64_t, bool)>;

class GuestShaderReadCache;

// Query resolvedTexture before texture bytes and mirroredResource before bound bytes. With
// view+shaderCache, shader objects are retained only while the view still matches every byte read.
struct ReadMemory : GuestMemoryRead
{
    using GuestMemoryRead::function;
    ResolvedTextureQuery                  resolvedTexture;
    MirroredResourceQuery                 mirroredResource;
    GuestMemoryView                       view;
    std::shared_ptr<GuestShaderReadCache> shaderCache;

    GuestBytes Resource(const GuestResourceRead& request) const
    {
        if (mirroredResource)
        {
            const GuestReadSiteScope site(GuestResourceReadSite(request.kind, true));
            if (auto bytes = mirroredResource(request))
                return std::move(*bytes);
        }
        const GuestReadSiteScope site(GuestResourceReadSite(request.kind, false));
        return (*this)(request.address, request.size, true);
    }
};

inline NativeDrawReplayTexture BindNativeResolvedTexture(const NativeResolvedTexture& resolved)
{
    NativeDrawReplayTexture texture;
    texture.width          = resolved.layout.width;
    texture.height         = resolved.layout.height;
    texture.format         = resolved.layout.format;
    texture.mipLevels      = resolved.layout.mipLevels;
    texture.dimension      = resolved.layout.dimension;
    texture.swizzle        = resolved.swizzle;
    texture.frameTextureId = resolved.frameTextureId;
    return texture;
}

struct IndexedUpArguments
{
    std::uint32_t graphics = 0, primitive = 0, minimumVertex = 0, vertexCount = 0;
    std::uint32_t indexCount = 0, indices = 0, indexFormat = 0, vertices = 0, stride = 0;
    std::uint64_t caller = 0;
};

inline constexpr std::string_view kPanelFamilyContract       = "panel.corpus.v1";
inline constexpr std::string_view kSolidPanelPixelWordDigest = "f15792acab07e97384dbaff573da53b2641cedd0e4ecbf1c5f3e1b34d2171921";

struct SolidDrawInputs
{
    bool                      solidCandidate = false, inputsComplete = false;
    IndexedUpArguments        arguments;
    std::uint32_t             vertexObject = 0, pixelObject = 0, declarationAddress = 0, variant = 0;
    std::vector<std::uint8_t> state, vertexCode, pixelCode, vertexMetadata, pixelMetadata;
    std::vector<std::uint8_t> vertexHeader, pixelHeader, declarationHeader, vertexLiterals, pixelLiterals;
    std::vector<std::uint8_t> fetchTemplates, fetchRecords, declaration, swizzleTable, formatTable;
    std::vector<std::uint8_t> vertices, indices;
    ShadowReadSet*            shadowReads = nullptr;
};

struct SolidDrawRecipe
{
    NativeDrawReplayRecipe    native;
    std::vector<std::uint8_t> patchedVertexCode, effectiveState;
    bool                      linked = false;
};

// Reads only CPU state at 0x826A3568 entry. False with an empty error means foreign; candidate read
// failures retain the available raw inputs and set solidCandidate without inputsComplete.
bool                      ReadSolidDrawInputs(const IndexedUpArguments& arguments, const ReadMemory& read, SolidDrawInputs& inputs, std::string& error, std::string_view pixelDigest = kSolidPanelPixelWordDigest, bool corpusInterface = false);
std::vector<std::uint8_t> TakeStateBuffer() noexcept;
void                      ReturnStateBuffer(std::vector<std::uint8_t>&& buffer) noexcept;

bool IsSolidDrawCandidate(const SolidDrawInputs& inputs, std::string_view pixelDigest = kSolidPanelPixelWordDigest);
bool FoldSolidShaderMetadata(const SolidDrawInputs& inputs, std::vector<std::uint8_t>& code, std::vector<std::uint8_t>& state, std::string& error, bool codeOnly = false);
bool PatchVertexFetch(const SolidDrawInputs& inputs, std::span<const std::uint32_t> admittedOffsets, std::vector<std::uint8_t>& code, std::string& error);
// Each fetch record's element must be on stream zero at an admitted byte offset below the stride,
// compared exactly; a record without an element needs offset 0 admitted.
bool                           CheckFetchDeclarationOffsets(const SolidDrawInputs& inputs, std::span<const std::uint32_t> admittedOffsets, std::string& error);
inline constexpr std::uint32_t kNoDeclarationElement = UINT32_MAX;

// `slot` is the destination instruction; `sourceRecord` identifies its template before sorting.
struct PatchedFetchSite
{
    std::uint32_t slot, sourceRecord, declarationElement;
};

// It must not alias `code`. An explicit byte stride also permits shader-only inputs with no device
// shadow; nonzero streams are still refused. `sites` receives one entry per record, in record order.
bool PatchVertexFetch(const SolidDrawInputs& inputs, std::span<const std::uint8_t> vertexCode, std::span<const std::uint32_t> admittedOffsets, std::vector<std::uint8_t>& code, std::string& error, std::optional<std::uint32_t> strideOverride = {}, std::vector<PatchedFetchSite>* sites = nullptr);

struct VertexShaderIdentity
{
    std::vector<std::uint8_t> code;
    std::string               digest, error;
    bool                      ok = false;
};

std::shared_ptr<const VertexShaderIdentity> MemoizedVertexShaderIdentity(const SolidDrawInputs& inputs, std::span<const std::uint32_t> admittedOffsets, bool linked, std::optional<std::uint32_t> strideOverride = {});

struct VertexShaderIdentityCounts
{
    std::uint64_t hits = 0, misses = 0, patches = 0, guestBytes = 0;
};

VertexShaderIdentityCounts TakeVertexShaderIdentityCounts() noexcept;

void CountVertexShaderIdentityHit() noexcept;
void CountVertexShaderIdentityMiss() noexcept;

namespace detail
{

inline std::atomic<std::uint64_t> shaderIdentityGuestBytes{ 0 };

} // namespace detail

inline void CountVertexShaderIdentityBytes(std::uint64_t bytes) noexcept
{
    detail::shaderIdentityGuestBytes.fetch_add(bytes, std::memory_order_relaxed);
}
// Follows the build-native-shaders.py exec walk: ordered VS attributes (mini inherits full
// constant/stride), exact PS slots/dimensions plus normalized 2D VS slot 16. All other fetches mismatch.
enum class ShaderFetchMatch
{
    Matched,
    VertexLayout,
    TextureLayout,
};
ShaderFetchMatch MatchShaderFetches(std::span<const std::uint8_t> vertexCode, std::span<const std::uint8_t> pixelCode, const NativeGameplayShaderInterface& shader);
// False for a fetch it refuses. With `textures`, texture fetches are collected there instead of
// refused; with `vertexSlots`, each attribute's instruction slot is appended in the same order.
bool                         DecodeShaderVertexFetches(std::span<const std::uint8_t> vertexCode, std::vector<NativeGameplayVertexAttribute>& attributes, std::vector<std::array<std::uint32_t, 3>>* textures = nullptr, std::vector<std::uint32_t>* vertexSlots = nullptr);
inline constexpr std::size_t kGuestDrawRegisterCount = 0x5003;
std::vector<std::uint32_t>   GuestDrawRegisters(std::span<const std::uint8_t> state);
void                         FillGuestDrawRegisters(std::span<const std::uint8_t> state, std::span<std::uint32_t> registers);
// Marks copied shadow words that affect a repeat draw, excluding refreshed, unused and explicitly skipped words.
void                                        MarkGuestDrawRegisterReads(ShadowReadSet& reads, std::span<const std::size_t> skipped = {});
inline constexpr std::array<std::size_t, 3> kFoldedShadowWords{ 0x2920, 0x2924, 0x2928 };
bool                                        LoadSolidDrawShader(const std::filesystem::path& directory, NativeGameplayShaderInterface& shader, std::string& error);
bool                                        LoadSolidPanelShader(const std::filesystem::path& capture, NativeGameplayShaderInterface& shader, std::string& error);
std::string                                 PixelShaderWordDigest(std::uint32_t pixelObject, const ReadMemory& read);
std::string                                 VertexShaderWordDigest(std::uint32_t vertexObject, const ReadMemory& read);
bool                                        BuildSolidDrawRecipe(const SolidDrawInputs& inputs, const NativeGameplayShaderInterface& shader, SolidDrawRecipe& recipe, std::string& error);
bool                                        LoadSolidDrawInputs(const std::filesystem::path& root, SolidDrawInputs& inputs, std::string& error);

struct FixedWord
{
    std::uint32_t shadow, hardware;
};

inline constexpr std::array<std::uint32_t, 2> kSolidAttributeOffsets{ 0, 4 };

inline constexpr std::array<FixedWord, 28> kSolidFixedWords{ { { 0x2880, 0x2000 }, { 0x2884, 0x2001 }, { 0x2888, 0x2002 }, { 0x28B8, 0x200E }, { 0x28BC, 0x200F }, { 0x28CC, 0x2100 }, { 0x28D0, 0x2101 }, { 0x28D4, 0x2102 }, { 0x28DC, 0x2104 }, { 0x2908, 0x210F }, { 0x290C, 0x2110 }, { 0x2910, 0x2111 }, { 0x2914, 0x2112 }, { 0x2918, 0x2113 }, { 0x291C, 0x2114 }, { 0x2920, 0x2180 }, { 0x2924, 0x2181 }, { 0x2928, 0x2182 }, { 0x2934, 0x2200 }, { 0x2938, 0x2201 }, { 0x293C, 0x2202 }, { 0x2944, 0x2204 }, { 0x2948, 0x2205 }, { 0x294C, 0x2206 }, { 0x2954, 0x2208 }, { 0x29C0, 0x2302 }, { 0x29D4, 0x2307 }, { 0x29D8, 0x2308 } } };

// The caller supplies storage, not a PM4 reservation. Successful completion
// preserves the source-copy/pending-output/return contract of RVA-F-0033.
struct IndexedUpStorage
{
    std::uint32_t pendingCursor = 0, vertexOutput = 0, indexOutput = 0;
};

bool CompleteIndexedUpAbi(const IndexedUpArguments& arguments, const IndexedUpStorage& storage, std::span<std::uint8_t> memory, std::uint32_t memoryBase, std::uint32_t& returnRegister, std::string& error);

} // namespace rerevved::gpu::guest_d3d
