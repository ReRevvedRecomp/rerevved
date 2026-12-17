#include "native_draw_shader_words.h"

#include "indexed_buffer_draw_inputs.h"
#include "native_frame_assembler.h"
#include "shader_resource_literals.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include <rex/crypto/sha256.h>

namespace rerevved::gpu::guest_d3d
{

namespace
{

std::uint32_t word(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() != 4)
        throw std::runtime_error("shader_words_extent");
    return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
}

std::uint32_t be(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("shader_words_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void putBe(std::vector<std::uint8_t>& bytes, std::uint32_t value)
{
    for (unsigned c = 0; c < 4; ++c)
        bytes.push_back(static_cast<std::uint8_t>(value >> (24 - c * 8)));
}

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

constexpr std::size_t kMaxStageBytes = 64 * 1024;
constexpr std::size_t kHeaderWords   = 9;
// The linkage patch's no-op for an unused export (0x826AD760).
constexpr std::array<std::uint32_t, 3> kDisabledExport{ 0xC8000000, 0, 0x02000000 };

std::span<const std::uint8_t> slotBytes(std::span<const std::uint8_t> code, std::size_t slot)
{
    return code.subspan(slot * 12, 12);
}

// An export an earlier draw already turned into the no-op cannot tell a non-corpus shader whose export differs;
// the completeness of the corpus enumeration covers that.
bool linkageSiteValid(std::span<const std::uint8_t> live, std::span<const std::uint8_t> original)
{
    const auto w0 = be(live, 0), w1 = be(live, 4), w2 = be(live, 8);
    if (w1 == be(original, 4) && w2 == be(original, 8) && (w0 & ~15U) == (be(original, 0) & ~15U))
        return true;
    return (w0 & ~15U) == kDisabledExport[0] && w1 == kDisabledExport[1] && w2 == kDisabledExport[2];
}

std::vector<std::uint8_t> instructionKinds(std::span<const std::uint8_t> code)
{
    const auto                slots    = code.size() / 12;
    auto                      boundary = slots;
    std::vector<std::uint8_t> kinds(slots, 0);
    for (std::size_t pair = 0; pair < boundary; ++pair)
    {
        const std::uint64_t w0 = be(code, pair * 12), w1 = be(code, pair * 12 + 4), w2 = be(code, pair * 12 + 8);
        for (const std::uint64_t cf : { w0 | (w1 & 0xFFFF) << 32, w1 >> 16 | w2 << 16 })
        {
            const auto opcode = unsigned(cf >> 44);
            if (!(opcode >= 1 && opcode <= 6) && opcode != 13 && opcode != 14)
                continue;
            const auto address = std::size_t(cf & 4095), count = std::size_t(cf >> 12 & 7);
            const auto sequence = unsigned(cf >> 16 & 4095);
            require(address > pair && address + count <= slots, "corpus_stage_exec_clause");
            boundary = std::min(boundary, address);
            for (std::size_t step = 0; step < count; ++step)
            {
                const auto slot = address + step;
                const auto kind = static_cast<std::uint8_t>((sequence >> (step * 2) & 1) ? ((be(code, slot * 12) & 31) == 0 ? 2 : 3) : 1);
                kinds[slot]     = kinds[slot] == 0 || kinds[slot] == kind ? kind : 4;
            }
        }
    }
    for (std::size_t slot = 0; slot < boundary; ++slot)
        kinds[slot] = 5;
    return kinds;
}

bool metadataComplete(std::span<const std::uint8_t> live)
{
    if (live.size() < kHeaderWords * 4)
        return false;
    const std::size_t skipped = be(live, 24), elements = be(live, 28), count = (be(live, 20) >> 5) & 31;
    if (skipped > 4096 || elements > 32)
        return false;
    const auto interpolators = (skipped + kHeaderWords + elements) * 4, lists = interpolators + count * 4;
    if (live.size() < lists)
        return false;
    for (std::size_t i = 0; i < count; ++i)
    {
        auto offset = lists + std::size_t((be(live, interpolators + i * 4) >> 16) & 0xFFF) * 4;
        for (unsigned step = 0;; ++step, offset += 4)
        {
            if (step == 4096 || offset + 4 > live.size())
                return false;
            if (be(live, offset) & 0x1000)
                break;
        }
    }
    return true;
}

bool metadataMatches(const PreparedCorpusVertexStage& stage, const CorpusVertexIdentity& in)
{
    const auto&                         m    = stage.manifest();
    const std::span<const std::uint8_t> live = in.vertexMetadata;
    for (std::size_t index = 1; index < kHeaderWords; ++index)
        if (be(live, index * 4) != m.header[index])
            return false;
    const auto interpolators = (std::size_t(m.header[6]) + kHeaderWords + m.fetchRecords.size()) * 4;
    const auto lists         = interpolators + m.interpolators.size() * 4;
    if (live.size() < lists || !std::equal(live.begin() + kHeaderWords * 4, live.begin() + lists, stage.metadata().begin() + kHeaderWords * 4))
        return false;
    for (std::size_t i = 0; i < m.interpolators.size(); ++i)
    {
        const auto first = lists + std::size_t((m.interpolators[i] >> 16) & 0xFFF) * 4;
        for (std::size_t j = 0; j < m.linkageLists[i].size(); ++j)
            if (first + j * 4 + 4 > live.size() || be(live, first + j * 4) != m.linkageLists[i][j])
                return false;
    }
    for (std::size_t i = 0; i < m.fetchRecords.size(); ++i)
        if (be(in.fetchRecords, i * 4) != m.fetchRecords[i])
            return false;
    return m.definitions == in.definitions;
}

// Fetch sites are not compared: replay rewrites them from the templates, which the resolver already requires
// to be the candidate's original fetch words. That rests on the guest evidence's premise that the patched code
// never aliases the templates at +68; it is not proven independently.
bool sitesMatch(const PreparedCorpusVertexStage& stage, std::span<const std::uint8_t> live)
{
    const auto sites = stage.siteKinds();
    for (std::size_t slot = 0; slot < sites.size(); ++slot)
    {
        const auto mine = slotBytes(live, slot), original = slotBytes(stage.manifest().code, slot);
        if (sites[slot] == 0 && !std::ranges::equal(mine, original))
            return false;
        if (sites[slot] == 2 && !linkageSiteValid(mine, original))
            return false;
    }
    return true;
}

void replay(const PreparedCorpusVertexStage& stage, const SolidDrawInputs& in, std::span<const std::uint8_t> live, std::span<const std::uint32_t> admittedOffsets, std::uint32_t stride, CorpusVertexResolution& result)
{
    const auto&     original = stage.manifest().code;
    SolidDrawInputs patch;
    patch.variant            = in.variant;
    patch.arguments.stride   = stride;
    patch.declarationAddress = in.declarationAddress;
    patch.vertexCode         = original;
    patch.vertexMetadata.assign(stage.metadata().begin(), stage.metadata().end());
    patch.pixelMetadata = in.pixelMetadata;
    patch.fetchTemplates.assign(stage.fetchTemplates().begin(), stage.fetchTemplates().end());
    patch.declaration  = in.declaration;
    patch.swizzleTable = in.swizzleTable;
    patch.formatTable  = in.formatTable;
    for (const auto record : stage.manifest().fetchRecords)
        putBe(patch.fetchRecords, record);

    // 0x826AD150 patches only with a declaration and fetch records.
    const bool  patches = in.declarationAddress && !stage.fetchSlots().empty();
    std::string error;
    auto        code = original;
    if (in.pixelObject)
    {
        std::vector<std::uint8_t> ignored;
        const bool                folded = FoldSolidShaderMetadata(patch, code, ignored, error, true);
        require(folded, error.c_str());
    }
    std::vector<PatchedFetchSite> sites;
    if (patches)
    {
        std::vector<std::uint8_t> patched;
        const bool                ok = PatchVertexFetch(patch, code, admittedOffsets, patched, error, stride, &sites);
        require(ok, error.c_str());
        code = std::move(patched);
    }
    else
    {
        for (const auto slot : stage.fetchSlots())
            std::ranges::copy(slotBytes(live, slot), code.begin() + std::ptrdiff_t(slot) * 12);
    }
    require(code.size() == original.size(), "replay_outside_patch_site");
    const auto kinds = stage.siteKinds();
    for (std::size_t slot = 0; slot < kinds.size(); ++slot)
        require(kinds[slot] || std::ranges::equal(slotBytes(code, slot), slotBytes(original, slot)), "replay_outside_patch_site");

    std::vector<NativeGameplayVertexAttribute> attributes;
    std::vector<std::uint32_t>                 slots;
    std::vector<std::array<std::uint32_t, 3>>  textures;
    require(DecodeShaderVertexFetches(code, attributes, &textures, &slots), "fetch_controls_unmodeled");
    for (std::uint32_t attribute = 0; attribute < slots.size(); ++attribute)
    {
        NativeVertexFetchControl control;
        control.slot               = slots[attribute];
        control.sourceRecord       = kNoRecord;
        control.declarationElement = kNoDeclarationElement;
        const auto w0 = be(code, std::size_t(control.slot) * 12), w1 = be(code, std::size_t(control.slot) * 12 + 4), w2 = be(code, std::size_t(control.slot) * 12 + 8);
        require(!(w0 >> 18 & 1), "fetch_destination_relative");
        control.destinationRegister = w0 >> 12 & 63;
        for (unsigned component = 0; component < 4; ++component)
        {
            const auto value = (w1 >> (component * 3)) & 7;
            require(value != 6, "fetch_destination_swizzle_reserved");
            control.destinationSwizzle[component] = static_cast<FetchComponent>(value);
        }
        control.predicated         = w1 >> 31 & 1;
        control.predicateCondition = w2 >> 31 & 1;
        control.mini               = w1 >> 30 & 1;
        if (const auto site = std::ranges::find(sites, control.slot, &PatchedFetchSite::slot); site != sites.end())
        {
            control.sourceRecord       = site->sourceRecord;
            control.declarationElement = site->declarationElement;
        }
        result.fetches.push_back(control);
    }
    result.effectiveDigest = IndexedBufferMicrocodeWordDigest(code);
    result.code            = std::move(code);
}

} // namespace

// Draw workers only read fully validated stages. The pack owns the binding,
// so a second creation of the same shader never replaces storage under a draw.
struct PreparedCorpusVertexStage::Binding
{
    std::mutex                mutex;
    std::atomic<bool>         ready{ false };
    PreparedCorpusVertexStage stage;
};

const PreparedCorpusVertexStage* PreparedCorpusVertexStage::active() const noexcept
{
    if (!binding_)
        return prepared_ ? this : nullptr;
    return binding_->ready.load(std::memory_order_acquire) ? &binding_->stage : nullptr;
}

bool PreparedCorpusVertexStage::bind(std::span<const std::uint8_t> code, std::string& error) const
{
    if (!binding_ || code.size() != manifest_.header[1])
        return false;
    const std::lock_guard lock(binding_->mutex);
    if (binding_->ready.load(std::memory_order_relaxed))
        return std::ranges::equal(code, binding_->stage.manifest().code);
    auto stage = manifest_;
    stage.guestCodeDigest.clear();
    stage.code.assign(code.begin(), code.end());
    if (!PrepareCorpusVertexStage(stage, binding_->stage, error))
        return false;
    binding_->ready.store(true, std::memory_order_release);
    return true;
}

bool BindGuestVertexShader(std::uint32_t address, const ReadMemory& read, std::span<const PreparedCorpusVertexStage> corpus, std::string& error)
{
    error.clear();
    try
    {
        constexpr std::uint64_t end         = 1ULL << 32;
        constexpr std::uint64_t headerBytes = kHeaderWords * 4;
        const auto              load        = [&](std::uint64_t offset, std::uint64_t size)
        {
            require(address && address + offset + size <= end, "guest_vertex_container_extent");
            auto bytes = read(address + offset, size, false);
            require(bytes.size() == size, "guest_vertex_container_unreadable");
            return bytes;
        };
        // Xenos container sizes and offsets are big endian. Its stage metadata
        // locates the code relative to the start of the physical section.
        const auto header = load(0, headerBytes);
        require(be(header, 0) == 0x102A1101, "guest_vertex_container_type");
        const std::uint64_t virtualSize = be(header, 4), physicalSize = be(header, 8), metadata = be(header, 24);
        require(address + virtualSize + physicalSize <= end && metadata >= headerBytes && metadata + headerBytes <= virtualSize, "guest_vertex_container_extent");
        const auto          stageHeader = load(metadata, 8);
        const std::uint64_t offset = be(stageHeader, 0), size = be(stageHeader, 4);
        require(offset % 4 == 0 && size && size % 12 == 0 && size <= kMaxStageBytes && offset + size <= physicalSize, "guest_vertex_code_extent");
        const auto code    = load(virtualSize + offset, size);
        const auto digest  = rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(code.data()), code.size()));
        bool       matched = false;
        for (const auto& stage : corpus)
        {
            if (stage.manifest().guestCodeDigest != digest)
                continue;
            if (!stage.bind(code, error))
            {
                if (error.empty())
                    error = "guest_vertex_code_mismatch";
                return false;
            }
            matched = true;
        }
        require(matched, "guest_vertex_shader_unknown");
        return true;
    }
    catch (const std::exception& ex)
    {
        error = ex.what();
        return false;
    }
}

