#pragma once

#include "indexed_buffer_draw_inputs.h"
#include "leader_geometry_store.h"
#include "native_draw_families.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct LeaderDrawShader
{
    NativeGameplayShaderInterface shader;
    std::uint32_t                 stride = 0;
    std::vector<std::uint32_t>    attributeOffsets;
};

struct LeaderDrawCatalog
{
    std::vector<LeaderDrawShader> entries;
    std::uint32_t                 caller = kLeaderDrawCaller;

    const LeaderDrawShader* Find(std::string_view pixelWordDigest) const;
};

inline constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 22> kLeaderFixedState{ {
    { 0x2000, 0x0A010280 },
    { 0x2001, 0 },
    { 0x2002, 0x530 },
    { 0x200E, 0 },
    { 0x200F, 0x20002000 },
    { 0x2080, 0 },
    { 0x2081, 0 },
    { 0x2100, 0xFFFFFF },
    { 0x2101, 0 },
    { 0x2102, 0 },
    { 0x2104, 15 },
    { 0x210F, 0x44200000 },
    { 0x2110, 0x44200000 },
    { 0x2113, 0x3F800000 },
    { 0x2114, 0 },
    { 0x2202, 0x8700000C },
    { 0x2204, 0x80000 },
    { 0x2206, 0x43F },
    { 0x2208, 4 },
    { 0x2302, 4 },
    { 0x2307, 0xFF000 },
    { 0x2308, 0xFF100 },
} };

struct LeaderTargetForm
{
    std::uint32_t scissorBottomRight = 0, viewportYScale = 0, viewportYOffset = 0;
};

inline constexpr std::array<LeaderTargetForm, 2> kLeaderTargetForms{ { { 0x015F0500, 0xC32F8000, 0x432F8000 }, { 0x02D00500, 0xC3B40000, 0x43B40000 } } };

inline constexpr std::array<std::uint32_t, 2> kLeaderDepthControls{ 0x24F00736, 0x24F00732 };
inline constexpr std::array<std::uint32_t, 3> kLeaderBlendControls{ 0x00010706, 0x01060106, 0x07060706 };
inline constexpr std::array<std::uint32_t, 2> kLeaderRasterControls{ 0x18002, 0x18000 };

// The renderer=xenos default of the SDK's anisotropic_override (4x), which its texture cache applies to the
// leader's mipped fetches. The native route loads no GPU plugin, so the leader samplers carry the value
// themselves.
inline constexpr std::int32_t kLeaderAnisotropicOverride = 3;

class LeaderTextureCache
{
public:
    static constexpr std::uint64_t kIdleFrames = 600;
    static constexpr std::size_t   kSweepPops  = 16;

    explicit LeaderTextureCache(std::uint64_t idleFrames = kIdleFrames);
    ~LeaderTextureCache();
    LeaderTextureCache(const LeaderTextureCache&)            = delete;
    LeaderTextureCache& operator=(const LeaderTextureCache&) = delete;

    static void TickAll();

    bool        Decode(const std::array<std::uint32_t, 6>& fetch, const GuestBytes& base, const GuestBytes& mips, NativeDrawReplayTexture& texture, std::string& error);
    std::size_t Retained();
    std::size_t Indexed();
    void        SeamKeepEntry();

private:
    struct Entry
    {
        std::array<std::uint32_t, 6> fetch{};
        std::uint64_t                key = 0, serial = 0;
        GuestBytes                   base, mips;
        NativeDrawReplayTexture      decoded;
        std::uint64_t                used = 0;
    };

    void Sweep(std::uint64_t frame);

    using Entries = std::list<Entry>;

    std::uint64_t idle;
    std::mutex    mutex;
    Entries       entries;
    // Entries by (hash of their fetch words, serial). A list iterator stays valid until its element is erased,
    // which happens only when the entry leaves, so an expiry erases its own element directly.
    std::map<std::pair<std::uint64_t, std::uint64_t>, Entries::iterator> index;
    std::uint64_t                                                        nextSerial = 0;
};

