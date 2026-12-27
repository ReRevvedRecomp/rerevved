#pragma once

#include "gpu/d3d12/native_texture_upload.h"
#include "native_draw_dispatch.h"
#include "shader_resource_literals.h"
#include "solid_draw_adapter.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::uint32_t                kSceneMeshDrawCaller = 0x8250C768;
inline constexpr std::uint32_t                kLeaderDrawCaller    = 0x8250CB98;
inline constexpr std::uint32_t                kFogDrawCaller       = 0x8230686C;
inline constexpr std::uint32_t                kMeshBatchDrawCaller = 0x825118D8;
inline constexpr std::array<std::uint32_t, 4> kSceneDrawCallers{ kSceneMeshDrawCaller, kLeaderDrawCaller, kFogDrawCaller, kMeshBatchDrawCaller };
inline constexpr std::uint32_t                kParticleDrawCaller = 0x82510BFC;

// `arguments.stride` holds stream 0's stride so the fetch patch consumes the base directly.
struct IndexedBufferDrawInputs : SolidDrawInputs
{
    bool                                                 sceneCandidate = false;
    std::uint32_t                                        primitive = 0, baseVertex = 0, startIndex = 0, indexCount = 0;
    std::uint32_t                                        indexBuffer = 0, indexAddress = 0, indexFormat = 0, indexEndian = 0;
    GuestBytes                                           indexBytes;
    std::vector<std::uint32_t>                           streams;
    std::vector<std::array<std::uint32_t, 2>>            streamFetches;
    std::vector<GuestBytes>                              streamBytes;
    std::vector<ShaderLiteralRange>                      vertexLiteralRanges, pixelLiteralRanges;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> vertexLiteralRegisters;
    std::array<std::uint32_t, 6>                         textureFetch{};
    std::uint32_t                                        textureAddress = 0;
    GuestBytes                                           textureBytes;
    std::size_t                                          pixelShader = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pixelLiteralRegisters;
    std::vector<std::array<std::uint32_t, 6>>            textureFetches;
    std::vector<NativeTextureMemoryRanges>               textureRanges;
    std::vector<GuestBytes>                              textureBaseBytes, textureMipBytes;
    // A resolved slot reads no bytes and keeps both byte entries empty.
    std::vector<std::optional<NativeResolvedTexture>> textureResolved;
    // Scene form: the texture vectors end with fetch 16 (G+0x480 + 24 * 16),
    // whose bytes stay empty when it names no readable storage.
    bool vertexTextureFetch = false;
    // Stamp of every resource read a mirror served, in read order, and whether any nonzero request returned
    // without a mirror stamp. `textureQueried` marks the slots that reached resolved-texture lookup, even
    // without a callback.
    std::vector<GuestResourceStamp> resourceStamps;
    bool                            resourceUnmirrored = false;
    GuestResourceKind               unmirroredKind     = GuestResourceKind::Texture;
    std::uint32_t                   unmirroredSize     = 0;
    std::uint32_t                   textureQueried     = 0;
    // `indexHeaderRead` is false when the read returned fewer bytes.
    std::array<std::uint8_t, 32> indexHeader{};
    bool                         indexHeaderRead = false;
};

inline std::span<const std::uint8_t> indexBytes(const IndexedBufferDrawInputs& inputs) noexcept
{
    return inputs.indexBytes.empty() ? std::span<const std::uint8_t>(inputs.indices) : std::span<const std::uint8_t>(inputs.indexBytes);
}

void ReturnDrawInputs(IndexedBufferDrawInputs&& inputs) noexcept;

enum class IndexedBufferForm
{
    Prepass,
    Menu,
    Leader,
    SceneLeader,
    Scene,
    // Particle: r4 primitive, r5 base vertex, r7 index count, r9 stride; r8 bit
    // 2=index format, bits 0..1=endian(0x826A3048). Shadow is entry snapshot,
    // geometry is commit, not caller memory after reuse.
    Particle,
};

