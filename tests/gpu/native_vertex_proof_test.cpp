// Which original corpus vertex stage the guest patched into a captured vertex
// shader. The catalog names each closed-family pair's vertex stage by the word
// digest of the patched words, which no corpus stage carries. For every corpus
// vertex stage C this check builds the draw the guest would have seen with C: C's
// own metadata, fetch records, templates and definitions as the identity, the
// captured words as the live code, a declaration made only of the catalog
// attributes (every consistent assignment to C's records is tried) and the pixel
// metadata of the corpus. The production resolver decides which stage the words fit;
// the replay it returns must then equal the captured words at every fetch site (up
// to the destination swizzles the patch can write), every linkage site, and the
// captured program, linkage and fetch registers. A pair is proven only when exactly
// one stage passes and no other candidate does, relative to the corpus examined.
//
// native_vertex_proof is the env-gated run on the private captures; it writes
// vertex-proofs.toml. native_vertex_proof_synthetic runs the same core on
// synthetic microcode.
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "native_corpus_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <rex/crypto/sha256.h>
#include <toml++/toml.hpp>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

namespace fs = std::filesystem;
using Bytes  = std::vector<std::uint8_t>;

constexpr std::string_view kSchema = "vertex-proofs.v1";

std::uint32_t be32(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void putBe32(Bytes& bytes, std::uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::string sha256Of(std::span<const std::uint8_t> bytes)
{
    return rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

// ---------------------------------------------------------------------------
// The core: one captured vertex shader against the corpus's vertex stages.

struct Attribute
{
    std::uint32_t fetch = 0, stride = 0, offset = 0, format = 0;
    bool          isSigned = false, normalized = false;
};

struct FileDigest
{
    std::string path, sha256;
};

// The register file of a capture: 0x5003 dwords. The vertex fetch constants
// start at 0x4800, two dwords each; dword 0 holds the constant's type in bits
// 0..1, 3 for a vertex fetch.
constexpr std::size_t kRegisterCount = 0x5003;

struct PairInput
{
    std::string family, catalog, entry, vertexDigest, pixelDigest;
    // The captured words, guest big-endian bytes.
    Bytes                  code;
    std::uint32_t          stride = 0;
    std::vector<Attribute> attributes;
    // The guest's two read-only fetch tables the patch consumes.
    Bytes swizzleTable, formatTable;
    // The pixel stage's metadata in guest layout; empty when not known.
    Bytes pixelMetadata;
    // The capture's registers; empty when the file is missing, truncated or unreadable.
    std::vector<std::uint32_t> registerFile;
    // Inputs the replay needs and the capture or corpus lacks, with the reason.
    std::vector<std::string> missing;
    std::vector<FileDigest>  files;
};

// A corpus vertex stage PrepareCorpusVertexStage refused. It cannot be replayed,
// so it is excluded only when its words differ from the captured ones outside
// every site its own corpus metadata lists.
struct UnpreparedStage
{
    std::string                id, reason;
    Bytes                      code;
    std::vector<std::uint32_t> sites;
};

struct CorpusVertexSet
{
    std::vector<PreparedCorpusVertexStage> prepared;
    std::vector<UnpreparedStage>           unprepared;
};

std::vector<std::string> examinedIds(const CorpusVertexSet& set)
{
    std::vector<std::string> ids;
    for (const auto& stage : set.prepared)
        ids.push_back(stage.manifest().id);
    for (const auto& stage : set.unprepared)
        ids.push_back(stage.id);
    std::ranges::sort(ids);
    return ids;
}

enum class Status
{
    Proven,
    Ambiguous,
    Unresolved,
    MissingInput,
};

std::string_view statusName(Status status)
{
    switch (status)
    {
        case Status::Proven:
            return "proven";
        case Status::Ambiguous:
            return "ambiguous";
        case Status::Unresolved:
            return "unresolved";
        case Status::MissingInput:
            return "missing_input";
    }
    return "unresolved";
}

struct Outcome
{
    Status                             status = Status::Unresolved;
    std::string                        reason; // overrides the status's default refusal reason
    std::string                        stage;  // the proven stage, or the one a missing input leaves unconfirmed
    CorpusVertexMatch                  match = CorpusVertexMatch::Reconstructed;
    std::vector<std::string>           ids;       // ambiguous survivors, or the stages that blocked a proof
    std::map<std::string, std::size_t> refusals;  // reason to the number of candidates refused with it
    std::map<std::string, std::string> undecided; // candidate stage to the reasons that left it undecided
    std::vector<std::string>           missing;
    std::string                        effectiveDigest;
    // What the replay was compared with at the winner.
    std::string fetchSites, linkageSites, registers;
};

// The semantic the fetch record names: usage in bits 12..15, index in bits 16..19.
std::uint32_t recordUsage(std::uint32_t record)
{
    return (record >> 12) & 15;
}

std::uint32_t recordUsageIndex(std::uint32_t record)
{
    return (record >> 16) & 15;
}

// PatchVertexFetch reads the format from bits 0..5, signed from bit 8 and
// not-normalized from bit 9. The catalog states nothing else about the
// declaration element's type, so the other bits the patch reads (6, 7 and
// 10..21) are free; `free` supplies them.
constexpr unsigned kFreeTypeBits = 14;

std::uint32_t declarationType(const Attribute& attribute, std::uint32_t free)
{
    return attribute.format | (attribute.isSigned ? 0x100U : 0U) | (attribute.normalized ? 0U : 0x200U) | ((free & 3U) << 6) | ((free >> 2) << 10);
}

constexpr std::uint32_t kPixelObject       = 0x50000000;
constexpr std::uint32_t kDeclarationObject = 0x60000000;

std::uint32_t fetchDestination(std::span<const std::uint8_t> code, std::size_t slot)
{
    return (be32(code, slot * 12) >> 12) & 63;
}

// One element of a declaration: the semantic it answers to and the catalog
// attribute that gives it its offset and type.
struct DeclaredElement
{
    std::uint32_t usage = 0, usageIndex = 0;
    int           attribute = 0;
};

using Declaration = std::vector<DeclaredElement>;

bool sameData(const Attribute& a, const Attribute& b)
{
    return a.offset == b.offset && a.format == b.format && a.isSigned == b.isSigned && a.normalized == b.normalized;
}

// What the patch writes for a record whose semantic has no element: k_8_8_8_8,
// unsigned and normalized, at offset 0.
bool isDefaultFetch(const Attribute& a)
{
    return a.offset == 0 && a.format == 6 && !a.isSigned && a.normalized;
}

std::uint32_t recordKey(std::uint32_t record)
{
    return recordUsage(record) << 4 | recordUsageIndex(record);
}

// The patch searches the declaration for each record's semantic, so a declaration
// with no element answering to any record still has elements: one is added under a
// semantic no record names.
void addDecoyIfEmpty(Declaration& declaration, const PreparedCorpusVertexStage& candidate)
{
    if (!declaration.empty())
        return;
    std::set<std::uint32_t> named;
    for (const auto record : candidate.manifest().fetchRecords)
        named.insert(recordKey(record));
    for (std::uint32_t key = 255;; --key)
        if (!named.contains(key))
        {
            declaration.push_back({ key >> 4, key & 15, 0 });
            return;
        }
}

// The declaration that gives record i the catalog attribute assignment[i], or no
// element when it is negative. Records that share a semantic share its element,
// so their assignments must agree.
Declaration declarationOf(const PreparedCorpusVertexStage& candidate, const std::vector<int>& assignment)
{
    Declaration             declaration;
    std::set<std::uint32_t> seen;
    const auto              records = candidate.manifest().fetchRecords;
    for (std::size_t index = 0; index < records.size(); ++index)
        if (assignment[index] >= 0 && seen.insert(recordKey(records[index])).second)
            declaration.push_back({ recordUsage(records[index]), recordUsageIndex(records[index]), assignment[index] });
    addDecoyIfEmpty(declaration, candidate);
    return declaration;
}

// Every declaration, built from the catalog attributes alone, under which the
// candidate's fetches could have become the captured ones. A declaration has one
// element per semantic; the patch keeps a fetch's destination register and takes
// offset, format, signedness and normalization from its element (or writes the
// default fetch without one), so a semantic's element must give each record of the
// semantic the data of a captured fetch that writes that record's destination.
// Records sharing a semantic share one element; one attribute may serve several
// semantics. Empty when some semantic has no such element or the product passes the
// cap (`overflow`).
std::vector<Declaration> candidateDeclarations(const PreparedCorpusVertexStage& candidate, const PairInput& pair, const std::vector<std::uint32_t>& fetchSlots, bool& overflow)
{
    constexpr std::size_t kLimit = 512;
    overflow                     = false;
    const auto templates         = candidate.fetchTemplates();
    const auto records           = candidate.manifest().fetchRecords;

    struct Group
    {
        std::uint32_t       key;
        std::vector<size_t> records;
        std::vector<int>    options;
    };

    std::vector<Group> groups;
    for (std::size_t index = 0; index < records.size(); ++index)
    {
        auto group = std::ranges::find(groups, recordKey(records[index]), &Group::key);
        if (group == groups.end())
            group = groups.insert(groups.end(), Group{ recordKey(records[index]), {}, {} });
        group->records.push_back(index);
    }
    const auto written = [&](std::size_t record, const auto& accepts)
    {
        const auto destination = (be32(templates, record * 12) >> 12) & 63;
        for (std::size_t j = 0; j < pair.attributes.size(); ++j)
            if (fetchDestination(pair.code, fetchSlots[j]) == destination && accepts(pair.attributes[j]))
                return true;
        return false;
    };
    for (auto& group : groups)
    {
        for (std::size_t k = 0; k < pair.attributes.size(); ++k)
            if (std::ranges::all_of(group.records, [&](std::size_t record)
                                    {
                                        return written(record, [&](const Attribute& a)
                                                       {
                                                           return sameData(a, pair.attributes[k]);
                                                       });
                                    }))
                group.options.push_back(int(k));
        if (std::ranges::all_of(group.records, [&](std::size_t record)
                                {
                                    return written(record, isDefaultFetch);
                                }))
            group.options.push_back(-1);
        if (group.options.empty())
            return {};
    }
    std::vector<Declaration> found;
    std::vector<int>         choice(groups.size(), -1);
    const auto               walk = [&](auto&& self, std::size_t index) -> void
    {
        if (overflow)
            return;
        if (index == groups.size())
        {
            if (found.size() == kLimit)
            {
                overflow = true;
                return;
            }
            Declaration declaration;
            for (std::size_t g = 0; g < groups.size(); ++g)
                if (choice[g] >= 0)
                    declaration.push_back({ groups[g].key >> 4, groups[g].key & 15, choice[g] });
            addDecoyIfEmpty(declaration, candidate);
            found.push_back(std::move(declaration));
            return;
        }
        for (const auto option : groups[index].options)
        {
            choice[index] = option;
            self(self, index + 1);
        }
    };
    walk(walk, 0);
    return found;
}

struct BuiltInputs
{
    SolidDrawInputs  inputs;
    std::vector<int> elementAttribute; // per declaration element, its catalog attribute
};

// The draw the guest would have made with `candidate` under one declaration.
BuiltInputs inputsFor(const PairInput& pair, const Declaration& declaration)
{
    BuiltInputs built;
    auto&       inputs        = built.inputs;
    inputs.arguments.stride   = pair.stride;
    inputs.vertexObject       = 0x40000000;
    inputs.declarationAddress = kDeclarationObject;
    inputs.swizzleTable       = pair.swizzleTable;
    inputs.formatTable        = pair.formatTable;
    for (const auto& item : declaration)
    {
        const auto& attribute = pair.attributes[item.attribute];
        Bytes       element(12);
        // Free type bits are all set here; the gate admits every other value.
        const auto type = declarationType(attribute, 0x3FFF);
        for (unsigned c = 0; c < 4; ++c)
        {
            element[c]     = static_cast<std::uint8_t>(attribute.offset >> (24 - c * 8));
            element[4 + c] = static_cast<std::uint8_t>(type >> (24 - c * 8));
        }
        element[9]  = static_cast<std::uint8_t>(item.usage);
        element[10] = static_cast<std::uint8_t>(item.usageIndex);
        inputs.declaration.insert(inputs.declaration.end(), element.begin(), element.end());
        built.elementAttribute.push_back(item.attribute);
    }
    if (!pair.pixelMetadata.empty())
    {
        inputs.pixelObject   = kPixelObject;
        inputs.pixelMetadata = pair.pixelMetadata;
    }
    return built;
}

CorpusVertexIdentity identityOf(const PreparedCorpusVertexStage& candidate, const Bytes& capturedCode)
{
    CorpusVertexIdentity identity;
    identity.vertexCode = capturedCode;
    identity.vertexMetadata.assign(candidate.metadata().begin(), candidate.metadata().end());
    for (const auto record : candidate.manifest().fetchRecords)
        putBe32(identity.fetchRecords, record);
    identity.fetchTemplates.assign(candidate.fetchTemplates().begin(), candidate.fetchTemplates().end());
    identity.definitions     = candidate.manifest().definitions;
    identity.definitionsRead = true;
    return identity;
}

bool sameAttribute(const NativeGameplayVertexAttribute& decoded, const Attribute& listed)
{
    return decoded.fetchConstant == listed.fetch && decoded.strideBytes == listed.stride && decoded.offsetBytes == std::int32_t(listed.offset) &&
           decoded.format == listed.format && decoded.isSigned == listed.isSigned && decoded.normalized == listed.normalized;
}

// The destination swizzle words (instruction word 1, bits 0..11) the fetch patch
// can write for one record: its template and every declaration element type that
// carries the attribute's format, signedness and normalization. The patch itself
// is run once per free-bit combination on a single-record shader; the sort and
// coalescing around it never read these bits. Empty when the patch refuses.
const std::set<std::uint32_t>& producibleSelectors(std::span<const std::uint8_t> templateWords, const Attribute& attribute, const PairInput& pair)
{
    static std::map<std::string, std::set<std::uint32_t>> cache;
    std::string                                           key(reinterpret_cast<const char*>(templateWords.data()), 12);
    key += std::format("{}.{}.{}", attribute.format, attribute.isSigned, attribute.normalized);
    key.append(reinterpret_cast<const char*>(pair.swizzleTable.data()), pair.swizzleTable.size());
    key.append(reinterpret_cast<const char*>(pair.formatTable.data()), pair.formatTable.size());
    if (const auto found = cache.find(key); found != cache.end())
        return found->second;

    SolidDrawInputs mini;
    mini.arguments.stride = 16;
    mini.vertexMetadata.assign(32, 0);
    mini.vertexMetadata[31] = 1; // one fetch record, usage 0 index 0, no flags
    mini.fetchRecords.assign(4, 0);
    mini.fetchTemplates.assign(templateWords.begin(), templateWords.begin() + 12);
    mini.declaration.assign(12, 0);
    mini.swizzleTable = pair.swizzleTable;
    mini.formatTable  = pair.formatTable;
    const Bytes                      code(12);
    const std::vector<std::uint32_t> admitted{ 0 };
    Bytes                            patched;
    std::string                      error;
    std::set<std::uint32_t>          selectors;
    for (std::uint32_t free = 0; free < (1U << kFreeTypeBits); ++free)
    {
        const auto type = declarationType(attribute, free);
        for (unsigned c = 0; c < 4; ++c)
            mini.declaration[4 + c] = static_cast<std::uint8_t>(type >> (24 - c * 8));
        if (!PatchVertexFetch(mini, code, admitted, patched, error, 16))
        {
            selectors.clear();
            break;
        }
        selectors.insert(be32(patched, 4) & 0xFFFU);
    }
    return cache.emplace(std::move(key), std::move(selectors)).first->second;
}

struct Gate
{
    std::string reason;
    std::size_t fetchEqual = 0, fetchTotal = 0, linkageEqual = 0, linkageTotal = 0;
    std::string registers;
};

// SQ_PROGRAM_CNTL, SQ_CONTEXT_MISC and the interpolator word the fold writes for
// this candidate and pixel metadata. Empty on success, else what happened.
std::string foldedRegisters(const PreparedCorpusVertexStage& stage, const PairInput& pair, std::array<std::uint32_t, 3>& folded)
{
    SolidDrawInputs inputs;
    inputs.vertexMetadata.assign(stage.metadata().begin(), stage.metadata().end());
    inputs.pixelMetadata = pair.pixelMetadata;
    inputs.state.assign(0x3500, 0);
    Bytes       code = stage.manifest().code, state;
    std::string error;
    if (!FoldSolidShaderMetadata(inputs, code, state, error))
        return "fold refused: " + error;
    folded = { be32(state, 0x2920), be32(state, 0x2924), be32(state, 0x2928) };
    return {};
}

// A replay is accepted only when the captured words equal the words the modeled
// patch writes: every fetch site up to the destination swizzles the patch can
// produce, every linkage site exactly, and the program, linkage and fetch
// registers the capture holds. Without pixel metadata the linkage and the
// registers cannot be replayed; the pair then stays a missing input.
Gate gateResolution(const PreparedCorpusVertexStage& stage, const CorpusVertexResolution& resolution, const BuiltInputs& built, const PairInput& pair)
{
    Gate        gate;
    const auto& replay    = resolution.code;
    const auto  slotEqual = [&](std::size_t slot)
    {
        return std::equal(replay.begin() + std::ptrdiff_t(slot) * 12, replay.begin() + std::ptrdiff_t(slot) * 12 + 12, pair.code.begin() + std::ptrdiff_t(slot) * 12);
    };
    const auto fail = [&](const char* reason)
    {
        if (gate.reason.empty())
            gate.reason = reason;
    };
    gate.fetchTotal = stage.fetchSlots().size();
    for (const auto slot : stage.fetchSlots())
    {
        const auto at      = std::size_t(slot) * 12;
        const auto control = std::ranges::find(resolution.fetches, slot, &NativeVertexFetchControl::slot);
        if (control == resolution.fetches.end() || control->declarationElement == kNoDeclarationElement)
        {
            // The default fetch and a site no vertex fetch executes have no free selector.
            if (slotEqual(slot))
                ++gate.fetchEqual;
            else
                fail("fetch_site_mismatch");
            continue;
        }
        if (control->sourceRecord == kNoRecord || control->sourceRecord >= stage.manifest().fetchRecords.size() || control->declarationElement >= built.elementAttribute.size())
        {
            fail("fetch_swizzle_unmodeled");
            continue;
        }
        const auto& allowed = producibleSelectors(stage.fetchTemplates().subspan(std::size_t(control->sourceRecord) * 12, 12), pair.attributes[built.elementAttribute[control->declarationElement]], pair);
        if (allowed.empty())
            fail("fetch_swizzle_unmodeled");
        else if (be32(replay, at) != be32(pair.code, at) || be32(replay, at + 8) != be32(pair.code, at + 8) || (be32(replay, at + 4) & ~0xFFFU) != (be32(pair.code, at + 4) & ~0xFFFU))
            fail("fetch_site_mismatch");
        else if (!allowed.contains(be32(pair.code, at + 4) & 0xFFFU))
            fail("fetch_swizzle_not_producible");
        else
            ++gate.fetchEqual;
    }

    if (pair.pixelMetadata.empty())
    {
        gate.registers = "not replayed";
        return gate;
    }
    gate.linkageTotal = stage.linkageSlots().size();
    for (const auto slot : stage.linkageSlots())
        if (slotEqual(slot))
            ++gate.linkageEqual;
    if (gate.linkageEqual != gate.linkageTotal)
        fail("linkage_site_mismatch");

    std::array<std::uint32_t, 3> folded{};
    if (const auto error = foldedRegisters(stage, pair, folded); !error.empty())
    {
        gate.registers = error;
        fail("register_conflict");
    }
    else if (folded != std::array<std::uint32_t, 3>{ pair.registerFile[0x2180], pair.registerFile[0x2181], pair.registerFile[0x2182] })
    {
        gate.registers = std::format("differ: folded {:08x} {:08x} {:08x}, captured {:08x} {:08x} {:08x}", folded[0], folded[1], folded[2], pair.registerFile[0x2180], pair.registerFile[0x2181], pair.registerFile[0x2182]);
        fail("register_conflict");
    }
    else
        gate.registers = "agree";
    // Every full fetch names a constant the capture holds as a vertex fetch constant.
    for (const auto& control : resolution.fetches)
    {
        if (control.mini)
            continue;
        const auto w0       = be32(replay, std::size_t(control.slot) * 12);
        const auto constant = ((w0 >> 20) & 31) * 3 + ((w0 >> 25) & 3);
        // As the draw path reads it: a vertex type, endian 2 and a nonzero size in dwords.
        const auto low = pair.registerFile[0x4800 + constant * 2], high = pair.registerFile[0x4800 + constant * 2 + 1];
        if ((low & 3) != 3 || (high & 3) != 2 || ((high >> 2) & 0xFFFFFF) == 0)
        {
            gate.registers += std::format("; fetch constant {} is not a usable vertex constant", constant);
            fail("fetch_constant_conflict");
        }
    }
    return gate;
}

bool identityLevel(const std::string& reason)
{
    return reason == "no_corpus_candidate" || reason == "mutation_outside_patch_site" || reason == "ambiguous_candidates" || reason.starts_with("vertex_") ||
           reason == "corpus_stage_unprepared";
}

// Whether an unprepared stage could be what the guest patched into the captured
// words: the same size, and the captured words equal its own outside every site its
// corpus metadata lists.
bool unpreparedViable(const UnpreparedStage& stage, const Bytes& captured)
{
    if (stage.code.size() != captured.size())
        return false;
    std::set<std::uint32_t> sites(stage.sites.begin(), stage.sites.end());
    for (std::size_t slot = 0; slot * 12 < captured.size(); ++slot)
        if (!sites.contains(std::uint32_t(slot)) && !std::equal(captured.begin() + std::ptrdiff_t(slot) * 12, captured.begin() + std::ptrdiff_t(slot) * 12 + 12, stage.code.begin() + std::ptrdiff_t(slot) * 12))
            return false;
    return true;
}

// A pair is proven when exactly one candidate stage resolves under some consistent
// declaration and passes the gate, and every other candidate is definitively
// eliminated: its identity does not match, its words differ outside its own patch
// sites, or its replay misses the capture under every consistent declaration. A
// candidate the adapter refuses, or whose swizzles the model cannot enumerate, is
// undecided, and an undecided candidate refuses the pair. The proof is relative to
// the corpus the set holds.
Outcome proveVertex(const CorpusVertexSet& set, const PairInput& pair)
{
    Outcome outcome;
    outcome.missing         = pair.missing;
    const auto missingInput = [&](std::string reason)
    {
        outcome.status = Status::MissingInput;
        outcome.missing.push_back(std::move(reason));
        return outcome;
    };
    if (pair.code.empty() || pair.code.size() % 12 != 0)
        return missingInput("captured vertex words");
    if (pair.attributes.empty() || !pair.stride)
        return missingInput("catalog attributes and stride");
    if (pair.swizzleTable.size() != 16 || pair.formatTable.size() != 64)
        return missingInput("fetch swizzle and format tables");
    if (pair.registerFile.size() != kRegisterCount)
        return missingInput("captured register file is missing, truncated or unreadable");

    std::vector<NativeGameplayVertexAttribute> decoded;
    std::vector<std::uint32_t>                 fetchSlots;
    if (!DecodeShaderVertexFetches(pair.code, decoded, nullptr, &fetchSlots))
        return missingInput("captured vertex fetches decode");
    if (!std::ranges::equal(decoded, pair.attributes, sameAttribute))
        return missingInput("catalog attributes disagree with the captured words");

    struct Win
    {
        std::size_t            candidate;
        CorpusVertexResolution resolution;
        Gate                   gate;
    };

    std::map<std::string, Win> winners;
    std::set<std::string>      ambiguous, viable;
    bool                       unbounded = false;
    for (const auto& stage : set.unprepared)
    {
        if (unpreparedViable(stage, pair.code))
            viable.insert(stage.id);
        else
            ++outcome.refusals["unprepared_excluded"];
    }
    if (!viable.empty())
        outcome.refusals["unprepared_candidate_viable"] = viable.size();

    const std::span<const PreparedCorpusVertexStage> corpus = set.prepared;
    for (std::size_t index = 0; index < corpus.size(); ++index)
    {
        const auto& candidate    = corpus[index];
        const auto& id           = candidate.manifest().id;
        bool        overflow     = false;
        auto        declarations = candidateDeclarations(candidate, pair, fetchSlots, overflow);
        if (overflow)
        {
            unbounded = true;
            ++outcome.refusals["declaration_assignments_unbounded"];
            continue;
        }
        // Without a consistent declaration the candidate cannot be the capture, but
        // the identity checks still run once, on a declaration that answers to nothing.
        const bool noDeclaration = declarations.empty();
        if (noDeclaration)
        {
            Declaration decoy;
            addDecoyIfEmpty(decoy, candidate);
            declarations.push_back(std::move(decoy));
        }
        const auto            identity = identityOf(candidate, pair.code);
        bool                  passed   = false;
        std::string           definitive, gateFailure;
        std::set<std::string> undecidedReasons;
        std::size_t           bestScore = 0;
        for (const auto& declaration : declarations)
        {
            const auto             built = inputsFor(pair, declaration);
            CorpusVertexResolution resolution;
            const auto             offsets = DeclaredFetchOffsets(built.inputs);
            const bool             ok      = ResolveCorpusVertexShader(built.inputs, identity, corpus, offsets, pair.stride, resolution);
            if (ok && resolution.ok)
            {
                if (resolution.id != id)
                {
                    // The words fit another stage of this identity, not this one.
                    definitive = "resolved_other_stage";
                    break;
                }
                if (noDeclaration)
                {
                    gateFailure = "no_consistent_declaration";
                    break;
                }
                const auto gate = gateResolution(corpus[resolution.candidate], resolution, built, pair);
                if (gate.reason.empty())
                {
                    passed = true;
                    winners.try_emplace(id, Win{ resolution.candidate, resolution, gate });
                    break;
                }
                if (gate.reason == "fetch_swizzle_unmodeled")
                    undecidedReasons.insert(gate.reason);
                else
                {
                    // Report the declaration whose replay came closest to the capture.
                    const auto score = gate.fetchEqual * 1000 + gate.linkageEqual + 1;
                    if (score > bestScore)
                    {
                        bestScore   = score;
                        gateFailure = gate.reason;
                    }
                }
                continue;
            }
            const auto& reason = resolution.error.empty() ? std::string("unnamed_refusal") : resolution.error;
            for (const auto& other : resolution.ambiguous)
                ambiguous.insert(other);
            if (identityLevel(reason))
            {
                definitive = reason; // the identity checks come first: no declaration changes them
                break;
            }
            undecidedReasons.insert(reason);
        }
        if (passed)
            continue;
        if (!definitive.empty())
            ++outcome.refusals[definitive];
        else if (!undecidedReasons.empty())
        {
            std::string joined;
            for (const auto& reason : undecidedReasons)
                joined += (joined.empty() ? "" : "+") + reason;
            outcome.undecided[id] = joined;
            ++outcome.refusals["undecided:" + joined];
        }
        else
            ++outcome.refusals[gateFailure.empty() ? "unnamed_refusal" : gateFailure];
    }

    std::set<std::string> ids = ambiguous;
    for (const auto& [id, win] : winners)
        ids.insert(id);
    if (ids.size() > 1)
    {
        outcome.status = Status::Ambiguous;
        outcome.ids.assign(ids.begin(), ids.end());
        return outcome;
    }
    if (!winners.empty())
        outcome.stage = winners.begin()->first;
    if (!viable.empty() || unbounded || !outcome.undecided.empty() || winners.empty())
    {
        outcome.status = Status::Unresolved;
        if (!viable.empty())
        {
            outcome.reason = "unprepared_candidate_viable";
            outcome.ids.assign(viable.begin(), viable.end());
        }
        else if (unbounded)
            outcome.reason = "declaration_assignments_unbounded";
        else if (!outcome.undecided.empty())
        {
            outcome.reason = "candidate_undecided";
            for (const auto& [id, reason] : outcome.undecided)
                outcome.ids.push_back(id);
        }
        return outcome;
    }
    const auto& winner      = winners.begin()->second;
    outcome.match           = winner.resolution.match;
    outcome.effectiveDigest = winner.resolution.effectiveDigest;
    outcome.fetchSites      = std::format("{} of {}", winner.gate.fetchEqual, winner.gate.fetchTotal);
    outcome.linkageSites    = pair.pixelMetadata.empty() ? "not replayed" : std::format("{} of {}", winner.gate.linkageEqual, winner.gate.linkageTotal);
    outcome.registers       = winner.gate.registers;
    outcome.status          = outcome.missing.empty() ? Status::Proven : Status::MissingInput;
    return outcome;
}

// ---------------------------------------------------------------------------
// vertex-proofs.toml

std::string tomlString(std::string_view text)
{
    std::string out = "\"";
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
            out += '\\';
        out += (c >= 0x20 && c < 0x7F) ? c : '?';
    }
    return out + "\"";
}

std::string tomlStrings(const std::vector<std::string>& items)
{
    std::string out = "[";
    for (std::size_t index = 0; index < items.size(); ++index)
        out += (index ? ", " : "") + tomlString(items[index]);
    return out + "]";
}

std::string refusalDetail(const Outcome& outcome)
{
    std::string text;
    for (const auto& [reason, count] : outcome.refusals)
        text += std::format("{}{}={}", text.empty() ? "" : ", ", reason, count);
    std::string undecided;
    for (const auto& [id, reason] : outcome.undecided)
        undecided += std::format("{}{}={}", undecided.empty() ? "" : ", ", id.substr(0, 16), reason);
    if (!undecided.empty())
        text += (text.empty() ? "" : "; ") + std::string("undecided: ") + undecided;
    return text;
}

struct ProofEntry
{
    PairInput pair;
    Outcome   outcome;
};

std::string renderProofs(std::string_view corpusDigest, std::string_view packDigest, const CorpusVertexSet& set, const std::vector<ProofEntry>& entries)
{
    std::string text = std::format("schema = {}\ncorpus_sha256 = {}\npack_digest = {}\nvertex_stages = [\n", tomlString(kSchema), tomlString(corpusDigest), tomlString(packDigest));
    for (const auto& id : examinedIds(set))
        text += "  " + tomlString(id) + ",\n";
    text += "]\nunprepared_stages = [\n";
    for (const auto& stage : set.unprepared)
        text += "  " + tomlString(stage.id) + ",\n";
    text += "]\n";
    for (const auto& [pair, outcome] : entries)
    {
        text += std::format("\n[[proofs]]\nfamily = {}\ncatalog = {}\nentry = {}\ncatalog_vertex_sha256 = {}\ncatalog_pixel_sha256 = {}\nstatus = {}\n", tomlString(pair.family), tomlString(pair.catalog), tomlString(pair.entry), tomlString(pair.vertexDigest), tomlString(pair.pixelDigest), tomlString(statusName(outcome.status)));
        if (outcome.status == Status::Proven)
            text += std::format("stage = {}\nmatch = {}\n", tomlString(outcome.stage), tomlString(outcome.match == CorpusVertexMatch::ExactOriginal ? "ExactOriginal" : "Reconstructed"));
        else
        {
            const auto reason = !outcome.reason.empty() ? outcome.reason : outcome.status == Status::MissingInput ? "missing_input"
                                                                       : outcome.status == Status::Ambiguous      ? "ambiguous_candidates"
                                                                                                                  : "no_resolving_candidate";
            text += std::format("reason = {}\n", tomlString(reason));
            std::string detail = refusalDetail(outcome);
            if (!outcome.missing.empty())
            {
                std::string joined;
                for (const auto& item : outcome.missing)
                    joined += (joined.empty() ? "" : "; ") + item;
                detail = (detail.empty() ? "" : detail + "; ") + "missing: " + joined;
            }
            text += std::format("detail = {}\n", tomlString(detail));
            if (!outcome.stage.empty())
                text += std::format("unconfirmed_stage = {}\n", tomlString(outcome.stage));
            if (!outcome.ids.empty())
                text += std::format("candidates = {}\n", tomlStrings(outcome.ids));
        }
        if (!outcome.effectiveDigest.empty())
            text += std::format("effective_vertex_sha256 = {}\nevidence_fetch_sites = {}\nevidence_linkage_sites = {}\nevidence_registers = {}\n", tomlString(outcome.effectiveDigest), tomlString(outcome.fetchSites), tomlString(outcome.linkageSites), tomlString(outcome.registers));
        text += "files = [\n";
        for (const auto& file : pair.files)
            text += std::format("  {{ path = {}, sha256 = {} }},\n", tomlString(file.path), tomlString(file.sha256));
        text += "]\n";
    }
    return text;
}

// ---------------------------------------------------------------------------
// Private-data side: the families file, the corpus, the catalog and the captures.

class Json
{
public:
    enum class Kind
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object,
    };

    Kind                                      kind    = Kind::Null;
    std::int64_t                              integer = 0;
    std::string                               text;
    std::vector<Json>                         items;
    std::vector<std::pair<std::string, Json>> members;

    const Json* find(std::string_view key) const
    {
        for (const auto& [name, value] : members)
            if (name == key)
                return &value;
        return nullptr;
    }

    const Json& at(std::string_view key) const
    {
        if (const auto* value = find(key))
            return *value;
        throw std::runtime_error("json: missing " + std::string(key));
    }

    std::string str(std::string_view key) const
    {
        const auto& value = at(key);
        if (value.kind != Kind::String)
            throw std::runtime_error("json: not a string: " + std::string(key));
        return value.text;
    }
};

class JsonReader
{
public:
    explicit JsonReader(std::string_view source)
    : source_(source)
    {
    }

    Json read()
    {
        auto value = parse();
        skip();
        if (at_ != source_.size())
            throw std::runtime_error("json: trailing data");
        return value;
    }

private:
    void skip()
    {
        while (at_ < source_.size() && (source_[at_] == ' ' || source_[at_] == '\n' || source_[at_] == '\r' || source_[at_] == '\t'))
            ++at_;
    }

    void expect(char c)
    {
        skip();
        if (at_ >= source_.size() || source_[at_] != c)
            throw std::runtime_error(std::string("json: expected ") + c);
        ++at_;
    }

    std::string string()
    {
        expect('"');
        std::string out;
        while (at_ < source_.size() && source_[at_] != '"')
        {
            char c = source_[at_++];
            if (c == '\\')
            {
                if (at_ >= source_.size())
                    break;
                c = source_[at_++];
                switch (c)
                {
                    case 'n':
                        c = '\n';
                        break;
                    case 't':
                        c = '\t';
                        break;
                    case 'r':
                        c = '\r';
                        break;
                    case 'u':
                        if (at_ + 4 > source_.size())
                            throw std::runtime_error("json: bad escape");
                        c = static_cast<char>(std::stoi(std::string(source_.substr(at_, 4)), nullptr, 16));
                        at_ += 4;
                        break;
                    default:
                        break;
                }
            }
            out += c;
        }
        expect('"');
        return out;
    }

    Json parse()
    {
        skip();
        if (at_ >= source_.size())
            throw std::runtime_error(std::format("json: unexpected end at {}", at_));
        Json       value;
        const char c = source_[at_];
        if (c == '{')
        {
            ++at_;
            value.kind = Json::Kind::Object;
            skip();
            if (source_[at_] == '}')
            {
                ++at_;
                return value;
            }
            for (;;)
            {
                auto key = string();
                expect(':');
                value.members.emplace_back(std::move(key), parse());
                skip();
                if (at_ < source_.size() && source_[at_] == ',')
                {
                    ++at_;
                    continue;
                }
                expect('}');
                return value;
            }
        }
        if (c == '[')
        {
            ++at_;
            value.kind = Json::Kind::Array;
            skip();
            if (source_[at_] == ']')
            {
                ++at_;
                return value;
            }
            for (;;)
            {
                value.items.push_back(parse());
                skip();
                if (at_ < source_.size() && source_[at_] == ',')
                {
                    ++at_;
                    continue;
                }
                expect(']');
                return value;
            }
        }
        if (c == '"')
        {
            value.kind = Json::Kind::String;
            value.text = string();
            return value;
        }
        for (const auto word : { std::string_view("true"), std::string_view("false"), std::string_view("null") })
            if (source_.substr(at_, word.size()) == word)
            {
                at_ += word.size();
                value.kind    = word == "null" ? Json::Kind::Null : Json::Kind::Bool;
                value.integer = word == "true";
                return value;
            }
        const auto start = at_;
        while (at_ < source_.size() && std::string_view("+-0123456789.eE").find(source_[at_]) != std::string_view::npos)
            ++at_;
        if (start == at_)
            throw std::runtime_error(std::format("json: unexpected character at {}", at_));
        value.kind    = Json::Kind::Number;
        value.integer = static_cast<std::int64_t>(std::stod(std::string(source_.substr(start, at_ - start))));
        return value;
    }

    std::string_view source_;
    std::size_t      at_ = 0;
};

Bytes readFile(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}

std::string readText(const fs::path& path)
{
    const auto bytes = readFile(path);
    return { bytes.begin(), bytes.end() };
}

struct PixelRecord
{
    std::string id;
    Bytes       metadata; // guest layout
    std::string problem;
};

// The corpus's pixel stage records by word digest. A digest two stages share has
// no single metadata.
std::map<std::string, std::vector<PixelRecord>> pixelRecords(const Json& corpus)
{
    std::map<std::string, std::vector<PixelRecord>> records;
    for (const auto& stage : corpus.at("stages").items)
    {
        if (stage.str("stage") != "ps")
            continue;
        PixelRecord record;
        record.id            = stage.str("identity");
        const auto& metadata = stage.at("metadata");
        const auto& header   = metadata.at("header").items;
        const auto& inputs   = metadata.at("interpolators").items;
        // Word 0 is the code's offset in its resource, which no fold reads.
        putBe32(record.metadata, 0);
        for (const auto& word : header)
            putBe32(record.metadata, std::uint32_t(word.integer));
        if (header.size() != 7 || inputs.size() != ((std::uint32_t(header[4].integer) >> 5) & 31))
            record.problem = "the corpus record's header and interpolator count disagree";
        for (const auto& input : inputs)
            putBe32(record.metadata, std::uint32_t(input.at("word").integer));
        records[stage.str("microcode_word_sha256")].push_back(std::move(record));
    }
    return records;
}

struct CaptureDir
{
    fs::path    path;
    std::string vertexHash, pixelHash;
};

std::vector<CaptureDir> indexCaptures(const fs::path& sources)
{
    std::vector<CaptureDir> found;
    std::vector<fs::path>   roots;
    for (const auto& entry : fs::directory_iterator(sources))
        if (entry.is_directory())
        {
            roots.push_back(entry.path());
            for (const auto& child : fs::directory_iterator(entry.path()))
                if (child.is_directory())
                    roots.push_back(child.path());
        }
    std::ranges::sort(roots);
    for (const auto& root : roots)
    {
        if (!fs::is_regular_file(root / "shader-recipe.json") || !fs::is_regular_file(root / "vs.ucode.be.bin"))
            continue;
        try
        {
            const auto recipe = JsonReader(readText(root / "shader-recipe.json")).read();
            CaptureDir dir{ root, {}, {} };
            for (const auto& shader : recipe.at("shaders").items)
                (shader.str("stage") == "vs" ? dir.vertexHash : dir.pixelHash) = shader.str("hash");
            found.push_back(std::move(dir));
        }
        catch (const std::exception&)
        {
        }
    }
    return found;
}

std::string relativeName(const fs::path& root, const fs::path& path)
{
    return fs::relative(path, root).generic_string();
}

void addFile(const fs::path& root, const fs::path& path, const Bytes& bytes, std::vector<FileDigest>& files)
{
    files.push_back({ relativeName(root, path), sha256Of(bytes) });
}

Attribute attributeOf(const toml::table& table)
{
    Attribute attribute;
    attribute.fetch      = table["fetch"].value_or(0U);
    attribute.stride     = table["stride_bytes"].value_or(0U);
    attribute.offset     = table["offset_bytes"].value_or(0U);
    attribute.format     = table["format"].value_or(0U);
    attribute.isSigned   = table["signed"].value_or(false);
    attribute.normalized = table["normalized"].value_or(false);
    return attribute;
}

bool sameAttributes(const std::vector<Attribute>& a, const std::vector<Attribute>& b)
{
    return std::ranges::equal(a, b, [](const Attribute& x, const Attribute& y)
                              {
                                  return x.fetch == y.fetch && x.stride == y.stride && x.offset == y.offset && x.format == y.format && x.isSigned == y.isSigned && x.normalized == y.normalized;
                              });
}

struct PrivateTables
{
    Bytes                   swizzle, format;
    std::vector<FileDigest> files;
    std::string             problem;
    fs::path                adapter; // the one guest-adapter capture holding them
};

// The two tables are title constants; the guest-adapter capture holds copies.
PrivateTables loadTables(const fs::path& root)
{
    PrivateTables         tables;
    std::vector<fs::path> directories;
    for (const auto& entry : fs::directory_iterator(root / "sources"))
        if (entry.is_directory() && fs::is_regular_file(entry.path() / "adapter" / "format-table.bin") && fs::is_regular_file(entry.path() / "adapter" / "swizzle-table.be.bin"))
            directories.push_back(entry.path() / "adapter");
    if (directories.size() != 1)
    {
        tables.problem = std::format("{} guest-adapter captures hold the fetch tables, expected one", directories.size());
        return tables;
    }
    tables.swizzle = readFile(directories[0] / "swizzle-table.be.bin");
    tables.format  = readFile(directories[0] / "format-table.bin");
    tables.adapter = directories[0];
    addFile(root, directories[0] / "swizzle-table.be.bin", tables.swizzle, tables.files);
    addFile(root, directories[0] / "format-table.bin", tables.format, tables.files);
    return tables;
}

// The panel adapter pair has no shaders.toml; its inputs are the guest-adapter
// capture's own files, read as solid_draw_adapter.cpp reads them. Whatever the
// capture lacks or contradicts is recorded as missing, never replaced.
void loadAdapterInputs(const fs::path& root, const fs::path& capture, PairInput& pair)
{
    const auto runtime = root / "runtime" / pair.catalog / pair.entry;
    const auto before  = pair.missing.size();
    const auto fail    = [&](std::string reason)
    {
        pair.missing.push_back(std::move(reason));
    };
    const auto read = [&](const fs::path& directory, const char* name, std::size_t size = 0) -> Bytes
    {
        const auto path = directory / name;
        if (!fs::is_regular_file(path))
        {
            fail(std::format("{} is missing", relativeName(root, path)));
            return {};
        }
        auto bytes = readFile(path);
        addFile(root, path, bytes, pair.files);
        if (bytes.empty() || (size && bytes.size() != size))
            fail(std::format("{} has {} bytes{}", relativeName(root, path), bytes.size(), size ? std::format(", expected {}", size) : ""));
        return bytes;
    };
    const auto code = read(capture, "vs-patched.be.bin"), source = read(capture, "vs-source.be.bin"), pixel = read(capture, "ps.be.bin");
    const auto declaration = read(capture, "declaration.be.bin"), records = read(capture, "fetch-records.be.bin"), vertices = read(capture, "vertices.be.bin");
    // The draw-time state: the shadow after the fold, which is what GuestDrawRegisters reads.
    const auto state  = read(capture, "effective-state.be.bin", 0x3500);
    const auto recipe = read(capture, "recipe.toml");
    // Optional in the loader (1163), so only a present header is read.
    const auto header = fs::is_regular_file(capture / "declaration-header.be.bin") ? read(capture, "declaration-header.be.bin", 52) : Bytes{};
    if (pair.missing.size() != before)
        return;

    for (const auto* name : { "vs-patched.be.bin", "ps.be.bin", "effective-state.be.bin" })
    {
        const auto copy = read(runtime, name);
        if (pair.missing.size() == before && copy != readFile(capture / name))
            fail(std::format("the runtime {} differs from the capture's", name));
    }
    if (code.size() % 12 != 0 || code.size() != source.size())
        fail("vs-patched.be.bin is not whole instruction slots of the size of vs-source.be.bin");
    else if (IndexedBufferMicrocodeWordDigest(code) != pair.vertexDigest)
        fail("the capture's vertex words are not the pair's");
    if (pixel.size() % 12 != 0 || IndexedBufferMicrocodeWordDigest(pixel) != pair.pixelDigest)
        fail("the capture's pixel words are not the pair's");
    if (pair.missing.size() != before)
        return;

    // LoadSolidDrawInputs (solid_draw_adapter.cpp:1128-1143) refuses a recipe over 4096 bytes, any
    // schema but 1, one not taken before the original, or one lacking a field; PatchVertexFetch
    // (446) refuses variant != 0; the builder (1001) refuses an unaligned source vertex address.
    // The builder's caller, primitive, stride 8 and count checks (982-987) are not mirrored.
    toml::table table;
    bool        parsed = recipe.size() <= 4096;
    try
    {
        if (parsed)
            table = toml::parse(std::string_view(reinterpret_cast<const char*>(recipe.data()), recipe.size()));
    }
    catch (const toml::parse_error&)
    {
        parsed = false;
    }
    if (!parsed || table["adapter_schema"].value_or(0) != 1 || !table["before_original"].value_or(false))
    {
        fail("recipe.toml is over 4096 bytes, unparsable, not adapter_schema 1 or not taken before the original");
        return;
    }
    for (const auto* key : { "graphics", "primitive", "minimum_vertex", "vertex_count", "index_count", "source_indices", "index_format", "source_vertices", "stride", "caller", "vertex_object", "pixel_object", "declaration", "variant" })
        if (!table[key].value<std::uint32_t>())
        {
            fail(std::format("recipe.toml lacks {}", key));
            return;
        }
    const auto stride = *table["stride"].value<std::uint32_t>(), vertexCount = *table["vertex_count"].value<std::uint32_t>(), sourceVertices = *table["source_vertices"].value<std::uint32_t>();
    if (*table["variant"].value<std::uint32_t>() != 0 || (sourceVertices & 3))
    {
        fail("recipe.toml names a shader variant other than 0 or an unaligned source vertex address");
        return;
    }
    const auto elements = declaration.size() / 12, count = records.size() / 4;
    // The patch needs a dword stride up to 0xFF dwords, whole elements and records.
    if (!stride || stride % 4 || stride / 4 > 0xFF || declaration.size() % 12 || !elements || elements > 32 || records.size() % 4 || !count || count > 32)
        fail("the declaration, fetch records or stride are not in the adapter's extents");
    // ReadSolidDrawInputs (356-360) takes the element count from header word 24; the loader (1163) treats the header as optional.
    else if (!header.empty() && std::uint64_t(be32(header, 24)) * 12 != declaration.size())
        fail("declaration-header.be.bin counts a different number of elements than declaration.be.bin holds");
    else if (vertices.size() != std::uint64_t(vertexCount) * stride)
        fail("vertices.be.bin is not vertex_count times stride bytes");
    // A flagged record sorts or coalesces the fetches, so a record's slot no longer holds its fetch.
    else if (std::ranges::any_of(std::views::iota(std::size_t(0), count), [&](std::size_t i)
                                 {
                                     return (be32(records, i * 4) & 0x300000) != 0;
                                 }))
        fail("a fetch record reorders the fetches, so the declared attribute order is not derivable");
    if (pair.missing.size() != before)
        return;

    // The order is the unpatched shader's fetch order; the patched words are not read for it.
    std::vector<std::uint32_t>                 slots;
    std::vector<NativeGameplayVertexAttribute> unpatched;
    if (!DecodeShaderVertexFetches(source, unpatched, nullptr, &slots) || slots.size() != count)
    {
        fail("the unpatched vertex fetches do not decode to one fetch per record");
        return;
    }
    // PatchVertexFetch (solid_draw_adapter.cpp:620-624) writes record i's fetch to slot record & 0xFFF.
    // Each field comes from the element answering to the record's semantic, or the default fetch.
    for (const auto slot : slots)
    {
        std::size_t at = 0, named = 0;
        for (std::size_t i = 0; i < count; ++i)
            if ((be32(records, i * 4) & 0xFFF) == slot)
                at = i, ++named;
        if (named != 1)
        {
            fail("a fetch slot of the unpatched words is not named by exactly one record");
            return;
        }
        const auto record  = be32(records, at * 4);
        auto       element = std::size_t(0);
        while (element < elements && (declaration[element * 12 + 9] != recordUsage(record) || declaration[element * 12 + 10] != recordUsageIndex(record)))
            ++element;
        if (element == elements)
        {
            pair.attributes.push_back({ 95, stride, 0, 6, false, true });
            continue;
        }
        const auto offsetWord = be32(declaration, element * 12), type = be32(declaration, element * 12 + 4);
        const auto offset = offsetWord & 0xFFFF;
        if (offsetWord >> 16 || offset % 4 || offset >= stride)
        {
            fail("a declaration element uses another stream or an offset the fetch cannot hold");
            return;
        }
        pair.attributes.push_back({ 95, stride, offset, type & 0x3F, (type & 0x100) != 0, (type & 0x200) == 0 });
    }
    // The patched words are only the proof's input: copied, digested and size-checked above.
    pair.code   = code;
    pair.stride = stride;
    try
    {
        pair.registerFile = GuestDrawRegisters(state);
    }
    catch (const std::exception&)
    {
        fail("effective-state.be.bin does not give the draw registers");
        return;
    }
    // The UP draw's fetch constant 95, as solid_draw_adapter.cpp builds it from the source vertices.
    const auto raw            = sourceVertices;
    pair.registerFile[0x48BE] = ((raw & 0x1FFFFFFFU) + (((raw >> 20) + 512) & 0x1000U)) | 3U;
    pair.registerFile[0x48BF] = std::uint32_t(vertices.size()) | 0x10000002U;
}

void attachPixelMetadata(PairInput& pair, const std::map<std::string, std::vector<PixelRecord>>& pixels)
{
    const auto records = pixels.find(pair.pixelDigest);
    if (records == pixels.end())
        pair.missing.push_back("the pixel stage is not in the corpus: no pixel metadata");
    else if (records->second.size() != 1)
        pair.missing.push_back("the pixel digest names more than one corpus stage: no single pixel metadata");
    else if (!records->second.front().problem.empty())
        pair.missing.push_back(records->second.front().problem);
    else
        pair.pixelMetadata = records->second.front().metadata;
}

PairInput loadPair(const fs::path& root, const std::vector<CaptureDir>& captures, const PrivateTables& tables, const std::map<std::string, std::vector<PixelRecord>>& pixels, std::string family, const Json& item)
{
    PairInput pair;
    pair.family            = std::move(family);
    pair.catalog           = item.str("catalog");
    pair.entry             = item.str("entry");
    pair.vertexDigest      = item.str("vertex");
    const auto pixelDigest = item.str("pixel");
    pair.pixelDigest       = pixelDigest;
    pair.files             = tables.files;
    if (!tables.problem.empty())
        pair.missing.push_back(tables.problem);
    pair.swizzleTable = tables.swizzle;
    pair.formatTable  = tables.format;

    const auto catalogPath = root / "runtime" / pair.catalog / "shaders.toml";
    if (!fs::is_regular_file(catalogPath))
    {
        if (pair.catalog == "panel" && pair.entry == "adapter" && !tables.adapter.empty())
        {
            loadAdapterInputs(root, tables.adapter, pair);
            attachPixelMetadata(pair, pixels);
            return pair;
        }
        pair.missing.push_back("the catalog has no shaders.toml for " + pair.catalog);
        return pair;
    }
    const auto catalogBytes = readFile(catalogPath);
    addFile(root, catalogPath, catalogBytes, pair.files);
    toml::table catalog;
    try
    {
        catalog = toml::parse(std::string_view(reinterpret_cast<const char*>(catalogBytes.data()), catalogBytes.size()));
    }
    catch (const toml::parse_error& failure)
    {
        pair.missing.push_back("catalog parse: " + std::string(failure.description()));
        return pair;
    }
    std::vector<std::vector<Attribute>> listings;
    std::string                         vertexHash, pixelHash;
    if (const auto* shaders = catalog["shaders"].as_array())
        for (const auto& node : *shaders)
        {
            const auto* table = node.as_table();
            if (!table || (*table)["vertex_word_sha256"].value_or(std::string()) != pair.vertexDigest || (*table)["pixel_word_sha256"].value_or(std::string()) != pixelDigest)
                continue;
            vertexHash = (*table)["vertex_hash"].value_or(std::string());
            pixelHash  = (*table)["pixel_hash"].value_or(std::string());
            std::vector<Attribute> attributes;
            if (const auto* list = (*table)["attributes"].as_array())
                for (const auto& attribute : *list)
                    if (const auto* fields = attribute.as_table())
                        attributes.push_back(attributeOf(*fields));
            listings.push_back(std::move(attributes));
        }
    if (listings.empty())
    {
        pair.missing.push_back("no catalog entry carries the pair's word digests");
        return pair;
    }
    for (const auto& listing : listings)
        if (!sameAttributes(listing, listings.front()))
        {
            pair.missing.push_back("catalog entries of the pair list different attributes");
            return pair;
        }
    pair.attributes = listings.front();
    if (pair.attributes.empty() || std::ranges::any_of(pair.attributes, [&](const Attribute& a)
                                                       {
                                                           return a.stride != pair.attributes.front().stride;
                                                       }))
    {
        pair.missing.push_back("catalog attributes list no single stride");
        return pair;
    }
    pair.stride = pair.attributes.front().stride;

    const CaptureDir* chosen  = nullptr;
    std::size_t       matches = 0;
    for (const auto& capture : captures)
    {
        if (capture.vertexHash != vertexHash || capture.pixelHash != pixelHash)
            continue;
        const auto code = readFile(capture.path / "vs.ucode.be.bin");
        if (IndexedBufferMicrocodeWordDigest(code) != pair.vertexDigest)
            continue;
        ++matches;
        if (!chosen)
            chosen = &capture;
    }
    if (!chosen)
    {
        pair.missing.push_back("no capture holds the pair's vertex words under the recipe hashes " + vertexHash + " " + pixelHash);
        return pair;
    }
    pair.code = readFile(chosen->path / "vs.ucode.be.bin");
    addFile(root, chosen->path / "vs.ucode.be.bin", pair.code, pair.files);
    for (const auto* name : { "ps.ucode.be.bin", "shader-recipe.json", "stride.txt" })
        if (fs::is_regular_file(chosen->path / name))
        {
            const auto bytes = readFile(chosen->path / name);
            addFile(root, chosen->path / name, bytes, pair.files);
            if (std::string_view(name) == "ps.ucode.be.bin" && IndexedBufferMicrocodeWordDigest(bytes) != pixelDigest)
                pair.missing.push_back("the capture's pixel words are not the pair's");
            if (std::string_view(name) == "stride.txt" && std::atoi(std::string(bytes.begin(), bytes.end()).c_str()) != int(pair.stride))
                pair.missing.push_back("stride.txt disagrees with the catalog attributes");
        }
    const auto registersPath = chosen->path / "registers.le.bin";
    if (fs::is_regular_file(registersPath))
    {
        const auto registers = readFile(registersPath);
        addFile(root, registersPath, registers, pair.files);
        if (registers.size() == kRegisterCount * 4)
            for (std::size_t index = 0; index < kRegisterCount; ++index)
                pair.registerFile.push_back(std::uint32_t(registers[index * 4]) | std::uint32_t(registers[index * 4 + 1]) << 8 | std::uint32_t(registers[index * 4 + 2]) << 16 | std::uint32_t(registers[index * 4 + 3]) << 24);
    }
    if (pair.registerFile.empty())
        pair.missing.push_back("registers.le.bin is missing or truncated");

    attachPixelMetadata(pair, pixels);
    return pair;
}

// ---------------------------------------------------------------------------
// Candidate pack loading, as native_pack_admission does it.

class TempRoot
{
public:
    TempRoot()
    {
        static std::atomic<unsigned> counter;
        path_ = fs::temp_directory_path() / std::format("rerevved-vertex-proof-{}-{}", std::chrono::steady_clock::now().time_since_epoch().count(), counter++);
        std::error_code error;
        created_ = fs::create_directory(path_, error) && !error;
    }

    ~TempRoot()
    {
        std::error_code error;
        if (created_)
            fs::remove_all(path_, error);
    }

    TempRoot(const TempRoot&)            = delete;
    TempRoot& operator=(const TempRoot&) = delete;

    const fs::path& path() const noexcept
    {
        return path_;
    }

    bool created() const noexcept
    {
        return created_;
    }

private:
    fs::path path_;
    bool     created_ = false;
};

bool isReparsePoint(const fs::path& path)
{
    std::error_code error;
    if (fs::is_symlink(fs::symlink_status(path, error)) || error)
        return true;
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return false;
#endif
}

// The candidate names its manifest pack.candidate.toml; the loader reads a root
// of links to the same files under the name it expects.
bool linkedRoot(const fs::path& candidate, const fs::path& root, std::string& error)
{
    if (isReparsePoint(candidate))
    {
        error = "the candidate root is a reparse point";
        return false;
    }
    for (const auto& entry : fs::recursive_directory_iterator(candidate))
    {
        if (isReparsePoint(entry.path()))
        {
            error = entry.path().string() + " is a reparse point";
            return false;
        }
        if (!entry.is_regular_file())
            continue;
        auto relative = fs::relative(entry.path(), candidate);
        if (relative == "pack.candidate.toml")
            relative = "pack.toml";
        else if (relative == "pack.toml" || relative == "admission.result.toml")
            continue;
        const auto target = root / relative;
        fs::create_directories(target.parent_path());
        std::error_code linked;
        fs::create_hard_link(entry.path(), target, linked);
        if (linked)
            fs::copy_file(entry.path(), target);
    }
    return true;
}

bool readIdentity(const fs::path& candidate, NativeCorpusPackIdentity& identity, std::string& error)
{
    toml::table table;
    try
    {
        table = toml::parse_file((candidate / "identity.candidate.toml").string());
    }
    catch (const toml::parse_error& failure)
    {
        error = std::string("identity.candidate.toml: ") + std::string(failure.description());
        return false;
    }
    const auto field = [&](const char* name, std::string& out)
    {
        out = table[name].value_or(std::string());
        if (out.empty())
            error += std::format("{} ", name);
    };
    field("corpus_sha256", identity.corpusDigest);
    field("adapter_sha256", identity.adapterDigest);
    field("compiler", identity.compiler);
    field("pack_digest", identity.packDigest);
    if (!error.empty())
        error = "identity.candidate.toml lacks " + error;
    return error.empty();
}

Bytes hexBytes(const std::string& text)
{
    if (text.size() % 2)
        throw std::runtime_error("hex: odd length");
    Bytes out;
    for (std::size_t index = 0; index < text.size(); index += 2)
        out.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(index, 2), nullptr, 16)));
    return out;
}