bool PrepareCorpusVertexStage(const CorpusVertexStage& manifest, PreparedCorpusVertexStage& prepared, std::string& error)
{
    prepared = {};
    error.clear();
    try
    {
        PreparedCorpusVertexStage result;
        result.manifest_     = manifest;
        const auto& stage    = result.manifest_;
        const auto& code     = stage.code;
        const bool  deferred = !stage.guestCodeDigest.empty();
        const auto  size     = deferred ? stage.header[1] : code.size();
        const auto  slots    = size / 12;
        require(size && size % 12 == 0 && size <= kMaxStageBytes, "corpus_stage_code_extent");
        if (deferred)
        {
            require(code.empty(), "corpus_stage_code_source");
            result.binding_ = std::make_shared<PreparedCorpusVertexStage::Binding>();
        }
        else
            require(IndexedBufferMicrocodeWordDigest(code) == stage.wordDigest, "corpus_stage_digest");
        const auto interpolatorCount = (stage.header[5] >> 5) & 31;
        require(stage.header[1] == size && stage.interpolators.size() == interpolatorCount && stage.linkageLists.size() == interpolatorCount, "corpus_stage_header");
        require(stage.fetchRecords.size() == stage.header[7] && stage.header[7] <= 32 && stage.fieldWords.size() == stage.header[6] && stage.header[6] <= 4096, "corpus_stage_header");
        const auto instructions = instructionKinds(code);
        auto&      kinds        = result.siteKinds_;
        kinds.assign(slots, 0);
        for (const auto record : stage.fetchRecords)
        {
            const auto slot = record & 0xFFF;
            require(slot < slots && kinds[slot] == 0, "corpus_stage_fetch_slot");
            require(deferred || instructions[slot] == 2, "corpus_stage_fetch_site_kind");
            kinds[slot] = 1;
            result.fetchSlots_.push_back(slot);
            if (deferred)
                continue;
            const auto original = slotBytes(code, slot);
            result.fetchTemplates_.insert(result.fetchTemplates_.end(), original.begin(), original.end());
        }
        std::vector<std::optional<std::uint32_t>> flat;
        for (std::size_t i = 0; i < stage.interpolators.size(); ++i)
        {
            const auto& list  = stage.linkageLists[i];
            const auto  first = std::size_t((stage.interpolators[i] >> 16) & 0xFFF);
            require(!list.empty() && list.size() <= 4096, "corpus_stage_linkage_lists");
            if (flat.size() < first + list.size())
                flat.resize(first + list.size());
            for (std::size_t j = 0; j < list.size(); ++j)
            {
                const bool last = j + 1 == list.size();
                require(bool(list[j] & 0x1000) == last && (list[j] & 0xFFF) < slots, "corpus_stage_linkage_lists");
                require(!flat[first + j] || *flat[first + j] == list[j], "corpus_stage_linkage_lists");
                flat[first + j] = list[j];
                const auto slot = list[j] & 0xFFF;
                require(kinds[slot] != 1, "corpus_stage_patch_sites_overlap");
                require(deferred || (instructions[slot] == 1 && (be(code, slot * 12) >> 15 & 1)), "corpus_stage_linkage_site_kind");
                if (!kinds[slot])
                {
                    kinds[slot] = 2;
                    result.linkageSlots_.push_back(slot);
                }
            }
        }
        std::ranges::sort(result.linkageSlots_);
        for (const auto value : stage.header)
            putBe(result.metadata_, value);
        for (const auto value : stage.fieldWords)
            putBe(result.metadata_, value);
        for (const auto value : stage.fetchRecords)
            putBe(result.metadata_, value);
        for (const auto value : stage.interpolators)
            putBe(result.metadata_, value);
        for (const auto& value : flat)
            putBe(result.metadata_, value.value_or(0));
        require(result.metadata_.size() <= kMaxStageBytes, "corpus_stage_metadata_extent");
        result.prepared_ = true;
        prepared         = std::move(result);
        return true;
    }
    catch (const std::exception& exception)
    {
        prepared = {};
        error    = exception.what();
        return false;
    }
}

