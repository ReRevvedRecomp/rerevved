#include "native_draw_families.h"
#include "native_draw_profile.h"
#include "ui_draw_fast.h"

#include "gfx_draw_adapter.h"
#include "guest_memory.h"
#include "label_draw_adapter.h"
#include "leader_draw_adapter.h"
#include "lean_hooks.h"
#include "movie_draw_adapter.h"
#include "scene_draw_adapter.h"
#include "scene_mesh_draw_adapter.h"

#include "indexed_buffer_draw_inputs.h"
#include "shader_resource_literals.h"
#include "shadow_reads.h"
#include "solid_draw_adapter.h"

#include <rex/graphics/format/ucode.h>
#include <rex/hash.h>
#include <rex/logging.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

// The SDK's GPU plugin defines these tables and the title does not link it; the
// copy is generated from the SDK's source (scripts/sync_ucode_alu_tables.py).
namespace rex::graphics::ucode
{

#include "ucode_alu_tables.inc"

} // namespace rex::graphics::ucode

namespace rerevved::gpu::guest_d3d
{

std::span<const NativeDrawFamilyRegistration> NativeDrawFamilyRegistry()
{
    static const std::array registry{
        SolidPanelDrawFamily(),
        LabelDrawFamily(),
        GfxDrawFamily(),
        SceneMeshDrawFamily(),
        SceneMenuDrawFamily(),
        LeaderDrawFamily(),
        MovieDrawFamily(),
        SceneDrawFamily(),
    };
    return registry;
}

namespace
{

std::mutex                            guestShaderMutex;
std::weak_ptr<const NativeCorpusPack> guestShaderPack;

} // namespace

void PublishGuestShaderPack(const std::shared_ptr<const NativeCorpusPack>& pack)
{
    const std::lock_guard lock(guestShaderMutex);
    guestShaderPack = pack;
}

void ObserveGuestVertexShader(std::uint32_t container) noexcept
{
    try
    {
        std::shared_ptr<const NativeCorpusPack> pack;
        {
            const std::lock_guard lock(guestShaderMutex);
            pack = guestShaderPack.lock();
        }
        if (!pack)
            return;
        const ReadMemory read = [](std::uint64_t address, std::uint64_t size, bool physical)
        {
            const auto                view = ViewGuestMemory(address, size, physical);
            std::vector<std::uint8_t> bytes(view.size());
            if (!CopyGuestGuarded(bytes.data(), view.data(), view.size()))
                bytes.clear();
            return bytes;
        };
        std::string error;
        if (!BindGuestVertexShader(container, read, pack->PreparedVertexStages(), error))
            REXLOG_WARN("Native vertex shader creation: {}", error);
    }
    catch (...)
    {
        // Observation must never prevent the guest from creating its shader.
    }
}

bool LoadNativeShaderPack(const std::filesystem::path&             directory,
                          std::shared_ptr<const NativeCorpusPack>& pack,
                          std::string&                             error,
                          NativeShaderFormat                       format,
                          const NativeCorpusPackIdentity&          expected,
                          NativeShaderSource                       source)
{
    pack.reset();
    if (expected.corpusDigest.empty() || expected.adapterDigest.empty() || expected.compiler.empty() || expected.packDigest.empty())
    {
        error = "corpus_pack_identity_unpinned: the corpus, adapter, compiler and pack digests must all be pinned";
        return false;
    }
    NativeCorpusPackOptions options;
    options.source        = source;
    options.format        = format;
    options.prepareVertex = &PrepareCorpusVertexStage;
    options.expected      = expected;
    for (const auto& family : NativeDrawFamilyRegistry())
        options.requiredFamilies.emplace_back(family.directory);
    auto loaded = std::make_shared<NativeCorpusPack>();
    if (!LoadNativeCorpusPack(directory, *loaded, error, options))
        return false;
    pack = std::move(loaded);
    return true;
}

bool AdmitNativeDrawFamiliesFromPack(const std::filesystem::path&                  directory,
                                     const ReadMemory&                             read,
                                     NativeShaderFormat                            format,
                                     const NativeCorpusPackIdentity&               expected,
                                     std::vector<NativeDrawFamily>&                families,
                                     std::vector<std::string>&                     summaries,
                                     std::string&                                  error,
                                     std::span<const NativeDrawFamilyRegistration> registry,
                                     std::shared_ptr<const NativeCorpusPack>*      packOut,
                                     NativeShaderSource                            source)
{
    families.clear();
    summaries.clear();
    std::shared_ptr<const NativeCorpusPack> pack;
    if (!LoadNativeShaderPack(directory, pack, error, format, expected, source))
        return false;
    const bool                       registryComposition = registry.data() == NativeDrawFamilyRegistry().data() && registry.size() == NativeDrawFamilyRegistry().size();
    std::shared_ptr<UiDrawFastTable> ui;
    if (registryComposition)
        ui = MakeUiDrawFastTable(read);
    for (const auto& registration : registry)
    {
        NativeDrawFamily admitted;
        std::string      summary, reason = "the family has no admission from the pack";
        const bool       uiFamily = ui && IsUiDrawFamilyDirectory(registration.directory);
        if (!registration.admitPack || !registration.admitPack(pack, uiFamily ? ui->Read() : read, admitted, summary, reason))
        {
            error = std::format("{} ({}): {}", registration.name, registration.directory, reason);
            families.clear();
            summaries.clear();
            return false;
        }
        if (uiFamily)
            admitted = MakeUiDrawFastFamily(ui, std::move(admitted), registration.name);
        families.push_back(std::move(admitted));
        summaries.push_back(std::move(summary));
    }
    if (registryComposition)
        for (std::size_t i = 0; i < families.size(); ++i)
            if (const auto* scene = families[i].target<SceneCorpusFamily>())
                scene->Vouch(i);
    if (packOut)
        *packOut = std::move(pack);
    return true;
}

bool OverlayShaderLiterals(std::span<std::uint32_t>                                 registers,
                           std::span<const std::pair<std::uint32_t, std::uint32_t>> vertexRecords,
                           std::span<const std::pair<std::uint32_t, std::uint32_t>> pixelRecords,
                           std::string&                                             error)
{
    error.clear();
    for (const auto records : { vertexRecords, pixelRecords })
        for (const auto& [index, value] : records)
            if (index < kShaderLiteralRegisterBase || index >= kShaderLiteralRegisterEnd || index >= registers.size())
            {
                error = "literal_register_range";
                return false;
            }
    for (const auto records : { vertexRecords, pixelRecords })
        for (const auto& [index, value] : records)
            registers[index] = value;
    return true;
}

} // namespace rerevved::gpu::guest_d3d