std::vector<std::uint32_t> wordsOf(const Json& array)
{
    std::vector<std::uint32_t> words;
    for (const auto& item : array.items)
        words.push_back(std::uint32_t(item.integer));
    return words;
}

// Refuses a stage file that is not the corpus's: every corpus vertex stage appears
// once, its words digest to the corpus record's word digest, and its metadata and
// definitions equal the corpus record's. The file's header word 0 (the code's offset
// in its resource) is the only field the corpus does not record.
void authenticateStages(const Json& file, const Json& corpus)
{
    const auto wordsEqual = [](const Json& array, const Json& listed)
    {
        if (array.items.size() != listed.items.size())
            return false;
        for (std::size_t index = 0; index < array.items.size(); ++index)
            if (array.items[index].integer != listed.items[index].integer)
                return false;
        return true;
    };
    if (const auto* missing = file.find("missing"); missing && !missing->items.empty())
        throw std::runtime_error("stage file: the producer could not read " + std::to_string(missing->items.size()) + " corpus vertex stages");
    std::map<std::string, const Json*> records;
    for (const auto& stage : corpus.at("stages").items)
        if (stage.str("stage") == "vs")
            records[stage.str("identity")] = &stage;
    std::set<std::string> seen;
    for (const auto& item : file.at("stages").items)
    {
        const auto id    = item.str("id");
        const auto found = records.find(id);
        const auto fail  = [&](const char* what)
        {
            throw std::runtime_error("stage file: " + id + ": " + what);
        };
        if (found == records.end() || !seen.insert(id).second)
            fail("not a corpus vertex stage, or repeated");
        const auto& record = *found->second;
        const auto  code   = hexBytes(item.str("code"));
        if (code.empty() || code.size() % 12 != 0 || IndexedBufferMicrocodeWordDigest(code) != record.str("microcode_word_sha256") || item.str("word_sha256") != record.str("microcode_word_sha256"))
            fail("words do not digest to the corpus word digest");
        const auto& metadata = record.at("metadata");
        const auto& header   = item.at("header").items;
        if (header.size() != 9)
            fail("header is not nine words");
        Json tail;
        tail.items.assign(header.begin() + 1, header.end());
        if (!wordsEqual(tail, metadata.at("header")))
            fail("header differs from the corpus record");
        if (!wordsEqual(item.at("field_words"), metadata.at("field18_words")))
            fail("field words differ from the corpus record");
        const auto listed = [&](const Json& array, const char* key)
        {
            Json out;
            for (const auto& entry : array.items)
                out.items.push_back(entry.at(key));
            return out;
        };
        if (!wordsEqual(item.at("fetch_records"), listed(metadata.at("vertex_elements"), "word")))
            fail("fetch records differ from the corpus record");
        if (!wordsEqual(item.at("interpolators"), listed(metadata.at("interpolators"), "word")))
            fail("interpolators differ from the corpus record");
        const auto& lists = metadata.at("linkage_lists").items;
        if (item.at("linkage_lists").items.size() != lists.size())
            fail("linkage lists differ from the corpus record");
        for (std::size_t index = 0; index < lists.size(); ++index)
            if (!wordsEqual(item.at("linkage_lists").items[index], lists[index].at("words")))
                fail("linkage lists differ from the corpus record");
        const auto& definitions = record.at("definitions");
        const auto& mine        = item.at("definitions");
        if ((definitions.kind == Json::Kind::Object) != (mine.kind == Json::Kind::Object))
            fail("definitions presence differs from the corpus record");
        if (definitions.kind != Json::Kind::Object)
            continue;
        Json head;
        head.items.assign(definitions.at("header").items.begin(), definitions.at("header").items.begin() + std::min<std::size_t>(4, definitions.at("header").items.size()));
        if (!wordsEqual(mine.at("header"), head) || !wordsEqual(mine.at("trailing_words"), definitions.at("trailing_words")))
            fail("definition header or trailing words differ from the corpus record");
        const auto& floats = definitions.at("float").items;
        const auto& ints   = definitions.at("int4").items;
        if (mine.at("floats").items.size() != floats.size() || mine.at("int4").items.size() != ints.size())
            fail("definition records differ from the corpus record");
        for (std::size_t index = 0; index < floats.size(); ++index)
            if (mine.at("floats").items[index].at("register").integer != floats[index].at("register_index").integer || !wordsEqual(mine.at("floats").items[index].at("values"), floats[index].at("values")))
                fail("float definitions differ from the corpus record");
        for (std::size_t index = 0; index < ints.size(); ++index)
            if (mine.at("int4").items[index].at("register").integer != ints[index].at("register_index").integer || !wordsEqual(mine.at("int4").items[index].at("values"), ints[index].at("values")) ||
                mine.at("int4").items[index].at("extra_word").integer != ints[index].at("extra_word").integer)
                fail("int4 definitions differ from the corpus record");
    }
    if (seen.size() != records.size())
        throw std::runtime_error(std::format("stage file: lists {} of {} corpus vertex stages", seen.size(), records.size()));
}