// Scene snapshots vertex fetch 16 only with vertexTexture, for a paired VS that
// may sample it.
struct IndexedBufferPixelShader
{
    std::string_view wordDigest;
    std::uint32_t    textureFetches = 0;
    bool             vertexTexture  = false;
    // Nonzero: the bit mask of the fetch slots below textureFetches the shader
    // references. Only those are read; the others keep empty entries, so every
    // vector stays indexed by slot. Zero reads every slot 0..textureFetches-1.
    std::uint32_t textureMask = 0;
};

// Shader cache keys PS by object and VS/interface by both objects,
// declaration/form. Reuse only when view still equals every guest read, so hit
// matches reads. Code views never wait for resolves:none writes shader code.
class GuestShaderReadCache
{
public:
    GuestShaderReadCache();
    ~GuestShaderReadCache();
    GuestShaderReadCache(const GuestShaderReadCache&)            = delete;
    GuestShaderReadCache& operator=(const GuestShaderReadCache&) = delete;

    struct Counts
    {
        std::uint64_t hits = 0, misses = 0, stale = 0;
    };

    Counts TakeCounts() noexcept;

    struct Impl;

    Impl& State() noexcept
    {
        return *impl;
    }

private:
    std::unique_ptr<Impl> impl;
};

std::string IndexedBufferMicrocodeWordDigest(std::span<const std::uint8_t> bytes);

// The word digest of a depth-only draw's VS after the guest's fetch patch, with an explicit stream-zero
// byte stride override; empty when the patch cannot run on these inputs.
using PatchedVertexDigest = std::function<std::string(const IndexedBufferDrawInputs&, std::uint32_t)>;

bool ReadIndexedBufferDrawInputs(const NativeDrawSubmission& submission, const ReadMemory& read, std::string_view pixelWordDigest, IndexedBufferDrawInputs& inputs, std::string& error, IndexedBufferForm form = IndexedBufferForm::Prepass);
// Depth-only Scene uses the patched VS digest, not stale guest words. Particle uses the entry shadow and
// committed geometry, stride r9.
bool ReadIndexedBufferDrawInputs(const NativeDrawSubmission& submission, const ReadMemory& read, std::span<const IndexedBufferPixelShader> pixelShaders, IndexedBufferDrawInputs& inputs, std::string& error, IndexedBufferForm form, std::span<const std::string_view> depthOnlyVertexShaders = {}, const PatchedVertexDigest& patchedVertexDigest = {}, bool corpusInterface = false);

bool ReadDrawShaderCode(std::uint32_t device, const ReadMemory& read, IndexedBufferDrawInputs& inputs, std::string& error);
bool ReadDrawShaderInputs(std::uint32_t device, const ReadMemory& read, IndexedBufferDrawInputs& inputs, std::string& error);

struct GuestReadJournal
{
    struct Read
    {
        std::uint64_t             address = 0, size = 0;
        bool                      physical = false;
        std::vector<std::uint8_t> bytes;
        // The byte ranges [begin, end) of the read a comparison takes; empty compares them all.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> compared;
    };

    std::vector<Read> reads;

    bool Complete() const;
    bool Current(const GuestMemoryView& view) const;

    struct Stale
    {
        std::uint64_t address = 0;
        std::uint32_t had = 0, now = 0;
    };

    // False when every read is current, or there is no view (address 0 then).
    bool FirstStale(const GuestMemoryView& view, Stale& stale) const;
};

ReadMemory JournalGuestReads(const ReadMemory& read, GuestReadJournal& journal);
// Narrows the comparison of the shader objects' header reads to the bytes the scene builder consumes. The
// guest updates the resource header's reference count and fences independently.
void NarrowShaderObjectReads(GuestReadJournal& journal, std::uint32_t vertexObject, std::uint32_t pixelObject);
bool ReadSceneShaderState(const ReadMemory& read, const IndexedBufferDrawInputs& inputs, std::string& error, IndexedBufferDrawInputs* out = nullptr);

bool ReadHostPatchInputs(std::uint32_t device, std::uint32_t stride, const ReadMemory& read, IndexedBufferDrawInputs& inputs, bool& patches, std::string& error, bool diagnostic = false);

} // namespace rerevved::gpu::guest_d3d
