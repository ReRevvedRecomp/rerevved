#pragma once

#include "native_gameplay_draw.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct CorpusVertexStage;
class PreparedCorpusVertexStage;

} // namespace rerevved::gpu::guest_d3d

namespace rerevved::gpu
{

// The compiled artifact a load reads from each catalog entry. Schema 1
// catalogs hold DXIL only; schema 2 entries may hold both formats.
enum class NativeShaderFormat
{
    Dxil,
    Spirv,
};

// Loads a directory's shaders.toml (schema 1 or 2). Only the requested
// format's bytes and digests are filled; an entry without that format's
// artifact refuses the whole catalog as "shader_format_missing: <entry>".
bool LoadNativeGameplayShaders(const std::filesystem::path&                directory,
                               std::vector<NativeGameplayShaderInterface>& shaders,
                               std::string&                                error,
                               NativeShaderFormat                          format = NativeShaderFormat::Dxil);

// depth-only.toml schema 1/2 supplies vertex-only entries, absent file means
// none. Pin VS/hash/word/artifact/SQ/context/interpolator identity,
// mode_control5, color_mask0; attributes come from each draw's vertex fetches.
bool LoadNativeDepthOnlyShaders(const std::filesystem::path&                directory,
                                std::vector<NativeGameplayShaderInterface>& shaders,
                                std::string&                                error,
                                NativeShaderFormat                          format = NativeShaderFormat::Dxil);

// ---------------------------------------------------------------------------
// Corpus pack: native-shaders/runtime
//
//   pack.toml
//   stages/<stage-id>/stage.toml
//   objects/<sha256>.ucode.be.bin   offline validation inputs only
//   objects/<sha256>.dxil           compiled stage artifact
//   objects/<sha256>.spv            compiled stage artifact (SPIR-V)
//   <family>/family.toml
//
// Every file is read beneath the canonical pack root through a pack-relative
// path built from a validated id or a digest. An object's name is the SHA-256
// of its bytes; each read checks it and the 4 MiB bound. Unknown keys refuse.
// A stage id is [a-z0-9][a-z0-9._-]{0,63} without "..". Every digest is 64
// lowercase hex digits. Integers are TOML integers; a "word" is 0..2^32-1.
//
// pack.toml
//   schema_version = 1               pinned, kNativeCorpusPackSchema
//   control_abi_version = 1          pinned, kNativeCorpusControlAbi
//   metadata_schema_version = 1      pinned, kNativeCorpusMetadataSchema
//   corpus_sha256 = "<digest>"       the corpus manifest identity
//   stages = ["<id>", ...]           the stage index, unique, 1..65536
//   families = ["<name>", ...]       family directories, unique, may be empty
//   [toolchain]
//     adapter_sha256 = "<digest>"    the translator executable
//     compiler = "<text>"            the compiler identity
//
// stages/<id>/stage.toml
//   schema_version = 1
//   id = "<id>"                      equals its directory
//   stage = "vs" | "ps"
//   word_sha256 = "<digest>"         word digest of the original microcode:
//                                    SHA-256 over its numeric words, little-endian
//   code_sha256 = "<digest>"         SHA-256 of the guest big-endian code
//   container_sha256 = "<digest>"    the extracted container (identity record)
//   translation_sha256 = "<digest>"  the translation identity (identity record)
//   [requirements]                   the translator's static requirements
//     uses_loops = bool
//     textures = [{ slot = N, dimension = "1d" | "2d" | "3d" | "cube" }, ...]  slot
//                                    order; a 1d or 3d slot is kept and any draw
//                                    using it refuses
//     zero_descriptor_bias_slots = [N, ...]                       textures' slots
//     effective_ps_c0_x_bits = 1069547520    ps only, optional; 0x3FC00000
//     inputs = [N, ...]                      ps: declared interpolators < 16
//     color_targets = [N, ...]               ps: exported targets < 4
//     depth = bool                           ps: exports depth
//     alpha_test_applicable = bool           ps: color 0 is exported
//     supported_alpha_functions = [4, 6]     ps: a subset of 4 and 6
//     vertex_texture_fetch = bool            vs
//     fetch_destination_registers = [N, ...] vs: registers < 64
//     fetch_sites = [{ slot, destination_register, mini_fetch, predicated,
//                      predicate_condition }, ...]       vs: 0..16, in order; none
//                                    keeps the stage and refuses any draw of it
//     export_sites = [{ slot, original_destination }, ...]   vs: 0..32
//   [reconstruction]                 vs only; what PrepareCorpusVertexStage takes
//     header = [9 words]             stage metadata words 0..8
//     field_words = [word, ...]
//     fetch_records = [word, ...]
//     interpolators = [word, ...]
//     linkage_lists = [[word, ...], ...]
//     [reconstruction.definitions]
//       present = bool
//       header = [4 words]
//       trailing_words = [word, ...]
//       floats = [{ register, values = [word, ...] }, ...]
//       int4 = [{ register, values = [word, ...], extra_word }, ...]
//   [[variants]]                     one per compiled artifact, 1..64
//     dxil = "<digest>"              objects/<digest>.dxil     (either or both)
//     spirv = "<digest>"             objects/<digest>.spv
//     centroid_inputs = [N, ...]     ps: sorted subset of inputs
//     screen_space_position = bool   vs: optional
//     user_clip_plane = bool         vs: optional, not with screen space
//     texture_bindings = [{ slot, descriptor_index, dimension }, ...]
//                                    the pair-scoped table: ascending slots,
//                                    descriptor_index equals the rank, and it
//                                    holds this stage's own 1d, 2d and cube
//                                    textures (a 1d slot shares the 2d descriptors)
//
// <family>/family.toml
//   schema_version = 1
//   family = "<name>"                equals its directory
//   contract = "<text>"              the admission contract the adapter checks
//   stages = ["<id>", ...]           indexed stages, unique, non-empty
//   pairs = [{ vertex = "<id>", pixel = "<id>" }, ...]   optional; pixel may
//                                    be omitted for a depth-only pair
//
// A format load fills only the requested format's artifacts; a variant
// without it refuses the pack as "shader_format_missing: <stage id>".

inline constexpr std::uint32_t kNativeCorpusPackSchema     = 1;
inline constexpr std::uint32_t kNativeCorpusMetadataSchema = 1;
inline constexpr std::size_t   kNativeCorpusMaxStages      = 65536;
inline constexpr std::size_t   kNativeCorpusMaxVariants    = 64;

struct NativeCorpusPackIdentity
{
    std::string corpusDigest;
    std::string adapterDigest;
    std::string compiler;
    // SHA-256 over pack.toml, every stage.toml in index order and every family.toml in listed order, each as the line
    // "<path> <file digest>\n". Stage requirements and artifact mappings live only in those files, so a pinned value binds all of them.
    std::string packDigest;
};

struct NativeCorpusFamilyPair
{
    std::string vertex;
    std::string pixel;
};

struct NativeCorpusFamily
{
    std::string                         name;
    std::string                         contract;
    std::vector<std::string>            stages;
    std::vector<NativeCorpusFamilyPair> pairs;
};

// Prepares one vertex stage's resolver record. The pack loader takes it from
// its caller because the resolver lives with the guest adapters; callers pass
// guest_d3d::PrepareCorpusVertexStage.
using NativeCorpusVertexPreparer = bool (*)(const guest_d3d::CorpusVertexStage&,
                                            guest_d3d::PreparedCorpusVertexStage&,
                                            std::string&);

enum class NativeShaderSource
{
    OfflinePack,
    Guest,
};

struct NativeCorpusPackOptions
{
    NativeShaderFormat         format        = NativeShaderFormat::Dxil;
    NativeCorpusVertexPreparer prepareVertex = nullptr;
    // Each non-empty field must equal the pack's identity. An empty field pins
    // nothing; the startup loader (LoadNativeShaderPack) requires all four.
    NativeCorpusPackIdentity expected;
    std::vector<std::string> requiredFamilies;
    NativeShaderSource       source = NativeShaderSource::OfflinePack;
};

class NativeCorpusPack
{
public:
    NativeCorpusPack() noexcept;
    ~NativeCorpusPack();
    NativeCorpusPack(NativeCorpusPack&&) noexcept;
    NativeCorpusPack& operator=(NativeCorpusPack&&) noexcept;
    NativeCorpusPack(const NativeCorpusPack&)            = delete;
    NativeCorpusPack& operator=(const NativeCorpusPack&) = delete;