// The corpus's vertex stages as the pack manifest would state them, one object per
// stage: id, code (hex of the guest big-endian words), word_sha256, header (nine
// words), field_words, fetch_records, interpolators, linkage_lists, and definitions
// (null, or header, trailing_words, floats [{register, values}] and int4
// [{register, values, extra_word}]); corpus_sha256 names the corpus they come from.
// The assembler writes the file from the containers it verified against the corpus
// (vertex-stages.json); authenticateStages checks it against the corpus again.
// Each stage is prepared as the production loader prepares it; the ones it refuses
// stay as unprepared stages with the slots their own metadata lists.
CorpusVertexSet loadStageSet(const Json& file, const Json& corpus)
{
    authenticateStages(file, corpus);
    CorpusVertexSet set;
    for (const auto& item : file.at("stages").items)
    {
        CorpusVertexStage stage;
        stage.id          = item.str("id");
        stage.code        = hexBytes(item.str("code"));
        stage.wordDigest  = item.str("word_sha256");
        const auto header = wordsOf(item.at("header"));
        if (header.size() == stage.header.size())
            std::ranges::copy(header, stage.header.begin());
        stage.fieldWords    = wordsOf(item.at("field_words"));
        stage.fetchRecords  = wordsOf(item.at("fetch_records"));
        stage.interpolators = wordsOf(item.at("interpolators"));
        for (const auto& list : item.at("linkage_lists").items)
            stage.linkageLists.push_back(wordsOf(list));
        if (const auto& definitions = item.at("definitions"); definitions.kind == Json::Kind::Object)
        {
            stage.definitions.present = true;
            const auto words          = wordsOf(definitions.at("header"));
            for (std::size_t index = 0; index < stage.definitions.header.size() && index < words.size(); ++index)
                stage.definitions.header[index] = words[index];
            stage.definitions.trailingWords = wordsOf(definitions.at("trailing_words"));
            for (const auto& record : definitions.at("floats").items)
                stage.definitions.floats.push_back({ std::uint32_t(record.at("register").integer), wordsOf(record.at("values")) });
            for (const auto& record : definitions.at("int4").items)
                stage.definitions.int4.push_back({ std::uint32_t(record.at("register").integer), wordsOf(record.at("values")), std::uint32_t(record.at("extra_word").integer) });
        }
        PreparedCorpusVertexStage prepared;
        std::string               error;
        if (header.size() == stage.header.size() && PrepareCorpusVertexStage(stage, prepared, error))
        {
            set.prepared.push_back(std::move(prepared));
            continue;
        }
        UnpreparedStage unprepared{ stage.id, error.empty() ? "stage header is not nine words" : error, stage.code, {} };
        for (const auto record : stage.fetchRecords)
            unprepared.sites.push_back(record & 0xFFF);
        for (const auto& list : stage.linkageLists)
            for (const auto word : list)
                unprepared.sites.push_back(word & 0xFFF);
        set.unprepared.push_back(std::move(unprepared));
    }
    return set;
}