struct LeaderDrawRecipe
{
    NativeDrawReplayRecipe               native;
    std::vector<std::uint8_t>            patchedVertexCode, effectiveState;
    std::vector<NativeDrawReplayTexture> textures;
    std::vector<NativeDrawReplaySampler> samplers;
};

bool LoadLeaderDrawCatalog(const std::filesystem::path& directory, LeaderDrawCatalog& catalog, std::string& error);
bool AdmitLeaderDrawShaders(std::vector<NativeGameplayShaderInterface> shaders, std::uint32_t caller, LeaderDrawCatalog& catalog, std::string& error);
void RequireZPrepassAsOneDraw(const IndexedBufferDrawInputs& inputs, std::string_view family);

bool                                  DecodeLeaderSampler(const std::array<std::uint32_t, 6>& fetch, NativeDrawReplayTextureDimension dimension, NativeDrawReplaySampler& sampler, std::string& error, std::int32_t anisotropicOverride = -1);
bool                                  BuildLeaderDrawRecipe(const IndexedBufferDrawInputs& inputs, const LeaderDrawCatalog& catalog, LeaderDrawRecipe& recipe, std::string& error, LeaderTextureCache* cache = nullptr);
bool                                  BuildLeaderDraw(const IndexedBufferDrawInputs& inputs, const LeaderDrawCatalog& catalog, NativeDrawReplayRecipe& draw, std::string& detail, LeaderTextureCache* cache = nullptr);
std::vector<IndexedBufferPixelShader> LeaderPixelShaders(const LeaderDrawCatalog& catalog);

NativeDrawFamily MakeLeaderDrawFamily(ReadMemory read, std::shared_ptr<const LeaderDrawCatalog> catalog);

inline constexpr std::string_view kLeaderFamilyContract = "leader.corpus.v1";

std::vector<IndexedBufferPixelShader> LeaderCorpusPixelShaders(const NativeCorpusPack& pack, const NativeCorpusFamily& family);

bool BuildLeaderCorpusDraw(const IndexedBufferDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& error, LeaderTextureCache* cache = nullptr);

void SetLeaderContentReuse(bool enabled);
bool LeaderContentReuse() noexcept;

// A reference build must not share what it is checked against. It does not empty the store.
class LeaderContentPause
{
public:
    LeaderContentPause() noexcept;
    ~LeaderContentPause();
    LeaderContentPause(const LeaderContentPause&)            = delete;
    LeaderContentPause& operator=(const LeaderContentPause&) = delete;

private:
    bool earlier;
};

LeaderGeometryStore& LeaderContentStore() noexcept;
bool                 AttachLeaderCompanion(std::shared_ptr<const LeaderCompanion> kept) noexcept;

enum class LeaderBuildStage : std::uint8_t
{
    Admit,    // pixel stage, draw tuple, Z prepass, stream form
    Fold,     // linkage fold and fetch patch of the guest VS
    Identity, // the guest VS identity read and its match
    Select,   // corpus resolution and the pair and layout checks
    State,    // register block, fixed state and literal overlay
    Textures, // sampler and texture decode
    Recipe,   // viewport and BuildNativeCorpusDrawRecipe
    Offer,    // filing the claimed draw in the fast table
    Count,
};
inline constexpr std::size_t kLeaderBuildStageCount  = static_cast<std::size_t>(LeaderBuildStage::Count);
inline constexpr unsigned    kLeaderBuildSampleEvery = 4;

struct LeaderBuildCounts
{
    std::uint64_t                                     reads = 0, readsAccepted = 0, builds = 0, built = 0, probesDropped = 0;
    std::uint64_t                                     indexBytes = 0, vertexBytes = 0, codeBytes = 0, textureBytes = 0;
    std::uint64_t                                     hashedBytes = 0, sameAddress = 0, recurred = 0, changed = 0, unseen = 0;
    std::uint64_t                                     samples = 0, readSamples = 0, readerNanoseconds = 0, probeNanoseconds = 0;
    std::array<std::uint64_t, kLeaderBuildStageCount> stageNanoseconds{};
    std::uint64_t                                     indexNanoseconds = 0, vertexNanoseconds = 0, indices = 0, vertices = 0, decodedBytes = 0;
    bool                                              contentReuse = false;
    LeaderGeometryCounters                            geometry;
    std::uint64_t                                     reuseSamples = 0, reuseNanoseconds = 0, freshSamples = 0, freshNanoseconds = 0;
};