    bool loaded() const noexcept
    {
        return loaded_;
    }

    // Unique to each constructed pack object and carried by moves, so a cache
    // keyed on the pack never mistakes a later pack at a reused address for it.
    std::uint64_t generation() const noexcept
    {
        return generation_;
    }

    const NativeCorpusPackIdentity& identity() const noexcept
    {
        return identity_;
    }

    NativeShaderFormat format() const noexcept
    {
        return format_;
    }

    std::span<const NativeCorpusStage> stages() const noexcept
    {
        return stages_;
    }

    std::span<const NativeCorpusFamily> families() const noexcept
    {
        return families_;
    }

    const NativeCorpusStage* FindStage(std::string_view id) const noexcept;
    // The pixel stage with this word digest. Several stages may carry the same
    // microcode with different translation metadata, which a draw cannot tell
    // apart: the result is null with `*ambiguous` set.
    const NativeCorpusStage*  FindPixelStage(std::string_view wordDigest, bool* ambiguous = nullptr) const noexcept;
    const NativeCorpusFamily* FindFamily(std::string_view name) const noexcept;

    std::span<const guest_d3d::PreparedCorpusVertexStage> PreparedVertexStages() const noexcept;
    const NativeCorpusStage*                              VertexStage(std::size_t candidate) const noexcept;

private:
    friend bool LoadNativeCorpusPack(const std::filesystem::path&, NativeCorpusPack&, std::string&, const NativeCorpusPackOptions&);

    static std::uint64_t nextGeneration() noexcept
    {
        static std::atomic<std::uint64_t> counter{ 0 };
        return counter.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    std::uint64_t                                     generation_ = nextGeneration();
    bool                                              loaded_     = false;
    NativeShaderFormat                                format_     = NativeShaderFormat::Dxil;
    NativeCorpusPackIdentity                          identity_;
    std::vector<NativeCorpusStage>                    stages_;
    std::vector<NativeCorpusFamily>                   families_;
    std::vector<guest_d3d::PreparedCorpusVertexStage> prepared_;
    std::vector<std::size_t>                          vertexOrder_;
};

bool LoadNativeCorpusPack(const std::filesystem::path&   directory,
                          NativeCorpusPack&              pack,
                          std::string&                   error,
                          const NativeCorpusPackOptions& options);

} // namespace rerevved::gpu