// ---------------------------------------------------------------------------
// Synthetic fixtures

constexpr std::array<Attribute, 3> kSyntheticAttributes{ { { 95, 16, 0, 38, true, false }, { 95, 16, 12, 37, true, false }, { 95, 16, 8, 6, false, true } } };

std::vector<PreparedCorpusVertexStage> prepareAll(const std::vector<CorpusVertexStage>& manifests)
{
    std::vector<PreparedCorpusVertexStage> prepared(manifests.size());
    for (std::size_t index = 0; index < manifests.size(); ++index)
    {
        std::string error;
        REQUIRE(PrepareCorpusVertexStage(manifests[index], prepared[index], error));
    }
    return prepared;
}

CorpusVertexSet setOf(std::vector<PreparedCorpusVertexStage> prepared, std::vector<UnpreparedStage> unprepared = {})
{
    CorpusVertexSet set;
    set.prepared   = std::move(prepared);
    set.unprepared = std::move(unprepared);
    return set;
}

PairInput syntheticBase(std::string entry)
{
    PairInput pair;
    pair.family       = "synthetic";
    pair.catalog      = "synthetic";
    pair.entry        = std::move(entry);
    pair.vertexDigest = std::string(64, 'd');
    pair.pixelDigest  = std::string(64, 'e');
    pair.stride       = 16;
    // Eight selector masks that differ per component group, so the type bits matter.
    for (const std::uint16_t mask : { 0x0FFF, 0x0555, 0x0AAA, 0x0F0F, 0x00FF, 0x0F00, 0x0924, 0x0492 })
    {
        pair.swizzleTable.push_back(static_cast<std::uint8_t>(mask >> 8));
        pair.swizzleTable.push_back(static_cast<std::uint8_t>(mask));
    }
    pair.formatTable.assign(64, 4);
    // Eight header words, then the two interface words the stage's own list has;
    // the interface flags equal the vertex stage's, so no linkage is needed.
    putBe32(pair.pixelMetadata, 0);
    for (const std::uint32_t word : { 36U, 0x00130000U, 0U, 0U, 0x0841U, 0x00010002U, 1U })
        putBe32(pair.pixelMetadata, word);
    putBe32(pair.pixelMetadata, 0x350);
    putBe32(pair.pixelMetadata, 0x2B0);
    pair.registerFile.assign(kRegisterCount, 0);
    pair.registerFile[0x2180]              = 0x00130001;
    pair.registerFile[0x2182]              = 0x00010002;
    pair.registerFile[0x4800 + 95 * 2]     = 0x10000003;
    pair.registerFile[0x4800 + 95 * 2 + 1] = 0x00000102;
    return pair;
}