void              SetLeaderBuildProfile(bool enabled) noexcept;
LeaderBuildCounts TakeLeaderBuildCounts() noexcept;
std::string       FormatLeaderBuildCounts(const LeaderBuildCounts& counts);

inline constexpr std::array<std::string_view, 24> kLeaderPixelWordDigests{
    "8a262559d000fa990d4bb4f64fa88aa72b9a48ee779fc486fe2419dfddfd103e",
    "a56daedc28ae0d8ebb3132e6e1e73b01779192ee427fddf7dae1c536e6705c3e",
    "ad5bde90a4be8c150d2d3b218498a4e2db61e151f518d1759d26d90b5d1f3f71",
    "b32102717c09ce0f46df40781a91c801995721cd8a418d8cc90c2090c7f7bc89",
    "4713d027140269928d4357c428a43f204a6fe575994f26d97761e45ba095b05f",
    "b0204512fa63f097d033de9df4c2180947ca4ae64dd84831bfa42fe138f315cb",
    "7e39b7397c7d7fb5a366713d4ed930f89aee0dc7a82a90e9bcec74e9e3df5621",
    "d91077621c2efe3de6bcd256e177d4df00008411b27e494731bf1aa4ecaf16a2",
    "22f1d804d1317e7d4646507e3891d41e8a255d66844f8c4ed83b7168c0d903f9",
    "92b696af9b6cb388fce84afc1bbe6d86f068f99174af13c292b3b0a2be5782a5",
    "f10bfea361e74a88fad745195f67b5417c43f773b3743caa40dc12330067a96e",
    "fed864463f7e682855241367ceadcf900a6c98e41b3a32ea88875faeb64ab0f5",
    "883cc621e7f759ffb881d450dbca069c368dc62d9b8d9190c0b1152e5363d62a",
    "6f16d78c4c082b3486c3cb0c21a7e2a021494aa1bfd5102759d77bcaf2ba1af5",
    "36839857e7a2282cbe76fce2768c28dd2da0c35abea146db2cdc07a06733393f",
    "ee8a34ea30da1f19480e57084b2e2065a2c9cbc91b659fc385032de63c595084",
    "d3bc8bf39dd194800fe0314ecbaa7ed4584b53b8cb4329dab37beb789fb141a3",
    "107c749f5051524a3a3938c744c7597a8f25be5acc64d1feef3166c711fcca02",
    "7bcce508d75e68579ee64014b09cd6cb08ec411e93fcb7f42690ba2e2ddfb549",
    "eb00eca14abcae6efea882b90e815b5d83c773860ee0519fe925d979b221d17e",
    "62e4024018ad2ae152adcb7352cf1f39be513e1e5bb8791fc092f2c4e03371b0",
    "1643a96b2532e4180e30e75b3a81ff04d53508550d534c19d3ebd64d1779e265",
    "1f7485c48507665e928f226ce6ed7af65ca78e2b9e694359b22a49c65d86382b",
    "788785513f7cc10c5fbe859b8007a2a570ff06c7c0dfe6d16849c8a42437b2ca",
};

inline constexpr std::span<const std::string_view, 2> kLeaderBandPixelWordDigests{ kLeaderPixelWordDigests.data() + 22, 2 };

bool AdmitLeaderCorpusFamily(const NativeCorpusPack& pack, std::span<const std::string_view> required, std::string& summary, std::string& error);

// The manifest names no call site, so a pixel stage serves both the leader model's draws and the leader-band
// draws.
NativeDrawFamily MakeLeaderCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::span<const std::string_view> bandPixels);
NativeDrawFamily MakeLeaderCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack);

NativeDrawFamilyRegistration LeaderDrawFamily();

} // namespace rerevved::gpu::guest_d3d