std::vector<std::uint32_t> DeclaredFetchOffsets(const SolidDrawInputs& inputs)
{
    std::vector<std::uint32_t> offsets;
    for (std::size_t element = 0; element + 12 <= inputs.declaration.size(); element += 12)
        offsets.push_back(be(inputs.declaration, element) & 0xFFFF);
    if (std::ranges::find(offsets, 0U) == offsets.end())
        offsets.push_back(0);
    return offsets;
}

bool ParseGuestVertexDefinitions(std::span<const std::uint8_t> table, std::span<const std::pair<std::uint32_t, std::uint32_t>> registers, CorpusVertexDefinitions& definitions, std::string& error)
{
    definitions = {};
    error.clear();
    try
    {
        if (table.empty())
        {
            require(registers.empty(), "vertex_definitions_malformed");
            return true;
        }
        require(table.size() >= 20, "vertex_definitions_malformed");
        const std::size_t size = be(table, 16);
        require(size % 4 == 0 && table.size() == 20 + size, "vertex_definitions_malformed");
        definitions.present = true;
        for (unsigned i = 0; i < 4; ++i)
            definitions.header[i] = be(table, i * 4);
        const auto count = size / 4;
        const auto at    = [&](std::size_t index)
        {
            return be(table, 20 + index * 4);
        };
        std::size_t position = 0, used = 0;
        for (;; position += 2)
        {
            require(position < count, "vertex_definitions_malformed");
            const auto head = at(position);
            if (!head)
            {
                ++position;
                break;
            }
            require(position + 2 <= count, "vertex_definitions_malformed");
            CorpusVertexDefinitions::Float record{ head >> 16, {} };
            for (std::uint32_t k = 0; k < (head & 0xFFFF); ++k, ++used)
            {
                require(used < registers.size() && registers[used].first == kShaderLiteralRegisterBase + record.registerIndex * 4 + k, "vertex_definitions_malformed");
                record.values.push_back(registers[used].second);
            }
            definitions.floats.push_back(std::move(record));
        }
        require(used == registers.size(), "vertex_definitions_malformed");
        for (;;)
        {
            require(position < count, "vertex_definitions_malformed");
            const auto head = at(position);
            if (!head)
            {
                ++position;
                break;
            }
            const std::size_t values = head & 0xFFFF;
            require(position + 2 + values <= count, "vertex_definitions_malformed");
            CorpusVertexDefinitions::Int4 record{ head >> 16, {}, at(position + 1 + values) };
            for (std::size_t k = 0; k < values; ++k)
                record.values.push_back(at(position + 1 + k));
            definitions.int4.push_back(std::move(record));
            position += 2 + values;
        }
        for (; position < count; ++position)
            definitions.trailingWords.push_back(at(position));
        return true;
    }
    catch (const std::exception& exception)
    {
        definitions = {};
        error       = exception.what();
        return false;
    }
}