// The words the guest's patch leaves in `stage` for the given records' attributes:
// the resolver replays them from the stage's own original words.
PairInput syntheticCapture(const PreparedCorpusVertexStage& stage, const std::vector<int>& assignment, std::string entry, std::vector<Attribute> seed = { kSyntheticAttributes.begin(), kSyntheticAttributes.end() })
{
    auto pair                    = syntheticBase(std::move(entry));
    pair.attributes              = std::move(seed);
    const auto             built = inputsFor(pair, declarationOf(stage, assignment));
    CorpusVertexResolution resolution;
    REQUIRE(ResolveCorpusVertexShader(built.inputs, identityOf(stage, stage.manifest().code), std::span(&stage, 1), DeclaredFetchOffsets(built.inputs), pair.stride, resolution));
    pair.code = resolution.code;
    std::vector<NativeGameplayVertexAttribute> decoded;
    REQUIRE(DecodeShaderVertexFetches(pair.code, decoded));
    pair.attributes.clear();
    for (const auto& item : decoded)
        pair.attributes.push_back({ item.fetchConstant, item.strideBytes, std::uint32_t(item.offsetBytes), item.format, item.isSigned, item.normalized });
    return pair;
}

std::uint32_t wordAt(const Bytes& code, std::size_t slot, std::size_t lane)
{
    return be32(code, slot * 12 + lane * 4);
}

} // namespace

