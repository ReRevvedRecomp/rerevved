#pragma once

#include "solid_draw_adapter.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

bool HostPatchedVertexDigest(std::uint32_t device, std::uint32_t stride, const ReadMemory& read, std::string& digest, std::string& error);

struct CorpusVertexDefinitions
{
    struct Float
    {
        std::uint32_t              registerIndex = 0;
        std::vector<std::uint32_t> values;
        bool                       operator==(const Float&) const = default;
    };

    struct Int4
    {
        std::uint32_t              registerIndex = 0;
        std::vector<std::uint32_t> values;
        std::uint32_t              extraWord                     = 0;
        bool                       operator==(const Int4&) const = default;
    };

    bool                         present = false;
    std::array<std::uint32_t, 4> header{};
    std::vector<Float>           floats;
    std::vector<Int4>            int4;
    std::vector<std::uint32_t>   trailingWords;
    bool                         operator==(const CorpusVertexDefinitions&) const = default;
};

bool ParseGuestVertexDefinitions(std::span<const std::uint8_t> table, std::span<const std::pair<std::uint32_t, std::uint32_t>> registers, CorpusVertexDefinitions& definitions, std::string& error);

// `definitionsRead` is false when the literal table and its registers were not read together.
struct CorpusVertexIdentity
{
    std::vector<std::uint8_t> vertexCode, vertexMetadata, fetchRecords, fetchTemplates;
    CorpusVertexDefinitions   definitions;
    bool                      definitionsRead = false;
};

// The templates are the shader object's own records at +68, which the fetch patch at 0x826AD150 reads and never
// writes (rerevved-research manifest RVA-F-0304, copy/mapping and copy/globalAliasGuard).
bool ReadCorpusVertexIdentity(std::uint32_t device, const ReadMemory& read, CorpusVertexIdentity& identity, std::string& error);

struct CorpusVertexStage
{
    std::string                             id;
    std::string                             wordDigest;
    std::vector<std::uint8_t>               code; // original words, guest big-endian bytes
    std::array<std::uint32_t, 9>            header{};
    std::vector<std::uint32_t>              fieldWords;
    std::vector<std::uint32_t>              fetchRecords;
    std::vector<std::uint32_t>              interpolators;
    std::vector<std::vector<std::uint32_t>> linkageLists;
    CorpusVertexDefinitions                 definitions;
    std::string                             guestCodeDigest; // Only for stages awaiting the game's original shader.
};

class PreparedCorpusVertexStage
{
public:
    // The source is published once and lives as long as this pack.
    const PreparedCorpusVertexStage* active() const noexcept;

    bool prepared() const noexcept
    {
        return prepared_;
    }

    const CorpusVertexStage& manifest() const noexcept
    {
        return manifest_;
    }

    std::span<const std::uint8_t> metadata() const noexcept
    {
        return metadata_;
    }

    std::span<const std::uint8_t> fetchTemplates() const noexcept
    {
        return fetchTemplates_;
    }

    std::span<const std::uint32_t> fetchSlots() const noexcept
    {
        return fetchSlots_;
    }

    std::span<const std::uint32_t> linkageSlots() const noexcept
    {
        return linkageSlots_;
    }

    std::span<const std::uint8_t> siteKinds() const noexcept
    {
        return siteKinds_;
    }

private:
    friend bool PrepareCorpusVertexStage(const CorpusVertexStage&, PreparedCorpusVertexStage&, std::string&);

    friend bool BindGuestVertexShader(std::uint32_t, const ReadMemory&, std::span<const PreparedCorpusVertexStage>, std::string&);
    bool        bind(std::span<const std::uint8_t> code, std::string& error) const;

    struct Binding;
    std::shared_ptr<Binding>   binding_;
    bool                       prepared_ = false;
    CorpusVertexStage          manifest_;
    std::vector<std::uint8_t>  metadata_, fetchTemplates_, siteKinds_;
    std::vector<std::uint32_t> fetchSlots_, linkageSlots_;
};

bool PrepareCorpusVertexStage(const CorpusVertexStage& manifest, PreparedCorpusVertexStage& prepared, std::string& error);

// CreateVertexShader passes an unpatched container in r3.
bool BindGuestVertexShader(std::uint32_t address, const ReadMemory& read, std::span<const PreparedCorpusVertexStage> corpus, std::string& error);

// Destination swizzle component of a vertex fetch; the encoding follows
// reblue-XenosRecomp XenosRecomp/shader_code.h:186 FetchDestinationSwizzle.
enum class FetchComponent : std::uint8_t
{
    X    = 0,
    Y    = 1,
    Z    = 2,
    W    = 3,
    Zero = 4,
    One  = 5,
    Keep = 7,
};

struct NativeVertexFetchControl
{
    std::uint32_t slot = 0;
    // The patch's sort moves instructions between slots. kNoRecord marks an executed vertex fetch that no record
    // names, and kNoDeclarationElement a record whose semantic the declaration lacks.
    std::uint32_t                 sourceRecord        = 0;
    std::uint32_t                 declarationElement  = 0;
    std::uint32_t                 destinationRegister = 0;
    std::array<FetchComponent, 4> destinationSwizzle{};
    bool                          predicated         = false;
    bool                          predicateCondition = false;
    bool                          mini               = false;
};

inline constexpr std::uint32_t kNoRecord = UINT32_MAX;

enum class CorpusVertexMatch : std::uint8_t
{
    ExactOriginal,
    Reconstructed,
};

struct CorpusVertexResolution
{
    bool                                  ok    = false;
    CorpusVertexMatch                     match = CorpusVertexMatch::ExactOriginal;
    std::string                           error;
    std::vector<std::string>              ambiguous;
    std::size_t                           candidate = 0;
    std::string                           id, originalDigest, effectiveDigest;
    std::vector<std::uint8_t>             code;
    std::vector<NativeVertexFetchControl> fetches;
};

std::vector<std::uint32_t> DeclaredFetchOffsets(const SolidDrawInputs& inputs);

bool ResolveCorpusVertexShader(const SolidDrawInputs& inputs, const CorpusVertexIdentity& identity, std::span<const PreparedCorpusVertexStage> corpus, std::span<const std::uint32_t> admittedOffsets, std::uint32_t stride, CorpusVertexResolution& resolution);

} // namespace rerevved::gpu::guest_d3d