namespace
{

struct IdentityRead
{
    std::uint64_t             address = 0, size = 0;
    bool                      physical = false;
    std::vector<std::uint8_t> bytes;
};

// The identity of a VS object is a function of the bytes its reads returned, so a thread keeps the last identity
// per slot and serves it only while `view` still shows every read. A failed read is never kept.
struct IdentityMemoEntry
{
    bool                      filled = false, pixel = false;
    std::uint32_t             vertex = 0;
    std::vector<IdentityRead> reads;
    CorpusVertexIdentity      identity;
};

constexpr std::size_t kIdentityMemoSlots    = 256;
constexpr std::size_t kIdentityMemoMaxBytes = 64 * 1024;

bool identityReadsCurrent(const std::vector<IdentityRead>& reads, const GuestMemoryView& view)
{
    return std::ranges::all_of(reads, [&](const IdentityRead& entry)
                               {
                                   const auto bytes = view(entry.address, entry.size, entry.physical);
                                   return bytes.size() == entry.size && std::ranges::equal(bytes, entry.bytes);
                               });
}

} // namespace

bool ReadCorpusVertexIdentity(std::uint32_t device, const ReadMemory& read, CorpusVertexIdentity& identity, std::string& error)
{
    identity = {};
    error.clear();
    try
    {
        const auto                objectsAddress = std::uint64_t(device) + 0x3194;
        std::vector<IdentityRead> reads;
        std::uint64_t             readBytes = 0;
        const auto                recorded  = [&](std::uint64_t address, std::uint64_t size, bool physical, bool journaled = true) -> GuestBytes
        {
            auto bytes = read(address, size, physical);
            CountVertexShaderIdentityBytes(bytes.size());
            if (read.view && bytes.size() == size && journaled)
            {
                readBytes += size;
                reads.push_back({ address, size, physical, std::vector<std::uint8_t>(bytes.begin(), bytes.end()) });
            }
            return bytes;
        };
        const auto fetch = [&](std::uint64_t address, std::uint64_t size, bool physical, bool journaled = true)
        {
            std::vector<std::uint8_t> bytes;
            if (address > UINT32_MAX)
                throw std::runtime_error("corpus_identity_unreadable");
            try
            {
                bytes = recorded(address, size, physical, journaled);
            }
            catch (const std::exception&)
            {
                throw std::runtime_error("corpus_identity_unreadable");
            }
            require(bytes.size() == size, "corpus_identity_unreadable");
            return bytes;
        };
        const auto objects = fetch(objectsAddress, 8, false, false);
        const auto pixel = be(objects, 0), vertex = be(objects, 4);
        require(vertex != 0, "corpus_identity_vertex_unset");
        thread_local std::array<IdentityMemoEntry, kIdentityMemoSlots> memo;
        auto&                                                          slot = memo[(std::uint64_t(vertex) * 0x9E3779B97F4A7C15ULL >> 32) % kIdentityMemoSlots];
        if (read.view && slot.filled && slot.vertex == vertex && slot.pixel == bool(pixel) && identityReadsCurrent(slot.reads, read.view))
        {
            identity = slot.identity;
            return true;
        }
        const auto header = fetch(vertex, 912, false);
        // Variant 1 (a vertex-only draw whose header word +872 has bit 0x20) keeps
        // its templates at +416; the fetch patch models only variant 0.
        require(!(!pixel && (be(header, 872) & 0x20)), "corpus_identity_variant_unsupported");
        const auto        metadataAddress = std::uint64_t(vertex) + be(header, 896) + 872;
        auto              metadata        = fetch(metadataAddress, 36, false);
        const std::size_t skipped = be(metadata, 24), elements = be(metadata, 28), count = (be(metadata, 20) >> 5) & 31;
        require(skipped <= 4096 && elements <= 32, "corpus_identity_metadata_extent");
        const auto interpolators = (skipped + kHeaderWords + elements) * 4, lists = interpolators + count * 4;
        require(lists <= kMaxStageBytes, "corpus_identity_metadata_extent");
        if (lists > metadata.size())
            metadata = fetch(metadataAddress, lists, false);
        for (std::size_t i = 0; i < count; ++i)
        {
            auto offset = lists + std::size_t((be(metadata, interpolators + i * 4) >> 16) & 0xFFF) * 4;
            for (unsigned step = 0;; ++step, offset += 4)
            {
                require(step < 4096 && offset + 4 <= kMaxStageBytes, "corpus_identity_linkage_list");
                if (offset + 4 > metadata.size())
                    metadata = fetch(metadataAddress, offset + 4, false);
                if (be(metadata, offset) & 0x1000)
                    break;
            }
        }
        const auto codeSize = be(metadata, 4);
        require(codeSize && codeSize % 4 == 0 && codeSize <= kMaxStageBytes, "corpus_identity_code_extent");
        const std::uint64_t raw = std::uint64_t(be(header, 32)) + be(metadata, 0);
        require(raw <= UINT32_MAX, "corpus_identity_code_extent");
        identity.vertexCode     = fetch((raw & 0x1FFFFFFF) + (((raw >> 20) + 512) & 0x1000), codeSize, true);
        identity.vertexMetadata = std::move(metadata);
        if (elements)
        {
            identity.fetchRecords   = fetch(metadataAddress + (skipped + kHeaderWords) * 4, elements * 4, false);
            identity.fetchTemplates = fetch(std::uint64_t(vertex) + 68, elements * 12, false);
        }
        std::vector<std::uint8_t> table;
        std::uint64_t             tableAddress = 0;
        if (const auto relative = be(header, 892))
        {
            tableAddress           = std::uint64_t(vertex) + 872 + relative;
            table                  = fetch(tableAddress, 20, false);
            const std::size_t size = be(table, 16);
            require(size % 4 == 0 && size <= kShaderLiteralMaxTableBytes, "corpus_identity_literals");
            table = fetch(tableAddress, 20 + size, false);
            require(be(table, 16) == size, "corpus_identity_literals");
        }
        ReadMemory snapshot                     = read;
        static_cast<GuestMemoryRead&>(snapshot) = [&](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
        {
            const auto slice = [&](const std::vector<std::uint8_t>& bytes, std::uint64_t base) -> std::optional<GuestBytes>
            {
                if (physical || bytes.empty() || address < base || address + size > base + bytes.size())
                    return std::nullopt;
                const auto first = bytes.begin() + std::ptrdiff_t(address - base);
                return GuestBytes(std::vector<std::uint8_t>(first, first + std::ptrdiff_t(size)));
            };
            if (auto bytes = slice(header, vertex))
                return std::move(*bytes);
            if (auto bytes = slice(table, tableAddress))
                return std::move(*bytes);
            return recorded(address, size, physical);
        };
        std::vector<ShaderLiteralRange>                      ranges;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> registers;
        std::string                                          literalError;
        require(ReadShaderResourceLiterals(snapshot, vertex, false, ranges, registers, literalError), "corpus_identity_literals");
        std::string parseError;
        require(ParseGuestVertexDefinitions(table, registers, identity.definitions, parseError), "corpus_identity_literals");
        identity.definitionsRead = true;
        if (read.view && readBytes + identity.vertexCode.size() + identity.vertexMetadata.size() <= kIdentityMemoMaxBytes)
        {
            // The entry answers only once complete: copy first, publish last.
            slot.filled   = false;
            slot.vertex   = vertex;
            slot.pixel    = bool(pixel);
            auto kept     = identity;
            slot.reads    = std::move(reads);
            slot.identity = std::move(kept);
            slot.filled   = true;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        identity = {};
        error    = exception.what();
        return false;
    }
}

bool ResolveCorpusVertexShader(const SolidDrawInputs& inputs, const CorpusVertexIdentity& identity, std::span<const PreparedCorpusVertexStage> corpus, std::span<const std::uint32_t> admittedOffsets, std::uint32_t stride, CorpusVertexResolution& resolution)
{
    resolution        = {};
    const auto refuse = [&](const char* reason)
    {
        resolution.ok    = false;
        resolution.error = reason;
        resolution.fetches.clear();
        resolution.code.clear();
        return false;
    };
    try
    {
        const auto& live = identity.vertexCode;
        if (live.empty() || live.size() % 12 != 0)
            return refuse("vertex_code_size");
        if (!metadataComplete(identity.vertexMetadata))
            return refuse("vertex_metadata_incomplete");
        const std::size_t elements = be(identity.vertexMetadata, 28);
        if (identity.fetchRecords.size() != elements * 4 || identity.fetchTemplates.size() != elements * 12)
            return refuse("vertex_metadata_incomplete");
        if (!identity.definitionsRead)
            return refuse("vertex_definitions_unread");
        std::vector<std::size_t> survivors;
        // Promotion rejects stages indistinguishable after linkage. Binding
        // another stage can satisfy a pending draw, never invalidate a match.
        bool identified = false, pending = false;
        for (std::size_t i = 0; i < corpus.size(); ++i)
        {
            const auto& record = corpus[i];
            if (!record.prepared())
                return refuse("corpus_stage_unprepared");
            if (record.manifest().header[1] != live.size() || !metadataMatches(record, identity))
                continue;
            const auto* bound = record.active();
            if (!bound)
            {
                pending = true;
                continue;
            }
            const auto& stage = *bound;
            if (!std::ranges::equal(identity.fetchTemplates, stage.fetchTemplates()))
                continue;
            identified = true;
            if (sitesMatch(stage, live))
                survivors.push_back(i);
        }
        if (survivors.size() > 1)
        {
            for (const auto index : survivors)
                resolution.ambiguous.push_back(corpus[index].manifest().id);
            return refuse("ambiguous_candidates");
        }
        if (survivors.empty())
            return refuse(pending ? "guest_vertex_shader_pending" : identified ? "mutation_outside_patch_site"
                                                                               : "no_corpus_candidate");
        const auto& stage         = *corpus[survivors.front()].active();
        const auto& m             = stage.manifest();
        resolution.match          = std::ranges::equal(live, m.code) ? CorpusVertexMatch::ExactOriginal : CorpusVertexMatch::Reconstructed;
        resolution.candidate      = survivors.front();
        resolution.id             = m.id;
        resolution.originalDigest = m.wordDigest;
        replay(stage, inputs, live, admittedOffsets, stride, resolution);
        resolution.ok = true;
        return true;
    }
    catch (const std::exception& exception)
    {
        refuse("");
        resolution.error = exception.what();
        return false;
    }
}

bool HostPatchedVertexDigest(std::uint32_t device, std::uint32_t stride, const ReadMemory& read, std::string& digest, std::string& error)
{
    digest.clear();
    IndexedBufferDrawInputs inputs;
    bool                    patches = false;
    if (!ReadHostPatchInputs(device, stride, read, inputs, patches, error))
        return false;
    if (!patches)
    {
        digest = IndexedBufferMicrocodeWordDigest(inputs.vertexCode);
        return true;
    }
    try
    {
        const auto offsets  = DeclaredFetchOffsets(inputs);
        const auto identity = MemoizedVertexShaderIdentity(inputs, offsets, bool(inputs.pixelObject), stride);
        if (!identity->ok)
        {
            error = identity->error;
            return false;
        }
        digest = identity->digest;
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool ReadNativeDrawShaderWords(const NativeDrawSubmission& submission, const ReadMemory& read, NativeDrawShaderWords& words, std::string& error)
{
    words = {};
    error.clear();
    try
    {
        const auto objects = read(std::uint64_t(submission.Graphics()) + 0x3194, 8, false);
        CountVertexShaderIdentityBytes(objects.size());
        if (objects.size() != 8)
            throw std::runtime_error("shader_objects_unreadable");
        const auto pixel = word(std::span(objects).first(4)), vertex = word(std::span(objects).subspan(4));
        if (!vertex || !pixel)
            throw std::runtime_error("shader_object_unset");
        // Stream 0's stride in bytes, where each hook's lowerer finds it. The VS
        // is digested as this draw's fetch patch leaves it: the words in guest
        // memory follow the guest's last patch, which a consumed draw skips.
        const auto strideWord = [&](std::uint64_t address)
        {
            const auto bytes = read(address, 4, false);
            CountVertexShaderIdentityBytes(bytes.size());
            if (bytes.size() != 4)
                throw std::runtime_error("shader_stride_unreadable");
            return word(bytes);
        };
        const auto strideBytes = [&]() -> std::uint32_t
        {
            if (submission.hook == NativeDrawHook::IndexedUp)
                return strideWord(std::uint64_t(submission.stack) + 84);
            if (submission.hook == NativeDrawHook::NonindexedUp)
                return submission.arguments[4];
            return (strideWord(std::uint64_t(submission.Graphics()) + 0x30F0) >> 24) * 4;
        };
        std::string patchError;
        if (!HostPatchedVertexDigest(submission.Graphics(), strideBytes(), read, words.vertex, patchError))
            throw std::runtime_error(patchError);
        words.pixel = PixelShaderWordDigest(pixel, read);
        return true;
    }
    catch (const std::exception& exception)
    {
        words = {};
        error = exception.what();
        return false;
    }
}

} // namespace rerevved::gpu::guest_d3d