TEST_CASE("native_vertex_proof", "[.][renderer-research][native-vertex-proof]")
{
    const auto env = [](const char* name) -> std::string
    {
        const char* value = std::getenv(name);
        return value ? value : "";
    };
    const auto candidateRoot = env("REREVVED_NATIVE_VERTEX_PROOF_CANDIDATE");
    const auto shadersRoot   = env("REREVVED_NATIVE_VERTEX_PROOF_SHADERS");
    const auto outputPath    = env("REREVVED_NATIVE_VERTEX_PROOF_OUT");
    const auto stagesPath    = env("REREVVED_NATIVE_VERTEX_PROOF_STAGES");
    const auto corpusPath    = env("REREVVED_NATIVE_VERTEX_PROOF_CORPUS");
    if (candidateRoot.empty() || shadersRoot.empty() || outputPath.empty() || corpusPath.empty() || stagesPath.empty())
    {
        SKIP("Set REREVVED_NATIVE_VERTEX_PROOF_CANDIDATE, _SHADERS, _CORPUS, _STAGES and _OUT to run this check");
    }
    // The families file of the checkout the tests run from, found upward from the
    // working directory unless REREVVED_NATIVE_VERTEX_PROOF_FAMILIES names one.
    fs::path familiesPath = env("REREVVED_NATIVE_VERTEX_PROOF_FAMILIES");
    for (auto directory = fs::current_path(); familiesPath.empty() && directory.has_parent_path() && directory != directory.parent_path(); directory = directory.parent_path())
        if (fs::is_regular_file(directory / "scripts" / "native-shader-families.json"))
            familiesPath = directory / "scripts" / "native-shader-families.json";
    REQUIRE(fs::is_regular_file(familiesPath));
    const fs::path candidate = candidateRoot, shaders = shadersRoot;
    REQUIRE(fs::exists(candidate / "identity.candidate.toml"));
    REQUIRE(fs::is_directory(shaders / "sources"));

    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    std::string error;
    REQUIRE(readIdentity(candidate, options.expected, error));
    const TempRoot temp;
    REQUIRE(temp.created());
    REQUIRE(linkedRoot(candidate, temp.path(), error));
    NativeCorpusPack pack;
    REQUIRE(LoadNativeCorpusPack(temp.path(), pack, error, options));
    REQUIRE_FALSE(pack.PreparedVertexStages().empty());

    const auto corpusBytes = readFile(corpusPath);
    REQUIRE(sha256Of(corpusBytes) == pack.identity().corpusDigest);
    const auto corpusJson = JsonReader(std::string_view(reinterpret_cast<const char*>(corpusBytes.data()), corpusBytes.size())).read();
    const auto stageFile  = JsonReader(readText(stagesPath)).read();
    REQUIRE(stageFile.str("corpus_sha256") == pack.identity().corpusDigest);
    const auto set = loadStageSet(stageFile, corpusJson);
    {
        // Every corpus vertex stage is examined, and the pack's stages are the same stages.
        std::vector<std::string> corpusIds;
        for (const auto& stage : corpusJson.at("stages").items)
            if (stage.str("stage") == "vs")
                corpusIds.push_back(stage.str("identity"));
        std::ranges::sort(corpusIds);
        REQUIRE(examinedIds(set) == corpusIds);
        std::size_t differing = 0;
        for (const auto& packed : pack.PreparedVertexStages())
        {
            const auto mine = std::ranges::find(set.prepared, packed.manifest().id, [](const PreparedCorpusVertexStage& stage)
                                                {
                                                    return stage.manifest().id;
                                                });
            differing += mine == set.prepared.end() || !std::ranges::equal(mine->manifest().code, packed.manifest().code) || !std::ranges::equal(mine->metadata(), packed.metadata()) ||
                         !std::ranges::equal(mine->fetchTemplates(), packed.fetchTemplates()) || !(mine->manifest().definitions == packed.manifest().definitions);
        }
        REQUIRE(differing == 0);
    }
    const auto pixels   = pixelRecords(corpusJson);
    const auto families = JsonReader(readText(familiesPath)).read();
    const auto captures = indexCaptures(shaders / "sources");
    const auto tables   = loadTables(shaders);

    std::vector<ProofEntry> entries;
    for (const auto& family : families.at("families").items)
    {
        const auto* pairs = family.find("pairs");
        if (!pairs)
            continue;
        for (const auto& item : pairs->items)
        {
            auto pair    = loadPair(shaders, captures, tables, pixels, family.str("name"), item);
            auto outcome = proveVertex(set, pair);
            std::fprintf(stderr, "%s %s: %s%s%s\n", pair.family.c_str(), pair.entry.c_str(), std::string(statusName(outcome.status)).c_str(), outcome.stage.empty() ? "" : " ", outcome.stage.substr(0, 12).c_str());
            entries.push_back({ std::move(pair), std::move(outcome) });
        }
    }
    const auto text = renderProofs(pack.identity().corpusDigest, pack.identity().packDigest, set, entries);
    fs::create_directories(fs::path(outputPath).parent_path());
    std::ofstream(outputPath, std::ios::binary) << text;
    REQUIRE_FALSE(entries.empty());
}