namespace rerevved::gpu
{

struct NativeCorpusDrawFactory
{
    static void Set(NativeCorpusDraw&                          draw,
                    const NativeCorpusStage*                   vertex,
                    const NativeCorpusStage*                   pixel,
                    std::string                                effectiveDigest,
                    std::vector<std::uint8_t>                  effectiveCode,
                    std::vector<NativeCorpusFetchControl>      fetches,
                    std::vector<NativeGameplayVertexAttribute> attributes,
                    std::array<std::uint32_t, 3>               program)
    {
        draw                  = {};
        draw.vertex_          = vertex;
        draw.pixel_           = pixel;
        draw.effectiveDigest_ = std::move(effectiveDigest);
        draw.effectiveCode_   = std::move(effectiveCode);
        draw.fetches_         = std::move(fetches);
        draw.attributes_      = std::move(attributes);
        draw.program_         = program[0];
        draw.context_         = program[1];
        draw.interpolators_   = program[2];
    }
};

} // namespace rerevved::gpu

namespace rerevved::gpu::guest_d3d
{

namespace
{

bool refuse(std::string& error, const char* reason)
{
    error = reason;
    return false;
}

std::uint32_t beWord(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

constexpr std::uint32_t kFetchSourceBits     = (0x3FU << 5) | (1U << 11) | (3U << 30);
constexpr std::uint32_t kFetchSourceRelative = 1U << 11;
namespace ucode                              = rex::graphics::ucode;

// The container translator starts r0.x as the vertex index, so a write to r0.x is the only way a later full
// fetch would address another vertex.
constexpr std::uint32_t kIndexSource = 0;
constexpr std::uint32_t kIndexX      = 0;

struct ProgramStep
{
    std::uint32_t slot  = 0;
    bool          fetch = false;
};

struct ProgramWalk
{
    bool                     unsupported = false;
    std::vector<ProgramStep> prefix, rest;
};

ProgramWalk walkProgram(std::span<const std::uint8_t> code)
{
    ProgramWalk                walk;
    const auto                 slots    = code.size() / 12;
    auto                       boundary = slots;
    std::optional<std::size_t> prefixEnd;
    std::vector<std::uint32_t> targets;
    for (std::size_t pair = 0; pair < boundary && (pair + 1) * 12 <= code.size(); ++pair)
    {
        const auto  w0 = beWord(code, pair * 12), w1 = beWord(code, pair * 12 + 4), w2 = beWord(code, pair * 12 + 8);
        std::size_t half = 0;
        for (const std::uint64_t cf : { w0 | std::uint64_t(w1 & 0xFFFF) << 32, w1 >> 16 | std::uint64_t(w2) << 16 })
        {
            const auto index  = pair * 2 + half++;
            const auto opcode = unsigned(cf >> 44);
            if (opcode == 0 || opcode == 12)
                continue;
            if (opcode != 1 && opcode != 2 && !prefixEnd)
                prefixEnd = index;
            if (opcode == 9 || opcode == 10)
                walk.unsupported = true;
            if (opcode == 7 || opcode == 8 || opcode == 11)
                targets.push_back(std::uint32_t(cf & 0x1FFF));
            const bool exec = (opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14;
            if (!exec)
                continue;
            const auto address = std::size_t(cf & 4095), count = std::size_t(cf >> 12 & 7);
            const auto sequence = unsigned(cf >> 16 & 4095);
            if (!address || address + count > slots)
            {
                walk.unsupported = true;
                continue;
            }
            boundary    = std::min(boundary, address);
            auto& steps = prefixEnd ? walk.rest : walk.prefix;
            for (std::size_t i = 0; i < count; ++i)
                steps.push_back({ static_cast<std::uint32_t>(address + i), bool(sequence >> (i * 2) & 1) });
        }
    }
    for (const auto target : targets)
        if (prefixEnd && target < *prefixEnd)
            walk.unsupported = true;
    return walk;
}

ucode::AluInstruction aluAt(std::span<const std::uint8_t> code, std::uint32_t slot)
{
    const std::uint32_t   words[3]{ beWord(code, std::size_t(slot) * 12), beWord(code, std::size_t(slot) * 12 + 4), beWord(code, std::size_t(slot) * 12 + 8) };
    ucode::AluInstruction instruction;
    std::memcpy(&instruction, words, sizeof instruction);
    return instruction;
}

bool fetchWritesIndexX(std::span<const std::uint8_t> code, std::uint32_t slot)
{
    const auto w0 = beWord(code, std::size_t(slot) * 12), w1 = beWord(code, std::size_t(slot) * 12 + 4);
    if (w0 >> 18 & 1U)
        return true;
    return ((w0 >> 12) & 63U) == kIndexSource && ucode::GetFetchDestinationComponentSwizzle(w1 & 0xFFFU, kIndexX) != ucode::FetchDestinationSwizzle::kKeep;
}

bool mayWriteIndexX(std::span<const std::uint8_t> code, const ProgramStep& step)
{
    if (step.fetch)
        return fetchWritesIndexX(code, step.slot);
    const auto alu = aluAt(code, step.slot);
    if (alu.is_export())
        return false;
    const bool vector = (alu.vector_write_mask() >> kIndexX & 1U) && (alu.vector_dest() == kIndexSource || alu.is_vector_dest_relative());
    const bool scalar = (alu.scalar_write_mask() >> kIndexX & 1U) && (alu.scalar_dest() == kIndexSource || alu.is_scalar_dest_relative());
    return vector || scalar;
}

} // namespace

static bool buildNativeCorpusDraw(const NativeCorpusPack&     pack,
                                  const SolidDrawInputs&      inputs,
                                  const CorpusVertexIdentity& identity,
                                  NativeCorpusDraw&           draw,
                                  std::string&                error)
{
    CorpusVertexResolution resolution;
    const auto             offsets = DeclaredFetchOffsets(inputs);
    if (!ResolveCorpusVertexShader(inputs, identity, pack.PreparedVertexStages(), offsets, inputs.arguments.stride, resolution) || !resolution.ok)
    {
        error = resolution.error.empty() ? "corpus_resolution_failed" : resolution.error;
        return false;
    }
    const auto* vertex = pack.VertexStage(resolution.candidate);
    if (!vertex || vertex->pixel || vertex->id != resolution.id || vertex->wordDigest != resolution.originalDigest ||
        resolution.candidate >= pack.PreparedVertexStages().size())
        return refuse(error, "corpus_resolution_mismatch");
    const auto& prepared = *pack.PreparedVertexStages()[resolution.candidate].active();

    const NativeCorpusStage* pixel = nullptr;
    if (inputs.pixelObject)
    {
        bool ambiguous = false;
        pixel          = pack.FindPixelStage(IndexedBufferMicrocodeWordDigest(inputs.pixelCode), &ambiguous);
        if (!pixel)
            return refuse(error, ambiguous ? "corpus_pixel_ambiguous" : "corpus_pixel_unknown");
        // The live metadata must describe the interface this stage was translated for: the interpolator registers
        // its inputs name are the registers the translation reads, no more and no fewer.
        if (inputs.pixelMetadata.size() < 32)
            return refuse(error, "corpus_pixel_interface");
        const auto inputCount = (beWord(inputs.pixelMetadata, 20) >> 5) & 31U;
        if (inputs.pixelMetadata.size() < 32 + std::size_t(inputCount) * 4)
            return refuse(error, "corpus_pixel_interface");
        std::vector<std::uint32_t> live;
        for (std::uint32_t input = 0; input < inputCount; ++input)
            live.push_back((beWord(inputs.pixelMetadata, 32 + std::size_t(input) * 4) >> 8) & 15U);
        std::ranges::sort(live);
        live.erase(std::ranges::unique(live).begin(), live.end());
        auto required = pixel->requirements.inputs;
        std::ranges::sort(required);
        required.erase(std::ranges::unique(required).begin(), required.end());
        if (live != required)
            return refuse(error, "corpus_pixel_interface");
    }

    std::vector<NativeGameplayVertexAttribute> attributes;
    std::vector<std::uint32_t>                 slots;
    std::vector<std::array<std::uint32_t, 3>>  textures;
    if (!DecodeShaderVertexFetches(resolution.code, attributes, &textures, &slots) || slots.size() != resolution.fetches.size() || attributes.size() != slots.size())
        return refuse(error, "corpus_fetch_interface");
    const auto& sites = vertex->requirements.fetchSites;
    if (resolution.fetches.empty())
        return refuse(error, "corpus_no_vertex_fetches");
    if (resolution.fetches.size() != sites.size() || resolution.fetches.size() > kNativeCorpusMaxFetchSites)
        return refuse(error, "corpus_fetch_interface");
    std::vector<std::size_t> siteOf(resolution.fetches.size());
    for (std::size_t index = 0; index < resolution.fetches.size(); ++index)
    {
        const auto found = std::ranges::find(sites, resolution.fetches[index].slot, &NativeCorpusFetchSite::slot);
        if (found == sites.end() || resolution.fetches[index].slot != slots[index])
            return refuse(error, "corpus_fetch_interface");
        siteOf[index] = static_cast<std::size_t>(found - sites.begin());
    }
    for (const auto site : siteOf)
        if (std::ranges::count(siteOf, site) != 1)
            return refuse(error, "corpus_fetch_interface");

    std::vector<NativeCorpusFetchControl> controls;
    controls.reserve(resolution.fetches.size());
    std::vector<std::uint32_t> sources;
    for (std::size_t index = 0; index < resolution.fetches.size(); ++index)
    {
        const auto&              fetch = resolution.fetches[index];
        NativeCorpusFetchControl control;
        control.slot                = fetch.slot;
        control.attribute           = static_cast<std::uint32_t>(index);
        control.destinationRegister = fetch.destinationRegister;
        for (std::size_t component = 0; component < 4; ++component)
        {
            control.swizzle[component] = static_cast<std::uint8_t>(fetch.destinationSwizzle[component]);
        }
        control.predicated         = fetch.predicated;
        control.predicateCondition = fetch.predicateCondition;
        control.mini               = fetch.mini;
        if (std::ranges::find(vertex->requirements.fetchDestinationRegisters, control.destinationRegister) == vertex->requirements.fetchDestinationRegisters.end())
            return refuse(error, "corpus_fetch_destination");
        controls.push_back(control);
        const auto word0 = beWord(resolution.code, std::size_t(fetch.slot) * 12);
        if (word0 & kFetchSourceRelative)
            return refuse(error, "corpus_fetch_source");
        sources.push_back(word0 & kFetchSourceBits);
    }

    // Clauses after the first conditional, jump or loop are not followed: they may hold no fetch.
    const auto walk = walkProgram(resolution.code);
    for (const auto& control : controls)
    {
        if (control.mini)
            continue;
        const auto word0 = beWord(resolution.code, std::size_t(control.slot) * 12);
        if (((word0 >> 5) & 63U) != kIndexSource || (word0 >> 30) != 0)
            return refuse(error, "corpus_fetch_source");
    }
    if (walk.unsupported || std::ranges::any_of(walk.rest, &ProgramStep::fetch))
        return refuse(error, "corpus_control_flow");
    const auto controlAt = [&](const ProgramStep& step) -> std::optional<std::size_t>
    {
        if (!step.fetch)
            return std::nullopt;
        const auto found = std::ranges::find(controls, step.slot, &NativeCorpusFetchControl::slot);
        return found == controls.end() ? std::nullopt : std::optional(static_cast<std::size_t>(found - controls.begin()));
    };
    using Layout              = std::optional<std::pair<std::uint32_t, std::uint32_t>>;
    bool                dirty = false;
    std::vector<Layout> inherited{ std::nullopt };
    for (const auto& step : walk.prefix)
    {
        const auto control = controlAt(step);
        if (control && !controls[*control].mini)
        {
            if (dirty)
                return refuse(error, "corpus_fetch_source");
            const Layout layout{ std::pair{ attributes[*control].fetchConstant, attributes[*control].strideBytes } };
            if (!controls[*control].predicated)
                inherited.clear();
            inherited.push_back(layout);
        }
        else if (control)
        {
            const Layout layout{ std::pair{ attributes[*control].fetchConstant, attributes[*control].strideBytes } };
            if (std::ranges::any_of(inherited, [&](const Layout& possible)
                                    {
                                        return possible != layout;
                                    }))
                return refuse(error, "corpus_mini_fetch_inheritance");
        }
        if (mayWriteIndexX(resolution.code, step))
            dirty = true;
    }

    // The patch moves whole instructions between the stage's fetch slots, so the sources of the effective fetches
    // are those of the original ones. Words the resolver kept without a declaration may be another draw's.
    std::vector<std::uint32_t> original;
    for (std::size_t record = 0; record < prepared.fetchSlots().size(); ++record)
        original.push_back(beWord(prepared.fetchTemplates(), record * 12) & kFetchSourceBits);
    std::ranges::sort(original);
    std::ranges::sort(sources);
    if (original != sources)
        return refuse(error, "corpus_fetch_source");

    std::array<std::uint32_t, 3> program{};
    const auto                   metadata = prepared.metadata();
    if (pixel)
    {
        SolidDrawInputs fold;
        fold.variant = inputs.variant;
        fold.vertexMetadata.assign(metadata.begin(), metadata.end());
        fold.pixelMetadata = inputs.pixelMetadata;
        fold.state.assign(0x3500, 0);
        auto                      code = prepared.manifest().code;
        std::vector<std::uint8_t> state;
        std::string               foldError;
        if (!FoldSolidShaderMetadata(fold, code, state, foldError))
        {
            error = "corpus_program_fold: " + foldError;
            return false;
        }
        program = { beWord(state, 0x2920), beWord(state, 0x2924), beWord(state, 0x2928) };
    }
    else
        program = { beWord(metadata, 8), beWord(metadata, 12), 0 };

    std::vector<NativeCorpusFetchControl> ordered(controls.size());
    for (std::size_t index = 0; index < controls.size(); ++index)
        ordered[siteOf[index]] = controls[index];
    NativeCorpusDrawFactory::Set(draw, vertex, pixel, resolution.effectiveDigest, std::move(resolution.code), std::move(ordered), std::move(attributes), program);
    return true;
}

namespace
{

// Each thread keeps the latest result per slot and a hit needs every byte equal; the hash only picks the slot,
// so a reused guest address holding other bytes can never answer for old ones.
struct DrawMemoKey
{
    std::uint64_t                                generation = 0;
    const void*                                  stages     = nullptr;
    std::array<std::uint32_t, 4>                 scalars{};
    std::array<std::span<const std::uint8_t>, 9> bytes;
    const CorpusVertexDefinitions*               definitions     = nullptr;
    bool                                         definitionsRead = false;
};

struct DrawMemoEntry
{
    bool                                     filled = false, ok = false;
    std::uint64_t                            generation = 0;
    const void*                              stages     = nullptr;
    std::array<std::uint32_t, 4>             scalars{};
    std::array<std::vector<std::uint8_t>, 9> bytes;
    CorpusVertexDefinitions                  definitions;
    bool                                     definitionsRead = false;
    NativeCorpusDraw                         draw;
    std::string                              error;
};

constexpr std::size_t kDrawMemoSlots       = 256;
constexpr std::size_t kDrawMemoMaxKeyBytes = 64 * 1024;

std::size_t drawMemoSlot(const DrawMemoKey& key)
{
    std::uint64_t hash = key.generation * 0x9E3779B97F4A7C15ULL;
    for (const auto scalar : key.scalars)
        hash = (hash ^ scalar) * 0x9E3779B97F4A7C15ULL;
    for (const auto bytes : key.bytes)
        hash = (hash * 0x9E3779B97F4A7C15ULL) ^ XXH3_64bits(bytes.data(), bytes.size());
    hash = (hash * 0x9E3779B97F4A7C15ULL) ^ (key.definitions->header[0] + key.definitions->floats.size() * 31 + key.definitions->int4.size() * 131);
    return std::size_t(hash % kDrawMemoSlots);
}

bool drawMemoMatches(const DrawMemoEntry& entry, const DrawMemoKey& key)
{
    if (!entry.filled || entry.generation != key.generation || entry.stages != key.stages || entry.scalars != key.scalars || entry.definitionsRead != key.definitionsRead || !(entry.definitions == *key.definitions))
        return false;
    for (std::size_t i = 0; i < key.bytes.size(); ++i)
        if (!std::ranges::equal(entry.bytes[i], key.bytes[i]))
            return false;
    return true;
}

} // namespace

bool MakeNativeCorpusDraw(const NativeCorpusPack&     pack,
                          const SolidDrawInputs&      inputs,
                          const CorpusVertexIdentity& identity,
                          NativeCorpusDraw&           draw,
                          std::string&                error)
{
    draw = {};
    error.clear();
    if (!pack.loaded())
        return refuse(error, "corpus_pack_unloaded");
    DrawMemoKey key;
    key.generation       = pack.generation();
    key.stages           = pack.PreparedVertexStages().data();
    key.scalars          = { inputs.arguments.stride, inputs.variant, inputs.pixelObject != 0, inputs.declarationAddress != 0 };
    key.bytes            = { identity.vertexCode, identity.vertexMetadata, identity.fetchRecords, identity.fetchTemplates, inputs.pixelCode, inputs.pixelMetadata, inputs.declaration, inputs.swizzleTable, inputs.formatTable };
    key.definitions      = &identity.definitions;
    key.definitionsRead  = identity.definitionsRead;
    std::size_t keyBytes = 0;
    for (const auto bytes : key.bytes)
        keyBytes += bytes.size();
    if (keyBytes > kDrawMemoMaxKeyBytes)
        return buildNativeCorpusDraw(pack, inputs, identity, draw, error);

    thread_local std::array<DrawMemoEntry, kDrawMemoSlots> memo;
    auto&                                                  entry = memo[drawMemoSlot(key)];
    if (drawMemoMatches(entry, key))
    {
        CountVertexShaderIdentityHit();
        draw  = entry.draw;
        error = entry.error;
        return entry.ok;
    }
    CountVertexShaderIdentityMiss();
    const bool ok = buildNativeCorpusDraw(pack, inputs, identity, draw, error);
    // The builder and the metadata fold turn a caught std::bad_alloc into a refusal
    // that names it; that is this call's memory, not the draw, so it is not kept.
    // Shader creation can supply a missing stage before the next identical draw.
    if (!ok && (error == "guest_vertex_shader_pending" || error.find(std::bad_alloc().what()) != std::string::npos))
        return false;
    // The entry answers only once it is complete: a failure while filling it
    // leaves it empty, never a matching key over half a result.
    entry.filled          = false;
    entry.generation      = key.generation;
    entry.stages          = key.stages;
    entry.scalars         = key.scalars;
    entry.definitions     = identity.definitions;
    entry.definitionsRead = key.definitionsRead;
    for (std::size_t i = 0; i < key.bytes.size(); ++i)
        entry.bytes[i].assign(key.bytes[i].begin(), key.bytes[i].end());
    entry.draw   = draw;
    entry.error  = error;
    entry.ok     = ok;
    entry.filled = true;
    return ok;
}

} // namespace rerevved::gpu::guest_d3d

namespace rerevved::gpu::guest_d3d
{

namespace
{

thread_local std::size_t lastFamily = kNoFamily;

std::array<std::array<LeanCounter, 2>, kNativeDrawFamilyTallySlots> familyTallies{};

} // namespace

std::size_t LastNativeDrawFamily() noexcept
{
    return lastFamily;
}

void NoteNativeDrawFamilyBuilt(std::size_t position) noexcept
{
    lastFamily = position;
    LeanAdd(familyTallies[std::min(position, kNativeDrawFamilyTallySlots - 1)][0], 1);
}

NativeDrawFamilyTallies NativeDrawFamilyTally() noexcept
{
    NativeDrawFamilyTallies out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = { familyTallies[i][0].Read(), familyTallies[i][1].Read() };
    return out;
}

NativeFrameDrawBuilder ComposeNativeDrawFamilies(std::vector<NativeDrawFamily> families)
{
    const auto build = [](const std::vector<NativeDrawFamily>& families, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail, std::optional<std::size_t>* claimer = nullptr, bool claiming = false)
    {
        detail.clear();
        lastFamily = kNoFamily;
        for (std::size_t i = 0; i < families.size(); ++i)
        {
            if (claiming)
                SceneClaimScope::Claimant(i);
            switch (families[i](submission, draw, detail))
            {
                case NativeDrawFamilyResult::Built:
                    lastFamily = i;
                    if (claimer)
                        *claimer = i;
                    return true;
                case NativeDrawFamilyResult::Refused:
                    lastFamily = i;
                    if (claimer)
                        *claimer = i;
                    return false;
                case NativeDrawFamilyResult::NotMine:
                    break;
            }
        }
        return false;
    };
    // A scene family's fast table is consulted before any family runs, but only when the families before it are
    // the registry's, whose declines of a scene colour draw its key covers. In any other composition an earlier
    // family may read what the key does not.
    const auto scene      = std::ranges::find_if(families, [](const NativeDrawFamily& family)
                                                 {
                                                return family.target<SceneCorpusFamily>() != nullptr;
                                                 });
    auto       sceneIndex = static_cast<std::size_t>(scene - families.begin());
    if (sceneIndex < families.size() && families[sceneIndex].target<SceneCorpusFamily>()->Vouched() != sceneIndex)
        sceneIndex = families.size();
    std::shared_ptr<UiDrawFastTable> ui;
    std::size_t                      uiPrefix = 0;
    std::vector<std::uint64_t>       uiIds;
    for (const auto& family : families)
    {
        const auto* info = UiDrawFastFamilyOf(family);
        if (!info || (ui && info->table != ui))
            break;
        ui = info->table;
        ui->NameFamily(uiPrefix++, info->name);
        uiIds.push_back(info->id);
    }
    if (ui)
        ui->Bind(uiIds);
    auto composed = [families = std::move(families), build, sceneIndex, ui, uiPrefix](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        ShadowReadScope                scope(sceneIndex < families.size());
        std::optional<SceneClaimScope> claim;
        if (sceneIndex < families.size())
            claim.emplace(*families[sceneIndex].target<SceneCorpusFamily>(), submission);
        const bool                 claiming = claim && claim->Armed();
        UiDrawFastTable::Recording recording;
        DrawProfileMark(DrawProfileStage::Scopes);
        if (ui)
        {
            std::size_t claimer = 0;
            const auto  served  = ui->Lookup(submission, uiPrefix, draw, detail, claimer, recording);
            DrawProfileMark(DrawProfileStage::Lookup);
            switch (served)
            {
                case UiDrawFastTable::Serve::Miss:
                    break;
                case UiDrawFastTable::Serve::Hit:
                    DrawProfileClassify(DrawProfileClass::UiHit);
                    lastFamily = claimer;
                    return true;
                case UiDrawFastTable::Serve::Patched:
                    lastFamily = claimer;
                    return true;
                case UiDrawFastTable::Serve::HitVerify:
                {
                    DrawProfileClassify(DrawProfileClass::UiHit);
                    NativeDrawReplayRecipe built;
                    std::string            builtDetail;
                    DrainNativeDrawHits();
                    const bool ok = build(families, submission, built, builtDetail);
                    ui->Judge(claimer, draw, detail, built, builtDetail, ok, submission);
                    draw   = std::move(built);
                    detail = std::move(builtDetail);
                    return ok;
                }
            }
        }
        if (sceneIndex < families.size())
        {
            const auto& fast = *families[sceneIndex].target<SceneCorpusFamily>();
            detail.clear();
            std::size_t claimant = sceneIndex;
            const auto  repeat   = fast.ServeRepeat(submission, draw, detail, claimant);
            DrawProfileMark(DrawProfileStage::Serve);
            switch (repeat)
            {
                case SceneCorpusFamily::Repeat::Miss:
                    if (submission.hook == NativeDrawHook::IndexedBuffer)
                        DrawProfileClassify(submission.caller == kLeaderDrawCaller ? DrawProfileClass::LeaderMiss : DrawProfileClass::SceneMiss);
                    break;
                case SceneCorpusFamily::Repeat::Hit:
                    DrawProfileClassify(claimant != sceneIndex ? DrawProfileClass::LeaderHit : DrawProfileClass::SceneHit);
                    lastFamily = claimant;
                    return true;
                case SceneCorpusFamily::Repeat::HitVerify:
                {
                    DrawProfileClassify(claimant != sceneIndex ? DrawProfileClass::LeaderHit : DrawProfileClass::SceneHit);
                    NativeDrawReplayRecipe built;
                    std::string            builtDetail;
                    DrainNativeDrawHits();
                    const bool ok = build(families, submission, built, builtDetail, nullptr, claiming);
                    fast.Judge(draw, detail, built, builtDetail, ok);
                    draw   = std::move(built);
                    detail = std::move(builtDetail);
                    return ok;
                }
            }
        }
        DrainNativeDrawHits();
        std::optional<std::size_t> claimer;
        const bool                 built = build(families, submission, draw, detail, &claimer, claiming);
        DrawProfileMark(DrawProfileStage::Build);
        if (sceneIndex < families.size())
            families[sceneIndex].target<SceneCorpusFamily>()->EndLookup(claimer && *claimer < sceneIndex ? claimer : std::nullopt);
        if (ui)
            ui->Finish(recording, submission, uiPrefix, built, claimer, draw, detail);
        DrawProfileMark(DrawProfileStage::File);
        return built;
    };
    return [composed = std::move(composed)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        const bool built = composed(submission, draw, detail);
        LeanAdd(familyTallies[std::min(lastFamily, kNativeDrawFamilyTallySlots - 1)][built ? 0 : 1], 1);
        return built;
    };
}

NativeDrawFamily MakeSolidPanelDrawFamily(ReadMemory read, NativeDrawFamilyShader shader)
{
    return [build = MakeSolidPanelDrawBuilder(std::move(read), std::move(shader))](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        if (build(submission, draw, detail))
            return NativeDrawFamilyResult::Built;
        return detail.empty() ? NativeDrawFamilyResult::NotMine : NativeDrawFamilyResult::Refused;
    };
}

ReadMemory NativeDrawObjectSnapshot(const ReadMemory& read, const SolidDrawInputs& inputs)
{
    const auto device                       = std::uint64_t(inputs.arguments.graphics) + 0x3194;
    ReadMemory snapshot                     = read;
    static_cast<GuestMemoryRead&>(snapshot) = [read, device, pixel = inputs.pixelObject, vertex = inputs.vertexObject](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
    {
        if (!physical && address == device && size == 8)
        {
            std::vector<std::uint8_t> objects(8);
            for (unsigned c = 0; c < 4; ++c)
            {
                objects[c]     = static_cast<std::uint8_t>(pixel >> (24 - c * 8));
                objects[4 + c] = static_cast<std::uint8_t>(vertex >> (24 - c * 8));
            }
            return GuestBytes(std::move(objects));
        }
        return read(address, size, physical);
    };
    return snapshot;
}

bool ReadDrawCorpusIdentity(const ReadMemory& read, const SolidDrawInputs& inputs, CorpusVertexIdentity& identity, std::string& error)
{
    return ReadCorpusVertexIdentity(inputs.arguments.graphics, NativeDrawObjectSnapshot(read, inputs), identity, error);
}

namespace
{

bool linkageExtent(std::span<const std::uint8_t> metadata, std::size_t& extent)
{
    const auto at = [&](std::size_t offset) -> std::uint32_t
    {
        return offset + 4 <= metadata.size() ? (std::uint32_t(metadata[offset]) << 24) | (std::uint32_t(metadata[offset + 1]) << 16) | (std::uint32_t(metadata[offset + 2]) << 8) | metadata[offset + 3] : 0;
    };
    if (metadata.size() < 36)
        return false;
    const std::size_t skipped = at(24), elements = at(28), count = (at(20) >> 5) & 31;
    const auto        interpolators = (skipped + 9 + elements) * 4, lists = interpolators + count * 4;
    if (skipped > 4096 || elements > 32 || lists > metadata.size())
        return false;
    extent = lists;
    for (std::size_t i = 0; i < count; ++i)
    {
        auto offset = lists + std::size_t((at(interpolators + i * 4) >> 16) & 0xFFF) * 4;
        for (unsigned step = 0;; ++step, offset += 4)
        {
            if (step == 4096 || offset + 4 > metadata.size())
                return false;
            if (at(offset) & 0x1000)
            {
                extent = std::max(extent, offset + 4);
                break;
            }
        }
    }
    return true;
}

} // namespace

bool CorpusMetadataMatches(std::span<const std::uint8_t> metadata, const CorpusVertexIdentity& identity)
{
    // The inputs hold the metadata through its whole linkage data (the corpus route reads it for unlinked draws
    // too), so a change anywhere in it is seen; the identity may hold more.
    std::size_t extent = 0;
    return linkageExtent(identity.vertexMetadata, extent) && metadata.size() >= extent && metadata.size() <= identity.vertexMetadata.size() &&
           std::equal(metadata.begin(), metadata.end(), identity.vertexMetadata.begin());
}

bool CorpusIdentityMatchesInputs(const SolidDrawInputs& inputs, const CorpusVertexIdentity& identity)
{
    return CorpusIdentityMatchesInputs(inputs, {}, identity);
}

bool CorpusIdentityMatchesInputs(const SolidDrawInputs& inputs, std::span<const std::pair<std::uint32_t, std::uint32_t>> literalRegisters, const CorpusVertexIdentity& identity)
{
    if (inputs.vertexCode != identity.vertexCode || inputs.fetchRecords != identity.fetchRecords || inputs.fetchTemplates != identity.fetchTemplates)
        return false;
    if (!CorpusMetadataMatches(inputs.vertexMetadata, identity))
        return false;
    CorpusVertexDefinitions held;
    std::string             error;
    return identity.definitionsRead && ParseGuestVertexDefinitions(inputs.vertexLiterals, literalRegisters, held, error) && held == identity.definitions;
}

bool NativeCorpusPairListed(const NativeCorpusFamily& family, const NativeCorpusStage& vertex, const NativeCorpusStage& pixel)
{
    return std::ranges::any_of(family.pairs, [&](const NativeCorpusFamilyPair& pair)
                               {
                                   return pair.vertex == vertex.id && pair.pixel == pixel.id;
                               });
}

std::string_view NativeCorpusPairVariantGap(const NativeCorpusStage& vertex, const NativeCorpusStage& pixel, bool screenSpace)
{
    std::vector<NativeCorpusTextureBinding>                   expected;
    std::map<std::uint32_t, NativeDrawReplayTextureDimension> dimensions;
    for (const auto* stage : { &vertex, &pixel })
        for (const auto& texture : stage->requirements.textures)
            dimensions.emplace(texture.slot, texture.dimension);
    for (const auto& [slot, dimension] : dimensions)
        expected.push_back({ slot, static_cast<std::uint32_t>(expected.size()), dimension });
    bool wrapper = false, bound = false;
    for (const auto& variant : vertex.variants)
        if (variant.screenSpacePosition == screenSpace && !variant.userClipPlane)
        {
            wrapper = true;
            bound   = bound || variant.textureBindings == expected;
        }
    if (!wrapper)
        return "vertex_variant";
    const auto signatureServed = [&](const std::vector<std::uint32_t>& signature)
    {
        return std::ranges::any_of(pixel.variants, [&](const NativeCorpusVariant& variant)
                                   {
                                       return variant.centroidInputs == signature && variant.textureBindings == expected;
                                   });
    };
    std::vector<std::uint32_t> every;
    for (const auto input : pixel.requirements.inputs)
        if (input < 16)
            every.push_back(input);
    const bool served = signatureServed({}) && signatureServed(every) &&
                        std::ranges::all_of(pixel.variants, [&](const NativeCorpusVariant& variant)
                                            {
                                                return signatureServed(variant.centroidInputs);
                                            });
    if (!bound || !served)
        return "texture_binding";
    return {};
}

bool NativeCorpusAttributesEqual(std::span<const NativeGameplayVertexAttribute> attributes, std::span<const NativeGameplayVertexAttribute> expected)
{
    return attributes.size() == expected.size() && std::ranges::equal(attributes, expected, [](const auto& a, const auto& b)
                                                                      {
                                                                          return a.fetchConstant == b.fetchConstant && a.strideBytes == b.strideBytes && a.offsetBytes == b.offsetBytes && a.format == b.format &&
                                                                                 a.isSigned == b.isSigned && a.normalized == b.normalized;
                                                                      });
}

bool CheckNativeCorpusFamily(const NativeCorpusPack& pack, std::string_view name, std::string_view contract, std::span<const NativeCorpusForm> forms, std::string& summary, std::string& error)
{
    const auto fail = [&](std::string_view what, std::string_view detail = {})
    {
        error = std::format("{}_family_{}", name, what);
        if (!detail.empty())
            error += std::format(": {}", detail);
        return false;
    };
    const auto* manifest = pack.FindFamily(name);
    if (!manifest)
        return fail("missing");
    if (manifest->contract != contract)
        return fail("contract", manifest->contract);
    const auto listed = [&](const NativeCorpusStage& stage)
    {
        return std::ranges::find(manifest->stages, stage.id) != manifest->stages.end();
    };
    for (const auto& id : manifest->stages)
    {
        const auto* stage = pack.FindStage(id);
        if (!stage)
            return fail("stage", id);
        if (!stage->pixel && (!stage->requirements.textures.empty() || stage->requirements.vertexTextureFetch))
            return fail("texture_slot", id);
    }
    for (const auto& form : forms)
    {
        bool        ambiguous = false;
        const auto* pixel     = pack.FindPixelStage(form.pixelDigest, &ambiguous);
        if (!pixel || !listed(*pixel))
            return fail(ambiguous ? "pixel_ambiguous" : "pixel", form.pixelDigest.substr(0, 16));
        if (!NativeCorpusExportsBoundTargets(*pixel, form.targets))
            return fail("color_targets", pixel->id);
        const auto& textures = pixel->requirements.textures;
        bool        slots    = textures.size() == form.textures;
        for (std::size_t i = 0; slots && i < textures.size(); ++i)
            slots = textures[i].slot == i && textures[i].dimension == NativeDrawReplayTextureDimension::Texture2D;
        if (!slots)
            return fail("texture_slot", pixel->id);
        const auto interfaceMatches = [&](const NativeCorpusStage& vertex)
        {
            const auto& sites = vertex.requirements.fetchSites;
            return !vertex.pixel && listed(vertex) && !vertex.requirements.vertexTextureFetch && sites.size() == form.fetches &&
                   std::ranges::none_of(sites, [](const NativeCorpusFetchSite& site)
                                        {
                                            return site.miniFetch || site.predicated;
                                        });
        };
        std::size_t pairs = 0;
        bool        wrong = false;
        for (const auto& pair : manifest->pairs)
        {
            if (pair.pixel != pixel->id)
                continue;
            const auto* vertex = pack.FindStage(pair.vertex);
            ++pairs;
            wrong = wrong || !vertex || !interfaceMatches(*vertex);
        }
        if (!pairs || wrong)
            return fail("pairs", form.pixelDigest.substr(0, 16));
    }
    summary = std::format("({} forms, {} pairs)", forms.size(), manifest->pairs.size());
    return true;
}

namespace
{

std::uint32_t panelWord(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("adapter_input_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void panelRequire(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

constexpr std::array<NativeGameplayVertexAttribute, 2> kPanelAttributes{ { { 95, 8, 0, 25, true, false }, { 95, 8, 4, 6, false, true } } };

constexpr std::array<NativeCorpusForm, 1> kPanelForms{ { { kSolidPanelPixelWordDigest, 0, 2 } } };

} // namespace

bool BuildSolidPanelCorpusDraw(const SolidDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& error)
{
    error.clear();
    try
    {
        const auto& a = inputs.arguments;
        panelRequire((a.caller == 0x82303E40 || a.caller == 0x82303E90) && a.primitive == 4 && a.stride == 8 && a.minimumVertex == 0 && a.indexFormat == 1 &&
                         a.vertexCount && a.indexCount && a.indexCount % 3 == 0,
                     "adapter_unsupported_indexed_up_tuple");
        panelRequire(inputs.state.size() == 0x3500 && !(inputs.state[0x2ABC] & 0x40) && !(inputs.state[0x2ABE] & 0x40), "adapter_conditional_or_recorded_shader");
        panelRequire(panelWord(inputs.vertexMetadata, 28) == 2, "adapter_solid_fetch_count");
        panelRequire(inputs.declaration.size() == 24, "adapter_solid_declaration_count");
        for (const auto* literals : { &inputs.vertexLiterals, &inputs.pixelLiterals })
            panelRequire(literals->size() <= 20 || (panelWord(*literals, 20) & 0xFFFF) == 0, "adapter_shader_resource_literals");
        // Read only now, so an earlier refusal keeps the catalog order.
        CorpusVertexIdentity identity;
        if (!identitySource(identity, error))
            return false;
        if (!CorpusIdentityMatchesInputs(inputs, identity))
        {
            error = "panel_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, error))
            return false;
        const auto* vertex = corpus.vertex();
        const auto* pixel  = corpus.pixel();
        if (!vertex || !pixel || !NativeCorpusPairListed(family, *vertex, *pixel))
        {
            error = "panel_corpus_pair_unlisted";
            return false;
        }
        if (!CheckFetchDeclarationOffsets(inputs, kSolidAttributeOffsets, error))
            return false;

        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, error))
            return false;
        panelRequire(inputs.vertices.size() == std::uint64_t(a.vertexCount) * 8 && inputs.indices.size() == std::uint64_t(a.indexCount) * 2 && !(a.vertices & 3U),
                     "adapter_geometry_extent_or_alignment");
        auto       registers = GuestDrawRegisters(effectiveState);
        const auto base      = static_cast<std::uint32_t>((std::uint64_t(a.vertices) & 0x1FFFFFFFULL) + (((std::uint64_t(a.vertices) >> 20) + 512) & 0x1000));
        registers[0x48BE]    = base | 3U;
        registers[0x48BF]    = static_cast<std::uint32_t>(inputs.vertices.size()) | 0x10000002U;
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, base, inputs.vertices } } };
        std::vector<std::uint32_t>                         vertexWords, pixelWords;
        for (std::size_t i = 0; i + 4 <= corpus.effectiveCode().size(); i += 4)
            vertexWords.push_back(panelWord(corpus.effectiveCode(), i));
        for (std::size_t i = 0; i + 4 <= inputs.pixelCode.size(); i += 4)
            pixelWords.push_back(panelWord(inputs.pixelCode, i));
        NativeGameplayDrawView view;
        view.registers       = registers;
        view.vertexMicrocode = vertexWords;
        view.pixelMicrocode  = pixelWords;
        view.vertexFetches   = fetches;
        view.indexBytes      = inputs.indices;
        view.primitive       = a.primitive;
        view.indexCount      = a.indexCount;
        view.indexFormat     = 0;
        NativeGameplayDrawTarget target;
        target.fullViewportTarget = true;
        target.width              = 1280;
        target.height             = 720;
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            panelRequire(panelWord(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "adapter_viewport_shadow_scale_mismatch");
        if (!NativeCorpusAttributesEqual(corpus.attributes(), kPanelAttributes))
        {
            error = "adapter_recipe_rejected: panel_vertex_fetch_layout";
            return false;
        }
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, native, error))
        {
            error = "adapter_recipe_rejected: " + error;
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

NativeDrawFamily MakeSolidPanelCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest)
{
    const auto* manifest = pack ? pack->FindFamily("panel") : nullptr;
    if (!manifest)
        throw std::invalid_argument("panel_family_missing");
    return [read, pack, family = *manifest, pixelDigest = std::string(pixelDigest)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        SolidDrawInputs inputs;
        struct Recycle
        {
            SolidDrawInputs& inputs;
            ~Recycle()
            {
                ReturnStateBuffer(std::move(inputs.state));
            }
        } recycle{ inputs };
        detail.clear();
        if (submission.hook != NativeDrawHook::IndexedUp || (submission.caller != 0x82303E40 && submission.caller != 0x82303E90))
            return NativeDrawFamilyResult::NotMine;
        std::uint32_t stride = 0;
        try
        {
            stride = panelWord(read(std::uint64_t(submission.stack) + 84, 4, false), 0);
        }
        catch (const std::exception& exception)
        {
            detail = exception.what();
            return NativeDrawFamilyResult::Refused;
        }
        const auto&              r = submission.arguments;
        const IndexedUpArguments arguments{ r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], stride, submission.caller };
        if (!ReadSolidDrawInputs(arguments, read, inputs, detail, pixelDigest, true))
            return detail.empty() ? NativeDrawFamilyResult::NotMine : NativeDrawFamilyResult::Refused;
        detail.clear();
        // Through this draw's own object pair, so the live binding cannot answer for another draw's stage.
        const NativeCorpusIdentitySource identitySource = [&](CorpusVertexIdentity& identity, std::string& error)
        {
            return ReadDrawCorpusIdentity(read, inputs, identity, error);
        };
        NativeDrawReplayRecipe built;
        if (BuildSolidPanelCorpusDraw(inputs, identitySource, *pack, family, built, detail))
        {
            draw = std::move(built);
            return NativeDrawFamilyResult::Built;
        }
        return detail.empty() ? NativeDrawFamilyResult::NotMine : NativeDrawFamilyResult::Refused;
    };
}

NativeDrawFamilyRegistration SolidPanelDrawFamily()
{
    return { "solid panel", "panel", "solid adapter capture", AdmitShaderDrawFamily<LoadSolidPanelShader, MakeSolidPanelDrawFamily>, [](std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 if (!CheckNativeCorpusFamily(*pack, "panel", kPanelFamilyContract, kPanelForms, summary, error))
                     return false;
                 family = MakeSolidPanelCorpusDrawFamily(std::move(read), std::move(pack));
                 return true;
             } };
}

NativeFrameDrawBuilder MakeBootDrawBuilder(ReadMemory read, NativeDrawFamilyShader panel, NativeDrawFamilyShader label, std::shared_ptr<const GfxDrawCatalog> gfx, NativeDrawFamilyShader sceneMesh, NativeDrawFamilyShader movie)
{
    std::vector<NativeDrawFamily> families;
    if (panel)
        families.push_back(MakeSolidPanelDrawFamily(read, std::move(panel)));
    if (label)
        families.push_back(MakeLabelDrawFamily(read, std::make_shared<LabelDrawShaders>(LabelDrawShaders{ *label, std::nullopt })));
    if (gfx)
        families.push_back(MakeGfxDrawFamily(read, std::move(gfx)));
    if (sceneMesh)
        families.push_back(MakeSceneMeshDrawFamily(read, std::move(sceneMesh)));
    if (movie)
        families.push_back(MakeMovieDrawFamily(read, std::move(movie)));
    return ComposeNativeDrawFamilies(std::move(families));
}

} // namespace rerevved::gpu::guest_d3d