TEST_CASE("native_vertex_proof_synthetic", "[ctest][native-vertex-proof][timeout-300]")
{
    using namespace corpus_fixture;
    const auto original = vertexCode();

    // B holds A's words but another literal definition: a second stage that fits
    // the same capture. C differs from A at a word no patch writes and in its
    // definitions, so no run can mistake one for the other.
    auto other                            = vertexManifest("vs-b");
    other.definitions.floats[0].values[0] = 0x40000000;
    auto changed                          = original;
    putBE(changed, 10 * 12, 0x00007778);
    auto foreign                            = vertexManifest("vs-c", changed);
    foreign.definitions.floats[0].values[0] = 0x40800000;
    const auto distinct                     = setOf(prepareAll({ vertexManifest("vs-a"), foreign }));
    const auto pair                         = syntheticCapture(distinct.prepared[0], { 0, 1, 2 }, "unique");

    SECTION("a unique proof")
    {
        REQUIRE(pair.attributes.size() == 3);
        const auto outcome = proveVertex(distinct, pair);
        REQUIRE(outcome.status == Status::Proven);
        REQUIRE(outcome.stage == "vs-a");
        REQUIRE(outcome.match == CorpusVertexMatch::Reconstructed);
        // The other candidate's run fails; none resolves to a stage but vs-a.
        REQUIRE(outcome.refusals.size() == 1);
        REQUIRE(outcome.refusals.at("mutation_outside_patch_site") == 1);
        REQUIRE(outcome.fetchSites == "3 of 3");
        REQUIRE(outcome.linkageSites == "2 of 2");
        REQUIRE(outcome.registers == "agree");

        // The record renders and the assembler's reader finds the fields it needs.
        std::vector<ProofEntry> entries{ { pair, outcome } };
        const auto              text   = renderProofs(kCorpusDigest, std::string(64, 'p'), distinct, entries);
        const auto              parsed = toml::parse(text);
        REQUIRE(parsed["schema"].value_or(std::string()) == kSchema);
        REQUIRE(parsed["corpus_sha256"].value_or(std::string()) == kCorpusDigest);
        REQUIRE(parsed["vertex_stages"].as_array()->size() == 2);
        const auto* proofs = parsed["proofs"].as_array();
        REQUIRE((proofs && proofs->size() == 1));
        const auto& record = *proofs->front().as_table();
        REQUIRE(record["status"].value_or(std::string()) == "proven");
        REQUIRE(record["stage"].value_or(std::string()) == "vs-a");
        REQUIRE(record["catalog_vertex_sha256"].value_or(std::string()) == pair.vertexDigest);
        REQUIRE(record["catalog_pixel_sha256"].value_or(std::string()) == pair.pixelDigest);
        REQUIRE_FALSE(record.contains("reason"));
    }

    SECTION("a second candidate that also resolves makes the pair ambiguous")
    {
        const auto outcome = proveVertex(setOf(prepareAll({ vertexManifest("vs-a"), other })), pair);
        REQUIRE(outcome.status == Status::Ambiguous);
        REQUIRE(outcome.ids == std::vector<std::string>{ "vs-a", "vs-b" });
        REQUIRE(outcome.stage.empty());

        // Two stages with one identity refuse the resolver itself.
        const auto twins = proveVertex(setOf(prepareAll({ vertexManifest("vs-a"), vertexManifest("vs-twin") })), pair);
        REQUIRE(twins.status == Status::Ambiguous);
        REQUIRE(twins.refusals.at("ambiguous_candidates") == 2);
    }

    SECTION("no candidate")
    {
        auto mutated = pair;
        putBE(mutated.code, 4 * 12, 0x12345678);
        const auto outcome = proveVertex(distinct, mutated);
        REQUIRE(outcome.status == Status::Unresolved);
        REQUIRE(outcome.refusals.at("mutation_outside_patch_site") == 2);

        // An extra trailing slot no clause reaches still decodes, but no stage has its size.
        auto longer = pair;
        longer.code.resize(pair.code.size() + 12);
        const auto sized = proveVertex(distinct, longer);
        REQUIRE(sized.status == Status::Unresolved);
        REQUIRE(sized.refusals.at("no_corpus_candidate") == 2);
    }

    SECTION("a missing input")
    {
        auto without = pair;
        without.pixelMetadata.clear();
        without.missing.push_back("the pixel stage is not in the corpus");
        const auto outcome = proveVertex(distinct, without);
        REQUIRE(outcome.status == Status::MissingInput);
        REQUIRE(outcome.stage == "vs-a");
        REQUIRE(outcome.missing.size() == 1);
        REQUIRE(outcome.linkageSites == "not replayed");

        auto tableless = pair;
        tableless.formatTable.clear();
        const auto stopped = proveVertex(distinct, tableless);
        REQUIRE(stopped.status == Status::MissingInput);
        REQUIRE(stopped.stage.empty());
    }

    SECTION("a register file that is missing or truncated refuses the pair")
    {
        for (const auto size : { std::size_t(0), kRegisterCount - 1 })
        {
            auto broken = pair;
            broken.registerFile.resize(size);
            const auto outcome = proveVertex(distinct, broken);
            REQUIRE(outcome.status == Status::MissingInput);
            REQUIRE(outcome.stage.empty());
        }
    }

    SECTION("captured registers that conflict with the replay refuse the candidate")
    {
        struct Conflict
        {
            std::size_t   index;
            std::uint32_t value;
            const char*   reason;
        };

        for (const auto& conflict : { Conflict{ 0x2180, 0x00130003U, "register_conflict" }, Conflict{ 0x2182, 0U, "register_conflict" }, Conflict{ 0x4800 + 95 * 2, 0x10000001U, "fetch_constant_conflict" }, Conflict{ 0x4800 + 95 * 2 + 1, 0x00000100U, "fetch_constant_conflict" }, Conflict{ 0x4800 + 95 * 2 + 1, 0x00000101U, "fetch_constant_conflict" } })
        {
            auto conflicting                         = pair;
            conflicting.registerFile[conflict.index] = conflict.value;
            const auto outcome                       = proveVertex(distinct, conflicting);
            CAPTURE(conflict.index, refusalDetail(outcome));
            REQUIRE(outcome.status == Status::Unresolved);
            REQUIRE(outcome.refusals.at(conflict.reason) == 1);
        }
    }

    SECTION("a replay is a gate: fetch and linkage sites must equal the captured words")
    {
        // A bit of the fetch's first word with no decoded meaning.
        auto fetched = pair;
        putBE(fetched.code, 3 * 12, wordAt(fetched.code, 3, 0) ^ 0x80000000U);
        const auto changedFetch = proveVertex(distinct, fetched);
        REQUIRE(changedFetch.status == Status::Unresolved);
        REQUIRE(changedFetch.refusals.at("fetch_site_mismatch") == 1);

        // The resolver admits another destination nibble; no linkage was needed, so the replay keeps the original.
        auto linked = pair;
        putBE(linked.code, 8 * 12, wordAt(linked.code, 8, 0) ^ 1U);
        const auto changedLinkage = proveVertex(distinct, linked);
        CAPTURE(refusalDetail(changedLinkage));
        REQUIRE(changedLinkage.status == Status::Unresolved);
        REQUIRE(changedLinkage.refusals.at("linkage_site_mismatch") == 1);
    }

    SECTION("destination swizzles are limited to what the patch can produce")
    {
        const auto& stage   = distinct.prepared[0];
        const auto& allowed = producibleSelectors(stage.fetchTemplates().subspan(0, 12), pair.attributes[0], pair);
        REQUIRE(allowed.size() > 1);
        REQUIRE(allowed.size() < 4096);
        for (const auto selector : { *allowed.begin(), *allowed.rbegin() })
        {
            auto chosen = pair;
            putBE(chosen.code, 3 * 12 + 4, (wordAt(chosen.code, 3, 1) & ~0xFFFU) | selector);
            REQUIRE(proveVertex(distinct, chosen).status == Status::Proven);
        }
        std::uint32_t impossible = 0;
        while (allowed.contains(impossible))
            ++impossible;
        auto refused = pair;
        putBE(refused.code, 3 * 12 + 4, (wordAt(refused.code, 3, 1) & ~0xFFFU) | impossible);
        const auto outcome = proveVertex(distinct, refused);
        REQUIRE(outcome.status == Status::Unresolved);
        REQUIRE(outcome.refusals.at("fetch_swizzle_not_producible") == 1);

        // A site the model cannot attribute to a record is refused, not guessed.
        // The patch's sort swaps the last two fetches, so the capture lists their attributes swapped.
        const auto             built = inputsFor(pair, declarationOf(stage, { 0, 2, 1 }));
        CorpusVertexResolution resolution;
        REQUIRE(ResolveCorpusVertexShader(built.inputs, identityOf(stage, pair.code), distinct.prepared, DeclaredFetchOffsets(built.inputs), pair.stride, resolution));
        REQUIRE(gateResolution(stage, resolution, built, pair).reason.empty());
        REQUIRE_FALSE(resolution.fetches.empty());
        resolution.fetches[0].sourceRecord = kNoRecord;
        REQUIRE(gateResolution(stage, resolution, built, pair).reason == "fetch_swizzle_unmodeled");
    }

    SECTION("every consistent assignment of attributes to records is tried")
    {
        // Slot 6's template writes r1 too, so records 0 and 1 can take either of
        // two attributes; the captured words came from the swapped assignment.
        auto shared = original;
        setSlot(shared, 6, fetchTemplate(1, 0x6A8));
        const auto sharing = setOf(prepareAll({ vertexManifest("vs-s", shared) }));
        const auto swapped = syntheticCapture(sharing.prepared[0], { 1, 0, 2 }, "shared");
        const auto natural = syntheticCapture(sharing.prepared[0], { 0, 1, 2 }, "shared");
        REQUIRE(swapped.code != natural.code);

        std::vector<std::uint32_t>                 slots;
        std::vector<NativeGameplayVertexAttribute> decoded;
        REQUIRE(DecodeShaderVertexFetches(swapped.code, decoded, nullptr, &slots));
        bool       overflow = false;
        const auto options  = candidateDeclarations(sharing.prepared[0], swapped, slots, overflow);
        REQUIRE_FALSE(overflow);
        REQUIRE(options.size() > 2);
        std::size_t passing = 0;
        for (const auto& declaration : options)
        {
            const auto             built = inputsFor(swapped, declaration);
            CorpusVertexResolution resolution;
            if (ResolveCorpusVertexShader(built.inputs, identityOf(sharing.prepared[0], swapped.code), sharing.prepared, DeclaredFetchOffsets(built.inputs), swapped.stride, resolution) && resolution.ok &&
                gateResolution(sharing.prepared[0], resolution, built, swapped).reason.empty())
                ++passing;
        }
        // Some assignments reproduce the words and others do not, so the choice matters.
        REQUIRE(passing >= 1);
        REQUIRE(passing < options.size());
        REQUIRE(proveVertex(sharing, swapped).status == Status::Proven);
        REQUIRE(proveVertex(sharing, natural).status == Status::Proven);
    }

    SECTION("a declaration may leave every record unmatched")
    {
        // The capture holds only default fetches: no element answered to any record.
        const auto bare = syntheticCapture(distinct.prepared[0], { -1, -1, -1 }, "bare");
        REQUIRE(bare.attributes.size() == 3);
        for (const auto& attribute : bare.attributes)
            REQUIRE(isDefaultFetch(attribute));
        bool                                       overflow = false;
        std::vector<std::uint32_t>                 slots;
        std::vector<NativeGameplayVertexAttribute> decoded;
        REQUIRE(DecodeShaderVertexFetches(bare.code, decoded, nullptr, &slots));
        const auto declarations = candidateDeclarations(distinct.prepared[0], bare, slots, overflow);
        REQUIRE_FALSE(overflow);
        // Each semantic takes the default or an element carrying the default's data.
        REQUIRE(declarations.size() > 1);
        REQUIRE(std::ranges::any_of(declarations, [](const Declaration& declaration)
                                    {
                                        return declaration.size() == 1 && declaration[0].usage == 15 && declaration[0].usageIndex == 15;
                                    }));
        const auto outcome = proveVertex(distinct, bare);
        REQUIRE(outcome.status == Status::Proven);
        REQUIRE(outcome.stage == "vs-a");
    }

    SECTION("records that share a semantic share one element, and a competitor the adapter refuses is undecided")
    {
        // Two fetches read the same attribute into r1 and r2. A stage whose records 0 and
        // 1 share a semantic can only take them through one element, which the adapter refuses.
        auto twin          = kSyntheticAttributes;
        twin[1]            = twin[0];
        const auto capture = syntheticCapture(distinct.prepared[0], { 0, 1, 2 }, "twin", { twin.begin(), twin.end() });
        REQUIRE(proveVertex(distinct, capture).status == Status::Proven);

        auto sharing                                        = vertexManifest("vs-share");
        sharing.fetchRecords[1]                             = 0x00100006; // usage and index 0, as record 0
        auto                                       both     = setOf(prepareAll({ vertexManifest("vs-a"), sharing }));
        bool                                       overflow = false;
        std::vector<std::uint32_t>                 slots;
        std::vector<NativeGameplayVertexAttribute> decoded;
        REQUIRE(DecodeShaderVertexFetches(capture.code, decoded, nullptr, &slots));
        const auto declarations = candidateDeclarations(both.prepared[1], capture, slots, overflow);
        REQUIRE_FALSE(overflow);
        REQUIRE_FALSE(declarations.empty());
        REQUIRE(std::ranges::all_of(declarations, [](const Declaration& declaration)
                                    {
                                        return std::ranges::count_if(declaration, [](const DeclaredElement& element)
                                                                     {
                                                                         return element.usage == 0 && element.usageIndex == 0;
                                                                     }) <= 1;
                                    }));
        const auto outcome = proveVertex(both, capture);
        REQUIRE(outcome.status == Status::Unresolved);
        REQUIRE(outcome.reason == "candidate_undecided");
        REQUIRE(outcome.ids == std::vector<std::string>{ "vs-share" });
        REQUIRE(outcome.undecided.at("vs-share") == "adapter_duplicate_fetch_semantic");
        REQUIRE(outcome.stage == "vs-a");
        REQUIRE(refusalDetail(outcome).find("undecided: vs-share=adapter_duplicate_fetch_semantic") != std::string::npos);
    }

    SECTION("the panel adapter pair is read from the guest-adapter capture")
    {
        using Files                  = std::map<std::string, Bytes>;
        const std::string captureDir = "sources/cap/adapter/", runtimeDir = "runtime/panel/adapter/";
        const auto        base = syntheticBase("adapter");

        const Bytes records = [&]
        {
            Bytes bytes;
            for (const std::uint32_t record : { 0x00000003U, 0x00004006U, 0x0000B007U })
                putBe32(bytes, record);
            return bytes;
        }();
        // Record 0 and 1 have elements; record 2's semantic has none.
        const Bytes declaration = [&]
        {
            Bytes      bytes(24);
            const auto put = [&](std::size_t at, const Attribute& attribute, std::uint8_t usage)
            {
                const auto type = declarationType(attribute, 0);
                for (unsigned c = 0; c < 4; ++c)
                {
                    bytes[at + c]     = static_cast<std::uint8_t>(attribute.offset >> (24 - c * 8));
                    bytes[at + 4 + c] = static_cast<std::uint8_t>(type >> (24 - c * 8));
                }
                bytes[at + 9] = usage;
            };
            put(0, kSyntheticAttributes[0], 0);
            put(12, kSyntheticAttributes[1], 4);
            return bytes;
        }();
        SolidDrawInputs in;
        in.vertexMetadata.assign(32, 0);
        in.vertexMetadata[31] = 3;
        in.fetchRecords       = records;
        for (const std::size_t slot : { 3, 6, 7 })
            in.fetchTemplates.insert(in.fetchTemplates.end(), original.begin() + std::ptrdiff_t(slot) * 12, original.begin() + std::ptrdiff_t(slot) * 12 + 12);
        in.declaration  = declaration;
        in.swizzleTable = base.swizzleTable;
        in.formatTable  = base.formatTable;
        Bytes       patched;
        std::string patchError;
        REQUIRE(PatchVertexFetch(in, original, std::array<std::uint32_t, 2>{ 0, 12 }, patched, patchError, 16));
        const auto pixelWords = pixelCode();
        Bytes      state(0x3500);
        putBE(state, 0x2920, 0x00130001);
        putBE(state, 0x2928, 0x00010002);
        const auto recipeOf = [](std::map<std::string, std::string> values, const std::string& drop = "")
        {
            values.try_emplace("adapter_schema", "1");
            values.try_emplace("before_original", "true");
            values.try_emplace("source_vertices", "4096");
            values.try_emplace("stride", "16");
            values.try_emplace("vertex_count", "3");
            for (const auto* key : { "adapter_schema", "before_original", "boundary", "caller", "declaration", "graphics", "index_count", "index_format", "minimum_vertex", "pixel_object", "primitive", "source_indices", "variant", "vertex_object" })
                values.try_emplace(key, "0");
            std::string text;
            for (const auto& [key, value] : values)
                if (key != drop)
                    text += key + " = " + value + "\n";
            return Bytes(text.begin(), text.end());
        };
        Bytes header(52);
        header[27] = 2;

        Files files;
        files[captureDir + "vs-patched.be.bin"]         = patched;
        files[captureDir + "vs-source.be.bin"]          = original;
        files[captureDir + "ps.be.bin"]                 = pixelWords;
        files[captureDir + "declaration.be.bin"]        = declaration;
        files[captureDir + "fetch-records.be.bin"]      = records;
        files[captureDir + "vertices.be.bin"]           = Bytes(48, 7);
        files[captureDir + "effective-state.be.bin"]    = state;
        files[captureDir + "recipe.toml"]               = recipeOf({});
        files[captureDir + "declaration-header.be.bin"] = header;
        files[captureDir + "swizzle-table.be.bin"]      = base.swizzleTable;
        files[captureDir + "format-table.bin"]          = base.formatTable;
        files[runtimeDir + "vs-patched.be.bin"]         = patched;
        files[runtimeDir + "ps.be.bin"]                 = pixelWords;
        files[runtimeDir + "effective-state.be.bin"]    = state;
        const auto vertexDigest                         = IndexedBufferMicrocodeWordDigest(patched);
        const auto pixelDigest                          = IndexedBufferMicrocodeWordDigest(pixelWords);

        const auto load = [&](Files changed, std::string vertex, std::string pixel, std::string entry)
        {
            const TempRoot temp;
            REQUIRE(temp.created());
            for (const auto& [name, bytes] : changed)
            {
                fs::create_directories((temp.path() / name).parent_path());
                std::ofstream(temp.path() / name, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
            }
            const auto                                      item = JsonReader(std::format("{{\"catalog\":\"panel\",\"entry\":\"{}\",\"vertex\":\"{}\",\"pixel\":\"{}\"}}", entry, vertex, pixel)).read();
            std::map<std::string, std::vector<PixelRecord>> pixels;
            pixels[pixel].push_back({ "ps", base.pixelMetadata, "" });
            return loadPair(temp.path(), {}, loadTables(temp.path()), pixels, "panel", item);
        };
        const auto loadWith = [&](const auto& change)
        {
            auto changed = files;
            auto vertex = vertexDigest, pixel = pixelDigest;
            change(changed, vertex, pixel);
            return load(std::move(changed), vertex, pixel, "adapter");
        };
        const auto missing = [&](const auto& change, const std::string& reason)
        {
            const auto pair = loadWith(change);
            INFO(reason);
            REQUIRE(std::ranges::find(pair.missing, reason) != pair.missing.end());
        };

        const auto pair = load(files, vertexDigest, pixelDigest, "adapter");
        REQUIRE(pair.missing.empty());
        REQUIRE(pair.code == patched);
        REQUIRE(pair.stride == 16);
        REQUIRE(sameAttributes(pair.attributes, { { 95, 16, 0, 38, true, false }, { 95, 16, 12, 37, true, false }, { 95, 16, 0, 6, false, true } }));
        std::vector<NativeGameplayVertexAttribute> decoded;
        REQUIRE(DecodeShaderVertexFetches(patched, decoded));
        REQUIRE(std::ranges::equal(decoded, pair.attributes, sameAttribute));
        REQUIRE(pair.registerFile.size() == kRegisterCount);
        REQUIRE(pair.registerFile[0x2180] == 0x00130001);
        REQUIRE(pair.registerFile[0x2182] == 0x00010002);
        REQUIRE(pair.registerFile[0x48BE] == (4096U | 3U));
        REQUIRE(pair.registerFile[0x48BF] == (48U | 0x10000002U));
        REQUIRE(pair.pixelMetadata == base.pixelMetadata);
        REQUIRE(pair.files.size() == files.size());

        // Any other entry of the catalog keeps its own refusal.
        REQUIRE(load(files, vertexDigest, pixelDigest, "other").missing.front() == "the catalog has no shaders.toml for panel");

        for (const auto* name : { "vs-patched.be.bin", "ps.be.bin", "effective-state.be.bin" })
            missing([&](Files& changed, std::string&, std::string&)
                    {
                        changed[runtimeDir + name].back() ^= 1;
                    },
                    std::format("the runtime {} differs from the capture's", name));
        missing([](Files&, std::string& vertex, std::string&)
                {
                    vertex = std::string(64, '0');
                },
                "the capture's vertex words are not the pair's");
        missing([](Files&, std::string&, std::string& pixel)
                {
                    pixel = std::string(64, '0');
                },
                "the capture's pixel words are not the pair's");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed.erase(captureDir + "declaration.be.bin");
                },
                "sources/cap/adapter/declaration.be.bin is missing");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "effective-state.be.bin"].resize(0x3400);
                },
                "sources/cap/adapter/effective-state.be.bin has 13312 bytes, expected 13568");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "vertices.be.bin"].resize(47);
                },
                "vertices.be.bin is not vertex_count times stride bytes");
        const auto recipeCase = [&](Bytes recipe, const std::string& reason)
        {
            missing([&](Files& changed, std::string&, std::string&)
                    {
                        changed[captureDir + "recipe.toml"] = recipe;
                    },
                    reason);
        };
        const std::string notRecipe = "recipe.toml is over 4096 bytes, unparsable, not adapter_schema 1 or not taken before the original";
        const std::string extents   = "the declaration, fetch records or stride are not in the adapter's extents";
        recipeCase(recipeOf({}, "stride"), "recipe.toml lacks stride");
        recipeCase(recipeOf({}, "variant"), "recipe.toml lacks variant");
        recipeCase(recipeOf({ { "adapter_schema", "2" } }), notRecipe);
        recipeCase(recipeOf({ { "before_original", "false" } }), notRecipe);
        recipeCase(Bytes(4097, '#'), notRecipe);
        recipeCase(recipeOf({ { "variant", "1" } }), "recipe.toml names a shader variant other than 0 or an unaligned source vertex address");
        recipeCase(recipeOf({ { "source_vertices", "4097" } }), "recipe.toml names a shader variant other than 0 or an unaligned source vertex address");
        recipeCase(recipeOf({ { "stride", "6" } }), extents);
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "declaration.be.bin"].push_back(0);
                },
                extents);
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "fetch-records.be.bin"].push_back(0);
                },
                extents);
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "vs-source.be.bin"].resize(original.size() + 12);
                },
                "vs-patched.be.bin is not whole instruction slots of the size of vs-source.be.bin");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "declaration-header.be.bin"][27] = 3;
                },
                "declaration-header.be.bin counts a different number of elements than declaration.be.bin holds");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "fetch-records.be.bin"][11] = 8;
                },
                "a fetch slot of the unpatched words is not named by exactly one record");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "fetch-records.be.bin"][5] = 0x10;
                },
                "a fetch record reorders the fetches, so the declared attribute order is not derivable");
        missing([&](Files& changed, std::string&, std::string&)
                {
                    changed[captureDir + "declaration.be.bin"][3] = 2;
                },
                "a declaration element uses another stream or an offset the fetch cannot hold");

        // The loaded pair goes through the proof against a stage whose records are the capture's.
        auto unflagged         = vertexManifest("vs-u");
        unflagged.fetchRecords = { 0x00000003, 0x00004006, 0x0000B007 };
        const auto outcome     = proveVertex(setOf(prepareAll({ unflagged })), pair);
        REQUIRE(outcome.missing.empty());
        REQUIRE(outcome.status == Status::Proven);
        REQUIRE(outcome.stage == "vs-u");
    }

    SECTION("a stage file is accepted only when it is the corpus's")
    {
        const auto manifest = vertexManifest("vs-a");
        const auto words    = [](const std::vector<std::uint32_t>& values)
        {
            std::string text = "[";
            for (std::size_t index = 0; index < values.size(); ++index)
                text += (index ? "," : "") + std::to_string(values[index]);
            return text + "]";
        };
        const auto hex = [](const Bytes& code)
        {
            std::string text;
            for (const auto byte : code)
                text += std::format("{:02x}", byte);
            return text;
        };
        const auto lists = [&](const char* key, const CorpusVertexStage& stage)
        {
            std::string text = "[";
            for (std::size_t index = 0; index < stage.linkageLists.size(); ++index)
                text += std::format("{}{{\"{}\":{}}}", index ? "," : "", key, words(stage.linkageLists[index]));
            return text + "]";
        };
        const std::string corpusText =
            std::format("{{\"stages\":[{{\"stage\":\"vs\",\"identity\":\"vs-a\",\"microcode_word_sha256\":\"{}\",\"metadata\":{{\"header\":{},\"field18_words\":{},"
                        "\"vertex_elements\":[{{\"word\":3}},{{\"word\":{}}},{{\"word\":{}}}],\"interpolators\":[{{\"word\":{}}},{{\"word\":{}}}],\"linkage_lists\":{}}},"
                        "\"definitions\":{{\"header\":[16,32,48,64,20],\"float\":[{{\"register_index\":4,\"values\":{}}}],\"int4\":[],\"trailing_words\":[]}}}}]}}",
                        manifest.wordDigest,
                        words({ manifest.header.begin() + 1, manifest.header.end() }),
                        words(manifest.fieldWords),
                        manifest.fetchRecords[1],
                        manifest.fetchRecords[2],
                        manifest.interpolators[0],
                        manifest.interpolators[1],
                        lists("words", manifest),
                        words(manifest.definitions.floats[0].values));
        // `tamper` changes one thing in the stage file's entry.
        const auto stageText = [&](const std::string& code, const std::string& digest, const std::string& extra, const std::string& header)
        {
            return std::format("{{\"corpus_sha256\":\"x\",{}\"stages\":[{{\"id\":\"vs-a\",\"code\":\"{}\",\"word_sha256\":\"{}\",\"header\":{},\"field_words\":{},"
                               "\"fetch_records\":{},\"interpolators\":{},\"linkage_lists\":[[4104],[4105]],"
                               "\"definitions\":{{\"header\":[16,32,48,64],\"trailing_words\":[],\"floats\":[{{\"register\":4,\"values\":{}}}],\"int4\":[]}}}}]}}",
                               extra,
                               code,
                               digest,
                               header,
                               words(manifest.fieldWords),
                               words(manifest.fetchRecords),
                               words(manifest.interpolators),
                               words(manifest.definitions.floats[0].values));
        };
        const auto goodHeader = words({ manifest.header.begin(), manifest.header.end() });
        const auto corpus     = JsonReader(corpusText).read();
        const auto accepted   = loadStageSet(JsonReader(stageText(hex(manifest.code), manifest.wordDigest, "", goodHeader)).read(), corpus);
        REQUIRE(accepted.prepared.size() == 1);

        auto otherCode = manifest.code;
        putBE(otherCode, 10 * 12, 0x00007778);
        auto otherHeader = manifest.header;
        otherHeader[7]   = 2;
        for (const auto& text : { stageText(hex(otherCode), manifest.wordDigest, "", goodHeader), stageText(hex(otherCode), IndexedBufferMicrocodeWordDigest(otherCode), "", goodHeader), stageText(hex(manifest.code), manifest.wordDigest, "", words({ otherHeader.begin(), otherHeader.end() })), stageText(hex(manifest.code), manifest.wordDigest, "\"missing\":[\"vs-z\"],", goodHeader) })
            REQUIRE_THROWS(loadStageSet(JsonReader(text).read(), corpus));
        // A corpus vertex stage the file omits is refused too.
        REQUIRE_THROWS(loadStageSet(JsonReader("{\"corpus_sha256\":\"x\",\"stages\":[]}").read(), corpus));
    }

    SECTION("a stage the loader could not prepare is excluded only when its words cannot be the capture")
    {
        const std::vector<std::uint32_t> listed{ 3, 6, 7, 8, 9 };
        const auto                       viable = proveVertex(setOf(prepareAll({ vertexManifest("vs-a") }), { { "vs-u", "stage header", original, listed } }), pair);
        REQUIRE(viable.status == Status::Unresolved);
        REQUIRE(viable.reason == "unprepared_candidate_viable");
        REQUIRE(viable.ids == std::vector<std::string>{ "vs-u" });
        REQUIRE(viable.refusals.at("unprepared_candidate_viable") == 1);

        // Its words outside its listed sites are the captured ones; inside them anything goes.
        auto fetchesOnly = original;
        for (const auto slot : { 3U, 6U, 7U })
            setSlot(fetchesOnly, slot, { 1, 2, 3 });
        REQUIRE(proveVertex(setOf(prepareAll({ vertexManifest("vs-a") }), { { "vs-u", "stage header", fetchesOnly, listed } }), pair).reason == "unprepared_candidate_viable");

        auto differs = original;
        putBE(differs, 4 * 12, 0x0BADF00D);
        auto shorter = original;
        shorter.resize(original.size() - 12);
        const auto excluded = proveVertex(setOf(prepareAll({ vertexManifest("vs-a") }), { { "vs-d", "stage header", differs, listed }, { "vs-s", "stage header", shorter, listed } }), pair);
        REQUIRE(excluded.status == Status::Proven);
        REQUIRE(excluded.stage == "vs-a");
        REQUIRE(excluded.refusals.at("unprepared_excluded") == 2);

        // The proof lists every examined stage, prepared or not.
        const auto set  = setOf(prepareAll({ vertexManifest("vs-a") }), { { "vs-d", "stage header", differs, listed } });
        const auto text = toml::parse(renderProofs(kCorpusDigest, std::string(64, 'p'), set, { { pair, excluded } }));
        REQUIRE(text["vertex_stages"].as_array()->size() == 2);
        REQUIRE(text["unprepared_stages"].as_array()->size() == 1);
    }
}
