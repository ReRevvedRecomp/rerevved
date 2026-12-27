#include "scene_draw_adapter.h"

#include "gpu/d3d12/native_texture_upload.h"
#include "native_draw_profile.h"
#include "resource_mirror_registry.h"
#include "scene_input_epoch.h"
#include "scene_mesh_draw_adapter.h"
#include "shadow_race_probe.h"
#include "shadow_reads.h"
#include "ui_draw_fast.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include <rex/hash.h>
#include <rex/logging.h>

namespace rerevved::gpu::guest_d3d
{

namespace
{

constexpr std::uint32_t kVertexTextureSlot = 16;

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("scene_input_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) |
           (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

std::vector<std::uint32_t> microcode(std::span<const std::uint8_t> bytes)
{
    require(!bytes.empty() && bytes.size() % 4 == 0, "scene_microcode_extent");
    std::vector<std::uint32_t> words;
    for (std::size_t i = 0; i < bytes.size(); i += 4)
        words.push_back(word(bytes, i));
    return words;
}

bool inStage(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& registers, bool pixel)
{
    const auto first = kShaderLiteralRegisterBase + (pixel ? kShaderLiteralPixelFirst * 4 : 0);
    return std::ranges::all_of(registers, [&](const auto& entry)
                               {
                                   return entry.first >= first && entry.first < first + 1024;
                               });
}

bool sceneCaller(std::uint64_t caller)
{
    return std::ranges::find(kSceneDrawCallers, caller) != kSceneDrawCallers.end();
}

// 37 is k_32_32_FLOAT and 57 is k_32_32_32_FLOAT, as signed floats; 6 is k_8_8_8_8 as
// unsigned bytes, normalized or integer (such as blend indices).
bool sceneAttribute(const NativeGameplayVertexAttribute& attribute, std::uint32_t stride)
{
    const bool          bytes = attribute.format == 6;
    const std::uint32_t size  = attribute.format == 57 ? 12U : (attribute.format == 37 ? 8U : (bytes ? 4U : 0U));
    return size && attribute.fetchConstant == 95 && attribute.strideBytes == stride && attribute.offsetBytes >= 0 && attribute.offsetBytes % 4 == 0 &&
           std::uint32_t(attribute.offsetBytes) + size <= stride && attribute.isSigned == !bytes && (bytes || !attribute.normalized);
}

void requireSceneDraw(const IndexedBufferDrawInputs& inputs, std::size_t textures)
{
    require(inputs.inputsComplete && inputs.textureFetches.size() == textures && inputs.textureBaseBytes.size() == textures && inputs.textureMipBytes.size() == textures,
            "scene_inputs_incomplete");
    const auto width  = inputs.indexFormat ? 4U : 2U;
    const bool caller = inputs.arguments.caller == kParticleDrawCaller ? inputs.primitive == 4 : sceneCaller(inputs.arguments.caller);
    require(caller && (inputs.primitive == 4 || inputs.primitive == 6) && !inputs.baseVertex && inputs.indexCount &&
                (inputs.primitive == 6 || inputs.indexCount % 3 == 0) && inputs.indexFormat <= 1 && inputs.indexEndian == (inputs.indexFormat ? 2U : 1U) &&
                indexBytes(inputs).size() == std::uint64_t(inputs.indexCount) * width,
            "scene_draw_tuple");
    RequireZPrepassAsOneDraw(inputs, "scene");
    require(inputs.streams == std::vector<std::uint32_t>{ 0 } && inputs.streamFetches.size() == 1 && inputs.streamBytes.size() == 1, "scene_stream_form");
    require(inStage(inputs.vertexLiteralRegisters, false) && inStage(inputs.pixelLiteralRegisters, true), "scene_literal_stage");
}

std::string sceneCode(const std::string& code)
{
    constexpr std::string_view leader = "leader_";
    return code.starts_with(leader) ? "scene_" + code.substr(leader.size()) : code;
}

} // namespace

std::vector<const SceneDrawShader*> SceneDrawCatalog::WithPixel(std::string_view pixelWordDigest) const
{
    std::vector<const SceneDrawShader*> found;
    for (const auto& entry : entries)
        if (entry.shader.pixelGuestWordDigest == pixelWordDigest)
            found.push_back(&entry);
    return found;
}

std::vector<IndexedBufferPixelShader> ScenePixelShaders(const SceneDrawCatalog& catalog)
{
    std::vector<IndexedBufferPixelShader> shaders;
    for (const auto& entry : catalog.entries)
    {
        const auto found = std::ranges::find(shaders, std::string_view(entry.shader.pixelGuestWordDigest), &IndexedBufferPixelShader::wordDigest);
        if (found == shaders.end())
            shaders.push_back({ entry.shader.pixelGuestWordDigest, entry.pixelTextures, entry.vertexTexture });
        else
            found->vertexTexture |= entry.vertexTexture;
    }
    return shaders;
}

const SceneTargetForm* FindSceneTargetForm(std::span<const std::uint32_t> registers)
{
    const auto found = std::ranges::find_if(kSceneTargetForms, [&](const SceneTargetForm& form)
                                            {
                                                return registers[0x2000] == form.surfaceInfo && registers[0x2001] == form.colorInfo &&
                                                       registers[0x2002] == form.depthInfo && registers[0x2082] == form.scissor;
                                            });
    return found == kSceneTargetForms.end() ? nullptr : &*found;
}

namespace
{

NativeGameplayDrawTarget SceneDrawTarget(const SceneTargetForm& form)
{
    NativeGameplayDrawTarget target;
    target.width  = form.width;
    target.height = form.height;
    // The host holds k_2_10_10_10 as Rgb10a2 and k_16_16 as Rg16Snorm, as
    // the frame assembler decodes RB_COLOR_INFO.
    const auto format = SceneTargetColorFormat(form);
    target.format     = format == 2 ? NativeDrawReplayTargetFormat::Rgb10a2 : format == 4 ? NativeDrawReplayTargetFormat::Rg16Snorm
                                                                                          : NativeDrawReplayTargetFormat::Rgba8;
    if (form.sampleCount == 4 && form.width == 1280 && form.height == 720)
        target.fullViewportTarget = true;
    else
    {
        target.sampleCount = form.sampleCount;
        target.sampleMask  = form.sampleCount == 4 ? 9 : 1;
    }
    return target;
}

} // namespace

bool LoadSceneDrawCatalog(const std::filesystem::path& directory, SceneDrawCatalog& catalog, std::string& error)
{
    catalog = {};
    error.clear();
    std::vector<NativeGameplayShaderInterface> shaders, depthOnly;
    if (!LoadNativeGameplayShaders(directory, shaders, error) || !AdmitSceneDrawShaders(std::move(shaders), catalog, error))
        return false;
    if (!LoadNativeDepthOnlyShaders(directory, depthOnly, error))
    {
        catalog = {};
        return false;
    }
    for (auto& shader : depthOnly)
        catalog.depthOnly.push_back({ std::move(shader) });
    return true;
}

std::vector<std::string_view> SceneDepthOnlyVertexShaders(const SceneDrawCatalog& catalog)
{
    std::vector<std::string_view> shaders;
    for (const auto& entry : catalog.depthOnly)
        if (std::ranges::find(shaders, std::string_view(entry.shader.vertexGuestWordDigest)) == shaders.end())
            shaders.push_back(entry.shader.vertexGuestWordDigest);
    return shaders;
}

bool AdmitSceneDrawShaders(std::vector<NativeGameplayShaderInterface> shaders, SceneDrawCatalog& catalog, std::string& error)
{
    catalog = {};
    error.clear();
    try
    {
        require(!shaders.empty(), "scene_catalog_empty");
        for (auto& shader : shaders)
        {
            SceneDrawShader entry;
            const auto&     slots = shader.textureFetchSlots;
            entry.vertexTexture   = !slots.empty() && slots.back() == kVertexTextureSlot;
            entry.pixelTextures   = static_cast<std::uint32_t>(slots.size() - (entry.vertexTexture ? 1 : 0));
            for (std::uint32_t i = 0; i < entry.pixelTextures; ++i)
                require(slots[i] == i, "scene_catalog_textures");
            for (const auto& other : catalog.entries)
                require(other.shader.pixelGuestWordDigest != shader.pixelGuestWordDigest || other.pixelTextures == entry.pixelTextures, "scene_catalog_textures");
            const auto& attributes = shader.vertexAttributes;
            require(!attributes.empty(), "scene_catalog_layout");
            entry.stride = attributes[0].strideBytes;
            require(entry.stride && entry.stride % 4 == 0 && entry.stride / 4 <= 0xFF, "scene_catalog_layout");
            for (const auto& attribute : attributes)
            {
                require(sceneAttribute(attribute, entry.stride), "scene_catalog_layout");
                entry.attributeOffsets.push_back(std::uint32_t(attribute.offsetBytes));
            }
            entry.shader = std::move(shader);
            catalog.entries.push_back(std::move(entry));
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        catalog = {};
        error   = exception.what();
        return false;
    }
}

namespace
{

template <typename Value>
class BytesMemo
{
public:
    static constexpr std::size_t kMaxEntries = 1024;

    const Value* Find(std::span<const std::uint8_t> bytes) const
    {
        const auto [first, last] = index.equal_range(XXH3_64bits(bytes.data(), bytes.size()));
        for (auto found = first; found != last; ++found)
            if (const auto& entry = entries[found->second]; std::ranges::equal(entry.bytes, bytes))
                return &entry.value;
        return nullptr;
    }

    const Value& Insert(std::span<const std::uint8_t> bytes, Value value)
    {
        if (entries.size() >= kMaxEntries)
        {
            entries.clear();
            index.clear();
        }
        // The entry exists before its index names it, so a failed insertion leaves
        // no index to a missing entry.
        entries.push_back({ { bytes.begin(), bytes.end() }, std::move(value) });
        try
        {
            index.emplace(XXH3_64bits(bytes.data(), bytes.size()), entries.size() - 1);
        }
        catch (...)
        {
            entries.pop_back();
            throw;
        }
        return entries.back().value;
    }

private:
    struct Entry
    {
        std::vector<std::uint8_t> bytes;
        Value                     value;
    };

    std::deque<Entry>                                   entries;
    std::unordered_multimap<std::uint64_t, std::size_t> index;
};

// Compared piece by piece, without joining them. The hash reads each piece's size and at most
// kHashedBytes of its head, so only the comparison reads whole pieces.
template <typename Value>
class PiecesMemo
{
public:
    static constexpr std::size_t kMaxEntries  = 1024;
    static constexpr std::size_t kMaxPieces   = 16;
    static constexpr std::size_t kHashedBytes = 32;
    using Pieces                              = std::span<const std::span<const std::uint8_t>>;

    const Value* Find(Pieces pieces) const
    {
        const auto [first, last] = index.equal_range(hash(pieces));
        for (auto found = first; found != last; ++found)
            if (const auto& entry = entries[found->second]; same(entry.bytes, pieces))
                return &entry.value;
        return nullptr;
    }

    const Value& Insert(Pieces pieces, Value value)
    {
        if (entries.size() >= kMaxEntries)
        {
            entries.clear();
            index.clear();
        }
        std::vector<std::uint8_t> bytes;
        for (const auto piece : pieces)
        {
            const auto size = static_cast<std::uint32_t>(piece.size());
            bytes.insert(bytes.end(), reinterpret_cast<const std::uint8_t*>(&size), reinterpret_cast<const std::uint8_t*>(&size) + sizeof(size));
            bytes.insert(bytes.end(), piece.begin(), piece.end());
        }
        const auto key = hash(pieces);
        entries.push_back({ std::move(bytes), std::move(value) });
        try
        {
            index.emplace(key, entries.size() - 1);
        }
        catch (...)
        {
            entries.pop_back();
            throw;
        }
        return entries.back().value;
    }

private:
    struct Entry
    {
        std::vector<std::uint8_t> bytes;
        Value                     value;
    };

    static std::uint64_t hash(Pieces pieces)
    {
        if (pieces.size() > kMaxPieces)
            throw std::runtime_error("scene_memo_pieces");
        std::array<std::uint8_t, kMaxPieces * (sizeof(std::uint32_t) + kHashedBytes)> heads;
        std::size_t                                                                   used = 0;
        for (const auto piece : pieces)
        {
            const auto size = static_cast<std::uint32_t>(piece.size());
            const auto head = std::min<std::size_t>(piece.size(), kHashedBytes);
            std::memcpy(heads.data() + used, &size, sizeof(size));
            if (head)
                std::memcpy(heads.data() + used + sizeof(size), piece.data(), head);
            used += sizeof(size) + head;
        }
        return XXH3_64bits(heads.data(), used);
    }

    static bool same(std::span<const std::uint8_t> bytes, Pieces pieces)
    {
        std::size_t offset = 0;
        for (const auto piece : pieces)
        {
            const auto size = static_cast<std::uint32_t>(piece.size());
            if (bytes.size() - offset < sizeof(size) + piece.size() || std::memcmp(bytes.data() + offset, &size, sizeof(size)) != 0 ||
                (!piece.empty() && std::memcmp(bytes.data() + offset + sizeof(size), piece.data(), piece.size()) != 0))
                return false;
            offset += sizeof(size) + piece.size();
        }
        return offset == bytes.size();
    }

    std::deque<Entry>                                   entries;
    std::unordered_multimap<std::uint64_t, std::size_t> index;
};

struct SceneSelection
{
    std::vector<const SceneDrawShader*> pair;
    std::vector<std::uint8_t>           patched;
};

struct DepthOnlyCode
{
    std::vector<const SceneDrawShader*>        pair;
    bool                                       decoded = false;
    std::vector<NativeGameplayVertexAttribute> attributes;
    std::vector<std::uint32_t>                 words;
};

constexpr auto kMemoShaderHit = NativeGameplayShaderValidationCache::Hit::Digests;

struct DepthOnlySpecialization
{
    NativeGameplayShaderInterface       shader;
    NativeGameplayShaderValidationCache validation{ kMemoShaderHit };
};

struct SceneEntryMemo
{
    std::vector<std::uint8_t>           digestVertexCode;
    std::vector<std::uint8_t>           vertexCode, pixelCode;
    std::vector<std::uint32_t>          vertexWords, pixelWords;
    ShaderFetchMatch                    layout = ShaderFetchMatch::Matched;
    NativeGameplayShaderValidationCache validation{ kMemoShaderHit };
    std::deque<DepthOnlySpecialization> depthOnly;
};

// The entry holds the stream's retained buffer so that no other buffer takes its address.
struct SceneGeometry
{
    std::shared_ptr<const std::vector<std::uint8_t>> stream;
    std::uint32_t                                    fetchConstant = 0, base = 0;
    std::vector<NativeGameplayVertexAttribute>       attributes;
    std::array<std::uint32_t, 10>                    controls{};
    GuestBytes                                       indexBytes;
    std::shared_ptr<const NativeDrawReplayIndices>   indices;
    std::shared_ptr<const std::vector<std::uint8_t>> vertices;
    std::size_t                                      bytes = 0;
    bool                                             used  = true;
};

std::array<std::uint32_t, 10> indexControls(const NativeGameplayDrawView& view)
{
    return { view.primitive, view.indexed, view.indexCount, view.indexFormat, view.indexEndian, view.registers[0x2100], view.registers[0x2101], view.registers[0x2102], view.registers[0x2103], view.registers[0x2205] };
}

bool sameAttributes(std::span<const NativeGameplayVertexAttribute> a, std::span<const NativeGameplayVertexAttribute> b)
{
    return std::ranges::equal(a, b, [](const NativeGameplayVertexAttribute& x, const NativeGameplayVertexAttribute& y)
                              {
                                  return x.fetchConstant == y.fetchConstant && x.strideBytes == y.strideBytes && x.offsetBytes == y.offsetBytes &&
                                         x.format == y.format && x.isSigned == y.isSigned && x.normalized == y.normalized;
                              });
}

// The shadow's float shader constants: vertex c0..c255 at 0x780 and pixel c0..c223 at 0x1780.
// FillGuestDrawRegisters copies them to registers 0x4000..0x477F, which only the recipe's
// constant files and the pixel c0.x guard of SelectNativeCorpusVariants read.
constexpr std::size_t kConstantsBegin = kSceneFloatConstantWords.begin, kPixelConstantsBegin = 0x1780, kConstantsEnd = kSceneFloatConstantWords.end, kStateBytes = 0x3500;
constexpr std::size_t kVertexConstantWords = 1024, kPixelConstantWords = 896, kConstantFileBytes = 256 * 16;
static_assert(kConstantFileBytes == kNativeConstantFileBytes && kVertexConstantWords * 4 == kConstantFileBytes);
static_assert(kConstantsBegin + kVertexConstantWords * 4 == kPixelConstantsBegin && kPixelConstantsBegin + kPixelConstantWords * 4 == kConstantsEnd);
static_assert(kShaderLiteralRegisterBase == 0x4000 && kShaderLiteralRegisterEnd == 0x4800 && kShaderLiteralPixelFirst * 4 == kVertexConstantWords);
static_assert(std::endian::native == std::endian::little);
static_assert(kGuestShaderEpochCauseCount == std::tuple_size_v<decltype(SceneDrawFastCounters::hookAdvanceCauses)>);

static_assert(kSceneFloatConstantWords.begin == kShadowFloatBegin && kSceneFloatConstantWords.end == kShadowFloatEnd && kSceneClipPlaneWords.begin == kShadowClipBegin && kSceneClipPlaneWords.end == kShadowClipEnd);

inline constexpr std::array<std::size_t, 6> kLookupWords{ 0x3198, 0x3194, 0x2E2C, 0x3094, 0x778, 0x77C };

struct KeyLayout
{
    static constexpr std::size_t kWords = kStateBytes / 4, kMaxRuns = 128;

    std::array<std::uint16_t, kWords>                             shadowWord{};
    std::array<std::pair<std::uint16_t, std::uint16_t>, kMaxRuns> runs{};
    std::size_t                                                   runCount = 0, keyedWords = 0;
};

constexpr KeyLayout makeKeyLayout()
{
    KeyLayout layout;
    bool      inRun = false;
    for (std::size_t word = 0; word < KeyLayout::kWords; ++word)
    {
        if (ShadowRefreshedWord(word * 4))
        {
            inRun = false;
            continue;
        }
        if (!inRun)
            layout.runs[layout.runCount++].first = static_cast<std::uint16_t>(word);
        inRun                                   = true;
        layout.runs[layout.runCount - 1].second = static_cast<std::uint16_t>(word + 1);
        layout.shadowWord[layout.keyedWords++]  = static_cast<std::uint16_t>(word);
    }
    return layout;
}

inline constexpr KeyLayout kKeyLayout       = makeKeyLayout();
constexpr std::size_t      kKeyedStateBytes = kKeyLayout.keyedWords * 4;
static_assert(kKeyLayout.runCount < KeyLayout::kMaxRuns);

void gatherKeyed(std::span<const std::uint8_t> state, std::uint8_t* out)
{
    for (std::size_t i = 0; i < kKeyLayout.runCount; ++i)
    {
        const auto [first, last] = kKeyLayout.runs[i];
        std::memcpy(out, state.data() + std::size_t(first) * 4, std::size_t(last - first) * 4);
        out += std::size_t(last - first) * 4;
    }
}

using LookupWords = std::array<std::uint8_t, kLookupWords.size() * 4>;

void gatherLookupWords(std::span<const std::uint8_t> state, LookupWords& out)
{
    for (std::size_t i = 0; i < kLookupWords.size(); ++i)
        std::memcpy(out.data() + i * 4, state.data() + kLookupWords[i], 4);
}

void swapWords(std::uint8_t* to, const std::uint8_t* from, std::size_t words)
{
    for (std::size_t i = 0; i < words; ++i)
    {
        std::uint32_t value;
        std::memcpy(&value, from + i * 4, 4);
        value = std::byteswap(value);
        std::memcpy(to + i * 4, &value, 4);
    }
}

using LiteralRecords = std::span<const std::pair<std::uint32_t, std::uint32_t>>;

// Recycled files hold stale bytes: the copies and the tail memset of finishConstantFiles write every byte.
void takeConstantFiles(std::vector<std::uint8_t>& vertex, std::vector<std::uint8_t>& pixel)
{
    if (vertex.size() != kConstantFileBytes)
        vertex = TakeNativeConstantFile();
    if (pixel.size() != kConstantFileBytes)
        pixel = TakeNativeConstantFile();
}

void finishConstantFiles(LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::vector<std::uint8_t>& vertex, std::vector<std::uint8_t>& pixel)
{
    std::memset(pixel.data() + kPixelConstantWords * 4, 0, kConstantFileBytes - kPixelConstantWords * 4);
    for (const auto records : { vertexRecords, pixelRecords })
        for (const auto& [index, value] : records)
        {
            require(index >= kShaderLiteralRegisterBase && index < kShaderLiteralRegisterEnd, "literal_register_range");
            const auto offset = std::size_t(index - kShaderLiteralRegisterBase) * 4;
            std::memcpy(offset < kConstantFileBytes ? vertex.data() + offset : pixel.data() + offset - kConstantFileBytes, &value, 4);
        }
}

// `constants` is the shadow's bytes [kConstantsBegin, kConstantsEnd).
void constantFilesFrom(std::span<const std::uint8_t> constants, LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::vector<std::uint8_t>& vertex, std::vector<std::uint8_t>& pixel)
{
    takeConstantFiles(vertex, pixel);
    swapWords(vertex.data(), constants.data(), kVertexConstantWords);
    swapWords(pixel.data(), constants.data() + (kPixelConstantsBegin - kConstantsBegin), kPixelConstantWords);
    finishConstantFiles(vertexRecords, pixelRecords, vertex, pixel);
}

void constantFiles(std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::vector<std::uint8_t>& vertex, std::vector<std::uint8_t>& pixel)
{
    require(state.size() == kStateBytes, "scene_input_extent");
    constantFilesFrom(state.subspan(kConstantsBegin, kConstantsEnd - kConstantsBegin), vertexRecords, pixelRecords, vertex, pixel);
}

// Register 0x4400 as the build's register file holds it.
std::uint32_t pixelC0x(std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords)
{
    std::uint32_t value = word(state, kPixelConstantsBegin);
    for (const auto records : { vertexRecords, pixelRecords })
        for (const auto& [index, literal] : records)
            if (index == 0x4400)
                value = literal;
    return value;
}

bool sameBytes(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b)
{
    return std::ranges::equal(a, b);
}

bool sameBits(float a, float b)
{
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}

bool sameSampler(const NativeDrawReplaySampler& a, const NativeDrawReplaySampler& b)
{
    return a.minLinear == b.minLinear && a.magLinear == b.magLinear && a.mipLinear == b.mipLinear && a.anisotropy == b.anisotropy && a.address == b.address &&
           std::ranges::equal(a.border, b.border, sameBits) && sameBits(a.minLod, b.minLod) && sameBits(a.maxLod, b.maxLod) && sameBits(a.mipBias, b.mipBias);
}

bool sameTexture(const NativeDrawReplayTexture& a, const NativeDrawReplayTexture& b)
{
    if (a.width != b.width || a.height != b.height || a.format != b.format || a.swizzle != b.swizzle || a.mipLevels != b.mipLevels || a.dimension != b.dimension ||
        a.frameTextureId != b.frameTextureId || !sameBytes(a.payloadBytes(), b.payloadBytes()) || bool(a.textureVersion) != bool(b.textureVersion))
        return false;
    if (!a.textureVersion)
        return true;
    const auto& x = *a.textureVersion;
    const auto& y = *b.textureVersion;
    return x.Layout() == y.Layout() && bool(x.Payload()) == bool(y.Payload()) && (!x.Payload() || sameBytes(*x.Payload(), *y.Payload()));
}

const char* recipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    const auto face = [](const NativeDrawReplayStencilState::Face& p, const NativeDrawReplayStencilState::Face& q)
    {
        return p.compare == q.compare && p.fail == q.fail && p.depthFail == q.depthFail && p.pass == q.pass;
    };
    const auto stencil = [&](const NativeDrawReplayStencilState& x, const NativeDrawReplayStencilState& y)
    {
        return x.enabled == y.enabled && x.reference == y.reference && x.readMask == y.readMask && x.writeMask == y.writeMask && face(x.front, y.front) && face(x.back, y.back);
    };
    const std::pair<const char*, bool> checks[] = {
        { "schemaVersion", a.schemaVersion == b.schemaVersion },
        { "sourcePath", a.sourcePath == b.sourcePath },
        { "outputPath", a.outputPath == b.outputPath },
        { "vertexShader", sameBytes(a.vertexShaderBytes(), b.vertexShaderBytes()) },
        { "pixelShader", sameBytes(a.pixelShaderBytes(), b.pixelShaderBytes()) },
        { "vertexData", sameBytes(a.vertexBytes(), b.vertexBytes()) },
        { "indices", std::ranges::equal(a.indexSpan(), b.indexSpan()) },
        { "vertexConstants", a.vertexConstants == b.vertexConstants },
        { "pixelConstants", a.pixelConstants == b.pixelConstants },
        { "sharedConstants", a.sharedConstants == b.sharedConstants },
        { "initialSample", a.initialSample0 == b.initialSample0 && a.initialSample1 == b.initialSample1 },
        { "clearColor", a.clearColor == b.clearColor },
        { "viewport", sameBits(a.viewport.x, b.viewport.x) && sameBits(a.viewport.y, b.viewport.y) && sameBits(a.viewport.width, b.viewport.width) && sameBits(a.viewport.height, b.viewport.height) && sameBits(a.viewport.minDepth, b.viewport.minDepth) && sameBits(a.viewport.maxDepth, b.viewport.maxDepth) },
        { "scissor", a.scissor.left == b.scissor.left && a.scissor.top == b.scissor.top && a.scissor.right == b.scissor.right && a.scissor.bottom == b.scissor.bottom },
        { "blend", a.blend == b.blend },
        { "textures", std::ranges::equal(a.textures, b.textures, sameTexture) },
        { "sampler", sameSampler(a.sampler, b.sampler) },
        { "samplers", std::ranges::equal(a.samplers, b.samplers, sameSampler) },
        { "depth", a.depth.enabled == b.depth.enabled && a.depth.writeEnabled == b.depth.writeEnabled && a.depth.compare == b.depth.compare && sameBits(a.depth.initialClear, b.depth.initialClear) && a.depth.initialSamples == b.depth.initialSamples },
        { "rasterizer", a.rasterizer.cull == b.rasterizer.cull && a.rasterizer.frontCounterClockwise == b.rasterizer.frontCounterClockwise && a.rasterizer.depthClip == b.rasterizer.depthClip },
        { "target", a.targetFormat == b.targetFormat && a.extraTargetCount == b.extraTargetCount && a.extraTargets == b.extraTargets && a.width == b.width && a.height == b.height && a.sampleCount == b.sampleCount && a.sampleMask == b.sampleMask },
        { "vertexLayout", a.vertexStrideBytes == b.vertexStrideBytes && a.vertexAttributeCount == b.vertexAttributeCount && a.indexCount == b.indexCount },
        { "textureMask", a.textureMask == b.textureMask },
        { "shaderHash", a.vertexShaderHash == b.vertexShaderHash && a.pixelShaderHash == b.pixelShaderHash },
        { "stencil", stencil(a.stencil, b.stencil) },
        { "flags", a.depthOnly == b.depthOnly && bool(a.shaderVersion) == bool(b.shaderVersion) && a.maskUnboundTargets == b.maskUnboundTargets && a.userClipPlane == b.userClipPlane },
    };
    for (const auto& [name, same] : checks)
        if (!same)
            return name;
    return nullptr;
}

bool sameRecipe(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    return !recipeDifference(a, b);
}

// A color draw's inputs but the shadow, as one comparable key: scalar words, then each piece's bytes.
// Piece 0 is the shadow's lookup words. Retained buffers are keyed by identity in the scalars and held
// by the template, so an address names one buffer.
constexpr std::uint64_t kMix = 0x9E3779B97F4A7C15ULL;

enum class Part : std::uint8_t
{
    PackGeneration,
    PackStages,
    Caller,
    Stride,
    Variant,
    Primitive,
    BaseVertex,
    IndexCount,
    IndexFormat,
    IndexEndian,
    VertexTextureFetch,
    HasPixel,
    HasDeclaration,
    InputsComplete,
    SceneCandidate,
    VertexHeader,
    StreamList,
    StreamFetch,
    StreamBytes,
    TextureCount,
    TextureFetch,
    TextureBase,
    TextureMip,
    ResolvedCount,
    ResolvedPresent,
    ResolvedLayout,
    ResolvedSwizzle,
    IndexShared,
    IndexBuffer,
    Count
};

constexpr std::size_t kParts = std::size_t(Part::Count);

struct DrawKey
{
    static constexpr std::size_t kMaxPieces = 15, kMaxOwnedBytes = std::size_t(64) << 10;

    std::vector<std::uint32_t>                               scalars;
    std::array<std::span<const std::uint8_t>, kMaxPieces>    pieces{};
    std::size_t                                              pieceCount = 0;
    std::vector<std::pair<const GuestBytes*, std::uint32_t>> held;
    std::uint64_t                                            hash = 0;
    LookupWords                                              lookupWords;
    std::array<std::uint8_t, kKeyedStateBytes>               classifiedState;
    std::array<std::uint64_t, kMaxPieces>                    pieceHash{};
    bool                                                     trace = false;
    Part                                                     part  = Part::PackGeneration;
    std::array<std::uint64_t, kParts>                        partHash{};

    void Reset()
    {
        scalars.clear();
        held.clear();
        pieceCount = 0;
        if (trace)
            partHash.fill(0);
    }

    void Mark(Part next)
    {
        part = next;
    }

    void Word(std::uint32_t value)
    {
        scalars.push_back(value);
        if (trace)
            partHash[std::size_t(part)] = (partHash[std::size_t(part)] + value + 1) * kMix;
    }

    void Wide(std::uint64_t value)
    {
        Word(std::uint32_t(value));
        Word(std::uint32_t(value >> 32));
    }

    void Piece(std::span<const std::uint8_t> bytes)
    {
        pieces[pieceCount++] = bytes;
    }

    // A retained buffer by identity; owned bytes cannot be named, empty ones need no name.
    bool Buffer(const GuestBytes& bytes)
    {
        if (bytes.IsShared())
        {
            held.emplace_back(&bytes, static_cast<std::uint32_t>(scalars.size()));
            Wide(reinterpret_cast<std::uintptr_t>(bytes.Buffer().get()));
            return true;
        }
        Wide(0);
        return bytes.empty();
    }
};

enum class KeyResult
{
    Keyed,
    Refused,
    Unkeyable,
};

struct ColorFacts
{
    std::array<std::pair<std::size_t, std::string>, 2>   listed;
    std::array<std::optional<std::uint32_t>, 2>          c0x;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> resolved;
};

struct ParticleGeometry
{
    std::vector<NativeGameplayVertexAttribute> attributes;
    // 0x2100 to 0x2103 and 0x2205.
    std::array<std::uint32_t, 5> registers{};
};

// The particle plan's counters (SceneParticlePlanCounters). Written under the scene cache's lock and read without
// it, so a report never waits on a draw that holds that lock.
struct ParticleCounterBlock
{
    static constexpr std::size_t kMaxCauses = 32;

    std::atomic<std::uint64_t> lookups{ 0 }, hits{ 0 }, misses{ 0 }, busy{ 0 }, memoHits{ 0 }, refreshFailed{ 0 }, firstSightings{ 0 }, compared{ 0 }, mismatches{ 0 }, inputsMoved{ 0 }, fallbacks{ 0 };
    // A slot is written before `causeCount` publishes it and never again; writers hold the cache's lock.
    std::array<std::string, kMaxCauses> causes;
    std::atomic<std::size_t>            causeCount{ 0 };

    static void Add(std::atomic<std::uint64_t>& counter, std::uint64_t by = 1) noexcept
    {
        counter.fetch_add(by, std::memory_order_relaxed);
    }

    bool Name(const std::string& cause)
    {
        const auto count = causeCount.load(std::memory_order_relaxed);
        if (count >= kMaxCauses || std::find(causes.begin(), causes.begin() + count, cause) != causes.begin() + count)
            return false;
        causes[count] = cause;
        causeCount.store(count + 1, std::memory_order_release);
        return true;
    }

    SceneParticlePlanCounters Snapshot() const
    {
        SceneParticlePlanCounters out;
        out.lookups        = lookups.load(std::memory_order_relaxed);
        out.hits           = hits.load(std::memory_order_relaxed);
        out.misses         = misses.load(std::memory_order_relaxed);
        out.busy           = busy.load(std::memory_order_relaxed);
        out.memoHits       = memoHits.load(std::memory_order_relaxed);
        out.refreshFailed  = refreshFailed.load(std::memory_order_relaxed);
        out.firstSightings = firstSightings.load(std::memory_order_relaxed);
        out.compared       = compared.load(std::memory_order_relaxed);
        out.mismatches     = mismatches.load(std::memory_order_relaxed);
        out.inputsMoved    = inputsMoved.load(std::memory_order_relaxed);
        out.fallbacks      = fallbacks.load(std::memory_order_relaxed);
        const auto count   = causeCount.load(std::memory_order_acquire);
        out.causes.assign(causes.begin(), causes.begin() + count);
        return out;
    }
};

struct DrawTemplate
{
    std::vector<std::uint8_t>                                                               key;
    std::vector<std::pair<std::shared_ptr<const std::vector<std::uint8_t>>, std::uint32_t>> held;
    ShadowReadSet                                                                           reads;
    ShadowWords                                                                             shadow;
    CorpusVertexDefinitions                                                                 definitions;
    std::shared_ptr<NativeDrawReplayRecipe>                                                 native;
    std::string                                                                             detail;
    ColorFacts                                                                              facts;
    std::uint64_t                                                                           geometryKey = 0;
    bool                                                                                    geometry    = false;
    bool                                                                                    particle    = false;
    mutable std::uint64_t                                                                   touched     = 0;
    std::vector<std::pair<const void*, std::size_t>>                                        holds;
    std::size_t                                                                             bytes  = 0;
    unsigned                                                                                idle   = 0;
    bool                                                                                    proven = false;
    // The pack generation under which `facts.listed` was last proved (native_lane_listed_memo). The last member,
    // and left out of the template's accounted size (kDrawTemplateAccounted), so the option changes no counted bytes.
    GenerationMemo listedProved;
};

// What a template's accounted size takes of sizeof(DrawTemplate): the size the struct has without the memo. The
// memo is the last member and as aligned as the struct, so it starts where the struct without it would end.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
constexpr std::size_t kDrawTemplateAccounted = sizeof(DrawTemplate) - sizeof(GenerationMemo);
static_assert(alignof(DrawTemplate) == alignof(GenerationMemo) && offsetof(DrawTemplate, listedProved) == kDrawTemplateAccounted);
// The particle flag sits in the padding after `geometry`: no template grows for it.
static_assert(offsetof(DrawTemplate, particle) == offsetof(DrawTemplate, geometry) + 1 && offsetof(DrawTemplate, touched) == offsetof(DrawTemplate, geometryKey) + 2 * sizeof(std::uint64_t));
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

std::uint64_t hashKey(DrawKey& key)
{
    auto hash = XXH3_64bits(key.scalars.data(), key.scalars.size() * sizeof(std::uint32_t));
    for (std::size_t i = 0; i < key.pieceCount; ++i)
    {
        const auto piece = key.pieces[i];
        const auto part  = XXH3_64bits(piece.data(), i == 0 ? piece.size() : std::min<std::size_t>(piece.size(), 64));
        key.pieceHash[i] = part;
        hash             = (hash * kMix) ^ (part + piece.size());
    }
    return hash;
}

bool sameKey(const std::vector<std::uint8_t>& bytes, const DrawKey& key)
{
    const auto size = key.scalars.size() * sizeof(std::uint32_t);
    if (bytes.size() < size || std::memcmp(bytes.data(), key.scalars.data(), size) != 0)
        return false;
    std::size_t offset = size;
    for (std::size_t i = 0; i < key.pieceCount; ++i)
    {
        const auto piece  = key.pieces[i];
        const auto prefix = static_cast<std::uint32_t>(piece.size());
        if (bytes.size() - offset < sizeof(prefix) + piece.size() || std::memcmp(bytes.data() + offset, &prefix, sizeof(prefix)) != 0 ||
            (!piece.empty() && std::memcmp(bytes.data() + offset + sizeof(prefix), piece.data(), piece.size()) != 0))
            return false;
        offset += sizeof(prefix) + piece.size();
    }
    return offset == bytes.size();
}

std::vector<std::uint8_t> joinKey(const DrawKey& key)
{
    std::vector<std::uint8_t> bytes;
    std::size_t               size = key.scalars.size() * sizeof(std::uint32_t);
    for (std::size_t i = 0; i < key.pieceCount; ++i)
        size += sizeof(std::uint32_t) + key.pieces[i].size();
    bytes.reserve(size);
    const auto* scalars = reinterpret_cast<const std::uint8_t*>(key.scalars.data());
    bytes.insert(bytes.end(), scalars, scalars + key.scalars.size() * sizeof(std::uint32_t));
    for (std::size_t i = 0; i < key.pieceCount; ++i)
    {
        const auto  piece  = key.pieces[i];
        const auto  prefix = static_cast<std::uint32_t>(piece.size());
        const auto* head   = reinterpret_cast<const std::uint8_t*>(&prefix);
        bytes.insert(bytes.end(), head, head + sizeof(prefix));
        bytes.insert(bytes.end(), piece.begin(), piece.end());
    }
    return bytes;
}

using HeldSpans = std::vector<std::pair<std::span<const std::uint8_t>, std::uint32_t>>;

// It keeps no address, so a later buffer at a freed one's address is another buffer unless its
// bytes are the same.
std::uint64_t contentDigest(std::vector<std::uint8_t> key, const HeldSpans& held, const CorpusVertexDefinitions& definitions, std::span<const std::uint8_t> shadowValues)
{
    for (const auto& [bytes, at] : held)
    {
        const auto digest = XXH3_64bits(bytes.data(), bytes.size());
        if (std::size_t(at) * 4 + sizeof(digest) <= key.size())
            std::memcpy(key.data() + std::size_t(at) * 4, &digest, sizeof(digest));
    }
    std::vector<std::uint32_t> words{ std::uint32_t(key.size()), std::uint32_t(definitions.present) };
    words.insert(words.end(), definitions.header.begin(), definitions.header.end());
    words.push_back(std::uint32_t(definitions.floats.size()));
    for (const auto& constant : definitions.floats)
    {
        words.insert(words.end(), { constant.registerIndex, std::uint32_t(constant.values.size()) });
        words.insert(words.end(), constant.values.begin(), constant.values.end());
    }
    words.push_back(std::uint32_t(definitions.int4.size()));
    for (const auto& constant : definitions.int4)
    {
        words.insert(words.end(), { constant.registerIndex, constant.extraWord, std::uint32_t(constant.values.size()) });
        words.insert(words.end(), constant.values.begin(), constant.values.end());
    }
    words.push_back(std::uint32_t(definitions.trailingWords.size()));
    words.insert(words.end(), definitions.trailingWords.begin(), definitions.trailingWords.end());
    const auto* head = reinterpret_cast<const std::uint8_t*>(words.data());
    key.insert(key.end(), head, head + words.size() * sizeof(std::uint32_t));
    key.insert(key.end(), shadowValues.begin(), shadowValues.end());
    return XXH3_64bits(key.data(), key.size());
}

using LiteralRegister = std::pair<std::uint32_t, std::uint32_t>;

std::span<const std::uint8_t> asBytes(const std::vector<LiteralRegister>& records)
{
    // The key needs two adjacent words even when std::pair has nontrivial assignment.
    static_assert(std::is_standard_layout_v<LiteralRegister> && sizeof(LiteralRegister) == 2 * sizeof(std::uint32_t));
    return { reinterpret_cast<const std::uint8_t*>(records.data()), records.size() * sizeof(records[0]) };
}

// Whether the color build of `inputs` is a function of the key made here and the identity's definitions.
// Hits refresh float constants, user clip plane 0 when enabled, and resolved texture IDs.
// `particle` keys a particle batch without its geometry, which a hit decodes from the batch itself (native_particle_plan).
template <bool particle = false>
KeyResult makeDrawKey(DrawKey& key, const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack)
{
    key.Reset();
    if (inputs.state.size() != kStateBytes || !identity.definitionsRead || inputs.vertexCode != identity.vertexCode || inputs.fetchRecords != identity.fetchRecords ||
        inputs.fetchTemplates != identity.fetchTemplates || !pack.loaded())
        return KeyResult::Refused;
    const auto textures = inputs.textureFetches.size();
    if (textures > 32 || inputs.streams.size() > 4 || inputs.streamFetches.size() > 4 || inputs.streamBytes.size() != 1 || inputs.textureBaseBytes.size() != textures ||
        inputs.textureMipBytes.size() != textures || inputs.textureResolved.size() > 32 || (!particle && !inputs.streamBytes[0].IsShared()))
        return KeyResult::Unkeyable;
    key.Mark(Part::PackGeneration);
    key.Wide(pack.generation());
    key.Mark(Part::PackStages);
    key.Wide(reinterpret_cast<std::uintptr_t>(pack.PreparedVertexStages().data()));
    key.Mark(Part::Caller);
    key.Wide(inputs.arguments.caller);
    const std::pair<Part, std::uint32_t> scalars[] = { { Part::Stride, inputs.arguments.stride },
                                                       { Part::Variant, inputs.variant },
                                                       { Part::Primitive, inputs.primitive },
                                                       { Part::BaseVertex, inputs.baseVertex },
                                                       { Part::IndexCount, particle ? 0U : inputs.indexCount },
                                                       { Part::IndexFormat, inputs.indexFormat },
                                                       { Part::IndexEndian, inputs.indexEndian },
                                                       { Part::VertexTextureFetch, std::uint32_t(inputs.vertexTextureFetch) },
                                                       { Part::HasPixel, std::uint32_t(inputs.pixelObject != 0) },
                                                       { Part::HasDeclaration, std::uint32_t(inputs.declarationAddress != 0) },
                                                       { Part::InputsComplete, std::uint32_t(inputs.inputsComplete) },
                                                       { Part::SceneCandidate, std::uint32_t(inputs.sceneCandidate) } };
    for (const auto& [part, value] : scalars)
    {
        key.Mark(part);
        key.Word(value);
    }
    // Read only with the state's zpass bit set, but keyed always.
    key.Mark(Part::VertexHeader);
    key.Word(inputs.vertexHeader.size() >= 876);
    key.Word(inputs.vertexHeader.size() >= 876 ? word(inputs.vertexHeader, 872) : 0);
    key.Mark(Part::StreamList);
    key.Word(std::uint32_t(inputs.streams.size()));
    for (const auto stream : inputs.streams)
        key.Word(stream);
    key.Mark(Part::StreamFetch);
    key.Word(std::uint32_t(inputs.streamFetches.size()));
    for (const auto& fetch : inputs.streamFetches)
        for (const auto value : fetch)
            key.Word(particle ? 0U : value);
    key.Mark(Part::StreamBytes);
    if constexpr (!particle)
        key.Buffer(inputs.streamBytes[0]);
    key.Mark(Part::TextureCount);
    key.Word(std::uint32_t(textures));
    for (std::size_t i = 0; i < textures; ++i)
    {
        key.Mark(Part::TextureFetch);
        for (const auto value : inputs.textureFetches[i])
            key.Word(value);
        key.Mark(Part::TextureBase);
        const bool base = key.Buffer(inputs.textureBaseBytes[i]);
        key.Mark(Part::TextureMip);
        if (!base || !key.Buffer(inputs.textureMipBytes[i]))
            return KeyResult::Unkeyable;
    }
    key.Mark(Part::ResolvedCount);
    key.Word(std::uint32_t(inputs.textureResolved.size()));
    for (const auto& resolved : inputs.textureResolved)
    {
        key.Mark(Part::ResolvedPresent);
        key.Word(resolved.has_value());
        if (!resolved)
            continue;
        key.Mark(Part::ResolvedLayout);
        for (const auto value : { resolved->layout.width, resolved->layout.height, std::uint32_t(resolved->layout.format), resolved->layout.mipLevels, std::uint32_t(resolved->layout.dimension) })
            key.Word(value);
        key.Mark(Part::ResolvedSwizzle);
        key.Word(std::uint32_t(resolved->swizzle[0]) | std::uint32_t(resolved->swizzle[1]) << 8 | std::uint32_t(resolved->swizzle[2]) << 16 | std::uint32_t(resolved->swizzle[3]) << 24);
    }
    const auto index  = indexBytes(inputs);
    const bool shared = !particle && inputs.indexBytes.IsShared() && !inputs.indexBytes.empty();
    key.Mark(Part::IndexShared);
    key.Word(shared);
    if (shared)
    {
        key.Mark(Part::IndexBuffer);
        key.Buffer(inputs.indexBytes);
    }
    else if constexpr (!particle)
    {
        if (index.size() > DrawKey::kMaxOwnedBytes)
            return KeyResult::Unkeyable;
    }
    gatherLookupWords(inputs.state, key.lookupWords);
    key.Piece(key.lookupWords);
    if (key.trace)
        gatherKeyed(inputs.state, key.classifiedState.data());
    key.Piece(inputs.vertexCode);
    key.Piece(inputs.pixelCode);
    key.Piece(inputs.vertexMetadata);
    key.Piece(inputs.pixelMetadata);
    key.Piece(identity.vertexMetadata);
    key.Piece(inputs.fetchRecords);
    key.Piece(inputs.fetchTemplates);
    key.Piece(inputs.declaration);
    key.Piece(inputs.swizzleTable);
    key.Piece(inputs.formatTable);
    key.Piece(inputs.vertexLiterals);
    key.Piece(asBytes(inputs.vertexLiteralRegisters));
    key.Piece(asBytes(inputs.pixelLiteralRegisters));
    key.Piece(shared || particle ? std::span<const std::uint8_t>() : index);
    key.hash = hashKey(key);
    return KeyResult::Keyed;
}

constexpr std::size_t kPieces      = DrawKey::kMaxPieces;
constexpr std::size_t kPieceReason = kParts, kReasons = kPieceReason + kPieces;

constexpr std::array<const char*, kParts>  kPartNames{ "pack generation",
                                                       "pack prepared stages",
                                                       "caller",
                                                       "stride",
                                                       "variant",
                                                       "primitive",
                                                       "base vertex",
                                                       "index count",
                                                       "index format",
                                                       "index endian",
                                                       "vertex texture fetch",
                                                       "has pixel shader",
                                                       "has declaration",
                                                       "inputs complete",
                                                       "scene candidate",
                                                       "vertex header word 872",
                                                       "stream list",
                                                       "stream fetch words",
                                                       "stream bytes (buffer identity)",
                                                       "texture count",
                                                       "texture fetch words",
                                                       "texture base (buffer identity)",
                                                       "texture mip (buffer identity)",
                                                       "resolved texture count",
                                                       "resolved texture presence",
                                                       "resolved layout",
                                                       "resolved swizzle",
                                                       "index bytes shared",
                                                       "index bytes (buffer identity)" };
constexpr std::array<const char*, kPieces> kPieceNames{ "state (all words but constants)",
                                                        "vertex code",
                                                        "pixel code",
                                                        "vertex metadata (inputs)",
                                                        "pixel metadata",
                                                        "vertex metadata (identity)",
                                                        "fetch records",
                                                        "fetch templates",
                                                        "declaration",
                                                        "swizzle table",
                                                        "format table",
                                                        "vertex literals",
                                                        "vertex literal registers",
                                                        "pixel literal registers",
                                                        "index bytes (owned content)" };

const char* reasonName(std::size_t reason)
{
    return reason < kPieceReason ? kPartNames[reason] : kPieceNames[reason - kPieceReason];
}

void countWordDifferences(const std::uint8_t* a, const std::uint8_t* b, std::size_t words, std::uint64_t* counters, const std::uint16_t* index)
{
    constexpr std::size_t kBlock = 16;
    for (std::size_t first = 0; first < words; first += kBlock)
    {
        const auto count = std::min(kBlock, words - first);
        if (std::memcmp(a + first * 4, b + first * 4, count * 4) == 0)
            continue;
        for (std::size_t i = first; i < first + count; ++i)
            if (std::memcmp(a + i * 4, b + i * 4, 4) != 0)
                ++counters[index ? index[i] : i];
    }
}

struct MissClassifier
{
    static constexpr std::size_t kSlots = 1024;

    struct Slot
    {
        std::uint64_t                      coarse = 0;
        bool                               used   = false;
        std::array<std::uint64_t, kParts>  partHash{};
        std::array<std::uint64_t, kPieces> pieceHash{};
        std::array<std::size_t, kPieces>   pieceSize{};
        std::vector<std::uint8_t>          state;
    };

    std::vector<Slot>                   slots;
    std::uint64_t                       classified = 0, notServed = 0, noCoarse = 0, identical = 0, compared = 0, nanoseconds = 0;
    std::array<std::uint64_t, kReasons> count{}, alone{};
    std::vector<std::uint64_t>          words = std::vector<std::uint64_t>(KeyLayout::kWords);

    void Miss(const DrawKey& key, const IndexedBufferDrawInputs& inputs, bool found)
    {
        const auto started = std::chrono::steady_clock::now();
        ++classified;
        if (found)
            ++notServed;
        else
            Compare(key, inputs);
        nanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    }

    void Compare(const DrawKey& key, const IndexedBufferDrawInputs& inputs)
    {
        if (slots.empty())
            slots.resize(kSlots);
        const auto                          coarse = SceneDrawCoarseIdentity(inputs);
        auto&                               slot   = slots[coarse % kSlots];
        const std::span<const std::uint8_t> state  = key.classifiedState;
        if (!slot.used || slot.coarse != coarse || slot.state.size() != state.size())
            ++noCoarse;
        else
        {
            std::array<bool, kReasons> differs{};
            for (std::size_t i = 0; i < kParts; ++i)
                differs[i] = slot.partHash[i] != key.partHash[i];
            for (std::size_t i = 0; i < key.pieceCount && i < kPieces; ++i)
                differs[kPieceReason + i] = i ? slot.pieceSize[i] != key.pieces[i].size() || slot.pieceHash[i] != key.pieceHash[i] : std::memcmp(slot.state.data(), state.data(), state.size()) != 0;
            const auto changed = std::size_t(std::ranges::count(differs, true));
            if (!changed)
                ++identical;
            else
            {
                ++compared;
                for (std::size_t i = 0; i < kReasons; ++i)
                    if (differs[i])
                    {
                        ++count[i];
                        alone[i] += changed == 1;
                    }
                if (differs[kPieceReason])
                    countWordDifferences(slot.state.data(), state.data(), state.size() / 4, words.data(), kKeyLayout.shadowWord.data());
            }
        }
        slot.coarse   = coarse;
        slot.used     = true;
        slot.partHash = key.partHash;
        for (std::size_t i = 0; i < kPieces; ++i)
        {
            slot.pieceHash[i] = i < key.pieceCount ? key.pieceHash[i] : 0;
            slot.pieceSize[i] = i < key.pieceCount ? key.pieces[i].size() : 0;
        }
        slot.state.assign(state.begin(), state.end());
    }

    SceneDrawMissReport Report(bool reset)
    {
        SceneDrawMissReport report;
        report.classified  = classified;
        report.compared    = compared;
        report.notServed   = notServed;
        report.noCoarse    = noCoarse;
        report.identical   = identical;
        report.nanoseconds = nanoseconds;
        report.stateLowWords.assign(words.begin(), words.begin() + kConstantsBegin / 4);
        report.stateHighWords.assign(words.begin() + kConstantsEnd / 4, words.end());
        for (std::size_t i = 0; i < kReasons; ++i)
            report.reasons.push_back({ reasonName(i), count[i], alone[i] });
        if (reset)
        {
            classified = notServed = noCoarse = identical = compared = nanoseconds = 0;
            count.fill(0);
            alone.fill(0);
            std::ranges::fill(words, 0);
        }
        return report;
    }
};

std::array<std::uint32_t, 6> resolvedWords(const NativeResolvedTexture& resolved)
{
    return { resolved.layout.width, resolved.layout.height, std::uint32_t(resolved.layout.format), resolved.layout.mipLevels, std::uint32_t(resolved.layout.dimension), std::uint32_t(resolved.swizzle[0]) | std::uint32_t(resolved.swizzle[1]) << 8 | std::uint32_t(resolved.swizzle[2]) << 16 | std::uint32_t(resolved.swizzle[3]) << 24 };
}

// Reuse assumes the guest does not rewrite shader objects in place within a frame without changing
// the shader epoch. Renewal checks every recorded read.
struct ShaderPieces
{
    static constexpr std::size_t kSpans = 13;

    std::array<std::uint32_t, 2>                      header{};
    std::array<std::span<const std::uint8_t>, kSpans> spans;

    ShaderPieces(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity)
    {
        header = { std::uint32_t(inputs.vertexHeader.size() >= 876), inputs.vertexHeader.size() >= 876 ? word(inputs.vertexHeader, 872) : 0 };
        spans  = { inputs.vertexCode, inputs.pixelCode, inputs.vertexMetadata, inputs.pixelMetadata, identity.vertexMetadata, inputs.fetchRecords, inputs.fetchTemplates, inputs.declaration, inputs.swizzleTable, inputs.formatTable, inputs.vertexLiterals, asBytes(inputs.vertexLiteralRegisters), asBytes(inputs.pixelLiteralRegisters) };
    }

    std::vector<std::uint8_t> Join() const
    {
        std::vector<std::uint8_t> bytes;
        const auto                append = [&](const void* data, std::size_t size)
        {
            const auto* from = static_cast<const std::uint8_t*>(data);
            bytes.insert(bytes.end(), from, from + size);
        };
        append(header.data(), sizeof(header));
        for (const auto& span : spans)
        {
            const auto size = static_cast<std::uint32_t>(span.size());
            append(&size, sizeof(size));
            append(span.data(), span.size());
        }
        return bytes;
    }

    bool Equals(const std::vector<std::uint8_t>& joined) const
    {
        if (joined.size() < sizeof(header) || std::memcmp(joined.data(), header.data(), sizeof(header)) != 0)
            return false;
        std::size_t offset = sizeof(header);
        for (const auto& span : spans)
        {
            const auto size = static_cast<std::uint32_t>(span.size());
            if (joined.size() - offset < sizeof(size) + span.size() || std::memcmp(joined.data() + offset, &size, sizeof(size)) != 0 ||
                (!span.empty() && std::memcmp(joined.data() + offset + sizeof(size), span.data(), span.size()) != 0))
                return false;
            offset += sizeof(size) + span.size();
        }
        return offset == joined.size();
    }
};

struct FastRecord
{
    std::vector<std::uint8_t>                            pieces;
    CorpusVertexDefinitions                              definitions;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> vertexRegisters, pixelRegisters;
    // Every byte the shader read cache and the identity memo compare for this object triple; a record
    // renews only while guest memory still holds all of them.
    GuestReadJournal journal;
    std::uint64_t    frame = ~std::uint64_t(0), hooks = ~std::uint64_t(0);
};

// A particle batch's record (native_particle_plan), with its journal also in the two parts the plan compares:
// the shader reads before the batch's geometry, the vertex identity after its queries.
struct ParticleRecord final : FastRecord
{
    GuestReadJournal shaders, identity;
};

struct FastSlot
{
    std::uint32_t                slot    = 0;
    bool                         present = false;
    std::array<std::uint32_t, 6> words{};
};

constexpr std::size_t kFastScalarWords = 6, kFastIndexHeaderBytes = 32;
constexpr std::size_t kFastKeyWords      = kFastScalarWords + kShadowWords + kFastIndexHeaderBytes / 4;
constexpr std::size_t kFastEntryLimit    = 8192;
constexpr std::size_t kClaimedEntryLimit = 64;
// ReadIndexedBufferDrawInputs reads flags at +0 and address and size at +24 and +28. Ignore the
// intervening words because the guest rewrites fences during use.
constexpr std::size_t kFastHeaderUnreadBegin = 4, kFastHeaderUnreadEnd = 24;
static_assert(kFastIndexHeaderBytes == kNativeDrawRepeatHeaderBytes && kLookupWords.size() * 4 == kNativeDrawRepeatLookupBytes);
constexpr std::size_t kFastBucketLimit = kSceneFastBucketLimit;

constexpr unsigned    kLaneListedMemo = 1, kLanePrefetch = 2;
std::atomic<unsigned> laneOptions{ 0 };

struct FastKey
{
    std::array<std::uint32_t, kFastScalarWords>     scalars{};
    std::array<std::uint8_t, kFastIndexHeaderBytes> header{};
    LookupWords                                     lookup{};
    std::uint64_t                                   hash = 0;
};

void makeFastKeyOf(const std::array<std::uint32_t, kFastScalarWords>& scalars, std::span<const std::uint8_t> state, std::span<const std::uint8_t> header, FastKey& key)
{
    key.scalars = scalars;
    std::memcpy(key.header.data(), header.data(), kFastIndexHeaderBytes);
    std::memset(key.header.data() + kFastHeaderUnreadBegin, 0, kFastHeaderUnreadEnd - kFastHeaderUnreadBegin);
    gatherLookupWords(state, key.lookup);
    std::array<std::uint8_t, sizeof(key.scalars) + sizeof(key.lookup) + kFastIndexHeaderBytes> bytes;
    std::memcpy(bytes.data(), key.scalars.data(), sizeof(key.scalars));
    std::memcpy(bytes.data() + sizeof(key.scalars), key.lookup.data(), sizeof(key.lookup));
    std::memcpy(bytes.data() + sizeof(key.scalars) + sizeof(key.lookup), key.header.data(), kFastIndexHeaderBytes);
    key.hash = XXH3_64bits(bytes.data(), bytes.size());
}

void makeFastKey(const NativeDrawSubmission& submission, std::span<const std::uint8_t> state, std::span<const std::uint8_t> header, FastKey& key)
{
    makeFastKeyOf({ submission.caller, submission.arguments[0], submission.arguments[1], submission.arguments[2], submission.arguments[3], submission.arguments[4] }, state, header, key);
}

// A particle batch's key (native_particle_plan): r3..r5, r8 and r9 with no index object; its vertex and
// index counts (r6, r7) and out slot (r10) are the batch's own, which a hit decodes.
constexpr std::array<std::uint8_t, kFastIndexHeaderBytes> kParticleHeader{};

void makeParticleFastKey(const NativeDrawSubmission& submission, std::span<const std::uint8_t> state, FastKey& key)
{
    const auto& r = submission.arguments;
    makeFastKeyOf({ submission.caller, r[0], r[1], r[2], r[5], r[6] }, state, kParticleHeader, key);
}

bool sameFastKey(const FastKey& a, const FastKey& b) noexcept
{
    return a.hash == b.hash && a.scalars == b.scalars && a.header == b.header && a.lookup == b.lookup;
}

// The words of a leader draw that the guest's recreation of its buffers leaves, hashed with the call's scalars.
// The declaration and stream 0's fetch size are compared, not hashed, so a moved declaration or size is counted as that.
// kRebindWords: the index object pointer and the address of stream 0's fetch constant, whose low bits stay.
constexpr std::array<std::size_t, 2> kRebindWords{ 0x3094, 0x778 };

// `owner` is the cache's identity: a companion belongs to the cache whose entry made it.
std::uint64_t rebindHashOf(const std::array<std::uint32_t, kFastScalarWords>& scalars, std::span<const std::uint8_t> state, std::span<const std::uint8_t> header, std::uint64_t owner)
{
    std::array<std::uint8_t, sizeof(scalars) + 4 + 4 + 8> bytes;
    std::memcpy(bytes.data(), scalars.data(), sizeof(scalars));
    std::memcpy(bytes.data() + sizeof(scalars), header.data(), 4);
    std::memcpy(bytes.data() + sizeof(scalars) + 4, header.data() + 28, 4);
    std::memcpy(bytes.data() + sizeof(scalars) + 8, state.data() + 0x3198, 4);
    std::memcpy(bytes.data() + sizeof(scalars) + 12, state.data() + 0x3194, 4);
    return XXH3_64bits_withSeed(bytes.data(), bytes.size(), owner);
}

struct FastLaneMemo
{
    struct Answer
    {
        std::uint32_t                        slot = 0;
        std::array<std::uint32_t, 6>         fetch{};
        std::optional<NativeResolvedTexture> texture;
        // The bucket word as it stood before the query ran, with no mutation in progress.
        std::uint32_t bucket = 0;
        std::uint64_t word   = 0;
    };

    // The device word. Zero disables replay.
    std::uint64_t       epoch    = 0;
    std::uint64_t       frame    = 0;
    bool                decoded  = false;
    bool                excluded = false;
    SceneQueryCounts    counts;
    std::vector<Answer> answers;

    void Adopt(FastLaneMemo& from) noexcept
    {
        epoch    = from.epoch;
        frame    = from.frame;
        decoded  = from.decoded;
        excluded = from.excluded;
        counts   = from.counts;
        answers.swap(from.answers);
    }
};

struct FastEntry
{
    std::uint64_t                                   serial = 0;
    std::array<std::uint32_t, kFastScalarWords>     scalars{};
    std::array<std::uint8_t, kFastIndexHeaderBytes> header{};
    ShadowWords                                     words;
    std::vector<GuestResourceStamp>                 stamps;
    std::vector<FastSlot>                           slots;
    std::shared_ptr<FastRecord>                     record;
    std::shared_ptr<const HitPlan>                  plan;
    DrawTemplate*                                   drawTemplate = nullptr;
    std::uint64_t                                   generation   = 0;
    const void*                                     stages       = nullptr;
    std::unique_ptr<DrawTemplate>                   owned;
    std::size_t                                     claimer = 0;
    bool                                            leader  = false;
    std::uint64_t                                   hash = 0, used = 0;
    // The floating-point rounding mode of the thread that built a leader entry's draw, which its decoded
    // vertices depend on: a hit under another mode is a miss.
    std::uint32_t                 rounding = 0;
    std::unique_ptr<FastLaneMemo> lane;
    SuccessorHint                 successor;

    bool Matches(const FastKey& key, std::span<const std::uint8_t> state) const
    {
        return scalars == key.scalars && header == key.header && words.Matches(state);
    }

    void CountDifferences(const FastKey& key, std::span<const std::uint8_t> state, std::uint64_t* counters) const
    {
        for (std::size_t i = 0; i < kFastScalarWords; ++i)
            counters[i] += scalars[i] != key.scalars[i];
        words.CountDifferences(state, counters + kFastScalarWords);
        for (std::size_t i = 0; i < kFastIndexHeaderBytes / 4; ++i)
            counters[kFastScalarWords + kShadowWords + i] += std::memcmp(header.data() + i * 4, key.header.data() + i * 4, 4) != 0;
    }
};

class FastTable
{
public:
    // A bucket reorders pointers, so a reference to an entry holds until the entry is erased.
    using Bucket = std::vector<std::unique_ptr<FastEntry>>;

    std::size_t Size() const
    {
        return count;
    }

    std::size_t Leaders() const
    {
        return leaderList.size();
    }

    void Clear()
    {
        const SceneInputMutation moved(SceneInputSource::Table);
        if (dropped)
            for (const auto& [hash, bucket] : buckets)
                (*dropped)[hash] = SceneDrawFastAudit::Why::Cleared;
        buckets.clear();
        leaderList.clear();
        last  = nullptr;
        count = 0;
    }

    void Track(std::unordered_map<std::uint64_t, SceneDrawFastAudit::Why>* drops)
    {
        dropped = drops;
    }

    Bucket* Find(std::uint64_t hash)
    {
        const auto it = buckets.find(hash);
        return it == buckets.end() ? nullptr : &it->second;
    }

    const Bucket* Find(std::uint64_t hash) const
    {
        const auto it = buckets.find(hash);
        return it == buckets.end() ? nullptr : &it->second;
    }

    bool File(std::uint64_t hash, FastEntry&& item, const FastKey& key, std::span<const std::uint8_t> state)
    {
        const SceneInputMutation moved(SceneInputSource::Table);
        if (dropped)
            dropped->erase(hash);
        auto& bucket = buckets[hash];
        for (auto it = bucket.begin(); it != bucket.end(); ++it)
            if ((*it)->Matches(key, state))
            {
                unlist(**it);
                bucket.erase(it);
                --count;
                break;
            }
        item.serial = ++lastSerial;
        item.hash   = hash;
        item.used   = ++useClock;
        bucket.insert(bucket.begin(), std::make_unique<FastEntry>(std::move(item)));
        if (bucket.front()->leader)
            leaderList.push_back(bucket.front().get());
        ++count;
        if (bucket.size() <= kFastBucketLimit)
            return false;
        unlist(*bucket.back());
        bucket.pop_back();
        --count;
        return true;
    }

    std::size_t TrimLeaders(std::size_t limit)
    {
        std::size_t removed = 0;
        while (leaderList.size() > limit && EraseLeastRecentLeader())
            ++removed;
        return removed;
    }

    bool EraseLeastRecentLeader()
    {
        if (leaderList.empty())
            return false;
        Erase(*std::ranges::min_element(leaderList, [](const FastEntry* a, const FastEntry* b)
                                        {
                                            return a->used < b->used;
                                        }));
        return true;
    }

    void Erase(const FastEntry* entry)
    {
        const SceneInputMutation moved(SceneInputSource::Table);
        const auto               found  = buckets.find(entry->hash);
        auto&                    bucket = found->second;
        const auto               at     = std::ranges::find_if(bucket, [&](const auto& held)
                                                               {
                                                 return held.get() == entry;
                                                               });
        unlist(*entry);
        bucket.erase(at);
        --count;
        if (bucket.empty())
        {
            if (dropped)
                (*dropped)[found->first] = SceneDrawFastAudit::Why::Swept;
            buckets.erase(found);
        }
    }

    FastEntry* LastServed() const
    {
        return last;
    }

    void Served(FastEntry* entry)
    {
        last = entry;
    }

    std::uint64_t NextSerial() const
    {
        return lastSerial + 1;
    }

    void Touch(Bucket& bucket, FastEntry* entry)
    {
        entry->used   = ++useClock;
        const auto at = std::ranges::find_if(bucket, [&](const auto& held)
                                             {
                                                 return held.get() == entry;
                                             });
        if (at != bucket.end() && at != bucket.begin())
            std::rotate(bucket.begin(), at, at + 1);
    }

    template <typename Pred>
    void EraseIf(Pred&& drop)
    {
        const SceneInputMutation moved(SceneInputSource::Table);
        for (auto it = buckets.begin(); it != buckets.end();)
        {
            count -= std::erase_if(it->second, [&](const auto& held)
                                   {
                                       const bool gone = drop(*held);
                                       if (gone)
                                           unlist(*held);
                                       return gone;
                                   });
            if (!it->second.empty())
            {
                ++it;
                continue;
            }
            if (dropped)
                (*dropped)[it->first] = SceneDrawFastAudit::Why::Swept;
            it = buckets.erase(it);
        }
    }

    template <typename Visit>
    void ForEach(Visit&& visit) const
    {
        for (const auto& [hash, bucket] : buckets)
            for (const auto& entry : bucket)
                visit(*entry);
    }

private:
    void unlist(const FastEntry& entry)
    {
        if (last == &entry)
            last = nullptr;
        if (!entry.leader)
            return;
        const auto at = std::ranges::find(leaderList, &entry);
        *at           = leaderList.back();
        leaderList.pop_back();
    }

    std::unordered_map<std::uint64_t, Bucket>                   buckets;
    std::vector<const FastEntry*>                               leaderList;
    std::size_t                                                 count      = 0;
    FastEntry*                                                  last       = nullptr;
    std::uint64_t                                               lastSerial = 0, useClock = 0;
    std::unordered_map<std::uint64_t, SceneDrawFastAudit::Why>* dropped = nullptr;
};

struct FastTrail
{
    using Why = SceneDrawFastAudit::Why;

    static constexpr std::size_t                                                   kIngredients = 7, kLimit = std::size_t(1) << 18;
    static constexpr std::array<std::pair<std::size_t, std::size_t>, kIngredients> kSpans{ { { 0, 4 }, { 4, 4 }, { 8, 16 }, { 24, 12 }, { 36, 4 }, { 40, 8 }, { 48, 32 } } };

    std::unordered_set<std::uint64_t>                                          met;
    std::unordered_map<std::uint64_t, Why>                                     dropped;
    std::array<std::unordered_map<std::uint64_t, std::uint64_t>, kIngredients> without;

    Why Observe(const FastKey& key, std::uint64_t frame, bool noEntry)
    {
        std::array<std::uint8_t, 80> bytes{};
        std::memcpy(bytes.data(), &key.scalars[0], 4);
        std::memcpy(bytes.data() + 4, &key.scalars[1], 4);
        std::memcpy(bytes.data() + 8, &key.scalars[2], 16);
        std::memcpy(bytes.data() + 24, key.lookup.data(), 12);
        std::memcpy(bytes.data() + 36, key.lookup.data() + 12, 4);
        std::memcpy(bytes.data() + 40, key.lookup.data() + 16, 8);
        std::memcpy(bytes.data() + 48, key.header.data(), 32);
        std::array<std::uint64_t, kIngredients> reduced{};
        for (std::size_t i = 0; i < kIngredients; ++i)
        {
            auto copy = bytes;
            std::memset(copy.data() + kSpans[i].first, 0, kSpans[i].second);
            reduced[i] = XXH3_64bits_withSeed(copy.data(), copy.size(), i + 1);
        }
        Why why = Why::Present;
        if (noEntry)
        {
            if (const auto it = dropped.find(key.hash); it != dropped.end())
                why = it->second;
            else if (met.contains(key.hash))
                why = Why::MetNotFiled;
            else
            {
                why               = Why::NewMany;
                std::size_t found = 0;
                for (std::size_t i = 0; i < kIngredients; ++i)
                    if (const auto seen = without[i].find(reduced[i]); seen != without[i].end() && seen->second < frame)
                    {
                        why = ++found == 1 ? Why(std::size_t(Why::NewCaller) + i) : Why::NewAmbiguous;
                    }
            }
        }
        if (met.size() >= kLimit)
        {
            met.clear();
            for (auto& set : without)
                set.clear();
        }
        met.insert(key.hash);
        for (std::size_t i = 0; i < kIngredients; ++i)
            without[i][reduced[i]] = frame;
        return why;
    }
};

struct FastFate
{
    bool                     open  = false;
    std::size_t              cause = 0;
    SceneDrawFastAudit::Why  why   = SceneDrawFastAudit::Why::Present;
    SceneDrawFastAudit::Fate fate  = SceneDrawFastAudit::Fate::Unset;
};

thread_local FastFate fastFate;

void noteFate(SceneDrawFastAudit::Fate fate) noexcept
{
    if (fastFate.open)
        fastFate.fate = fate;
}

std::string formatKeyWords(const std::vector<std::uint64_t>& counters)
{
    static constexpr std::array<const char*, kFastScalarWords> kScalarNames{ "caller", "r3", "r4", "r5", "r6", "r7" };
    std::vector<std::pair<std::uint64_t, std::size_t>>         ranked;
    for (std::size_t i = 0; i < counters.size(); ++i)
        if (counters[i])
            ranked.emplace_back(counters[i], i);
    std::ranges::sort(ranked, [](const auto& a, const auto& b)
                      {
                          return a.first != b.first ? a.first > b.first : a.second < b.second;
                      });
    std::string text;
    for (const auto& [count, position] : ranked)
    {
        if (!text.empty())
            text += ' ';
        if (position < kFastScalarWords)
            text += std::format("{}:{}", kScalarNames[position], count);
        else if (position < kFastScalarWords + kShadowWords)
            text += std::format("{:#x}:{}", (position - kFastScalarWords) * 4, count);
        else
            text += std::format("index+{:#x}:{}", (position - kFastScalarWords - kShadowWords) * 4, count);
    }
    return text;
}

} // namespace

struct SceneBuildCacheState
{
    explicit SceneBuildCacheState(std::shared_ptr<const SceneDrawCatalog> served)
    : held(std::move(served))
    , catalog(held.get())
    {
        if (catalog)
            entries.resize(catalog->entries.size() + catalog->depthOnly.size());
        for (std::size_t i = 0; i < kGuestShaderEpochCauseCount; ++i)
            epochCauseBase[i] = GuestShaderEpochAdvances(GuestShaderEpochCause(i));
        epochSkipBase = GuestShaderEpochSkips();
    }

    // The memo's entry pointers are into this catalog, held so that no other
    // catalog takes its address.
    std::shared_ptr<const SceneDrawCatalog>               held;
    const SceneDrawCatalog*                               catalog = nullptr;
    BytesMemo<std::vector<const SceneDrawShader*>>        candidates;
    PiecesMemo<SceneSelection>                            selections;
    BytesMemo<DepthOnlyCode>                              depthOnlyCode;
    std::vector<SceneEntryMemo>                           entries;
    std::unordered_multimap<std::uint64_t, SceneGeometry> geometry;
    std::uint64_t                                         geometryEpoch = 1;
    std::size_t                                           geometryBytes = 0, builds = 0;
    // GuestDrawRegisters' words: zero but for those it emits and those the
    // previous build wrote, listed in `written`.
    std::vector<std::uint32_t> registers = std::vector<std::uint32_t>(kGuestDrawRegisterCount);
    std::vector<std::uint32_t> written;

    BytesMemo<std::vector<std::uint32_t>> corpusVertexWords, corpusPixelWords;

    struct Hold
    {
        std::size_t count = 0, bytes = 0;
    };

    std::unordered_multimap<std::uint64_t, DrawTemplate> drawMemo;
    std::unordered_map<const void*, Hold>                holds;
    std::size_t                                          drawMemoBytes = 0, holdBytes = 0;
    bool                                                 drawMemoOn       = true;
    bool                                                 admitOnSecond    = true;
    unsigned                                             idleSweeps       = SceneBuildCache::kDrawMemoIdleSweeps;
    unsigned                                             provenIdleSweeps = 0;
    std::uint32_t                                        verifyInterval   = 0;
    std::uint64_t                                        hitsSeen         = 0;
    SceneDrawMemoCounters                                counters;
    DrawKey                                              drawKey;
    bool                                                 classify = false;
    MissClassifier                                       missClassifier;
    static constexpr std::size_t                         kMissedHashes = 16384;
    std::vector<std::uint64_t>                           missed        = std::vector<std::uint64_t>(kMissedHashes);

    bool MissedBefore(std::uint64_t hash)
    {
        const auto tag  = hash | 1;
        auto&      slot = missed[hash & (kMissedHashes - 1)];
        if (slot == tag)
            return true;
        slot = tag;
        return false;
    }

    std::vector<std::uint64_t> droppedHashes;

    struct DroppedTemplate
    {
        std::uint64_t sweep = 0, digest = 0;
        ShadowReadSet reads;
    };

    static_assert(sizeof(DroppedTemplate) * kMissedHashes <= (std::size_t(7) << 20));
    std::vector<DroppedTemplate> droppedTemplates;
    bool                         sightings = false;

    void NoteDropped(std::uint64_t hash, bool clear, const DrawTemplate& drawTemplate)
    {
        droppedHashes[hash & (kMissedHashes - 1)] = (hash & ~std::uint64_t(3)) | (clear ? 3 : 1);
        HeldSpans held;
        for (const auto& [bytes, at] : drawTemplate.held)
            held.emplace_back(bytes ? std::span<const std::uint8_t>(*bytes) : std::span<const std::uint8_t>(), at);
        auto& dropped  = droppedTemplates[hash & (kMissedHashes - 1)];
        dropped.sweep  = geometryEpoch;
        dropped.reads  = drawTemplate.reads;
        dropped.digest = contentDigest(drawTemplate.key, held, drawTemplate.definitions, drawTemplate.shadow.Held());
    }

    // Called before MissedBefore records the miss; reads the miss record without changing it. A refused build
    // never reaches MissedBefore. `epoch` is the sweep at the miss, before its build's sweep.
    void ClassifyMiss(const DrawKey& key, bool unserved, bool built, const CorpusVertexDefinitions& definitions, std::span<const std::uint8_t> shadow, std::uint64_t epoch, bool particle = false)
    {
        const auto  hash    = key.hash;
        auto&       slot    = droppedHashes[hash & (kMissedHashes - 1)];
        const auto& held    = droppedTemplates[hash & (kMissedHashes - 1)];
        const auto  dropped = [&]
        {
            HeldSpans spans;
            for (const auto& [bytes, at] : key.held)
                spans.emplace_back(std::span<const std::uint8_t>(bytes->data(), bytes->size()), at);
            return held.sweep <= epoch && held.digest == contentDigest(joinKey(key), spans, definitions, ShadowWords::Capture(held.reads, shadow).Held());
        };
        if (unserved)
            ++counters.missUnserved;
        else if (!built)
            ++counters.missRefused;
        else if (slot && (slot & ~std::uint64_t(3)) == (hash & ~std::uint64_t(3)) && dropped())
        {
            ++((slot & 2) ? counters.missEvictedClear : counters.missEvictedIdle);
            if (!(slot & 2))
            {
                const auto age = epoch - held.sweep;
                ++(age <= 8 ? counters.missEvictedIdleAge8 : age <= 32 ? counters.missEvictedIdleAge32
                                                         : age <= 64   ? counters.missEvictedIdleAge64
                                                         : age <= 128  ? counters.missEvictedIdleAge128
                                                                       : counters.missEvictedIdleAgeMore);
            }
            slot = 0;
        }
        else if ((particle ? particleMissed : missed)[hash & (kMissedHashes - 1)] == (hash | 1))
            ++counters.missSecond;
        else
            ++counters.missFirst;
    }

    std::uint64_t lastGeometryKey = 0;
    bool          lastGeometry    = false;

    FastTable                                                                        fast;
    FastTrail                                                                        trail;
    std::map<std::array<std::uint32_t, 3>, std::shared_ptr<FastRecord>>              fastRecords;
    bool                                                                             fastOn       = true;
    bool                                                                             leaderFast   = false;
    std::uint32_t                                                                    fastVerify   = 0;
    std::uint64_t                                                                    fastHitsSeen = 0;
    std::uint64_t                                                                    renewSeen    = 0;
    std::uint64_t                                                                    fastVersion  = 0;
    SceneDrawFastCounters                                                            fastCounters;
    SceneDrawFastStages*                                                             fastStages = nullptr;
    std::uint64_t                                                                    lastFrame  = ~std::uint64_t(0);
    std::uint64_t                                                                    epochBase  = GuestShaderEpoch();
    std::array<std::uint64_t, kGuestShaderEpochCauseCount>                           epochCauseBase{};
    std::uint64_t                                                                    epochSkipBase = 0;
    std::vector<std::uint64_t>                                                       keyDiff;
    bool                                                                             particlePlan = false, particleCompare = false;
    std::shared_ptr<ParticleCounterBlock>                                            particleCounters;
    std::unordered_map<const DrawTemplate*, std::shared_ptr<const ParticleGeometry>> particlePlans;
    FastTable                                                                        particleFast;
    std::uint64_t                                                                    particleHitsSeen = 0, particleMemoHitsSeen = 0;
    std::unordered_map<const void*, Hold>                                            particleHolds;
    std::size_t                                                                      particleMemoBytes = 0, particleHoldBytes = 0;
    std::vector<std::uint64_t>                                                       particleMissed;

    void ClearParticleMemo()
    {
        if (particleFast.Size())
            particleFast.Clear();
        std::erase_if(drawMemo, [](const auto& entry)
                      {
                          return entry.second.particle;
                      });
        particlePlans.clear();
        particleHolds.clear();
        particleMemoBytes = particleHoldBytes = 0;
    }

    const ParticleGeometry* ParticlePlanOf(const DrawTemplate& drawTemplate) const
    {
        if (!drawTemplate.particle)
            return nullptr;
        const auto it = particlePlans.find(&drawTemplate);
        return it == particlePlans.end() ? nullptr : it->second.get();
    }

    std::shared_ptr<const ParticleGeometry> ParticlePlanHeld(const DrawTemplate& drawTemplate) const
    {
        if (!drawTemplate.particle)
            return nullptr;
        const auto it = particlePlans.find(&drawTemplate);
        return it == particlePlans.end() ? nullptr : it->second;
    }

    void ClearDrawMemo()
    {
        ++fastVersion;
        fast.Clear();
        fastRecords.clear();
        if (sightings)
        {
            for (auto& entry : drawMemo)
                NoteDropped(entry.first, true, entry.second);
            counters.clearedTemplates += drawMemo.size();
        }
        drawMemo.clear();
        holds.clear();
        drawMemoBytes = holdBytes = 0;
        ClearParticleMemo();
    }

    void Drop(const DrawTemplate& drawTemplate)
    {
        const bool particle = drawTemplate.particle;
        auto&      pool     = particle ? particleHolds : holds;
        auto&      held     = particle ? particleHoldBytes : holdBytes;
        (particle ? particleMemoBytes : drawMemoBytes) -= drawTemplate.bytes;
        for (const auto& [address, bytes] : drawTemplate.holds)
            if (const auto it = pool.find(address); it != pool.end() && --it->second.count == 0)
            {
                held -= it->second.bytes;
                pool.erase(it);
            }
        if (particle)
            particlePlans.erase(&drawTemplate);
    }

    // `kept`, the template the sweeping draw was served from and still uses, outlives this sweep
    // whatever the idle limit.
    void Sweep(const DrawTemplate* kept = nullptr)
    {
        if (++builds % SceneBuildCache::kSweepBuilds != 0)
            return;
        for (auto it = geometry.begin(); it != geometry.end();)
            if (!it->second.used)
            {
                geometryBytes -= it->second.bytes;
                it = geometry.erase(it);
            }
            else
                (it++)->second.used = false;
        ++geometryEpoch;
        std::unordered_set<const DrawTemplate*> dropped;
        bool                                    sceneDropped = false;
        const unsigned                          proven       = provenIdleSweeps;
        for (auto it = drawMemo.begin(); it != drawMemo.end();)
            if (++it->second.idle >= (proven && it->second.proven ? proven : idleSweeps) && &it->second != kept)
            {
                sceneDropped |= !it->second.particle;
                Drop(it->second);
                dropped.insert(&it->second);
                if (sightings)
                    NoteDropped(it->first, false, it->second);
                it = drawMemo.erase(it);
                ++counters.evictions;
            }
            else
                ++it;
        if (sceneDropped)
        {
            ++fastVersion;
            fast.EraseIf([&](const FastEntry& entry)
                         {
                             return dropped.contains(entry.drawTemplate);
                         });
        }
        if (!dropped.empty() && particleFast.Size())
            particleFast.EraseIf([&](const FastEntry& entry)
                                 {
                                     return dropped.contains(entry.drawTemplate);
                                 });
    }

    DrawTemplate* FindTemplate(const DrawKey& key, const CorpusVertexDefinitions& definitions, std::span<const std::uint8_t> shadow)
    {
        for (auto [it, end] = drawMemo.equal_range(key.hash); it != end; ++it)
            if (sameKey(it->second.key, key) && it->second.definitions == definitions && it->second.shadow.Matches(shadow))
                return &it->second;
        return nullptr;
    }

    void TouchGeometry(const DrawTemplate& drawTemplate)
    {
        if (!drawTemplate.geometry || drawTemplate.touched == geometryEpoch)
            return;
        for (auto [it, end] = geometry.equal_range(drawTemplate.geometryKey); it != end; ++it)
            if (it->second.indices == drawTemplate.native->sharedIndices)
                it->second.used = true;
        drawTemplate.touched = geometryEpoch;
    }

    bool Begin(const SceneDrawCatalog& of)
    {
        if (catalog != &of || entries.size() != of.entries.size() + of.depthOnly.size())
            return false;
        Sweep();
        return true;
    }

    static std::uint64_t GeometryKey(const NativeGameplayDrawView& view, std::span<const NativeGameplayVertexAttribute> attributes)
    {
        const auto& fetch = view.vertexFetches[0];
        // Index bytes stay out of the key: a hit compares them once.
        std::array<std::uint64_t, 14 + 16 * 5> words{ reinterpret_cast<std::uintptr_t>(fetch.bytes.data()), fetch.fetchConstant, fetch.guestBase, attributes.size() };
        std::size_t                            count = 4;
        for (const auto value : indexControls(view))
            words[count++] = value;
        for (const auto& attribute : attributes.first(std::min<std::size_t>(attributes.size(), 16)))
            for (const std::uint64_t value : { std::uint64_t(attribute.fetchConstant), std::uint64_t(attribute.strideBytes), std::uint64_t(std::uint32_t(attribute.offsetBytes)), std::uint64_t(attribute.format), std::uint64_t(attribute.isSigned) << 1 | attribute.normalized })
                words[count++] = value;
        return XXH3_64bits(words.data(), count * sizeof(words[0]));
    }

    SceneGeometry* FindGeometry(const GuestBytes& stream, const GuestBytes& indexSource, const NativeGameplayDrawView& view, std::span<const NativeGameplayVertexAttribute> attributes)
    {
        if (!stream.IsShared() || view.vertexFetches.size() != 1 || view.vertexFetches[0].bytes.data() != stream.data() || view.vertexFetches[0].bytes.size() != stream.size())
            return nullptr;
        const auto& fetch    = view.vertexFetches[0];
        const auto  controls = indexControls(view);
        const auto  key      = GeometryKey(view, attributes);
        for (auto [it, end] = geometry.equal_range(key); it != end; ++it)
        {
            auto& entry = it->second;
            if (entry.stream == stream.Buffer() && entry.fetchConstant == fetch.fetchConstant && entry.base == fetch.guestBase && entry.controls == controls &&
                sameAttributes(entry.attributes, attributes) &&
                ((entry.indexBytes.SharesBuffer(indexSource) && entry.indexBytes.data() == view.indexBytes.data() && entry.indexBytes.size() == view.indexBytes.size()) ||
                 std::ranges::equal(entry.indexBytes, view.indexBytes)))
            {
                // Move-assign so a formerly owned copy releases its storage.
                if (indexSource.IsShared() && indexSource.data() == view.indexBytes.data() && indexSource.size() == view.indexBytes.size())
                    entry.indexBytes = GuestBytes::Shared(indexSource.Buffer());
                entry.used      = true;
                lastGeometryKey = key;
                lastGeometry    = true;
                return &entry;
            }
        }
        return nullptr;
    }

    void RememberGeometry(const GuestBytes& stream, const GuestBytes& indexSource, const NativeGameplayDrawView& view, std::span<const NativeGameplayVertexAttribute> attributes, NativeDrawReplayRecipe& native)
    {
        if (!stream.IsShared() || view.vertexFetches.size() != 1 || view.vertexFetches[0].bytes.data() != stream.data() || view.vertexFetches[0].bytes.size() != stream.size() ||
            native.sharedVertexData || native.vertexData.empty() || !native.vertexStrideBytes)
            return;
        const auto    bytes = native.vertexData.size() + native.indexSpan().size() * sizeof(std::uint32_t) + view.indexBytes.size() + stream.size() + sizeof(SceneGeometry) - sizeof(GuestBytes) + sizeof(std::vector<std::uint8_t>);
        SceneGeometry entry;
        entry.stream        = stream.Buffer();
        entry.fetchConstant = view.vertexFetches[0].fetchConstant;
        entry.base          = view.vertexFetches[0].guestBase;
        entry.attributes.assign(attributes.begin(), attributes.end());
        entry.controls = indexControls(view);
        if (indexSource.IsShared() && indexSource.data() == view.indexBytes.data() && indexSource.size() == view.indexBytes.size())
            entry.indexBytes = indexSource;
        else
            entry.indexBytes = std::vector<std::uint8_t>(view.indexBytes.begin(), view.indexBytes.end());
        if (!native.sharedIndices)
        {
            // A failed allocation here leaves the recipe its own indices.
            native.sharedIndices = std::make_shared<const NativeDrawReplayIndices>(std::move(native.indices));
            native.indices       = {};
        }
        entry.indices           = native.sharedIndices;
        entry.bytes             = bytes;
        entry.vertices          = std::make_shared<const std::vector<std::uint8_t>>(std::move(native.vertexData));
        native.vertexData       = {};
        native.sharedVertexData = entry.vertices;
        const auto key          = GeometryKey(view, attributes);
        geometry.emplace(key, std::move(entry));
        geometryBytes += bytes;
        lastGeometryKey = key;
        lastGeometry    = true;
    }

    bool BuildNative(NativeGameplayDrawView view, const GuestBytes& stream, const GuestBytes& indexSource, const NativeGameplayShaderInterface& shader, const NativeGameplayDrawTarget& target, NativeDrawReplayRecipe& native, std::string& error, NativeGameplayShaderValidationCache* validation)
    {
        NativeGameplayDecodedGeometry prepared;
        const auto*                   known = FindGeometry(stream, indexSource, view, shader.vertexAttributes);
        if (known)
        {
            prepared             = { known->indices, known->vertices };
            view.decodedGeometry = &prepared;
        }
        if (!BuildNativeGameplayDrawRecipe(view, shader, target, native, error, validation))
            return false;
        if (!known)
            RememberGeometry(stream, indexSource, view, shader.vertexAttributes, native);
        return true;
    }

    bool BuildNativeCorpus(NativeGameplayDrawView view, const GuestBytes& stream, const GuestBytes& indexSource, const NativeCorpusDraw& corpus, const NativeGameplayDrawTarget& target, NativeDrawReplayRecipe& native, std::string& error)
    {
        NativeGameplayDecodedGeometry prepared;
        const auto*                   known = FindGeometry(stream, indexSource, view, corpus.attributes());
        if (known)
        {
            prepared             = { known->indices, known->vertices };
            view.decodedGeometry = &prepared;
        }
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, native, error))
            return false;
        if (!known)
            RememberGeometry(stream, indexSource, view, corpus.attributes(), native);
        return true;
    }

    // The microcode words of `code`, kept until the memo's next insertion.
    static const std::vector<std::uint32_t>& Words(BytesMemo<std::vector<std::uint32_t>>& memo, std::span<const std::uint8_t> code)
    {
        if (const auto* known = memo.Find(code))
            return *known;
        return memo.Insert(code, microcode(code));
    }

    SceneEntryMemo& Entry(const SceneDrawShader* entry)
    {
        if (!catalog->entries.empty() && entry >= catalog->entries.data() && entry < catalog->entries.data() + catalog->entries.size())
            return entries[std::size_t(entry - catalog->entries.data())];
        if (!catalog->depthOnly.empty() && entry >= catalog->depthOnly.data() && entry < catalog->depthOnly.data() + catalog->depthOnly.size())
            return entries[catalog->entries.size() + std::size_t(entry - catalog->depthOnly.data())];
        throw std::runtime_error("scene_build_cache_entry");
    }

    std::span<std::uint32_t> Registers(std::span<const std::uint8_t> state)
    {
        for (const auto index : written)
            registers[index] = 0;
        written.clear();
        FillGuestDrawRegisters(state, registers);
        return registers;
    }
};

struct SceneBuildCacheAccess
{
    static std::unique_lock<std::mutex> Lock(SceneBuildCache& cache)
    {
        return std::unique_lock(cache.mutex);
    }

    static std::unique_lock<std::mutex> TryLock(SceneBuildCache& cache)
    {
        return std::unique_lock(cache.mutex, std::try_to_lock);
    }

    static SceneBuildCacheState& State(SceneBuildCache& cache)
    {
        return *cache.state;
    }
};

// The caches by number, so a lookup repeated on another thread finds the one the draw's own lookup
// used, or learns it is gone. Never destroyed, so a cache that ends with the process unregisters safely.
struct CacheRegistry
{
    std::mutex                                          mutex;
    std::unordered_map<std::uint64_t, SceneBuildCache*> caches;
    std::uint64_t                                       last = 0;
};

CacheRegistry& cacheRegistry()
{
    static auto* const registry = new CacheRegistry;
    return *registry;
}

std::uint64_t takeCacheId()
{
    auto&           registry = cacheRegistry();
    std::lock_guard lock(registry.mutex);
    return ++registry.last;
}

SceneBuildCache::SceneBuildCache(std::shared_ptr<const SceneDrawCatalog> catalog)
: id(takeCacheId())
, state(std::make_unique<SceneBuildCacheState>(std::move(catalog)))
{
    // Last, so a constructor that throws leaves no entry for a destructor that will not run.
    auto&           registry = cacheRegistry();
    std::lock_guard lock(registry.mutex);
    registry.caches.emplace(id, this);
}

SceneBuildCache::~SceneBuildCache()
{
    auto&           registry = cacheRegistry();
    std::lock_guard lock(registry.mutex);
    registry.caches.erase(id);
}

std::size_t SceneBuildCache::GeometryBytes()
{
    std::lock_guard lock(mutex);
    return state->geometryBytes;
}

void SceneBuildCache::SeamGeometryBytes(std::size_t bytes)
{
    std::lock_guard lock(mutex);
    state->geometryBytes += bytes;
}

void SceneBuildCache::SetDrawMemo(bool enabled)
{
    std::lock_guard lock(mutex);
    state->drawMemoOn = enabled;
    if (!enabled)
        state->ClearDrawMemo();
}

void SceneBuildCache::SetDrawMemoAdmission(bool afterSecondMiss)
{
    std::lock_guard lock(mutex);
    state->admitOnSecond = afterSecondMiss;
}

void SceneBuildCache::SetDrawMemoIdleSweeps(unsigned sweeps)
{
    std::lock_guard lock(mutex);
    state->idleSweeps = sweeps ? sweeps : kDrawMemoIdleSweeps;
}

void SceneBuildCache::SetDrawMemoProvenIdleSweeps(unsigned sweeps)
{
    std::lock_guard lock(mutex);
    state->provenIdleSweeps = sweeps;
}

void SceneBuildCache::SetDrawMemoSightings(bool enabled)
{
    std::lock_guard lock(mutex);
    if (enabled && state->droppedHashes.empty())
    {
        state->droppedHashes.assign(SceneBuildCacheState::kMissedHashes, 0);
        state->droppedTemplates.resize(SceneBuildCacheState::kMissedHashes);
    }
    else if (!enabled)
    {
        std::vector<std::uint64_t>().swap(state->droppedHashes);
        std::vector<SceneBuildCacheState::DroppedTemplate>().swap(state->droppedTemplates);
    }
    state->sightings = enabled;
}

void SceneBuildCache::SetDrawMemoVerifyInterval(std::uint32_t interval)
{
    std::lock_guard lock(mutex);
    state->verifyInterval = interval;
}

void SceneBuildCache::SetMissClassifier(bool enabled)
{
    std::lock_guard lock(mutex);
    state->classify = enabled;
    state->fast.Track(enabled ? &state->trail.dropped : nullptr);
    if (!enabled)
    {
        state->missClassifier = {};
        state->keyDiff        = {};
        state->trail          = {};
    }
    else if (state->keyDiff.empty())
        state->keyDiff.assign(kFastKeyWords, 0);
}

SceneDrawMissReport SceneBuildCache::MissReport(bool reset)
{
    std::lock_guard lock(mutex);
    return state->missClassifier.Report(reset);
}

SceneDrawMemoCounters SceneBuildCache::DrawMemoCounters()
{
    std::lock_guard lock(mutex);
    auto            counters = state->counters;
    if (state->sightings)
    {
        counters.templates     = state->drawMemo.size();
        counters.memoBytes     = state->drawMemoBytes + state->holdBytes + state->particleMemoBytes + state->particleHoldBytes;
        counters.fastEntries   = state->fast.Size() + state->particleFast.Size();
        counters.particlePlans = state->particlePlans.size();
    }
    return counters;
}

void SceneBuildCache::SetFastPath(bool enabled, std::uint32_t verifyInterval)
{
    std::lock_guard lock(mutex);
    if (!enabled)
    {
        ++state->fastVersion;
        state->fast.Clear();
        state->fastRecords.clear();
        if (state->particleFast.Size())
            state->particleFast.Clear();
    }
    state->fastOn     = enabled;
    state->fastVerify = verifyInterval;
}

void SceneBuildCache::SetLeaderFast(bool enabled)
{
    std::lock_guard lock(mutex);
    state->leaderFast = enabled;
    if (!enabled)
    {
        ++state->fastVersion;
        state->fast.EraseIf([](const FastEntry& entry)
                            {
                                return entry.leader;
                            });
    }
}

void SceneBuildCache::EnableParticlePlan(bool compare)
{
    std::lock_guard lock(mutex);
    state->particlePlan     = true;
    state->particleCompare  = compare;
    state->particleCounters = std::make_shared<ParticleCounterBlock>();
    state->particleMissed.resize(SceneBuildCacheState::kMissedHashes);
}

SceneDrawFastCounters SceneBuildCache::FastCounters(bool reset)
{
    std::lock_guard lock(mutex);
    auto            counters = state->fastCounters;
    counters.entries         = state->fast.Size();
    counters.hookAdvances    = GuestShaderEpoch() - state->epochBase;
    for (std::size_t i = 0; i < kGuestShaderEpochCauseCount; ++i)
        counters.hookAdvanceCauses[i] = GuestShaderEpochAdvances(GuestShaderEpochCause(i)) - state->epochCauseBase[i];
    counters.hookSkips      = GuestShaderEpochSkips() - state->epochSkipBase;
    counters.leader.entries = state->fast.Leaders();
    counters.keyWords       = formatKeyWords(state->keyDiff);
    if (const auto audit = counters.audit.Format(); !audit.empty())
        counters.keyWords += "\n" + audit;
    if (reset)
    {
        auto causes                = std::move(state->fastCounters.causes);
        state->fastCounters        = {};
        state->fastCounters.causes = std::move(causes);
        state->epochBase           = GuestShaderEpoch();
        for (std::size_t i = 0; i < kGuestShaderEpochCauseCount; ++i)
            state->epochCauseBase[i] = GuestShaderEpochAdvances(GuestShaderEpochCause(i));
        state->epochSkipBase = GuestShaderEpochSkips();
        std::ranges::fill(state->keyDiff, 0);
    }
    return counters;
}

std::size_t SceneBuildCache::DrawMemoBytes()
{
    std::lock_guard lock(mutex);
    return state->drawMemoBytes + state->holdBytes;
}

void SceneBuildCache::SeamDrawMemoBytes(std::size_t bytes, std::size_t particleBytes)
{
    std::lock_guard lock(mutex);
    state->drawMemoBytes += bytes;
    state->particleMemoBytes += particleBytes;
}

namespace
{

struct SceneRegisters
{
    std::vector<std::uint32_t> owned;
    std::span<std::uint32_t>   words;
    SceneBuildCacheState*      memo = nullptr;

    SceneRegisters(std::span<const std::uint8_t> state, SceneBuildCacheState* memo)
    : memo(memo)
    {
        if (memo)
            words = memo->Registers(state);
        else
        {
            owned = GuestDrawRegisters(state);
            words = owned;
        }
    }

    void Set(std::uint32_t index, std::uint32_t value)
    {
        words[index] = value;
        if (memo)
            memo->written.push_back(index);
    }
};

struct SceneBuildMemo
{
    std::unique_lock<std::mutex> lock;
    SceneBuildCacheState*        state = nullptr;

    SceneBuildMemo(SceneBuildCache* build, const SceneDrawCatalog& catalog)
    {
        if (!build)
            return;
        lock  = SceneBuildCacheAccess::Lock(*build);
        state = &SceneBuildCacheAccess::State(*build);
        if (!state->Begin(catalog))
        {
            state = nullptr;
            lock.unlock();
        }
    }

    explicit SceneBuildMemo(SceneBuildCache* build)
    {
        if (!build)
            return;
        lock  = SceneBuildCacheAccess::Lock(*build);
        state = &SceneBuildCacheAccess::State(*build);
    }

    // The template this draw was served from, which no sweep of its call drops: a verified hit's fresh build
    // sweeps as well.
    const DrawTemplate* kept    = nullptr;
    bool                counted = false;

    void Sweep() const
    {
        if (state && !counted)
            state->Sweep(kept);
    }
};

// OverlayShaderLiterals into a build's register file. The guest fill rewrites
// 0x4000..0x477F, but the literal range runs to 0x4800, so each record is
// listed for the next build to clear.
bool overlayLiterals(SceneRegisters& registers, std::span<const std::pair<std::uint32_t, std::uint32_t>> vertexRecords, std::span<const std::pair<std::uint32_t, std::uint32_t>> pixelRecords, std::string& error)
{
    if (!OverlayShaderLiterals(registers.words, vertexRecords, pixelRecords, error))
        return false;
    if (registers.memo)
        for (const auto records : { vertexRecords, pixelRecords })
            for (const auto& record : records)
                registers.memo->written.push_back(record.first);
    return true;
}

bool depthOnlyNative(const NativeGameplayDrawView& view, std::span<const std::uint8_t> effectiveState, const SceneDrawShader& entry, const SceneTargetForm& form, std::span<const NativeGameplayVertexAttribute> attributes, NativeDrawReplayRecipe& native, std::string& error, SceneBuildCacheState* memo, const GuestBytes* stream, const GuestBytes* indexSource);
bool buildSceneDepthOnlyRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, SceneBuildCache* build);

// ALPHA_FUNC (bits 0..2) has no effect while ALPHA_TEST_ENABLE (bit 3) is clear; an enabled test
// has Greater (4) and GreaterEqual (6) specializations.
bool checkSceneColorControl(std::span<const std::uint32_t> registers, bool& alphaTest, std::uint32_t& alphaFunc, std::string& error)
{
    const auto colorControl = registers[0x2202];
    if ((colorControl & ~0xFU) != 0x87000000U)
    {
        error = std::format("scene_color_control: {:#x}", colorControl);
        return false;
    }
    alphaTest = (colorControl & 8) != 0;
    alphaFunc = colorControl & 7;
    if (alphaTest && alphaFunc != 4 && alphaFunc != 6)
    {
        error = std::format("scene_alpha_func: {:#x}", colorControl);
        return false;
    }
    return true;
}

// `zpass` is the Z prepass flag (G+0x2ABC bit 6); `userClip` allows the user-plane clip control
// beside the fixed one.
bool checkSceneColorState(std::span<const std::uint32_t> registers, bool zpass, const SceneTargetForm& form, bool userClip, std::string& error)
{
    // Inside the Z prepass a colorless draw's depth would occlude earlier
    // colored draws in their color bins; one native pass cannot.
    const bool packed = SceneTargetColorFormat(form) == 4 && std::ranges::find(kScenePackedColorMasks, registers[0x2104]) != kScenePackedColorMasks.end();
    for (const auto [index, value] : kSceneFixedState)
        if (registers[index] != value && !(index == 0x2104 && ((registers[index] == kSceneNoColorMask && !zpass) || packed)) && !(index == 0x2204 && userClip))
        {
            error = std::format("scene_fixed_state {:#x}: {:#x}", index, registers[index]);
            return false;
        }
    for (const auto& [index, forms, code] : { std::tuple{ 0x2200U, std::span<const std::uint32_t>(kSceneDepthControls), "scene_depth_control" },
                                              std::tuple{ 0x2201U, std::span<const std::uint32_t>(kSceneBlendControls), "scene_blend_control" },
                                              std::tuple{ 0x2205U, std::span<const std::uint32_t>(kSceneRasterControls), "scene_raster_control" } })
        if (std::ranges::find(forms, registers[index]) == forms.end())
        {
            error = std::format("{}: {:#x}", code, registers[index]);
            return false;
        }
    // The host replays k_2_10_10_10 and k_16_16 targets without a depth
    // or stencil attachment, so their draws must leave both off.
    if (SceneTargetColorFormat(form) != 0 && (registers[0x2200] & 7) != 0)
    {
        error = std::format("scene_packed_target_depth: {:#x}", registers[0x2200]);
        return false;
    }
    return true;
}

struct SceneBuildScratch
{
    std::vector<std::uint8_t>                 folded;
    std::vector<NativeGameplayTextureBinding> bindings;
};

bool buildSceneDrawRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, LeaderTextureCache* cache, SceneBuildCache* build)
{
    if (!inputs.pixelObject)
        return buildSceneDepthOnlyRecipe(inputs, catalog, recipe, error, build);
    if (inputs.pixelCode.empty() || inputs.pixelCode.size() % 4)
        return false;
    const SceneBuildMemo                       memo(build, catalog);
    const std::vector<const SceneDrawShader*>* known = memo.state ? memo.state->candidates.Find(inputs.pixelCode) : nullptr;
    std::vector<const SceneDrawShader*>        computed;
    if (!known)
    {
        computed = catalog.WithPixel(IndexedBufferMicrocodeWordDigest(inputs.pixelCode));
        if (memo.state)
            known = &memo.state->candidates.Insert(inputs.pixelCode, computed);
    }
    const auto& candidates = known ? *known : computed;
    if (candidates.empty())
        return false;
    try
    {
        const auto pixelTextures = candidates.front()->pixelTextures;
        requireSceneDraw(inputs, pixelTextures + (inputs.vertexTextureFetch ? 1 : 0));

        thread_local SceneBuildScratch scratch;
        // 0x826ADD88 applies linkage before the fetch patch, whose admitted
        // offsets are each candidate's own; the patched words select the pair.
        auto& folded = scratch.folded;
        folded.assign(inputs.vertexCode.begin(), inputs.vertexCode.end());
        if (!FoldSolidShaderMetadata(inputs, folded, recipe.effectiveState, error))
            return false;
        auto& pair = recipe.pair;
        // Fetch patch reads 16 bytes at G+0x30F0; passed fold leaves
        // 0x3500-byte shadow.
        const std::array<std::uint32_t, 2>                  scalars{ inputs.arguments.stride, inputs.variant };
        const std::array<std::span<const std::uint8_t>, 11> selectionKey{
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(candidates.data()), candidates.size() * sizeof(candidates[0])),
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(scalars.data()), sizeof(scalars)),
            inputs.vertexCode,
            inputs.vertexMetadata,
            inputs.pixelMetadata,
            inputs.declaration,
            inputs.fetchTemplates,
            inputs.fetchRecords,
            inputs.swizzleTable,
            inputs.formatTable,
            std::span<const std::uint8_t>(inputs.state).subspan(0x30F0, 16),
        };
        const SceneSelection* selected = memo.state ? memo.state->selections.Find(selectionKey) : nullptr;
        if (selected)
        {
            pair                     = selected->pair;
            recipe.patchedVertexCode = selected->patched;
        }
        const std::vector<std::uint32_t>* patchedOffsets = nullptr;
        bool                              patchedOk      = false;
        std::vector<std::uint8_t>         patchedCode;
        std::string                       patchedDigest;
        const auto                        candidateWords = [&](const SceneDrawShader* candidate)
        {
            SceneEntryMemo* entryMemo = memo.state ? &memo.state->Entry(candidate) : nullptr;
            if (entryMemo && !entryMemo->digestVertexCode.empty() && entryMemo->digestVertexCode == patchedCode)
                return true;
            if (patchedDigest.empty())
                patchedDigest = IndexedBufferMicrocodeWordDigest(patchedCode);
            if (patchedDigest != candidate->shader.vertexGuestWordDigest)
                return false;
            if (entryMemo)
                entryMemo->digestVertexCode = patchedCode;
            return true;
        };
        for (const auto* candidate : selected ? std::span<const SceneDrawShader* const>() : std::span<const SceneDrawShader* const>(candidates))
        {
            if (!pair.empty())
            {
                if (candidate->shader.vertexGuestWordDigest == pair.front()->shader.vertexGuestWordDigest)
                    pair.push_back(candidate);
                continue;
            }
            if (word(inputs.vertexMetadata, 28) != candidate->attributeOffsets.size() || inputs.arguments.stride != candidate->stride)
                continue;
            if (!patchedOffsets || *patchedOffsets != candidate->attributeOffsets)
            {
                patchedOffsets      = &candidate->attributeOffsets;
                const auto identity = MemoizedVertexShaderIdentity(inputs, candidate->attributeOffsets, true);
                patchedOk           = identity->ok;
                patchedCode         = identity->code;
                patchedDigest       = identity->digest;
            }
            if (!patchedOk || !candidateWords(candidate))
                continue;
            recipe.patchedVertexCode = patchedCode;
            pair.push_back(candidate);
        }
        if (pair.empty())
        {
            error = "scene_catalog_vertex: " + IndexedBufferMicrocodeWordDigest(inputs.vertexCode).substr(0, 16);
            return false;
        }
        if (memo.state && !selected)
            memo.state->selections.Insert(selectionKey, { pair, recipe.patchedVertexCode });

        SceneRegisters guestRegisters(recipe.effectiveState, memo.state);
        const auto     registers = guestRegisters.words;
        recipe.form              = FindSceneTargetForm(registers);
        if (!recipe.form)
        {
            error = std::format("scene_target_form: {:#x} {:#x} {:#x} {:#x}", registers[0x2000], registers[0x2001], registers[0x2002], registers[0x2082]);
            return false;
        }
        const bool vertexTexture = pair.front()->vertexTexture;
        require(!vertexTexture || inputs.vertexTextureFetch, "scene_vertex_fetch_unread");
        bool          alphaTest = false;
        std::uint32_t alphaFunc = 0;
        if (!checkSceneColorControl(registers, alphaTest, alphaFunc, error))
            return false;
        // PA_CL_CLIP_CNTL 0x80001 (UCP_ENA_0) takes the entry whose VS clips by
        // user plane 0; the hall reflections at 0x8250C768 draw with it.
        const bool userClip = registers[0x2204] == kSceneUserClipControl;
        const auto chosen   = std::ranges::find_if(pair, [&](const SceneDrawShader* entry)
                                                   {
                                                     const auto& shader = entry->shader;
                                                     return shader.alphaTestEnabled == alphaTest && (!alphaTest || shader.alphaTestCompare == alphaFunc) &&
                                                            shader.sampleCount == recipe.form->sampleCount && shader.colorTargetFormat == SceneTargetColorFormat(*recipe.form) && shader.colorExpBias == 0 &&
                                                            shader.colorTargetCount == 1 && !shader.screenSpacePosition && shader.userClipPlane == userClip && shader.shaderProgram == registers[0x2180] &&
                                                            shader.shaderContext == registers[0x2181] && NativeGameplayInterpolatorsMatch(shader, registers[0x2182]);
                                                   });
        if (chosen == pair.end())
        {
            error = std::format("scene_specialization: alpha {} samples {} program {:#x} context {:#x} interpolators {:#x}{}", alphaTest ? alphaFunc : 0, recipe.form->sampleCount, registers[0x2180], registers[0x2181], registers[0x2182], userClip ? " user clip plane 0" : "");
            return false;
        }
        recipe.entry              = *chosen;
        const auto&     shader    = recipe.entry->shader;
        SceneEntryMemo* entryMemo = memo.state ? &memo.state->Entry(recipe.entry) : nullptr;
        if (entryMemo && (entryMemo->vertexWords.empty() || entryMemo->vertexCode != recipe.patchedVertexCode || entryMemo->pixelCode != inputs.pixelCode))
        {
            const auto layout      = MatchShaderFetches(recipe.patchedVertexCode, inputs.pixelCode, shader);
            auto       vertexWords = microcode(recipe.patchedVertexCode), pixelWords = microcode(inputs.pixelCode);
            entryMemo->vertexCode  = recipe.patchedVertexCode;
            entryMemo->pixelCode   = inputs.pixelCode;
            entryMemo->vertexWords = std::move(vertexWords);
            entryMemo->pixelWords  = std::move(pixelWords);
            entryMemo->layout      = layout;
        }
        const auto layout = entryMemo ? entryMemo->layout : MatchShaderFetches(recipe.patchedVertexCode, inputs.pixelCode, shader);
        require(layout != ShaderFetchMatch::VertexLayout, "scene_vertex_fetch_layout");
        require(layout != ShaderFetchMatch::TextureLayout, "scene_texture_fetch_layout");

        if (!checkSceneColorState(registers, inputs.state[0x2ABC] & 0x40, *recipe.form, userClip, error))
            return false;
        // The shadow lacks the literal records; 0x826ADB98 loads them in order.
        for (const auto* literals : { &inputs.vertexLiteralRegisters, &inputs.pixelLiteralRegisters })
            for (const auto [index, value] : *literals)
                guestRegisters.Set(index, value);

        // Index i binds pixel slot i, and the last one slot 16 when the VS
        // samples it; the converter names that slot's descriptor last too.
        const auto& dimensions = shader.textureDimensions;
        const auto  textures   = pixelTextures + (vertexTexture ? 1U : 0U);
        recipe.textures.resize(textures);
        recipe.samplers.resize(textures);
        auto& bindings = scratch.bindings;
        bindings.clear();
        for (std::uint32_t slot = 0; slot < textures; ++slot)
        {
            const auto  guestSlot = slot < pixelTextures ? slot : kVertexTextureSlot;
            const auto& fetch     = inputs.textureFetches[slot];
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(inputs.state, 0x480 + guestSlot * 24 + i * 4) == fetch[i], "scene_texture_fetch_mismatch");
            // Fetch dword 1 bits 0..5 hold the texture format.
            const auto format = fetch[1] & 63;
            if (std::ranges::find(kSceneTextureFormats, format) == kSceneTextureFormats.end())
            {
                error = std::format("scene_texture_format {}", format);
                return false;
            }
            // Fetch dword 4 bits 12..21 are signed LOD bias in 1/32 steps, used
            // as host mip bias. Equal mag(dword 3 bits 19..20)/min(21..22)
            // filters keep bias from changing filter choice.
            auto       sampled = fetch;
            const auto bias    = static_cast<std::int32_t>(fetch[4] << 10) >> 22;
            if (bias && ((fetch[3] >> 19) & 3) == ((fetch[3] >> 21) & 3))
                sampled[4] &= ~(0x3FFU << 12);
            if (!DecodeLeaderSampler(sampled, dimensions[slot], recipe.samplers[slot], error, kLeaderAnisotropicOverride))
            {
                error = sceneCode(error);
                return false;
            }
            recipe.samplers[slot].mipBias = float(bias) / 32.0F;
            const auto& base              = inputs.textureBaseBytes[slot];
            const auto& mips              = inputs.textureMipBytes[slot];
            std::string textureError;
            if (slot < inputs.textureResolved.size() && inputs.textureResolved[slot])
                recipe.textures[slot] = BindNativeResolvedTexture(*inputs.textureResolved[slot]);
            else if (!(cache ? cache->Decode(fetch, base, mips, recipe.textures[slot], textureError)
                             : DecodeNativeTextureVersioned(fetch, base, mips, recipe.textures[slot], textureError)))
            {
                error = "scene_texture_decode: " + textureError;
                return false;
            }
            require(recipe.textures[slot].dimension == dimensions[slot], "scene_texture_dimension");
            bindings.push_back({ guestSlot, &recipe.textures[slot], &recipe.samplers[slot] });
        }

        // Vertex fetch 95 is stream 0's guest descriptor and span.
        const auto& stream = inputs.streamFetches[0];
        guestRegisters.Set(0x48BE, stream[0]);
        guestRegisters.Set(0x48BF, stream[1]);
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        std::vector<std::uint32_t>                         vs, ps;
        if (!entryMemo)
        {
            vs = microcode(recipe.patchedVertexCode);
            ps = microcode(inputs.pixelCode);
        }
        NativeGameplayDrawView view;
        view.registers       = registers;
        view.vertexMicrocode = entryMemo ? entryMemo->vertexWords : vs;
        view.pixelMicrocode  = entryMemo ? entryMemo->pixelWords : ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = inputs.indexFormat;
        view.indexEndian     = inputs.indexEndian;
        auto target          = SceneDrawTarget(*recipe.form);
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(recipe.effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "scene_viewport_shadow_scale_mismatch");
        if (!(memo.state ? memo.state->BuildNative(view, inputs.streamBytes[0], inputs.indexBytes, shader, target, recipe.native, error, &entryMemo->validation)
                         : BuildNativeGameplayDrawRecipe(view, shader, target, recipe.native, error)))
        {
            error = "scene_recipe_rejected: " + error;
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

} // namespace

bool BuildSceneDrawRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, LeaderTextureCache* cache, SceneBuildCache* build)
{
    recipe = {};
    error.clear();
    return buildSceneDrawRecipe(inputs, catalog, recipe, error, cache, build);
}

namespace
{

std::shared_ptr<const VertexShaderIdentity> depthOnlyIdentity(const IndexedBufferDrawInputs& inputs, std::optional<std::uint32_t> strideOverride = {})
{
    std::vector<std::uint32_t> offsets;
    for (std::size_t element = 0; element + 12 <= inputs.declaration.size(); element += 12)
        offsets.push_back(word(inputs.declaration, element) & 0xFFFF);
    return MemoizedVertexShaderIdentity(inputs, offsets, false, strideOverride);
}

} // namespace

bool PatchDepthOnlyVertexFetch(const IndexedBufferDrawInputs& inputs, std::vector<std::uint8_t>& code, std::string& error)
{
    const auto identity = depthOnlyIdentity(inputs);
    code                = identity->code;
    error               = identity->error;
    return identity->ok;
}

bool BuildSceneDepthOnlyRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, SceneBuildCache* build)
{
    recipe = {};
    error.clear();
    return buildSceneDepthOnlyRecipe(inputs, catalog, recipe, error, build);
}

namespace
{

bool buildSceneDepthOnlyRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, SceneBuildCache* build)
{
    if (inputs.pixelObject || inputs.vertexCode.empty() || inputs.vertexCode.size() % 4)
        return false;
    const SceneBuildMemo memo(build, catalog);
    // The list pins the words the GPU runs: those 0x826AD150's fetch patch
    // writes for this draw. The words read at entry are the previous patch's,
    // or before the VS's first draw the shader file's fetch templates.
    const auto listed = [&](const std::string& digest)
    {
        return std::ranges::any_of(catalog.depthOnly, [&](const SceneDrawShader& entry)
                                   {
                                       return entry.shader.vertexGuestWordDigest == digest;
                                   });
    };
    const auto identity       = depthOnlyIdentity(inputs);
    const bool patched        = identity->ok;
    recipe.patchedVertexCode  = identity->code;
    const DepthOnlyCode* code = patched && memo.state ? memo.state->depthOnlyCode.Find(recipe.patchedVertexCode) : nullptr;
    if (code)
        recipe.pair = code->pair;
    else if (patched)
    {
        const auto& digest = identity->digest;
        for (const auto& entry : catalog.depthOnly)
            if (entry.shader.vertexGuestWordDigest == digest)
                recipe.pair.push_back(&entry);
        if (memo.state && !recipe.patchedVertexCode.empty() && recipe.patchedVertexCode.size() % 4 == 0)
        {
            DepthOnlyCode value;
            value.pair    = recipe.pair;
            value.decoded = DecodeShaderVertexFetches(recipe.patchedVertexCode, value.attributes);
            value.words   = microcode(recipe.patchedVertexCode);
            code          = &memo.state->depthOnlyCode.Insert(recipe.patchedVertexCode, std::move(value));
        }
    }
    if (recipe.pair.empty() && !listed(IndexedBufferMicrocodeWordDigest(inputs.vertexCode)))
        return false;
    try
    {
        requireSceneDraw(inputs, 0);
        require(!(inputs.state[0x2ABC] & 0x40), "scene_conditional_or_recorded_shader: zpass depth-only draw");
        require(inputs.pixelCode.empty() && inputs.pixelLiteralRegisters.empty(), "scene_inputs_incomplete");
        // Variant one has its own metadata, which the fetch patch does not read.
        require(inputs.variant == 0, "scene_depth_only_variant");
        require(patched && !recipe.pair.empty(), "scene_depth_only_fetch_patch");
        std::vector<NativeGameplayVertexAttribute>     decodedAttributes;
        std::span<const NativeGameplayVertexAttribute> attributes;
        bool                                           decoded = false;
        if (code)
        {
            attributes = code->attributes;
            decoded    = code->decoded;
        }
        else
        {
            decoded    = DecodeShaderVertexFetches(recipe.patchedVertexCode, decodedAttributes);
            attributes = decodedAttributes;
        }
        require(decoded && !attributes.empty() && attributes.size() == word(inputs.vertexMetadata, 28), "scene_vertex_fetch_layout");
        for (const auto& attribute : attributes)
            require(sceneAttribute(attribute, inputs.arguments.stride), "scene_vertex_fetch_layout");
        recipe.effectiveState = inputs.state;
        if (!CommitSceneDepthOnlyState(recipe.effectiveState, inputs.vertexMetadata, error))
            return false;
        SceneRegisters guestRegisters(recipe.effectiveState, memo.state);
        const auto     registers = guestRegisters.words;
        if (!CheckSceneDepthOnlyState(registers, recipe.pair, recipe.form, recipe.entry, error))
            return false;
        for (const auto [index, value] : inputs.vertexLiteralRegisters)
            guestRegisters.Set(index, value);

        const auto& stream = inputs.streamFetches[0];
        guestRegisters.Set(0x48BE, stream[0]);
        guestRegisters.Set(0x48BF, stream[1]);
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        std::vector<std::uint32_t>                         vs;
        if (!code)
            vs = microcode(recipe.patchedVertexCode);
        NativeGameplayDrawView view;
        view.registers       = registers;
        view.vertexMicrocode = code ? code->words : vs;
        view.vertexFetches   = fetches;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = inputs.indexFormat;
        view.indexEndian     = inputs.indexEndian;
        return depthOnlyNative(view, recipe.effectiveState, *recipe.entry, *recipe.form, attributes, recipe.native, error, memo.state, &inputs.streamBytes[0], &inputs.indexBytes);
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

} // namespace

bool CommitSceneDepthOnlyState(std::vector<std::uint8_t>& state, std::span<const std::uint8_t> vertexMetadata, std::string& error, bool* overwroteProgram)
{
    error.clear();
    if (overwroteProgram)
        *overwroteProgram = false;
    try
    {
        require(state.size() == 0x3500 && vertexMetadata.size() >= 32, "scene_inputs_incomplete");
        // 0x826ADA38 would call the linkage routine 0x826AD8E8 for a VS with
        // exports to link, which needs a pixel shader's records.
        require((word(vertexMetadata, 20) & 31) == 0, "scene_depth_only_linkage");
        const auto put = [&](std::size_t offset, std::uint32_t value)
        {
            for (unsigned c = 0; c < 4; ++c)
                state[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
        };
        // The draw callers (0x826A3608 and its siblings) pass the dirty
        // doubleword at G+16 and call 0x826ADD88 only when its low word has
        // a bit of 0x1E0000; otherwise the shadow stays as it is.
        auto dirty = word(state, 20);
        if (!(dirty & 0x1E0000U))
            return true;
        // loc_826ADE2C: Switching RB_MODECONTROL (G+0x2954) to 5 marks 0x80008 dirty. G+0x2ABF bit 3 then
        // clears RB_COLOR_INFO's format bits.
        const auto mode = word(state, 0x2954);
        if ((mode & 7) != 5)
        {
            put(0x2954, (mode & ~7U) | 5);
            if (state[0x2ABF] & 8)
                put(0x2884, word(state, 0x2884) & ~0xF0000U);
            dirty |= 0x80008U;
        }
        // loc_826AE1F0: with 0x180000 dirty, the VS metadata's program and
        // context words without pixel bits replace the shadow's; otherwise
        // the shadow keeps the last commit's.
        if (dirty & 0x180000U)
        {
            put(0x2920, word(vertexMetadata, 8));
            put(0x2924, word(vertexMetadata, 12));
            if (overwroteProgram)
                *overwroteProgram = true;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

namespace
{

bool checkSceneDepthOnlyState(std::span<std::uint32_t> registers, const std::span<const SceneDrawShader* const>* pair, const SceneTargetForm*& form, const SceneDrawShader*& entry, std::string& error)
{
    form  = FindSceneTargetForm(registers);
    entry = nullptr;
    error.clear();
    if (!form || SceneTargetColorFormat(*form) != 0)
    {
        form  = nullptr;
        error = std::format("scene_target_form: {:#x} {:#x} {:#x} {:#x}", registers[0x2000], registers[0x2001], registers[0x2002], registers[0x2082]);
        return false;
    }
    // No alpha-to-mask or offsets. An alpha test is a no-op here: the SDK
    // binds no PS in RB_MODECONTROL 5, and only a translated PS alpha tests.
    if ((registers[0x2202] & ~0xFU) != 0x87000000U)
    {
        error = std::format("scene_color_control: {:#x}", registers[0x2202]);
        return false;
    }
    for (const auto [index, value] : kSceneFixedState)
    {
        const auto expected = index == 0x2104 ? kSceneDepthOnlyState[0] : index == 0x2208 ? kSceneDepthOnlyState[1]
                                                                                          : value;
        if (registers[index] != expected)
        {
            error = std::format("scene_fixed_state {:#x}: {:#x}", index, registers[index]);
            return false;
        }
    }
    const SceneDrawShader* chosen = nullptr;
    if (pair)
    {
        const auto found = std::ranges::find_if(*pair, [&](const SceneDrawShader* candidate)
                                                {
                                                    const auto& shader = candidate->shader;
                                                    return shader.shaderProgram == registers[0x2180] && shader.shaderContext == registers[0x2181] &&
                                                           NativeGameplayInterpolatorsMatch(shader, registers[0x2182]);
                                                });
        if (found == pair->end())
        {
            error = std::format("scene_specialization: depth-only program {:#x} context {:#x} interpolators {:#x}", registers[0x2180], registers[0x2181], registers[0x2182]);
            return false;
        }
        chosen = *found;
    }
    for (const auto& [index, forms, code] : { std::tuple{ 0x2200U, std::span<const std::uint32_t>(kSceneDepthControls), "scene_depth_control" },
                                              std::tuple{ 0x2201U, std::span<const std::uint32_t>(kSceneBlendControls), "scene_blend_control" },
                                              std::tuple{ 0x2205U, std::span<const std::uint32_t>(kSceneRasterControls), "scene_raster_control" } })
        if (std::ranges::find(forms, registers[index]) == forms.end())
        {
            error = std::format("{}: {:#x}", code, registers[index]);
            return false;
        }
    entry = chosen;
    return true;
}

} // namespace

bool CheckSceneDepthOnlyState(std::span<std::uint32_t> registers, std::span<const SceneDrawShader* const> pair, const SceneTargetForm*& form, const SceneDrawShader*& entry, std::string& error)
{
    return checkSceneDepthOnlyState(registers, &pair, form, entry, error);
}

bool BuildSceneDepthOnlyNative(const NativeGameplayDrawView& view, std::span<const std::uint8_t> effectiveState, const SceneDrawShader& entry, const SceneTargetForm& form, std::vector<NativeGameplayVertexAttribute> attributes, NativeDrawReplayRecipe& native, std::string& error)
{
    return depthOnlyNative(view, effectiveState, entry, form, attributes, native, error, nullptr, nullptr, nullptr);
}

namespace
{

bool depthOnlyNative(const NativeGameplayDrawView& view, std::span<const std::uint8_t> effectiveState, const SceneDrawShader& entry, const SceneTargetForm& form, std::span<const NativeGameplayVertexAttribute> attributes, NativeDrawReplayRecipe& native, std::string& error, SceneBuildCacheState* memo, const GuestBytes* stream, const GuestBytes* indexSource)
{
    try
    {
        auto target = SceneDrawTarget(form);
        if (!DecodeNativeGameplayViewportAndScissor(view.registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "scene_viewport_shadow_scale_mismatch");
        NativeGameplayShaderInterface        owned;
        const NativeGameplayShaderInterface* shader     = &owned;
        NativeGameplayShaderValidationCache* validation = nullptr;
        if (memo)
        {
            constexpr std::size_t kMaxSpecializations = 64;
            auto&                 specializations     = memo->Entry(&entry).depthOnly;
            auto                  found               = std::ranges::find_if(specializations, [&](const DepthOnlySpecialization& known)
                                                                             {
                                                  return known.shader.sampleCount == target.sampleCount && known.shader.sampleMask == target.sampleMask &&
                                                         sameAttributes(known.shader.vertexAttributes, attributes);
                                                                             });
            if (found == specializations.end())
            {
                if (specializations.size() >= kMaxSpecializations)
                    specializations.clear();
                auto& made  = specializations.emplace_back();
                made.shader = entry.shader;
                made.shader.vertexAttributes.assign(attributes.begin(), attributes.end());
                made.shader.sampleCount = target.sampleCount;
                made.shader.sampleMask  = target.sampleMask;
                found                   = std::prev(specializations.end());
            }
            shader     = &found->shader;
            validation = &found->validation;
        }
        else
        {
            owned = entry.shader;
            owned.vertexAttributes.assign(attributes.begin(), attributes.end());
            owned.sampleCount = target.sampleCount;
            owned.sampleMask  = target.sampleMask;
        }
        if (!(memo ? memo->BuildNative(view, *stream, *indexSource, *shader, target, native, error, validation) : BuildNativeGameplayDrawRecipe(view, *shader, target, native, error)))
        {
            error = "scene_recipe_rejected: " + error;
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

} // namespace

bool BuildSceneDraw(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, NativeDrawReplayRecipe& draw, std::string& detail, LeaderTextureCache* cache, SceneBuildCache* build)
{
    detail.clear();
    if (!inputs.sceneCandidate)
        return false;
    thread_local SceneDrawRecipe scratch;

    struct Emptied
    {
        SceneDrawRecipe& recipe;

        ~Emptied()
        {
            recipe.patchedVertexCode.clear();
            recipe.effectiveState.clear();
            recipe.textures.clear();
            recipe.samplers.clear();
            recipe.entry = nullptr;
            recipe.form  = nullptr;
            recipe.pair.clear();
        }
    } const emptied{ scratch };

    if (!buildSceneDrawRecipe(inputs, catalog, scratch, detail, cache, build))
    {
        scratch.native = {};
        if (detail.empty())
            detail = "scene_recipe_rejected";
        return false;
    }
    static_assert(std::is_nothrow_move_constructible_v<NativeDrawReplayRecipe>);
    std::destroy_at(&draw);
    std::construct_at(&draw, std::move(scratch.native));
    return true;
}

namespace
{

std::string ScenePatchedVertexDigest(const IndexedBufferDrawInputs& inputs, std::uint32_t stride)
{
    const auto identity = depthOnlyIdentity(inputs, stride);
    return identity->ok ? identity->digest : std::string();
}

std::uint32_t pixelFetchCount(const NativeCorpusStage& stage)
{
    std::uint32_t count = 0;
    for (const auto& texture : stage.requirements.textures)
        count = std::max(count, texture.slot + 1);
    return count;
}

std::uint32_t pixelFetchMask(const NativeCorpusStage& stage)
{
    std::uint32_t mask = 0;
    for (const auto& texture : stage.requirements.textures)
        if (texture.slot < 32)
            mask |= 1U << texture.slot;
    return mask;
}

bool buildSceneCorpusDepthOnly(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& detail, const SceneBuildMemo& memo, ColorFacts* facts)
{
    detail.clear();
    try
    {
        requireSceneDraw(inputs, 0);
        require(!(inputs.state[0x2ABC] & 0x40), "scene_conditional_or_recorded_shader: zpass depth-only draw");
        require(inputs.pixelCode.empty() && inputs.pixelLiteralRegisters.empty(), "scene_inputs_incomplete");
        require(inputs.variant == 0, "scene_depth_only_variant");
        if (!CorpusIdentityMatchesInputs(inputs, inputs.vertexLiteralRegisters, identity))
        {
            detail = "scene_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, detail))
            return false;
        const auto* vertex = corpus.vertex();
        if (!vertex || corpus.pixel() || std::ranges::find(family.stages, vertex->id) == family.stages.end())
        {
            detail = "scene_corpus_stage_unlisted";
            return false;
        }
        if (facts)
        {
            facts->listed[0] = { std::size_t(std::ranges::find(family.stages, vertex->id) - family.stages.begin()), vertex->id };
            facts->listed[1] = facts->listed[0];
            facts->c0x[0]    = vertex->requirements.effectivePsC0xBits;
        }
        require(vertex->requirements.textures.empty() && !vertex->requirements.vertexTextureFetch, "scene_texture_slot");
        const auto stride = inputs.arguments.stride;
        require(stride && stride % 4 == 0 && stride / 4 <= 0xFF, "scene_vertex_fetch_layout");
        for (const auto& attribute : corpus.attributes())
            require(sceneAttribute(attribute, stride), "scene_vertex_fetch_layout");

        std::vector<std::uint8_t> effectiveState   = inputs.state;
        bool                      overwroteProgram = false;
        if (!CommitSceneDepthOnlyState(effectiveState, inputs.vertexMetadata, detail, &overwroteProgram))
            return false;
        memo.Sweep();
        SceneRegisters guestRegisters(effectiveState, memo.state);
        const auto     registers = guestRegisters.words;
        // The commit reads the dirty word and the mode and format words, which the
        // register blocks copy. G+0x2928 is no input (a depth-only draw ignores the
        // interpolators); G+0x2920/0x2924 are none when the commit replaced them.
        if (inputs.shadowReads)
        {
            inputs.shadowReads->MarkWord(0x14);
            const std::span<const std::size_t> folded(kFoldedShadowWords);
            MarkGuestDrawRegisterReads(*inputs.shadowReads, overwroteProgram ? folded : folded.last(1));
            inputs.shadowReads->MarkBytes(0x3168, 24);
        }
        const SceneTargetForm* form  = nullptr;
        const SceneDrawShader* entry = nullptr;
        if (!checkSceneDepthOnlyState(registers, nullptr, form, entry, detail))
            return false;
        if (!overlayLiterals(guestRegisters, inputs.vertexLiteralRegisters, {}, detail))
            return false;

        const auto& stream = inputs.streamFetches[0];
        guestRegisters.Set(0x48BE, stream[0]);
        guestRegisters.Set(0x48BF, stream[1]);
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        std::vector<std::uint32_t>                         ownedWords;
        std::span<const std::uint32_t>                     vertexWords;
        if (memo.state)
            vertexWords = SceneBuildCacheState::Words(memo.state->corpusVertexWords, corpus.effectiveCode());
        else
            vertexWords = ownedWords = microcode(corpus.effectiveCode());
        NativeGameplayDrawView view;
        view.registers       = registers;
        view.vertexMicrocode = vertexWords;
        view.vertexFetches   = fetches;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = inputs.indexFormat;
        view.indexEndian     = inputs.indexEndian;
        auto target          = SceneDrawTarget(*form);
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, detail))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "scene_viewport_shadow_scale_mismatch");
        if (!(memo.state ? memo.state->BuildNativeCorpus(view, inputs.streamBytes[0], inputs.indexBytes, corpus, target, native, detail) : BuildNativeCorpusDrawRecipe(view, corpus, target, native, detail)))
        {
            detail = "scene_recipe_rejected: " + detail;
            return false;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        detail = exception.what();
        return false;
    }
}

} // namespace

std::vector<IndexedBufferPixelShader> SceneCorpusPixelShaders(const NativeCorpusPack& pack, const NativeCorpusFamily& family)
{
    bool vertexTexture = false;
    for (const auto& id : family.stages)
        if (const auto* stage = pack.FindStage(id); stage && !stage->pixel && stage->requirements.vertexTextureFetch)
            vertexTexture = true;
    std::vector<IndexedBufferPixelShader> shaders;
    for (const auto& id : family.stages)
    {
        const auto* stage = pack.FindStage(id);
        if (!stage || !stage->pixel)
            continue;
        const auto count = pixelFetchCount(*stage);
        const auto mask  = pixelFetchMask(*stage);
        const auto found = std::ranges::find(shaders, std::string_view(stage->wordDigest), &IndexedBufferPixelShader::wordDigest);
        if (found == shaders.end())
            shaders.push_back({ stage->wordDigest, count, vertexTexture, mask });
        else
        {
            found->textureFetches = std::max(found->textureFetches, count);
            found->textureMask |= mask;
        }
    }
    return shaders;
}

namespace
{

void markState(const IndexedBufferDrawInputs& inputs, std::size_t offset, std::size_t bytes)
{
    if (inputs.shadowReads)
        inputs.shadowReads->MarkBytes(offset, bytes);
}

template <class... Particle>
bool buildSceneCorpusColor(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& detail, LeaderTextureCache* cache, const SceneBuildMemo& memo, ColorFacts* facts, Particle*... particle)
{
    detail.clear();
    try
    {
        requireSceneDraw(inputs, inputs.textureFetches.size());
        if (!CorpusIdentityMatchesInputs(inputs, inputs.vertexLiteralRegisters, identity))
        {
            detail = "scene_corpus_identity_stale";
            return false;
        }
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, detail))
            return false;
        const auto* vertex = corpus.vertex();
        const auto* pixel  = corpus.pixel();
        const auto  listed = [&](const NativeCorpusStage* stage)
        {
            return stage && std::ranges::find(family.stages, stage->id) != family.stages.end();
        };
        if (!listed(vertex) || !listed(pixel))
        {
            detail = "scene_corpus_stage_unlisted";
            return false;
        }
        if (facts)
            for (std::size_t i = 0; i < 2; ++i)
            {
                const auto* stage = i ? pixel : vertex;
                facts->listed[i]  = { std::size_t(std::ranges::find(family.stages, stage->id) - family.stages.begin()), stage->id };
                facts->c0x[i]     = stage->requirements.effectivePsC0xBits;
            }
        const auto pixelTextures = pixelFetchCount(*pixel);
        require(inputs.textureFetches.size() == pixelTextures + (inputs.vertexTextureFetch ? 1 : 0), "scene_inputs_incomplete");
        for (const auto& texture : pixel->requirements.textures)
            require(texture.slot < kVertexTextureSlot, "scene_texture_slot");
        for (const auto& texture : vertex->requirements.textures)
            require(texture.slot == kVertexTextureSlot && vertex->requirements.vertexTextureFetch, "scene_texture_slot");
        require(!vertex->requirements.vertexTextureFetch || inputs.vertexTextureFetch, "scene_vertex_fetch_unread");
        require(NativeCorpusExportsBoundTargets(*pixel, 1), "scene_color_targets");

        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, detail))
            return false;
        memo.Sweep();
        SceneRegisters guestRegisters(effectiveState, memo.state);
        const auto     registers = guestRegisters.words;
        if (inputs.shadowReads)
            MarkGuestDrawRegisterReads(*inputs.shadowReads, kFoldedShadowWords);
        const auto* form = FindSceneTargetForm(registers);
        if (!form)
        {
            detail = std::format("scene_target_form: {:#x} {:#x} {:#x} {:#x}", registers[0x2000], registers[0x2001], registers[0x2002], registers[0x2082]);
            return false;
        }
        bool          alphaTest = false;
        std::uint32_t alphaFunc = 0;
        if (!checkSceneColorControl(registers, alphaTest, alphaFunc, detail))
            return false;
        const auto stride = inputs.arguments.stride;
        require(stride && stride % 4 == 0 && stride / 4 <= 0xFF, "scene_vertex_fetch_layout");
        for (const auto& attribute : corpus.attributes())
            require(sceneAttribute(attribute, stride), "scene_vertex_fetch_layout");
        const bool userClip = registers[0x2204] == kSceneUserClipControl;
        markState(inputs, 0x2ABC, 1);
        if (!checkSceneColorState(registers, inputs.state[0x2ABC] & 0x40, *form, userClip, detail))
            return false;
        if (!overlayLiterals(guestRegisters, inputs.vertexLiteralRegisters, inputs.pixelLiteralRegisters, detail))
            return false;

        // Each slot a stage samples, with its dimension; the converter names
        // their descriptors by rank, so the bindings go in slot order.
        std::map<std::uint32_t, NativeDrawReplayTextureDimension> slots;
        for (const auto* stage : { vertex, pixel })
            for (const auto& texture : stage->requirements.textures)
            {
                const auto known = slots.emplace(texture.slot, texture.dimension).first;
                require(known->second == texture.dimension, "texture_dimension_conflict");
            }
        // The sampler decode below has no 1D form; the draw guard names it.
        for (const auto& slot : slots)
            require(slot.second != NativeDrawReplayTextureDimension::Texture1D, "corpus_texture_1d");
        std::vector<NativeDrawReplayTexture>      textures(slots.size());
        std::vector<NativeDrawReplaySampler>      samplers(slots.size());
        std::vector<NativeGameplayTextureBinding> bindings;
        bindings.reserve(slots.size());
        std::size_t bound = 0;
        for (const auto& [guestSlot, dimension] : slots)
        {
            const auto  index = guestSlot < kVertexTextureSlot ? guestSlot : pixelTextures;
            const auto& fetch = inputs.textureFetches[index];
            markState(inputs, 0x480 + guestSlot * 24, fetch.size() * 4);
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(inputs.state, 0x480 + guestSlot * 24 + i * 4) == fetch[i], "scene_texture_fetch_mismatch");
            const auto format = fetch[1] & 63;
            if (std::ranges::find(kSceneTextureFormats, format) == kSceneTextureFormats.end())
            {
                detail = std::format("scene_texture_format {}", format);
                return false;
            }
            auto       sampled = fetch;
            const auto bias    = static_cast<std::int32_t>(fetch[4] << 10) >> 22;
            if (bias && ((fetch[3] >> 19) & 3) == ((fetch[3] >> 21) & 3))
                sampled[4] &= ~(0x3FFU << 12);
            if (!DecodeLeaderSampler(sampled, dimension, samplers[bound], detail, kLeaderAnisotropicOverride))
            {
                detail = sceneCode(detail);
                return false;
            }
            samplers[bound].mipBias = float(bias) / 32.0F;
            const auto& base        = inputs.textureBaseBytes[index];
            const auto& mips        = inputs.textureMipBytes[index];
            std::string textureError;
            if (index < inputs.textureResolved.size() && inputs.textureResolved[index])
            {
                textures[bound] = BindNativeResolvedTexture(*inputs.textureResolved[index]);
                if (facts)
                    facts->resolved.emplace_back(static_cast<std::uint32_t>(index), static_cast<std::uint32_t>(bound));
            }
            else if (!(cache ? cache->Decode(fetch, base, mips, textures[bound], textureError)
                             : DecodeNativeTextureVersioned(fetch, base, mips, textures[bound], textureError)))
            {
                detail = "scene_texture_decode: " + textureError;
                return false;
            }
            require(textures[bound].dimension == dimension, "scene_texture_dimension");
            bindings.push_back({ guestSlot, &textures[bound], &samplers[bound] });
            for (std::size_t i = 0; i < fetch.size(); ++i)
                guestRegisters.Set(0x4800 + guestSlot * 6 + static_cast<std::uint32_t>(i), fetch[i]);
            ++bound;
        }

        const auto& stream = inputs.streamFetches[0];
        guestRegisters.Set(0x48BE, stream[0]);
        guestRegisters.Set(0x48BF, stream[1]);
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        std::vector<std::uint32_t>                         ownedVertex, ownedPixel;
        std::span<const std::uint32_t>                     vertexWords, pixelWords;
        if (memo.state)
        {
            vertexWords = SceneBuildCacheState::Words(memo.state->corpusVertexWords, corpus.effectiveCode());
            pixelWords  = SceneBuildCacheState::Words(memo.state->corpusPixelWords, inputs.pixelCode);
        }
        else
        {
            vertexWords = ownedVertex = microcode(corpus.effectiveCode());
            pixelWords = ownedPixel = microcode(inputs.pixelCode);
        }
        NativeGameplayDrawView view;
        view.registers       = registers;
        view.vertexMicrocode = vertexWords;
        view.pixelMicrocode  = pixelWords;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = inputs.indexFormat;
        view.indexEndian     = inputs.indexEndian;
        auto target          = SceneDrawTarget(*form);
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, detail))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        markState(inputs, 0x3168, viewport.size() * 4);
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "scene_viewport_shadow_scale_mismatch");
        if (!(memo.state ? memo.state->BuildNativeCorpus(view, inputs.streamBytes[0], inputs.indexBytes, corpus, target, native, detail) : BuildNativeCorpusDrawRecipe(view, corpus, target, native, detail)))
        {
            detail = "scene_recipe_rejected: " + detail;
            return false;
        }
        if constexpr (sizeof...(Particle) == 1)
            if (ParticleGeometry* const plan = (particle, ...))
            {
                plan->attributes.assign(corpus.attributes().begin(), corpus.attributes().end());
                plan->registers = { registers[0x2100], registers[0x2101], registers[0x2102], registers[0x2103], registers[0x2205] };
            }
        return true;
    }
    catch (const std::exception& exception)
    {
        detail = exception.what();
        return false;
    }
}

void describeTemplate(DrawTemplate& drawTemplate, const DrawKey& key)
{
    auto& native = *drawTemplate.native;
    // Swapped, not cleared: the template must not keep the allocations.
    std::vector<std::uint8_t>().swap(native.vertexConstants);
    std::vector<std::uint8_t>().swap(native.pixelConstants);
    drawTemplate.key = joinKey(key);
    for (const auto& [buffer, at] : key.held)
    {
        drawTemplate.held.emplace_back(buffer->Buffer(), at);
        drawTemplate.holds.emplace_back(buffer->Buffer().get(), buffer->size());
    }
    const auto share = [&](const auto& payload, std::size_t bytes)
    {
        if (payload)
            drawTemplate.holds.emplace_back(payload.get(), bytes);
    };
    share(native.sharedVertexData, native.sharedVertexData ? native.sharedVertexData->size() : 0);
    share(native.sharedIndices, native.sharedIndices ? native.sharedIndices->Values().size_bytes() : 0);
    share(native.sharedVertexShaderDxil, native.sharedVertexShaderDxil ? native.sharedVertexShaderDxil->size() : 0);
    share(native.sharedPixelShaderDxil, native.sharedPixelShaderDxil ? native.sharedPixelShaderDxil->size() : 0);
    share(native.shaderVersion, sizeof(NativeDrawReplayShaderVersion));
    std::size_t owned = native.vertexShaderDxil.size() + native.pixelShaderDxil.size() + native.vertexData.size() + native.indices.size() * sizeof(std::uint32_t) + native.sharedConstants.size() +
                        native.initialSample0.size() + native.initialSample1.size() + native.depth.initialSamples.size() + native.samplers.size() * sizeof(NativeDrawReplaySampler);
    for (const auto& texture : native.textures)
    {
        owned += texture.bytes.size();
        share(texture.sharedBytes, texture.sharedBytes ? texture.sharedBytes->size() : 0);
        if (const auto& version = texture.textureVersion)
            share(version, version->MetadataBytes() + (version->Payload() ? version->Payload()->size() : 0));
    }
    drawTemplate.bytes = kDrawTemplateAccounted + sizeof(NativeDrawReplayRecipe) + owned + drawTemplate.key.size() + drawTemplate.detail.capacity() + drawTemplate.definitions.floats.size() * sizeof(CorpusVertexDefinitions::Float) +
                         drawTemplate.definitions.int4.size() * sizeof(CorpusVertexDefinitions::Int4) + drawTemplate.holds.size() * sizeof(drawTemplate.holds[0]);
}

template <class... Particle>
DrawTemplate* storeTemplate(SceneBuildCacheState& state, const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeDrawReplayRecipe& native, const std::string& detail, ColorFacts& facts, Particle&&... particle)
{
    static_assert(sizeof...(Particle) <= 1);
    const auto& key = state.drawKey;
    try
    {
        for (const auto& [slot, bound] : facts.resolved)
            if (slot >= inputs.textureResolved.size() || !inputs.textureResolved[slot] || !inputs.textureResolved[slot]->frameTextureId || bound >= native.textures.size() ||
                native.textures[bound].frameTextureId != inputs.textureResolved[slot]->frameTextureId)
            {
                ++state.counters.disqualified;
                return nullptr;
            }
        DrawTemplate drawTemplate;
        drawTemplate.definitions = identity.definitions;
        drawTemplate.native      = std::make_shared<NativeDrawReplayRecipe>(native);
        drawTemplate.detail      = detail;
        drawTemplate.facts       = std::move(facts);
        drawTemplate.geometry    = state.lastGeometry && drawTemplate.native->sharedIndices;
        drawTemplate.geometryKey = state.lastGeometryKey;
        if (inputs.shadowReads)
            drawTemplate.reads = *inputs.shadowReads;
        else
            drawTemplate.reads.MarkAll();
        for (const auto offset : kLookupWords)
            drawTemplate.reads.MarkWord(offset);
        drawTemplate.shadow = ShadowWords::Capture(drawTemplate.reads, inputs.state);
        describeTemplate(drawTemplate, key);
        drawTemplate.bytes += drawTemplate.shadow.Bytes();
        if constexpr (sizeof...(Particle) == 1)
        {
            drawTemplate.bytes += ((sizeof(ParticleGeometry) + particle->attributes.size() * sizeof(NativeGameplayVertexAttribute)), ...);
            drawTemplate.particle = true;
        }
        constexpr bool kParticle = sizeof...(Particle) == 1;
        auto&          holds     = kParticle ? state.particleHolds : state.holds;
        auto&          memoBytes = kParticle ? state.particleMemoBytes : state.drawMemoBytes;
        auto&          holdBytes = kParticle ? state.particleHoldBytes : state.holdBytes;
        memoBytes += drawTemplate.bytes;
        for (const auto& [address, bytes] : drawTemplate.holds)
        {
            auto& hold = holds[address];
            if (hold.count++ == 0)
            {
                hold.bytes = bytes;
                holdBytes += bytes;
            }
        }
        const auto stored = state.drawMemo.emplace(key.hash, std::move(drawTemplate));
        ++state.counters.stores;
        if constexpr (kParticle)
            state.particlePlans.insert_or_assign(&stored->second, std::move(particle)...);
        return &stored->second;
    }
    catch (const std::exception&)
    {
        // The accounting may be half done; start the memo over, a particle store only the plan's part.
        if constexpr (sizeof...(Particle) == 1)
            state.ClearParticleMemo();
        else
            state.ClearDrawMemo();
        ++state.counters.disqualified;
        return nullptr;
    }
}

bool templateFactsHold(const DrawTemplate& drawTemplate, std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, const NativeCorpusFamily& family, std::uint64_t listedGeneration = 0)
{
    for (const auto& required : drawTemplate.facts.c0x)
        if (required && *required != pixelC0x(state, vertexRecords, pixelRecords))
            return false;
    return drawTemplate.listedProved.Holds(listedGeneration, [&]
                                           {
                                               for (const auto& [position, id] : drawTemplate.facts.listed)
                                                   if (!id.empty() && (position >= family.stages.size() || family.stages[position] != id) && std::ranges::find(family.stages, id) == family.stages.end())
                                                       return false;
                                               return true;
                                           });
}

bool templateResolves(const DrawTemplate& drawTemplate, std::span<const std::optional<NativeResolvedTexture>> resolved)
{
    for (const auto& [slot, bound] : drawTemplate.facts.resolved)
        if (slot >= resolved.size() || !resolved[slot] || !resolved[slot]->frameTextureId || bound >= drawTemplate.native->textures.size())
            return false;
    return true;
}

bool templateServes(const DrawTemplate& drawTemplate, std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::span<const std::optional<NativeResolvedTexture>> resolved, const NativeCorpusFamily& family)
{
    return templateFactsHold(drawTemplate, state, vertexRecords, pixelRecords, family) && templateResolves(drawTemplate, resolved);
}

void refreshClipPlane(std::span<const std::uint8_t> state, NativeDrawReplayRecipe& native)
{
    if (!native.userClipPlane)
        return;
    require(state.size() == kStateBytes && native.sharedConstants.size() >= kNativeGameplayUserClipPlaneOffset + 16, "scene_clip_plane_extent");
    swapWords(native.sharedConstants.data() + kNativeGameplayUserClipPlaneOffset, state.data() + kSceneClipPlaneWords.begin, 4);
}

void patchConstants(const DrawTemplate& drawTemplate, std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, NativeDrawReplayRecipe& native, std::string& detail)
{
    constantFiles(state, vertexRecords, pixelRecords, native.vertexConstants, native.pixelConstants);
    refreshClipPlane(state, native);
    detail = drawTemplate.detail;
}

void patchTextureIds(const DrawTemplate& drawTemplate, std::span<const std::optional<NativeResolvedTexture>> resolved, NativeDrawReplayRecipe& native)
{
    for (const auto& [slot, bound] : drawTemplate.facts.resolved)
        native.textures[bound].frameTextureId = resolved[slot]->frameTextureId;
}

void patchTemplate(const DrawTemplate& drawTemplate, std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::span<const std::optional<NativeResolvedTexture>> resolved, NativeDrawReplayRecipe& native, std::string& detail)
{
    patchConstants(drawTemplate, state, vertexRecords, pixelRecords, native, detail);
    patchTextureIds(drawTemplate, resolved, native);
}

bool serveTemplate(const DrawTemplate& drawTemplate, std::span<const std::uint8_t> state, LiteralRecords vertexRecords, LiteralRecords pixelRecords, std::span<const std::optional<NativeResolvedTexture>> resolved, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& detail)
{
    if (!templateServes(drawTemplate, state, vertexRecords, pixelRecords, resolved, family))
        return false;
    native = *drawTemplate.native;
    patchTemplate(drawTemplate, state, vertexRecords, pixelRecords, resolved, native, detail);
    return true;
}

struct FastRecording
{
    const NativeDrawSubmission* submission = nullptr;
    const ReadMemory*           read       = nullptr;
    const std::vector<bool>*    excluded   = nullptr;
    std::uint64_t               epoch      = 0;
};

ReadMemory objectSnapshot(const ReadMemory& read, const IndexedBufferDrawInputs& inputs);

// With `expect`, the reread must also give the pieces the draw's build used, so the journal cannot pair bytes
// written after the build with its recipe; with `particle`, also its literal definitions.
struct ParticleJournaling
{
    const CorpusVertexDefinitions* definitions  = nullptr;
    std::size_t                    identityFrom = 0;
};

template <class... Particle>
bool journalShaderReads(const ReadMemory& read, const IndexedBufferDrawInputs& inputs, GuestReadJournal& journal, const ShaderPieces* expect = nullptr, Particle*... particle)
{
    static_assert(sizeof...(Particle) <= 1);
    const auto              plain = JournalGuestReads(read, journal);
    std::string             error;
    IndexedBufferDrawInputs reread;
    if (!ReadSceneShaderState(plain, inputs, error, expect ? &reread : nullptr))
        return false;
    ((particle->identityFrom = journal.reads.size()), ...);
    CorpusVertexIdentity identity;
    if (!ReadCorpusVertexIdentity(inputs.arguments.graphics, objectSnapshot(plain, inputs), identity, error) || !journal.Complete())
        return false;
    if (expect && ShaderPieces(reread, identity).Join() != expect->Join())
        return false;
    if constexpr (sizeof...(Particle) == 1)
        if (!((identity.definitions == *particle->definitions) && ...))
            return false;
    NarrowShaderObjectReads(journal, inputs.vertexObject, inputs.pixelObject);
    return true;
}

std::atomic<bool> liveLeaderRebind{ false };

std::atomic<SceneRebindHook> rebindHook{ nullptr };

std::atomic<SceneParticleHook>          particleHook{ nullptr };
std::atomic<SceneParticleReferenceSeam> particleReferenceSeam{ nullptr };
std::atomic<std::size_t>                drawMemoBytesSeam{ 0 }, particleMemoBytesSeam{ 0 };

void runRebindHook(int phase)
{
    if (const auto hook = rebindHook.load(std::memory_order_relaxed))
        hook(phase);
}

std::size_t recordBytes(const FastRecord& record)
{
    std::size_t bytes = sizeof(FastRecord) + record.pieces.capacity() + (record.vertexRegisters.capacity() + record.pixelRegisters.capacity()) * sizeof(std::pair<std::uint32_t, std::uint32_t>);
    for (const auto& read : record.journal.reads)
        bytes += sizeof(read) + read.bytes.capacity() + read.compared.capacity() * sizeof(std::pair<std::uint32_t, std::uint32_t>);
    for (const auto& value : record.definitions.floats)
        bytes += sizeof(value) + value.values.capacity() * sizeof(std::uint32_t);
    for (const auto& value : record.definitions.int4)
        bytes += sizeof(value) + value.values.capacity() * sizeof(std::uint32_t);
    return bytes + record.definitions.trailingWords.capacity() * sizeof(std::uint32_t);
}

// The entry's first two stamps are its own buffers' and are not kept; the two shadow words that name them
// are recaptured from the new draw.
class RebindKept final : public LeaderCompanion
{
public:
    using LeaderCompanion::LeaderCompanion;

    std::array<std::uint32_t, kFastScalarWords>     scalars{};
    std::array<std::uint8_t, kFastIndexHeaderBytes> header{};
    ShadowWords                                     words;
    std::array<std::uint32_t, 10>                   controls{};
    std::vector<NativeGameplayVertexAttribute>      attributes;
    std::vector<GuestResourceStamp>                 stamps;
    std::vector<FastSlot>                           slots;
    std::shared_ptr<FastRecord>                     record;
    std::shared_ptr<const HitPlan>                  plan;
    std::shared_ptr<const DrawTemplate>             drawTemplate;
    std::uint64_t                                   generation = 0;
    const void*                                     stages     = nullptr;
    std::size_t                                     claimer    = 0;
    std::uint32_t                                   rounding   = 0;
    std::size_t                                     size       = 0;
    std::uint64_t                                   owner      = 0;

    std::size_t Bytes() const noexcept override
    {
        return size;
    }

    // The store counts each identity once while any companion keeps it. A claimed template does not list what
    // its recipe holds, so the recipe is read for it.
    void Retained(std::vector<LeaderRetained>& retained) const override
    {
        retained.clear();
        const auto& native = drawTemplate->native;
        retained.reserve(8);
        const auto add = [&](const void* identity, std::size_t bytes)
        {
            if (identity && std::ranges::none_of(retained, [&](const auto& item)
                                                 {
                                                     return item.identity == identity;
                                                 }))
                retained.push_back({ identity, bytes });
        };
        if (native)
        {
            add(native->sharedVertexShaderDxil.get(), native->sharedVertexShaderDxil ? native->sharedVertexShaderDxil->size() : 0);
            add(native->sharedPixelShaderDxil.get(), native->sharedPixelShaderDxil ? native->sharedPixelShaderDxil->size() : 0);
            add(native->shaderVersion.get(), sizeof(NativeDrawReplayShaderVersion));
            for (const auto& texture : native->textures)
            {
                add(texture.sharedBytes.get(), texture.sharedBytes ? texture.sharedBytes->size() : 0);
                if (const auto& version = texture.textureVersion)
                    add(version.get(), version->MetadataBytes() + (version->Payload() ? version->Payload()->size() : 0));
            }
        }
        if (record)
            add(record.get(), recordBytes(*record));
    }

    // Compares the captured words except the buffer addresses, and preserves the fetch type bits. A companion
    // for recreated buffers of the same state replaces the one made for the first.
    bool Replaces(const LeaderCompanion& kept) const noexcept override
    {
        const auto* const other = dynamic_cast<const RebindKept*>(&kept);
        if (!other || other->key != key || other->scalars != scalars || other->generation != generation || other->stages != stages || other->rounding != rounding || other->claimer != claimer)
            return false;
        if (std::memcmp(header.data(), other->header.data(), 24) != 0 || std::memcmp(header.data() + 28, other->header.data() + 28, 4) != 0)
            return false;
        std::uint8_t a = 0, b = 0;
        if (!words.ByteAt(0x778 + 3, a) || !other->words.ByteAt(0x778 + 3, b) || ((a ^ b) & 3) != 0)
            return false;
        return words.SameButFor(other->words, kRebindWords);
    }
};

static_assert(sizeof(HitPrepared) == sizeof(void*) && alignof(HitPlan) == alignof(void*) && sizeof(HitPlan) % sizeof(void*) == 0);

std::size_t keptBytes(const RebindKept& kept, const DrawTemplate& drawTemplate)
{
    std::size_t bytes = sizeof(RebindKept) + kept.words.Bytes() + kept.attributes.capacity() * sizeof(NativeGameplayVertexAttribute) + kept.stamps.capacity() * sizeof(GuestResourceStamp) + kept.slots.capacity() * sizeof(FastSlot);
    bytes += sizeof(HitPlan) - sizeof(HitPrepared) + kept.plan->detail.capacity() + (kept.plan->resolved.capacity() + kept.plan->vertexRegisters.capacity() + kept.plan->pixelRegisters.capacity()) * sizeof(std::pair<std::uint32_t, std::uint32_t>);
    bytes += kDrawTemplateAccounted + drawTemplate.key.capacity() + drawTemplate.detail.capacity() + drawTemplate.shadow.Bytes() + drawTemplate.facts.resolved.capacity() * sizeof(std::pair<std::uint32_t, std::uint32_t>);
    if (const auto& native = drawTemplate.native)
    {
        bytes += sizeof(NativeDrawReplayRecipe) + native->sharedConstants.capacity() + native->vertexConstants.capacity() + native->pixelConstants.capacity() + native->initialSample0.capacity() + native->initialSample1.capacity() + native->samplers.capacity() * sizeof(NativeDrawReplaySampler);
        for (const auto& texture : native->textures)
            bytes += texture.bytes.capacity();
    }
    return bytes;
}

std::shared_ptr<const LeaderCompanion> makeKept(const FastEntry& item, const FastKey& key, const IndexedBufferDrawInputs& inputs, const DrawTemplate& drawTemplate, const LeaderGeometryQuery& query, std::uint64_t owner)
{
    if (!liveLeaderRebind.load(std::memory_order_relaxed))
        return {};
    if (!drawTemplate.native || !drawTemplate.native->vertexData.empty() || !drawTemplate.native->indices.empty() || inputs.streamBytes.size() != 1 || item.stamps.size() < 2 || !item.stamps[0].counter || !item.stamps[1].counter || inputs.state.size() != kStateBytes || !item.plan)
        return {};
    auto kept      = std::make_shared<RebindKept>(rebindHashOf(key.scalars, inputs.state, key.header, owner));
    kept->scalars  = item.scalars;
    kept->header   = item.header;
    kept->words    = item.words;
    kept->controls = query.controls;
    kept->attributes.assign(query.attributes.begin(), query.attributes.end());
    kept->stamps.assign(item.stamps.begin() + 2, item.stamps.end());
    kept->slots  = item.slots;
    kept->record = item.record;
    // The recipe and plan the companion keeps hold no geometry: the geometry is of the content, which another entry of
    // the store holds, and one that this companion kept alive would be counted by no one.
    auto native = std::make_shared<NativeDrawReplayRecipe>(*drawTemplate.native);
    native->sharedVertexData.reset();
    native->sharedIndices.reset();
    auto bodyTemplate    = std::make_shared<DrawTemplate>(drawTemplate);
    bodyTemplate->native = native;
    auto plan            = std::make_shared<HitPlan>(*item.plan);
    plan->native         = native;
    kept->plan           = std::move(plan);
    kept->drawTemplate   = std::move(bodyTemplate);
    kept->generation     = item.generation;
    kept->stages         = item.stages;
    kept->claimer        = item.claimer;
    kept->rounding       = item.rounding;
    kept->owner          = owner;
    kept->size           = keptBytes(*kept, *kept->drawTemplate);
    return kept;
}

template <bool Plan = false>
void recordFast(SceneBuildCacheState& state, const FastRecording& note, const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, DrawTemplate& drawTemplate, std::unique_ptr<DrawTemplate>* owned = nullptr, std::size_t claimer = 0, std::shared_ptr<const LeaderCompanion>* kept = nullptr, const LeaderGeometryQuery* descriptor = nullptr, std::uint64_t owner = 0)
{
    if (!state.fastOn)
        return;
    auto&                         counters   = state.fastCounters;
    const auto&                   submission = *note.submission;
    std::span<const std::uint8_t> header;
    if (submission.hook == NativeDrawHook::IndexedBuffer && sceneCaller(submission.caller) && note.read->view && inputs.indexBuffer && inputs.indexHeaderRead)
        header = inputs.indexHeader;
    [[maybe_unused]] bool particle = false;
    if constexpr (Plan)
    {
        particle = drawTemplate.particle && submission.hook == NativeDrawHook::IndexedUpLowerer && submission.caller == kParticleDrawCaller && !submission.deferral;
        if (particle)
            header = kParticleHeader;
    }
    const bool  deferred = submission.deferral != nullptr;
    const auto* scope    = ShadowReadScope::Current();
    using Fate           = SceneDrawFastAudit::Fate;
    const auto refuse    = [&](Fate fate)
    {
        if (!owned)
            ++counters.ineligible;
        else
            ++(fate == Fate::Unmirrored ? counters.leader.unmirrored : fate == Fate::NoCoveringScope ? counters.leader.noScope
                                                                                                     : counters.leader.notFiled);
        noteFate(fate);
    };
    if (header.size() != kFastIndexHeaderBytes)
        return refuse(Fate::NoHeader);
    if (deferred && GuestReadSnapshotScope::CleanEpoch() != std::optional<std::uint64_t>(note.epoch))
        return refuse(Fate::DeferredUnsound);
    if (inputs.resourceUnmirrored)
    {
        if (fastFate.open)
        {
            const auto size = inputs.unmirroredSize;
            ++counters.audit.unmirrored[std::size_t(inputs.unmirroredKind)][size < 256 ? 0 : std::min<std::size_t>(std::bit_width(size) - 8, SceneDrawFastAudit::kSizeClasses - 1)];
        }
        return refuse(Fate::Unmirrored);
    }
    if (inputs.state.size() != kStateBytes || inputs.textureResolved.size() > 32)
        return refuse(Fate::TextureSlots);
    if (!owned && inputs.pixelObject && (inputs.pixelShader >= note.excluded->size() || (*note.excluded)[inputs.pixelShader]))
        return refuse(Fate::PixelStageList);
    if (!scope || !scope->CoversFamilies() || inputs.shadowReads != &scope->Reads())
        return refuse(Fate::NoCoveringScope);
    if (!particle)
        ++state.fastVersion;
    try
    {
        FastKey key;
        if constexpr (Plan)
        {
            if (particle)
                makeParticleFastKey(submission, inputs.state, key);
            else
                makeFastKey(submission, inputs.state, header, key);
        }
        else
            makeFastKey(submission, inputs.state, header, key);
        FastEntry item;
        item.scalars = key.scalars;
        for (std::uint32_t slot = 0; slot < 32; ++slot)
            if (inputs.textureQueried >> slot & 1U)
            {
                const auto& resolved = inputs.textureResolved.at(slot);
                if (resolved && !resolved->frameTextureId)
                {
                    refuse(Fate::FrameTextureId);
                    return;
                }
                auto& queried   = item.slots.emplace_back();
                queried.slot    = slot;
                queried.present = resolved.has_value();
                if (resolved)
                    queried.words = resolvedWords(*resolved);
            }
        const ShaderPieces pieces(inputs, identity);
        if (!particle && state.fastRecords.size() >= kFastEntryLimit)
        {
            state.fast.Clear();
            state.fastRecords.clear();
        }
        const ReadMemory held = deferred ? HeldReads(*note.read) : ReadMemory{};
        const auto&      from = deferred ? held : *note.read;
        // A particle batch's record is its entry's alone, never one a scene draw files or finds: the scene fast path
        // proves a record once per frame, and a particle hit must neither prove one for it nor be proved by it.
        std::shared_ptr<FastRecord> own;
        bool                        shared = true;
        if constexpr (Plan)
            shared = !particle;
        auto& record = shared ? state.fastRecords[{ inputs.vertexObject, inputs.pixelObject, inputs.declarationAddress }] : own;
        // A particle batch's record, its own, is always journaled anew against what its build read: a write since the
        // build must refuse the filing.
        const bool fresh = !record || !pieces.Equals(record->pieces) || !(record->definitions == identity.definitions) || !record->journal.Current(from.view);
        if (fresh)
        {
            std::shared_ptr<FastRecord> created;
            if constexpr (Plan)
                created = particle ? std::shared_ptr<FastRecord>(std::make_shared<ParticleRecord>()) : std::make_shared<FastRecord>();
            else
                created = std::make_shared<FastRecord>();
            created->pieces          = pieces.Join();
            created->definitions     = identity.definitions;
            created->vertexRegisters = inputs.vertexLiteralRegisters;
            created->pixelRegisters  = inputs.pixelLiteralRegisters;
            bool journaled           = false;
            if constexpr (Plan)
            {
                if (particle)
                {
                    if (const auto hook = particleHook.load(std::memory_order_relaxed))
                        hook(0);
                    ParticleJournaling journaling{ &identity.definitions };
                    journaled = journalShaderReads(from, inputs, created->journal, &pieces, &journaling);
                    if (journaled)
                    {
                        const auto& reads = created->journal.reads;
                        const auto  split = reads.begin() + static_cast<std::ptrdiff_t>(journaling.identityFrom);
                        auto&       parts = static_cast<ParticleRecord&>(*created);
                        parts.shaders.reads.assign(reads.begin(), split);
                        parts.identity.reads.assign(split, reads.end());
                    }
                }
                else
                    journaled = journalShaderReads(from, inputs, created->journal, owned ? &pieces : nullptr);
            }
            else
                journaled = journalShaderReads(from, inputs, created->journal, owned ? &pieces : nullptr);
            if (!journaled)
            {
                refuse(Fate::ShaderJournal);
                return;
            }
            record = std::move(created);
        }
        if (GuestShaderEpoch() != note.epoch)
        {
            refuse(Fate::ShaderJournal);
            return;
        }
        record->frame       = submission.frame;
        record->hooks       = note.epoch;
        ShadowReadSet reads = scope->Reads();
        reads.Merge(drawTemplate.reads);
        for (const auto offset : kLookupWords)
            reads.MarkWord(offset);
        item.words  = ShadowWords::Capture(reads, inputs.state);
        item.header = key.header;
        item.stamps = inputs.resourceStamps;
        item.record = record;
        {
            auto plan             = std::make_shared<HitPlan>();
            plan->native          = drawTemplate.native;
            plan->resolved        = drawTemplate.facts.resolved;
            plan->detail          = drawTemplate.detail;
            plan->vertexRegisters = record->vertexRegisters;
            plan->pixelRegisters  = record->pixelRegisters;
            item.plan             = std::move(plan);
        }
        item.drawTemplate = &drawTemplate;
        if (owned)
        {
            item.owned    = std::move(*owned);
            item.leader   = true;
            item.claimer  = claimer;
            item.rounding = FloatRoundingMode();
        }
        item.generation = pack.generation();
        item.stages     = pack.PreparedVertexStages().data();
        // Made last: it copies the entry as filed.
        std::shared_ptr<const LeaderCompanion> companion;
        if (owned && kept && descriptor)
        {
            try
            {
                companion = makeKept(item, key, inputs, drawTemplate, *descriptor, owner);
            }
            catch (const std::exception&)
            {
            }
        }
        auto& table = particle ? state.particleFast : state.fast;
        if (table.Size() >= kFastEntryLimit)
            table.Clear();
        const bool leader = item.leader;
        if (table.File(key.hash, std::move(item), key, inputs.state))
            ++counters.bucketOverflows;
        counters.leader.filed += leader;
        if (leader)
            counters.leader.evicted += state.fast.TrimLeaders(kClaimedEntryLimit);
        if (companion)
        {
            ++counters.leader.rebindKept;
            *kept = std::move(companion);
        }
        noteFate(Fate::Filed);
    }
    catch (const std::exception&)
    {
        noteFate(Fate::Threw);
        if (particle)
        {
            state.particleFast.Clear();
            return;
        }
        state.fast.Clear();
        state.fastRecords.clear();
    }
}

namespace
{

std::atomic<SceneRenewJournalHook> renewJournalHook{ nullptr };

} // namespace

bool refreshParticle(const ParticleGeometry& plan, std::uint32_t primitive, std::uint32_t indexCount, std::uint32_t indexFormat, std::uint32_t indexEndian, std::span<const std::uint8_t> indices, const std::array<std::uint32_t, 2>& fetch, std::span<const std::uint8_t> vertices, NativeDrawReplayRecipe& native)
{
    const auto width = indexFormat ? 4U : 2U;
    if (primitive != 4 || !indexCount || indexCount % 3 || indexFormat > 1 || indexEndian != (indexFormat ? 2U : 1U) || indices.size() != std::uint64_t(indexCount) * width)
        return false;
    NativeGameplayGeometryInputs geometry;
    geometry.primitive    = primitive;
    geometry.indexCount   = indexCount;
    geometry.indexFormat  = indexFormat;
    geometry.indexEndian  = indexEndian;
    geometry.maximumIndex = plan.registers[0];
    geometry.minimumIndex = plan.registers[1];
    geometry.indexOffset  = plan.registers[2];
    geometry.restartIndex = plan.registers[3];
    geometry.modeControl  = plan.registers[4];
    geometry.attributes   = plan.attributes;
    geometry.indexBytes   = indices;
    geometry.fetch        = { 95, fetch[0] & ~3U, vertices };
    geometry.fetchWords   = fetch;
    std::string error;
    return DecodeNativeGameplayGeometry(geometry, native, error);
}

bool refreshParticle(const ParticleGeometry& plan, const IndexedBufferDrawInputs& inputs, NativeDrawReplayRecipe& native)
{
    return inputs.streamFetches.size() == 1 && inputs.streamBytes.size() == 1 &&
           refreshParticle(plan, inputs.primitive, inputs.indexCount, inputs.indexFormat, inputs.indexEndian, indexBytes(inputs), inputs.streamFetches[0], inputs.streamBytes[0], native);
}

class GeometryAside
{
public:
    explicit GeometryAside(NativeDrawReplayRecipe& native)
    : native(native)
    {
        vertexData.swap(native.vertexData);
        indices.swap(native.indices);
        sharedVertexData.swap(native.sharedVertexData);
        sharedIndices.swap(native.sharedIndices);
    }

    ~GeometryAside()
    {
        vertexData.swap(native.vertexData);
        indices.swap(native.indices);
        sharedVertexData.swap(native.sharedVertexData);
        sharedIndices.swap(native.sharedIndices);
    }

    GeometryAside(const GeometryAside&)            = delete;
    GeometryAside& operator=(const GeometryAside&) = delete;

private:
    NativeDrawReplayRecipe&                          native;
    std::vector<std::uint8_t>                        vertexData;
    std::vector<std::uint32_t>                       indices;
    std::shared_ptr<const std::vector<std::uint8_t>> sharedVertexData;
    std::shared_ptr<const NativeDrawReplayIndices>   sharedIndices;
};

void judgeParticle(ParticleCounterBlock& counters, const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool wasBuilt);

constexpr bool particleKept(SceneBuildCacheState&, std::nullptr_t) noexcept
{
    return false;
}

bool particleKept(SceneBuildCacheState& state, const std::shared_ptr<ParticleGeometry>& plan) noexcept
{
    if (!plan)
        return false;
    const auto hash                                                        = state.drawKey.hash;
    state.particleMissed[hash & (SceneBuildCacheState::kMissedHashes - 1)] = hash | 1;
    return true;
}

struct PlanBuild
{
    bool deferred = false, swept = false;
};

template <bool Plan = false, class... Options>
bool buildSceneCorpusDraw(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& detail, LeaderTextureCache* cache, SceneBuildCache* build, const FastRecording* note, Options... options)
{
    static_assert(sizeof...(Options) == (Plan ? 1 : 0));
    detail.clear();
    using Fate = SceneDrawFastAudit::Fate;
    if (!inputs.sceneCandidate)
        return false;
    const bool depthOnly = !inputs.pixelObject;
    if (!depthOnly && (inputs.pixelCode.empty() || inputs.pixelCode.size() % 4))
    {
        noteFate(Fate::PixelCode);
        return false;
    }
    SceneBuildMemo memo(build);
    if constexpr (Plan)
        memo.counted = (options.swept || ...);
    const auto fresh = [&](NativeDrawReplayRecipe& out, std::string& outDetail, ColorFacts* facts, auto*... particle)
    {
        return depthOnly ? buildSceneCorpusDepthOnly(inputs, identity, pack, family, out, outDetail, memo, facts) : buildSceneCorpusColor(inputs, identity, pack, family, out, outDetail, cache, memo, facts, particle...);
    };
    auto*                 state    = memo.state;
    [[maybe_unused]] bool particle = false;
    const auto            again    = [&](NativeDrawReplayRecipe& out, std::string& outDetail)
    {
        if constexpr (Plan)
            if (particle)
                return buildSceneCorpusColor(inputs, identity, pack, family, out, outDetail, cache, SceneBuildMemo(nullptr), nullptr);
        return fresh(out, outDetail, nullptr);
    };
    if (!state || !state->drawMemoOn)
    {
        noteFate(depthOnly ? Fate::DepthOnly : Fate::MemoOff);
        return fresh(native, detail, nullptr);
    }
    if constexpr (Plan)
        particle = state->particlePlan && !depthOnly && inputs.arguments.caller == kParticleDrawCaller && !(options.deferred || ...);

    KeyResult keyed      = KeyResult::Unkeyable;
    state->drawKey.trace = state->classify;
    try
    {
        if constexpr (Plan)
            keyed = particle ? makeDrawKey<true>(state->drawKey, inputs, identity, pack) : makeDrawKey(state->drawKey, inputs, identity, pack);
        else
            keyed = makeDrawKey(state->drawKey, inputs, identity, pack);
    }
    catch (const std::exception&)
    {
    }
    bool unserved = false;
    if (keyed == KeyResult::Keyed)
    {
        auto* found = state->FindTemplate(state->drawKey, identity.definitions, inputs.state);
        unserved    = found != nullptr;
        if (found)
        {
            bool served = false;
            try
            {
                if constexpr (Plan)
                {
                    const auto* const plan = particle ? state->ParticlePlanOf(*found) : nullptr;
                    served                 = (particle ? plan != nullptr : !found->particle) && serveTemplate(*found, inputs.state, inputs.vertexLiteralRegisters, inputs.pixelLiteralRegisters, inputs.textureResolved, family, native, detail);
                    if (served && plan && !refreshParticle(*plan, inputs, native))
                    {
                        ParticleCounterBlock::Add(state->particleCounters->refreshFailed);
                        served = false;
                    }
                }
                else
                    served = serveTemplate(*found, inputs.state, inputs.vertexLiteralRegisters, inputs.pixelLiteralRegisters, inputs.textureResolved, family, native, detail);
            }
            catch (const std::exception&)
            {
            }
            if (served)
            {
                found->idle = 0;
                if (state->provenIdleSweeps)
                    found->proven = true;
                state->TouchGeometry(*found);
                memo.kept = found;
                memo.Sweep();
                ++state->counters.hits;
                if constexpr (Plan)
                    if (particle)
                        ParticleCounterBlock::Add(state->particleCounters->memoHits);
                if (note)
                    recordFast<Plan>(*state, *note, inputs, identity, pack, *found);
                if constexpr (Plan)
                    if (particle && state->particleCompare)
                    {
                        NativeDrawReplayRecipe built;
                        std::string            freshDetail;
                        const bool             ok = again(built, freshDetail);
                        if (const auto seam = particleReferenceSeam.load(std::memory_order_relaxed))
                            seam(built);
                        judgeParticle(*state->particleCounters, native, detail, built, freshDetail, ok);
                        return true;
                    }
                auto* seen = &state->hitsSeen;
                if constexpr (Plan)
                    if (particle)
                        seen = &state->particleMemoHitsSeen;
                if (!state->verifyInterval || ++*seen % state->verifyInterval)
                    return true;
                ++state->counters.verified;
                NativeDrawReplayRecipe built;
                std::string            freshDetail;
                const bool             ok = again(built, freshDetail);
                if (!ok || freshDetail != detail || !sameRecipe(native, built))
                    ++state->counters.mismatches;
                native = std::move(built);
                detail = std::move(freshDetail);
                return ok;
            }
        }
        ++state->counters.misses;
        if (state->classify)
            state->missClassifier.Miss(state->drawKey, inputs, found != nullptr);
    }
    else if (keyed == KeyResult::Unkeyable)
        ++state->counters.disqualified;

    ColorFacts                                                                                   facts;
    [[maybe_unused]] std::conditional_t<Plan, std::shared_ptr<ParticleGeometry>, std::nullptr_t> plan{};
    state->lastGeometry = false;
    const auto epoch    = state->geometryEpoch;
    bool       ok       = false;
    if constexpr (Plan)
    {
        if (particle && keyed == KeyResult::Keyed)
            plan = std::make_shared<ParticleGeometry>();
        ok = fresh(native, detail, &facts, plan.get());
        if (plan && ok && !unserved)
            ParticleCounterBlock::Add(state->particleCounters->firstSightings);
    }
    else
        ok = fresh(native, detail, &facts);
    if (state->sightings && keyed == KeyResult::Keyed)
        state->ClassifyMiss(state->drawKey, unserved, ok, identity.definitions, inputs.state, epoch, particle);
    if (!ok)
        noteFate(Fate::BuildRefused);
    else if (keyed != KeyResult::Keyed)
        noteFate(Fate::Unkeyable);
    if (ok && keyed == KeyResult::Keyed)
    {
        // Delaying admission avoids copying one-use recipes. Particle plans can reuse the emitter's recipe
        // across batches.
        if (!state->admitOnSecond || unserved || particleKept(*state, plan) || state->MissedBefore(state->drawKey.hash))
        {
            DrawTemplate* stored = nullptr;
            if constexpr (Plan)
            {
                if (plan)
                {
                    const GeometryAside aside(native);
                    stored = storeTemplate(*state, inputs, identity, native, detail, facts, std::shared_ptr<const ParticleGeometry>(std::move(plan)));
                }
                else
                    stored = storeTemplate(*state, inputs, identity, native, detail, facts);
            }
            else
                stored = storeTemplate(*state, inputs, identity, native, detail, facts);
            if (!stored)
                noteFate(Fate::NotStored);
            else if (note)
                recordFast<Plan>(*state, *note, inputs, identity, pack, *stored);
        }
        else
        {
            ++state->counters.firstSightings;
            noteFate(Fate::FirstSighting);
        }
    }
    return ok;
}

bool shaderVersionOwned(const NativeDrawReplayRecipe& recipe)
{
    const auto sameOwner = [](const auto& effective, const auto& owned)
    {
        return effective && effective == owned && !effective.owner_before(owned) && !owned.owner_before(effective);
    };
    return !recipe.shaderVersion || (sameOwner(recipe.sharedVertexShaderDxil, recipe.shaderVersion->VertexBytecode()) && sameOwner(recipe.sharedPixelShaderDxil, recipe.shaderVersion->PixelBytecode()));
}

bool textureVersionOwned(const NativeDrawReplayTexture& texture)
{
    if (!texture.textureVersion)
        return true;
    const auto&                         owner = texture.textureVersion->Payload();
    const NativeDrawReplayTextureLayout layout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
    return texture.textureVersion->MatchesOwner(texture.textureVersion) && texture.bytes.empty() && !texture.frameTextureId && texture.sharedBytes && owner.get() == texture.sharedBytes.get() &&
           !owner.owner_before(texture.sharedBytes) && !texture.sharedBytes.owner_before(owner) && texture.textureVersion->Layout() == layout;
}

const char* particleRecipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    if (const char* difference = recipeDifference(a, b))
        return difference;
    if (shaderVersionOwned(a) != shaderVersionOwned(b))
        return "shaderVersion";
    const auto sameOwnership = [](const NativeDrawReplayTexture& x, const NativeDrawReplayTexture& y)
    {
        return textureVersionOwned(x) == textureVersionOwned(y);
    };
    return std::ranges::equal(a.textures, b.textures, sameOwnership) ? nullptr : "textureVersion";
}

void judgeParticle(ParticleCounterBlock& counters, const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool wasBuilt)
{
    ParticleCounterBlock::Add(counters.compared);
    const char* difference = nullptr;
    std::string cause;
    if (!wasBuilt)
        cause = "families built nothing: " + builtDetail.substr(0, 64);
    else if (servedDetail != builtDetail)
        cause = "detail";
    else if ((difference = particleRecipeDifference(served, built)))
        cause = difference;
    if (cause.empty())
        return;
    ParticleCounterBlock::Add(counters.mismatches);
    if (counters.Name(cause))
        REXLOG_ERROR("Particle plan served a batch the families build differently: {}", cause);
}

} // namespace

bool BuildSceneCorpusDraw(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& native, std::string& detail, LeaderTextureCache* cache, SceneBuildCache* build)
{
    return buildSceneCorpusDraw(inputs, identity, pack, family, native, detail, cache, build, nullptr);
}

static_assert(kHitConstantBytes == (kVertexConstantWords + kPixelConstantWords) * 4 && kHitClipBytes == 16);

void CaptureHit(std::shared_ptr<const HitPlan> plan, std::span<const std::uint8_t> shadow, std::span<const std::optional<NativeResolvedTexture>> resolved, HitBlock& block, HitDeltaProducer* producer, std::uint32_t graphics)
{
    block.kind  = HitConstantKind::Full;
    block.seq   = 0;
    block.masks = {};
    require(plan && plan->native && shadow.size() == kStateBytes && plan->resolved.size() <= kHitTextureLimit, "scene_hit_extent");
    for (std::size_t i = 0; i < plan->resolved.size(); ++i)
    {
        const auto& [slot, bound] = plan->resolved[i];
        require(slot < resolved.size() && resolved[slot] && resolved[slot]->frameTextureId && bound < plan->native->textures.size(), "scene_hit_texture");
        block.frameIds[i] = resolved[slot]->frameTextureId;
    }
    for (std::size_t i = 0; i < kHitGuestWordOffsets.size(); ++i)
        block.guestWords[i] = word(shadow, kHitGuestWordOffsets[i]);
    if (plan->native->userClipPlane)
        std::memcpy(block.clip.data(), shadow.data() + kSceneClipPlaneWords.begin, kHitClipBytes);
    // Nothing below throws: staging numbers the hit in its chain.
    const auto constants = shadow.subspan(kConstantsBegin, kHitConstantBytes);
    if (producer)
    {
        const HitDeltaMasks captured{ (std::uint64_t{ word(shadow, 0) } << 32) | word(shadow, 4), (std::uint64_t{ word(shadow, 8) } << 32) | word(shadow, 12) };
        const auto          stage = producer->Next(std::this_thread::get_id(), graphics, captured);
        block.kind                = stage.kind;
        block.masks               = stage.masks;
        block.seq                 = stage.seq;
    }
    if (block.kind == HitConstantKind::Delta)
        PackHitDelta(HitConstantView(constants), block.masks, HitConstantImage(block.constants));
    else
        std::memcpy(block.constants.data(), constants.data(), kHitConstantBytes);
    block.plan = std::move(plan);
}

HitBlock CaptureHit(std::shared_ptr<const HitPlan> plan, std::span<const std::uint8_t> shadow, std::span<const std::optional<NativeResolvedTexture>> resolved)
{
    HitBlock block;
    CaptureHit(std::move(plan), shadow, resolved, block);
    return block;
}

namespace
{

[[noreturn]] void failHitSequence(HitDeltaState& delta)
{
    CountNativeDrawHitChain(NativeDrawHitChainCount::SeqError);
    delta.producer.Break();
    throw std::runtime_error("scene_hit_sequence");
}

// The hit joins its chain before anything else can fail, so a later throw leaves the
// chain at this hit.
void joinHitChain(const HitBlock& block, HitDeltaState* delta)
{
    require(delta != nullptr, "scene_hit_chain");
    HitChainStatus status;
    {
        std::lock_guard lock(delta->chain.mutex);
        status = ApplyHitConstants(delta->chain, block.kind, block.seq, block.masks, HitConstantView(block.constants));
    }
    if (status == HitChainStatus::SeqError)
        failHitSequence(*delta);
    if (status != HitChainStatus::Applied)
        CountNativeDrawHitChain(NativeDrawHitChainCount::Verified);
    if (status == HitChainStatus::Mismatch)
        CountNativeDrawHitChain(NativeDrawHitChainCount::Mismatch);
}

void patchHit(const HitBlock& block, NativeDrawReplayRecipe& recipe, std::string& detail, HitDeltaState* delta, const std::uint8_t* joined = nullptr)
{
    const auto& plan = *block.plan;
    if (block.seq)
    {
        if (!joined)
            require(delta != nullptr, "scene_hit_chain");
        takeConstantFiles(recipe.vertexConstants, recipe.pixelConstants);
        if (joined)
        {
            std::memcpy(recipe.vertexConstants.data(), joined, kVertexConstantWords * 4);
            std::memcpy(recipe.pixelConstants.data(), joined + kVertexConstantWords * 4, kPixelConstantWords * 4);
        }
        else
        {
            // Finishes run one at a time, so the chain still holds this hit; a finish that
            // ran in between would have moved its sequence.
            bool held;
            {
                std::lock_guard lock(delta->chain.mutex);
                held = delta->chain.primed && delta->chain.seq == block.seq;
                if (held)
                {
                    std::memcpy(recipe.vertexConstants.data(), delta->chain.image.data(), kVertexConstantWords * 4);
                    std::memcpy(recipe.pixelConstants.data(), delta->chain.image.data() + kVertexConstantWords * 4, kPixelConstantWords * 4);
                }
            }
            if (!held)
                failHitSequence(*delta);
        }
        finishConstantFiles(plan.vertexRegisters, plan.pixelRegisters, recipe.vertexConstants, recipe.pixelConstants);
    }
    else
        constantFilesFrom(block.constants, plan.vertexRegisters, plan.pixelRegisters, recipe.vertexConstants, recipe.pixelConstants);
    if (recipe.userClipPlane)
    {
        require(recipe.sharedConstants.size() >= kNativeGameplayUserClipPlaneOffset + kHitClipBytes, "scene_clip_plane_extent");
        swapWords(recipe.sharedConstants.data() + kNativeGameplayUserClipPlaneOffset, block.clip.data(), 4);
    }
    detail = plan.detail;
    for (std::size_t i = 0; i < plan.resolved.size(); ++i)
        recipe.textures[plan.resolved[i].second].frameTextureId = block.frameIds[i];
}

} // namespace

void FinishHit(const HitBlock& block, NativeDrawReplayRecipe& recipe, std::string& detail, HitDeltaState* delta)
{
    if (block.seq)
        joinHitChain(block, delta);
    recipe = *block.plan->native;
    patchHit(block, recipe, detail, delta);
}

void RebuildHit(const HitBlock& block, NativeDrawReplayRecipe& recipe, std::string& detail, HitDeltaState* delta)
{
    recipe = *block.plan->native;
    patchHit(block, recipe, detail, delta);
}

namespace
{

std::atomic<int> admitFailForTest{ 0 };

// AdmitHit after the hit joined its chain. An admission made off the draw worker's turn (`offTurn`) never turns a
// failure after the patch into a rebuilt answer: the failure propagates, the hit stays unprepared, and the draw
// worker admits it at its turn as with the options off.
bool admitPatched(const HitBlock& block, std::string& detail, HitDeltaState* delta, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, const std::uint8_t* joined = nullptr, bool offTurn = false)
{
    bool       patched = false;
    const auto edit    = [&](NativeDrawReplayRecipe& recipe)
    {
        patchHit(block, recipe, detail, delta, joined);
        patched = true;
        if (offTurn && admitFailForTest.load(std::memory_order_relaxed) > 0 && admitFailForTest.fetch_sub(1) > 0) [[unlikely]]
            throw std::bad_alloc();
    };
    try
    {
        AdmitEditedNativeDrawReplayRecipe(*block.plan->native, edit, admission, refused, error);
    }
    catch (...)
    {
        if (!patched || offTurn)
            throw;
        admission.reset();
        refused.reset();
        return false;
    }
    return true;
}

} // namespace

bool AdmitHit(const HitBlock& block, std::string& detail, HitDeltaState* delta, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error)
{
    if (block.seq)
        joinHitChain(block, delta);
    return admitPatched(block, detail, delta, admission, refused, error);
}

namespace
{

bool admitJoinedLean(const HitBlock& block, std::string& detail, HitDeltaState* delta, const std::uint8_t* joined, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool& leaned, bool offTurn = false)
{
    const auto& plan     = *block.plan;
    const auto* prepared = plan.prepared.Get();
    if (prepared && prepared->usable && prepared->source == plan.native)
    {
        admission.reset();
        refused.reset();
        error.clear();
        bool       patched = false;
        const auto edit    = [&](NativeDrawReplayRecipe& recipe)
        {
            patchHit(block, recipe, detail, delta, joined);
            patched = true;
            if (offTurn && admitFailForTest.load(std::memory_order_relaxed) > 0 && admitFailForTest.fetch_sub(1) > 0) [[unlikely]]
                throw std::bad_alloc();
        };
        try
        {
            if (AdmitLeanNativeDrawReplayRecipe(*prepared, edit, admission))
            {
                leaned = true;
                CountNativeDrawHitLean(NativeDrawHitLeanCount::Hit);
                return true;
            }
        }
        catch (...)
        {
            if (!patched || offTurn)
                throw;
            admission.reset();
            refused.reset();
            return false;
        }
    }
    const bool admitted = admitPatched(block, detail, delta, admission, refused, error, joined, offTurn);
    if (admitted && admission && !prepared)
    {
        try
        {
            std::size_t editedEnd = 0;
            for (const auto& entry : plan.resolved)
                editedEnd = std::max<std::size_t>(editedEnd, std::size_t{ entry.second } + 1);
            plan.prepared.Publish(PrepareNativeDrawReplayAdmission(plan.native, *admission, editedEnd));
        }
        catch (...)
        {
        }
    }
    return admitted;
}

} // namespace

bool AdmitHitLean(const HitBlock& block, std::string& detail, HitDeltaState* delta, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool& leaned)
{
    leaned = false;
    if (block.seq)
        joinHitChain(block, delta);
    return admitJoinedLean(block, detail, delta, nullptr, admission, refused, error, leaned);
}

// A sequence error is reported as a value: the dispatcher's join lock is held here, and nothing under it may throw
// or allocate. The caller raises it after the lock.
bool JoinHit(const HitBlock& block, HitDeltaState* delta, HitConstantImage image, bool& sequenceError)
{
    sequenceError = false;
    if (!block.seq)
        return false;
    require(delta != nullptr, "scene_hit_chain");
    HitChainStatus status;
    {
        std::lock_guard lock(delta->chain.mutex);
        status = ApplyHitConstants(delta->chain, block.kind, block.seq, block.masks, HitConstantView(block.constants));
        std::memcpy(image.data(), delta->chain.image.data(), kHitDeltaImageBytes);
    }
    if (status == HitChainStatus::SeqError)
    {
        CountNativeDrawHitChain(NativeDrawHitChainCount::SeqError);
        sequenceError = true;
        return false;
    }
    if (status != HitChainStatus::Applied)
        CountNativeDrawHitChain(NativeDrawHitChainCount::Verified);
    if (status == HitChainStatus::Mismatch)
        CountNativeDrawHitChain(NativeDrawHitChainCount::Mismatch);
    return true;
}

bool AdmitJoinedHit(const HitBlock& block, const std::uint8_t* joined, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool offTurn)
{
    return admitPatched(block, detail, nullptr, admission, refused, error, joined, offTurn);
}

void SetNativeHitAdmitFailForTest(int count) noexcept
{
    admitFailForTest.store(count, std::memory_order_relaxed);
}

bool AdmitJoinedHitLean(const HitBlock& block, const std::uint8_t* joined, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool& leaned, bool offTurn)
{
    leaned = false;
    return admitJoinedLean(block, detail, nullptr, joined, admission, refused, error, leaned, offTurn);
}

void RebuildJoinedHit(const HitBlock& block, const std::uint8_t* joined, NativeDrawReplayRecipe& recipe, std::string& detail)
{
    recipe = *block.plan->native;
    patchHit(block, recipe, detail, nullptr, joined);
}

namespace
{

using SceneReader = std::function<bool(const NativeDrawSubmission&, IndexedBufferDrawInputs&, std::string&)>;

SceneReader sceneReader(ReadMemory read, std::shared_ptr<const void> owner, std::vector<IndexedBufferPixelShader> shaders, std::vector<std::string_view> depthOnly, PatchedVertexDigest patchedDigest, std::string_view unknownPixel, bool corpusInterface = false)
{
    return [read = std::move(read), owner = std::move(owner), shaders = std::move(shaders), depthOnly = std::move(depthOnly), patchedDigest = std::move(patchedDigest), unknownPixel, corpusInterface](const NativeDrawSubmission& submission, IndexedBufferDrawInputs& inputs, std::string& detail)
    {
        const auto form = submission.hook == NativeDrawHook::IndexedUpLowerer ? IndexedBufferForm::Particle : IndexedBufferForm::Scene;
        if (ReadIndexedBufferDrawInputs(submission, read, shaders, inputs, detail, form, depthOnly, patchedDigest, corpusInterface))
            return true;
        if (!detail.empty() || inputs.state.size() != 0x3500)
            return false;
        if (!inputs.pixelObject)
            detail = "scene_no_pixel_shader";
        else if (!inputs.vertexObject)
            detail = "scene_no_vertex_shader";
        else if (!inputs.pixelCode.empty() && inputs.pixelCode.size() % 4 == 0)
            detail = std::string(unknownPixel) + ": " + IndexedBufferMicrocodeWordDigest(inputs.pixelCode).substr(0, 16);
        return false;
    };
}

// The samples the particle plan took of a batch (native_particle_plan), which the families' build of it reads in
// place of guest memory: the record's shader reads, the index and vertex copies, and the query answers in the
// order asked. Every other read is live.
struct FrozenParticle
{
    const ParticleRecord*                                                                      record         = nullptr;
    bool                                                                                       identityFrozen = false;
    std::uint64_t                                                                              indexAddress = 0, indexSize = 0, vertexAddress = 0, vertexSize = 0;
    std::vector<std::uint8_t>                                                                  indices, vertices;
    std::optional<std::uint64_t>                                                               failedAddress;
    std::string                                                                                failure;
    std::vector<std::pair<std::array<std::uint32_t, 6>, std::optional<NativeResolvedTexture>>> answers;
    mutable bool                                                                               identity = false;
    mutable std::array<std::size_t, 2>                                                         served{};
    mutable std::size_t                                                                        asked = 0;
    mutable bool                                                                               moved = false;
};

thread_local const FrozenParticle* frozenParticle = nullptr;

ReadMemory frozenParticleReads(ReadMemory read)
{
    auto frozen = read;
    frozen.view = nullptr;
    frozen.shaderCache.reset();
    const auto held = [](std::uint64_t address, std::uint64_t size, bool physical) -> const std::vector<std::uint8_t>*
    {
        const auto* at = frozenParticle;
        if (!at)
            return nullptr;
        if (!physical && address == at->failedAddress && size == (address == at->indexAddress ? at->indexSize : at->vertexSize))
            throw std::runtime_error(at->failure);
        if (!physical && address == at->indexAddress && size == at->indexSize)
            return &at->indices;
        if (!physical && address == at->vertexAddress && size == at->vertexSize)
            return &at->vertices;
        if (!physical && (address == at->indexAddress || address == at->vertexAddress))
            at->moved = true;
        if (!at->record || (at->identity && !at->identityFrozen))
            return nullptr;
        const auto& reads   = (at->identity ? at->record->identity : at->record->shaders).reads;
        auto&       next    = at->served[at->identity ? 1 : 0];
        const auto  matches = [&](const GuestReadJournal::Read& entry)
        {
            return entry.address == address && entry.size == size && entry.physical == physical;
        };
        if (next < reads.size() && matches(reads[next]))
            return &reads[next++].bytes;
        const auto found = std::ranges::find_if(reads, matches);
        return found == reads.end() ? nullptr : &found->bytes;
    };
    static_cast<GuestMemoryRead&>(frozen) = [inner = static_cast<const GuestMemoryRead&>(read), held](std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (const auto* bytes = held(address, size, physical))
            return GuestBytes(std::vector<std::uint8_t>(*bytes));
        return inner(address, size, physical);
    };
    // Two slots of equal fetch words can be answered with different frame ids, so answers go by order, not words.
    frozen.resolvedTexture = [inner = read.resolvedTexture](const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark, NativeResolvedTextureMiss& miss) -> std::optional<NativeResolvedTexture>
    {
        if (const auto* at = frozenParticle)
        {
            if (at->asked < at->answers.size() && at->answers[at->asked].first == fetch)
                return at->answers[at->asked++].second;
            at->moved = true;
        }
        return inner ? inner(fetch, mark, miss) : std::nullopt;
    };
    return frozen;
}

void deliver(NativeDrawReplayRecipe& draw, NativeDrawReplayRecipe&& built)
{
    static_assert(std::is_nothrow_move_constructible_v<NativeDrawReplayRecipe>);
    std::destroy_at(&draw);
    std::construct_at(&draw, std::move(built));
}

} // namespace

std::vector<std::optional<NativeResolvedTexture>> SceneParticleFrozenAnswers(std::span<const std::pair<std::array<std::uint32_t, 6>, std::optional<NativeResolvedTexture>>> frozen,
                                                                             std::span<const std::array<std::uint32_t, 6>>                                                  asked)
{
    FrozenParticle particle;
    particle.answers.assign(frozen.begin(), frozen.end());
    const auto* const                                 was   = std::exchange(frozenParticle, &particle);
    const auto                                        reads = frozenParticleReads(ReadMemory{});
    std::vector<std::optional<NativeResolvedTexture>> answers;
    try
    {
        for (const auto& fetch : asked)
        {
            auto miss = NativeResolvedTextureMiss::Unmodeled;
            answers.push_back(reads.resolvedTexture(fetch, 0, miss));
        }
    }
    catch (...)
    {
        frozenParticle = was;
        throw;
    }
    frozenParticle = was;
    return answers;
}

NativeDrawFamily MakeSceneDrawFamily(ReadMemory read, std::shared_ptr<const SceneDrawCatalog> catalog)
{
    auto cache = std::make_shared<LeaderTextureCache>();
    auto build = std::make_shared<SceneBuildCache>(catalog);
    return MakeReaderDrawFamily<IndexedBufferDrawInputs>(sceneReader(std::move(read), catalog, ScenePixelShaders(*catalog), SceneDepthOnlyVertexShaders(*catalog), PatchedVertexDigest(ScenePatchedVertexDigest), "scene_catalog_pixel"),
                                                         [catalog, cache, build](const IndexedBufferDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
                                                         {
                                                             return BuildSceneDraw(inputs, *catalog, draw, detail, cache.get(), build.get());
                                                         });
}

namespace
{

ReadMemory objectSnapshot(const ReadMemory& read, const IndexedBufferDrawInputs& inputs)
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

} // namespace

namespace
{

constexpr std::uint64_t packLiveOptions(bool memo, std::uint32_t memoVerify, bool classify, bool fast, std::uint32_t fastVerify, bool admitFirst)
{
    return std::uint64_t(memo) | std::uint64_t(classify) << 1 | std::uint64_t(fast) << 2 | std::uint64_t(std::min(memoVerify, 0x7FFFFFFFU)) << 3 |
           std::uint64_t(std::min(fastVerify, 0x1FFFFFFFU)) << 34 | std::uint64_t(admitFirst) << 63;
}

constexpr std::uint64_t kDefaultLiveOptions = packLiveOptions(true, 0, false, true, 0, false);

std::atomic<std::uint64_t> liveMemoOptions{ kDefaultLiveOptions };
std::atomic<bool>          liveLeaderFast{ false };
// Counts each switch off, so a family that missed the off state of a quick off and on still drops its entries.
std::atomic<std::uint64_t>     liveLeaderOffs{ 0 };
std::atomic<std::uint64_t>     liveIdleSweeps{ 0 };
std::atomic<bool>              liveSightings{ false };
std::atomic<unsigned>          liveParticlePlan{ 0 };
std::mutex                     liveMemoMutex;
std::weak_ptr<SceneBuildCache> liveMemoCache;
// The newest particle-plan family's counters, held past the family so a report at close still reads them.
std::shared_ptr<const ParticleCounterBlock> liveParticleCounters;

} // namespace

std::uint64_t SceneDrawCoarseIdentity(const IndexedBufferDrawInputs& inputs)
{
    const auto code = [](std::span<const std::uint8_t> bytes)
    {
        return XXH3_64bits(bytes.data(), std::min<std::size_t>(bytes.size(), 64)) + bytes.size();
    };
    const std::array<std::uint64_t, 7> words{ inputs.arguments.caller,
                                              inputs.arguments.stride,
                                              inputs.primitive,
                                              inputs.indexCount,
                                              inputs.textureFetches.size(),
                                              code(inputs.vertexCode),
                                              code(inputs.pixelCode) };
    return XXH3_64bits(words.data(), sizeof(words));
}

std::string SceneDrawMissReport::Format(std::size_t top) const
{
    std::string text = std::format("    misses classified {} at {:.2f} us each: template found but not served {}, no earlier draw of the coarse identity {}, an earlier draw has an equal key {}, compared {}\n", classified, classified ? double(nanoseconds) / 1e3 / double(classified) : 0.0, notServed, noCoarse, identical, compared);
    for (const auto& reason : reasons)
        if (reason.count)
            text += std::format("      {:<34} {:7} (only difference in {})\n", reason.name, reason.count, reason.alone);
    const auto offsets = [&](const char* name, const std::vector<std::uint64_t>& words, std::size_t base)
    {
        std::vector<std::pair<std::uint64_t, std::size_t>> ranked;
        for (std::size_t i = 0; i < words.size(); ++i)
            if (words[i])
                ranked.emplace_back(words[i], base + i * 4);
        std::ranges::sort(ranked, [](const auto& a, const auto& b)
                          {
                              return a.first != b.first ? a.first > b.first : a.second < b.second;
                          });
        if (ranked.empty())
            return;
        text += std::format("      {} differing words ({} distinct), top {}:", name, ranked.size(), std::min(top, ranked.size()));
        for (std::size_t i = 0; i < ranked.size() && i < top; ++i)
            text += std::format(" {:#x}x{}", ranked[i].second, ranked[i].first);
        text += '\n';
    };
    offsets("state[0,0x780)", stateLowWords, 0);
    offsets("state[0x2580,0x3500)", stateHighWords, kConstantsEnd);
    return text;
}

const char* NativeRecipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    return recipeDifference(a, b);
}

const char* NativeParticleRecipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    return particleRecipeDifference(a, b);
}

std::array<std::uint32_t, 10> NativeIndexConversionControls(const NativeGameplayDrawView& view)
{
    return indexControls(view);
}

void RefreshNativeRecipeConstants(std::span<const std::uint8_t> state, NativeDrawReplayRecipe& native)
{
    constantFiles(state, {}, {}, native.vertexConstants, native.pixelConstants);
    refreshClipPlane(state, native);
}

void SetSceneCorpusDrawMemo(bool enabled, std::uint32_t verifyInterval, bool classifyMisses, bool fast, std::uint32_t fastVerifyInterval, bool keepFirstMiss)
{
    liveMemoOptions.store(packLiveOptions(enabled, verifyInterval, classifyMisses, fast, fastVerifyInterval, keepFirstMiss), std::memory_order_relaxed);
    SetUiDrawFast(enabled && fast, fastVerifyInterval);
}

void SetSceneCorpusLeaderFast(bool enabled)
{
    if (!enabled)
        liveLeaderOffs.fetch_add(1, std::memory_order_relaxed);
    liveLeaderFast.store(enabled, std::memory_order_relaxed);
}

void SetSceneCorpusLeaderRebind(bool enabled)
{
    liveLeaderRebind.store(enabled, std::memory_order_relaxed);
    // The store keeps companions only while this is on: one made by a build in flight when it goes off is not kept.
    LeaderContentStore().SetCompanions(enabled);
}

bool SceneCorpusLeaderRebind() noexcept
{
    return liveLeaderRebind.load(std::memory_order_relaxed);
}

void SetSceneCorpusLeaderRebindHook(SceneRebindHook hook)
{
    rebindHook.store(hook, std::memory_order_relaxed);
}

void SetSceneCorpusDrawMemoIdleSweeps(unsigned sweeps)
{
    auto word = liveIdleSweeps.load(std::memory_order_relaxed);
    while (!liveIdleSweeps.compare_exchange_weak(word, (word & ~std::uint64_t(0xFFFFFFFFU)) | sweeps, std::memory_order_relaxed))
    {
    }
}

void SetSceneCorpusDrawMemoProvenIdleSweeps(unsigned sweeps)
{
    auto word = liveIdleSweeps.load(std::memory_order_relaxed);
    while (!liveIdleSweeps.compare_exchange_weak(word, (word & 0xFFFFFFFFU) | std::uint64_t(sweeps) << 32, std::memory_order_relaxed))
    {
    }
}

void SetSceneCorpusDrawMemoSightings(bool enabled)
{
    liveSightings.store(enabled, std::memory_order_relaxed);
}

void SetSceneCorpusParticlePlan(bool enabled, bool compare)
{
    liveParticlePlan.store((enabled ? 1U : 0U) | (enabled && compare ? 2U : 0U), std::memory_order_relaxed);
}

SceneParticlePlanCounters SceneCorpusParticlePlanCounters()
{
    // Copy the counter handle under liveMemoMutex, then read it without the cache lock.
    std::shared_ptr<const ParticleCounterBlock> block;
    {
        std::lock_guard lock(liveMemoMutex);
        block = liveParticleCounters;
    }
    return block ? block->Snapshot() : SceneParticlePlanCounters{};
}

void SetSceneParticleHook(SceneParticleHook hook) noexcept
{
    particleHook.store(hook, std::memory_order_relaxed);
}

void SetSceneParticleReferenceSeam(SceneParticleReferenceSeam seam) noexcept
{
    particleReferenceSeam.store(seam, std::memory_order_relaxed);
}

void SetSceneCorpusDrawMemoBytesSeam(std::size_t bytes, std::size_t particleBytes) noexcept
{
    drawMemoBytesSeam.store(bytes, std::memory_order_relaxed);
    particleMemoBytesSeam.store(particleBytes, std::memory_order_relaxed);
}

std::string FormatDrawMemoSightings(const SceneDrawMemoCounters& after, const SceneDrawMemoCounters& earlier)
{
    const bool restarted = after.misses < earlier.misses || after.hits < earlier.hits || after.evictions < earlier.evictions || after.clearedTemplates < earlier.clearedTemplates;
    const auto before    = restarted ? SceneDrawMemoCounters{} : earlier;
    const auto d         = [](std::uint64_t later, std::uint64_t base)
    {
        return later < base ? later : later - base;
    };
    // The table sizes are the latest reading's, not a difference. over_budget is always 0; it stays for
    // the readers of these lines.
    return std::format(" hits={} misses={} stores={} miss_first={} miss_second={} miss_evicted_idle={} miss_evicted_clear={} miss_unserved={} miss_refused={} evictions_idle={} evictions_clear={} over_budget=0"
                       " miss_evicted_idle_age_8={} miss_evicted_idle_age_32={} miss_evicted_idle_age_64={} miss_evicted_idle_age_128={} miss_evicted_idle_age_more={} templates={} memo_mb={:.1f} fast_entries={}",
                       d(after.hits, before.hits),
                       d(after.misses, before.misses),
                       d(after.stores, before.stores),
                       d(after.missFirst, before.missFirst),
                       d(after.missSecond, before.missSecond),
                       d(after.missEvictedIdle, before.missEvictedIdle),
                       d(after.missEvictedClear, before.missEvictedClear),
                       d(after.missUnserved, before.missUnserved),
                       d(after.missRefused, before.missRefused),
                       d(after.evictions, before.evictions),
                       d(after.clearedTemplates, before.clearedTemplates),
                       d(after.missEvictedIdleAge8, before.missEvictedIdleAge8),
                       d(after.missEvictedIdleAge32, before.missEvictedIdleAge32),
                       d(after.missEvictedIdleAge64, before.missEvictedIdleAge64),
                       d(after.missEvictedIdleAge128, before.missEvictedIdleAge128),
                       d(after.missEvictedIdleAgeMore, before.missEvictedIdleAgeMore),
                       after.templates,
                       double(after.memoBytes) / double(1 << 20),
                       after.fastEntries);
}

SceneDrawMissReport SceneCorpusDrawMissReport(bool reset)
{
    std::shared_ptr<SceneBuildCache> cache;
    {
        std::lock_guard lock(liveMemoMutex);
        cache = liveMemoCache.lock();
    }
    return cache ? cache->MissReport(reset) : SceneDrawMissReport{};
}

SceneDrawFastCounters SceneCorpusDrawFastCounters(bool reset)
{
    std::shared_ptr<SceneBuildCache> cache;
    {
        std::lock_guard lock(liveMemoMutex);
        cache = liveMemoCache.lock();
    }
    return cache ? cache->FastCounters(reset) : SceneDrawFastCounters{};
}

std::string FormatRebindFaults(const LeaderFastCounters& now, const LeaderFastCounters& was)
{
    std::string text;
    for (std::size_t i = 0; i < kRebindFaultCount; ++i)
        if (const auto count = now.rebindFaults[i] - was.rebindFaults[i])
            text += std::format("{}{}:{}", text.empty() ? " rebind_why=" : ",", kRebindFaultNames[i], count);
    if (const auto lookups = now.rebindNearestLookups - was.rebindNearestLookups)
    {
        text += std::format(" rebind_near=lookups:{}", lookups);
        for (std::size_t i = 0; i < kRebindKeyFieldCount; ++i)
            text += std::format(",{}:{}", kRebindKeyFieldNames[i], now.rebindNearest[i] - was.rebindNearest[i]);
    }
    return text;
}

LeaderFastCounters SceneCorpusLeaderFastCounters()
{
    std::shared_ptr<SceneBuildCache> cache;
    {
        std::lock_guard lock(liveMemoMutex);
        cache = liveMemoCache.lock();
    }
    if (!cache)
        return {};
    auto  lock       = SceneBuildCacheAccess::Lock(*cache);
    auto& state      = SceneBuildCacheAccess::State(*cache);
    auto  counters   = state.fastCounters.leader;
    counters.entries = state.fast.Leaders();
    return counters;
}

void SetSceneCorpusDrawFastStages(SceneDrawFastStages* sink)
{
    std::shared_ptr<SceneBuildCache> cache;
    {
        std::lock_guard lock(liveMemoMutex);
        cache = liveMemoCache.lock();
    }
    if (!cache)
        return;
    auto lock                                       = SceneBuildCacheAccess::Lock(*cache);
    SceneBuildCacheAccess::State(*cache).fastStages = sink;
}

SceneDrawMemoCounters SceneCorpusDrawMemoCounters()
{
    std::shared_ptr<SceneBuildCache> cache;
    {
        std::lock_guard lock(liveMemoMutex);
        cache = liveMemoCache.lock();
    }
    return cache ? cache->DrawMemoCounters() : SceneDrawMemoCounters{};
}

namespace
{

// The leader, scene mesh and scene menu families read such a draw in full before they decline it, so the fast table
// leaves it to them. Every other scene draw is declined early by each earlier family, on the hook, caller,
// keyed shadow words and the pixel stage's word digest alone.
std::vector<bool> earlierPixelStages(const NativeCorpusPack& pack, const std::vector<IndexedBufferPixelShader>& scene)
{
    std::vector<bool> excluded(scene.size(), false);
    const auto*       leader = pack.FindFamily("leader");
    if (!leader)
        return excluded;
    try
    {
        auto earlier = LeaderCorpusPixelShaders(pack, *leader);
        earlier.push_back({ kSceneMeshPixelWordDigest, 0 });
        earlier.push_back({ kSceneMenuPixelWordDigest, 0 });
        for (const auto& shader : earlier)
            for (std::size_t i = 0; i < scene.size(); ++i)
                if (scene[i].wordDigest == shader.wordDigest)
                    excluded[i] = true;
    }
    catch (const std::exception&)
    {
        excluded.assign(scene.size(), true);
    }
    return excluded;
}

} // namespace

struct SceneCorpusFamily::Impl
{
    ReadMemory                              read;
    std::shared_ptr<const NativeCorpusPack> pack;
    NativeCorpusFamily                      family;
    SceneReader                             reader;
    std::shared_ptr<LeaderTextureCache>     cache;
    std::shared_ptr<SceneBuildCache>        build;
    std::vector<bool>                       excluded;
    std::atomic<std::uint64_t>              applied{ kDefaultLiveOptions };
    std::atomic<bool>                       appliedLeaderFast{ false };
    std::atomic<std::uint64_t>              appliedLeaderOffs{ 0 };
    std::atomic<std::uint64_t>              appliedIdleSweeps{ 0 };
    bool                                    particle = false;
    ReadMemory                              frozenRead;
    SceneReader                             frozenReader;
    std::shared_ptr<ParticleCounterBlock>   particleCounters;
    static constexpr std::size_t            kUnvouched = ~std::size_t(0);
    std::atomic<std::size_t>                vouched{ kUnvouched };

    bool Pending() const noexcept
    {
        return liveLeaderOffs.load(std::memory_order_relaxed) != appliedLeaderOffs.load(std::memory_order_relaxed) ||
               liveLeaderFast.load(std::memory_order_relaxed) != appliedLeaderFast.load(std::memory_order_relaxed) ||
               liveIdleSweeps.load(std::memory_order_relaxed) != appliedIdleSweeps.load(std::memory_order_relaxed) || liveMemoOptions.load(std::memory_order_relaxed) != applied.load(std::memory_order_relaxed);
    }

    void Apply()
    {
        const auto offs = liveLeaderOffs.load(std::memory_order_relaxed);
        if (offs != appliedLeaderOffs.load(std::memory_order_relaxed))
        {
            build->SetLeaderFast(false);
            appliedLeaderFast.store(false, std::memory_order_relaxed);
            appliedLeaderOffs.store(offs, std::memory_order_relaxed);
        }
        const auto leader = liveLeaderFast.load(std::memory_order_relaxed);
        if (leader != appliedLeaderFast.load(std::memory_order_relaxed))
        {
            build->SetLeaderFast(leader);
            appliedLeaderFast.store(leader, std::memory_order_relaxed);
        }
        const auto idle = liveIdleSweeps.load(std::memory_order_relaxed);
        if (idle != appliedIdleSweeps.load(std::memory_order_relaxed))
        {
            build->SetDrawMemoIdleSweeps(static_cast<unsigned>(idle));
            build->SetDrawMemoProvenIdleSweeps(static_cast<unsigned>(idle >> 32));
            appliedIdleSweeps.store(idle, std::memory_order_relaxed);
        }
        const auto options = liveMemoOptions.load(std::memory_order_relaxed);
        if (options == applied.load(std::memory_order_relaxed))
            return;
        build->SetDrawMemo(options & 1);
        build->SetMissClassifier(options >> 1 & 1);
        build->SetDrawMemoVerifyInterval(static_cast<std::uint32_t>(options >> 3 & 0x7FFFFFFFU));
        build->SetFastPath(options >> 2 & 1, static_cast<std::uint32_t>(options >> 34 & 0x1FFFFFFFU));
        build->SetDrawMemoAdmission(!(options >> 63));
        applied.store(options, std::memory_order_relaxed);
    }
};

SceneCorpusFamily::SceneCorpusFamily(std::shared_ptr<Impl> impl)
: impl(std::move(impl))
{
}

namespace
{

enum class ParticleServe
{
    Served,
    Verify,
    Refused,
    Miss,
    Busy,
};

ParticleServe serveParticle(SceneCorpusFamily::Impl& impl, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail);

extern thread_local bool verifyingClaimed;

template <bool Plan>
NativeDrawFamilyResult familyBuild(SceneCorpusFamily::Impl& impl, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
{
    impl.Apply();
    const auto              epoch = GuestShaderEpoch();
    IndexedBufferDrawInputs inputs;

    struct Recycle
    {
        IndexedBufferDrawInputs& inputs;

        ~Recycle()
        {
            ReturnDrawInputs(std::move(inputs));
        }
    } recycle{ inputs };

    std::optional<ShadowReadScope> own;
    if (!ShadowReadScope::Current())
        own.emplace();
    if (!impl.reader(submission, inputs, detail))
    {
        noteFate(detail.empty() ? SceneDrawFastAudit::Fate::ReaderDeclined : SceneDrawFastAudit::Fate::ReaderRefused);
        return detail.empty() ? NativeDrawFamilyResult::NotMine : NativeDrawFamilyResult::Refused;
    }
    // The identity is read as the guest holds the VS, through the object
    // pair of this draw's own snapshot: the live shadow may already
    // serve another draw.
    const auto           snapshot = objectSnapshot(impl.read, inputs);
    CorpusVertexIdentity identity;
    if (!ReadCorpusVertexIdentity(inputs.arguments.graphics, snapshot, identity, detail))
    {
        noteFate(SceneDrawFastAudit::Fate::IdentityRefused);
        return NativeDrawFamilyResult::Refused;
    }
    NativeDrawReplayRecipe built;
    const FastRecording    note{ &submission, &impl.read, &impl.excluded, epoch };
    bool                   ok = false;
    if constexpr (Plan)
        ok = buildSceneCorpusDraw<true>(inputs, identity, *impl.pack, impl.family, built, detail, impl.cache.get(), impl.build.get(), impl.vouched.load(std::memory_order_relaxed) == SceneCorpusFamily::Impl::kUnvouched ? nullptr : &note, PlanBuild{ submission.deferral != nullptr });
    else
        ok = buildSceneCorpusDraw(inputs, identity, *impl.pack, impl.family, built, detail, impl.cache.get(), impl.build.get(), impl.vouched.load(std::memory_order_relaxed) == SceneCorpusFamily::Impl::kUnvouched ? nullptr : &note);
    if (!ok)
    {
        if (detail.empty())
            detail = "scene_recipe_rejected";
        return NativeDrawFamilyResult::Refused;
    }
    deliver(draw, std::move(built));
    return NativeDrawFamilyResult::Built;
}

} // namespace

NativeDrawFamilyResult SceneCorpusFamily::operator()(const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail) const
{
    if (impl->particle && submission.hook == NativeDrawHook::IndexedUpLowerer && submission.caller == kParticleDrawCaller) [[unlikely]]
        switch (serveParticle(*impl, submission, draw, detail))
        {
            case ParticleServe::Served:
                return NativeDrawFamilyResult::Built;
            case ParticleServe::Refused:
                return NativeDrawFamilyResult::Refused;
            case ParticleServe::Verify:
            {
                // The families' result for the same batch is the answer, as for a verified scene hit. Judged as no
                // claimed hit, with the thread's flag left as the plan-off batch leaves it.
                NativeDrawReplayRecipe built;
                std::string            builtDetail;
                const auto             result  = familyBuild<true>(*impl, submission, built, builtDetail);
                const bool             claimed = std::exchange(verifyingClaimed, false);
                Judge(draw, detail, built, builtDetail, result == NativeDrawFamilyResult::Built);
                verifyingClaimed = claimed;
                deliver(draw, std::move(built));
                detail = std::move(builtDetail);
                return result;
            }
            case ParticleServe::Miss:
                return familyBuild<true>(*impl, submission, draw, detail);
            case ParticleServe::Busy:
                break;
        }
    return familyBuild<false>(*impl, submission, draw, detail);
}

namespace
{

struct LookupAudit
{
    SceneBuildCacheState& state;
    const FastKey*        key;
    bool                  keyed = false;
    const std::uint64_t   hits, noEntry, keyBytes;

    LookupAudit(SceneBuildCacheState& state, const FastKey* key)
    : state(state)
    , key(key)
    , hits(state.fastCounters.hits)
    , noEntry(state.fastCounters.noEntry)
    , keyBytes(state.fastCounters.keyBytes)
    {
    }

    ~LookupAudit()
    {
        if (!state.classify)
            return;
        const auto& counters = state.fastCounters;
        const bool  served   = counters.hits != hits;
        const auto  cause    = counters.noEntry != noEntry ? 0 : counters.keyBytes != keyBytes ? 1
                                                                                               : 2;
        auto        why      = SceneDrawFastAudit::Why::Present;
        if (keyed)
            why = state.trail.Observe(*key, state.lastFrame, cause == 0);
        fastFate = {};
        if (served)
            return;
        fastFate.open  = true;
        fastFate.cause = std::size_t(cause);
        fastFate.why   = why;
    }
};

class FastLap
{
public:
    explicit FastLap(const SceneDrawFastStages* sink)
    : active(sink != nullptr)
    {
        if (active)
            last = std::chrono::steady_clock::now();
    }

    void operator()(std::uint64_t SceneDrawFastStages::* stage)
    {
        if (!active)
            return;
        const auto now = std::chrono::steady_clock::now();
        laps.*stage += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
        last = now;
    }

    void Add(SceneDrawFastStages& sink) const
    {
        sink.hits += 1;
        sink.key += laps.key;
        sink.checks += laps.checks;
        sink.slots += laps.slots;
        sink.serve += laps.serve;
        sink.views += laps.views;
        sink.copy += laps.copy;
        sink.finish += laps.finish;
    }

    bool Active() const
    {
        return active;
    }

private:
    bool                                  active;
    std::chrono::steady_clock::time_point last;
    SceneDrawFastStages                   laps;
};

} // namespace

void SceneCorpusFamily::Vouch(std::size_t earlier) const
{
    impl->vouched.store(earlier, std::memory_order_relaxed);
}

std::optional<std::size_t> SceneCorpusFamily::Vouched() const
{
    const auto earlier = impl->vouched.load(std::memory_order_relaxed);
    return earlier == Impl::kUnvouched ? std::nullopt : std::optional<std::size_t>(earlier);
}

namespace
{

thread_local bool verifyingClaimed = false;

struct LeaderTally
{
    enum class Result
    {
        Other,
        NoEntry,
        KeyBytes,
        Stamp,
        Hit,
        SceneHit
    };

    SceneDrawFastCounters& counters;
    const bool             on;
    Result                 result  = Result::Other;
    bool                   rebound = false;

    LeaderTally(SceneDrawFastCounters& counters, bool on)
    : counters(counters)
    , on(on)
    {
    }

    ~LeaderTally()
    {
        if (!on)
            return;
        auto& leader = counters.leader;
        ++leader.lookups;
        switch (result)
        {
            case Result::NoEntry:
                ++leader.noEntry;
                break;
            case Result::KeyBytes:
                ++leader.keyBytes;
                break;
            case Result::Stamp:
                ++leader.stamp;
                break;
            case Result::Hit:
                ++leader.hits;
                leader.rebound += rebound;
                break;
            case Result::SceneHit:
                ++leader.sceneHits;
                break;
            case Result::Other:
                ++leader.otherMisses;
                break;
        }
    }
};

void noteRepeat(NativeDrawRepeatOutcome outcome, const FastKey* key, std::uint64_t serial, const SceneBuildCacheState* table, std::uint64_t cache) noexcept
{
    auto& slot = nativeDrawRepeatSlot;
    if (!slot.wanted) [[likely]]
        return;
    auto& answer      = slot.answer;
    answer.outcome    = outcome;
    answer.serial     = serial;
    answer.version    = table ? table->fastVersion : 0;
    answer.nextSerial = table ? table->fast.NextSerial() : 0;
    answer.cache      = cache;
    answer.hash       = key ? key->hash : 0;
    if (key)
    {
        answer.lookup = key->lookup;
        answer.header = key->header;
    }
}

bool keyRepeat(const NativeDrawRepeatQuery& query, NativeDrawRepeatAnswer& answer, FastKey& key)
{
    if (query.hook != NativeDrawHook::IndexedBuffer || !sceneCaller(query.caller))
    {
        answer.outcome = NativeDrawRepeatOutcome::NotScene;
        return false;
    }
    if (query.shadow.size() != kStateBytes || query.header.size() != kFastIndexHeaderBytes)
    {
        answer.outcome = NativeDrawRepeatOutcome::Ineligible;
        return false;
    }
    makeFastKeyOf({ query.caller, query.arguments[0], query.arguments[1], query.arguments[2], query.arguments[3], query.arguments[4] }, query.shadow, query.header, key);
    answer.hash   = key.hash;
    answer.lookup = key.lookup;
    answer.header = key.header;
    return true;
}

void identifyRepeatIn(SceneBuildCache& build, const NativeDrawRepeatQuery& query, const FastKey& key, NativeDrawRepeatAnswer& answer)
{
    answer.cache = build.Id();
    // A thread that holds the table while it waits for this one must not wait on it in turn.
    auto lock = SceneBuildCacheAccess::TryLock(build);
    if (!lock.owns_lock())
    {
        answer.outcome = NativeDrawRepeatOutcome::Busy;
        return;
    }
    const auto& state = SceneBuildCacheAccess::State(build);
    answer.version    = state.fastVersion;
    answer.nextSerial = state.fast.NextSerial();
    if (!state.drawMemoOn || !state.fastOn)
    {
        answer.outcome = NativeDrawRepeatOutcome::Unavailable;
        return;
    }
    if (query.serial)
        answer.held = NativeDrawRepeatHeld::Absent;
    const auto* const bucket = state.fast.Find(key.hash);
    if (!bucket)
    {
        answer.outcome = NativeDrawRepeatOutcome::NoBucket;
        return;
    }
    answer.outcome = NativeDrawRepeatOutcome::NoEntry;
    for (const auto& candidate : *bucket)
    {
        const bool matches = candidate->Matches(key, query.shadow);
        if (matches && answer.outcome != NativeDrawRepeatOutcome::Matched)
        {
            answer.outcome = NativeDrawRepeatOutcome::Matched;
            answer.serial  = candidate->serial;
        }
        if (query.serial && candidate->serial == query.serial)
            answer.held = matches ? NativeDrawRepeatHeld::Matches : NativeDrawRepeatHeld::Differs;
    }
}

bool stampsCurrent(const FastEntry& entry)
{
    return std::ranges::all_of(entry.stamps, [](const GuestResourceStamp& stamp)
                               {
                                   return stamp.Current();
                               });
}

bool entryStale(const FastEntry& entry, const NativeCorpusPack& pack)
{
    return entry.generation != pack.generation() || entry.stages != pack.PreparedVertexStages().data() || (entry.leader && entry.rounding != FloatRoundingMode());
}

using ResolvedSlots = std::array<std::optional<NativeResolvedTexture>, 32>;

enum class SlotAsk : std::uint8_t
{
    Same,
    Pattern,
    Table,
    Stamp,
    Epoch,
};

// Release the table lock while queries can wait on the assembler. Recheck the entry after relocking.
SlotAsk askSlots(std::unique_lock<std::mutex>& lock, SceneBuildCacheState& state, const FastEntry& entry, const FastRecord& record, const NativeCorpusPack& pack, const ReadMemory& read, std::uint64_t operationMark, std::span<const std::uint8_t> shadow, ResolvedSlots& resolved, bool lane)
{
    struct Asked
    {
        std::uint32_t                slot;
        bool                         present;
        std::array<std::uint32_t, 6> words, fetch;
    };

    std::array<Asked, 32> asked;
    std::size_t           count = 0;
    for (const auto& slot : entry.slots)
    {
        auto& item   = asked[count++];
        item.slot    = slot.slot;
        item.present = slot.present;
        item.words   = slot.words;
        for (std::size_t i = 0; i < item.fetch.size(); ++i)
            item.fetch[i] = word(shadow, 0x480 + slot.slot * 24 + i * 4);
    }
    const auto version = state.fastVersion;
    lock.unlock();
    bool       same   = true;
    const bool direct = lane && read.resolvedTexture && read.resolvedTexture.HasDirect();
    try
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& item   = asked[i];
            auto        miss   = NativeResolvedTextureMiss::Unmodeled;
            auto        answer = !read.resolvedTexture ? std::nullopt : direct ? read.resolvedTexture.CallDirect(item.fetch, operationMark, miss)
                                                                               : read.resolvedTexture(item.fetch, operationMark, miss);
            if (answer.has_value() != item.present || (answer && (resolvedWords(*answer) != item.words || !answer->frameTextureId)))
            {
                same = false;
                break;
            }
            resolved[item.slot] = std::move(answer);
        }
    }
    catch (...)
    {
        lock.lock();
        throw;
    }
    lock.lock();
    if (!same)
        return SlotAsk::Pattern;
    if (state.fastVersion != version)
        return SlotAsk::Table;
    // What the queries did may have changed a mirrored byte or a shader: the reader reads them after the
    // queries it makes, so a change reported meanwhile is left to it.
    if (entryStale(entry, pack))
        return SlotAsk::Table;
    if (!stampsCurrent(entry))
        return SlotAsk::Stamp;
    if (record.hooks != GuestShaderEpoch())
        return SlotAsk::Epoch;
    return SlotAsk::Same;
}

class QueryNoted
{
public:
    QueryNoted(bool on, SceneQueryNotes& taken) noexcept
    : on(on)
    , taken(taken)
    {
        if (on)
        {
            auto& notes = CurrentSceneQueryNotes();
            notes       = {};
            notes.armed = true;
        }
    }

    ~QueryNoted()
    {
        if (!on)
            return;
        auto& notes = CurrentSceneQueryNotes();
        taken       = notes;
        notes       = {};
    }

    QueryNoted(const QueryNoted&)            = delete;
    QueryNoted& operator=(const QueryNoted&) = delete;

private:
    bool             on;
    SceneQueryNotes& taken;
};

bool memoFetchHolds(const FastLaneMemo& memo, std::span<const std::uint8_t> shadow)
{
    for (const auto& answer : memo.answers)
        for (std::size_t i = 0; i < answer.fetch.size(); ++i)
            if (answer.fetch[i] != word(shadow, 0x480 + answer.slot * 24 + i * 4))
                return false;
    return true;
}

std::size_t slotBucketOf(std::span<const std::uint8_t> shadow, std::uint32_t slot)
{
    return SceneInputBucketOf(word(shadow, 0x480 + slot * 24 + 4) & 0x1FFFF000U);
}

// Whether every bucket word `memo` asked under is what it was before its queries ran. Each was quiet then, so a
// word equal now was quiet at this load too, and no mutation of its bucket began or finished since.
bool memoBucketsHold(const FastLaneMemo& memo) noexcept
{
    for (const auto& answer : memo.answers)
        if (SceneInputBucketWord(answer.bucket) != answer.word)
            return false;
    return true;
}

SceneLaneMovedBy movedByOf(const FastLaneMemo& memo, std::uint64_t seen) noexcept
{
    if (!SceneInputQuiet(seen) || !memo.epoch)
        return SceneLaneMovedBy::Busy;
    if (SceneInputEpoch() != memo.epoch)
        return SceneLaneMovedBy::Device;
    bool busy = false, collided = false;
    for (const auto& answer : memo.answers)
        if (const auto now = SceneInputBucketWord(answer.bucket); now != answer.word)
        {
            if (!SceneInputQuiet(now))
                busy = true;
            else if (SceneInputBucketHeld(answer.bucket, answer.fetch[1] & 0x1FFFF000U))
                return SceneLaneMovedBy::Surface;
            else
                collided = true;
        }
    return busy || !collided ? SceneLaneMovedBy::Busy : SceneLaneMovedBy::Collision;
}

class ShadowRaceProbe
{
public:
    void Arm(std::span<const std::uint8_t> shadow, std::span<const std::uint8_t> header) noexcept
    {
        auto& copy = Copy();
        std::memcpy(copy.shadow.data(), shadow.data(), kStateBytes);
        maskHeader(header, copy.header);
        armed = true;
    }

    void Compare(const FastEntry& entry, std::span<const std::uint8_t> shadow, std::span<const std::uint8_t> header) noexcept
    {
        if (!armed)
            return;
        armed                                                    = false;
        const auto&                                         copy = Copy();
        std::array<ShadowRaceChange, kShadowRaceClassCount> found;
        const auto                                          note = [&](ShadowRaceClass kind, std::size_t offset, std::uint32_t before, std::uint32_t after)
        {
            auto& change = found[static_cast<std::size_t>(kind)];
            if (!change.changed)
                change = { true, static_cast<std::uint32_t>(offset), before, after };
        };
        for (std::size_t at = 0; at < kStateBytes; at += 8)
        {
            std::uint64_t held, live;
            std::memcpy(&held, copy.shadow.data() + at, 8);
            std::memcpy(&live, shadow.data() + at, 8);
            if (held == live)
                continue;
            for (std::size_t offset = at; offset < at + 8; offset += 4)
            {
                const auto before = be32(copy.shadow.data() + offset), after = be32(shadow.data() + offset);
                if (before == after)
                    continue;
                if (offset < 16)
                    note(ShadowRaceClass::Masks, offset, before, after);
                if (offset >= kSceneFloatConstantWords.begin && offset < kSceneFloatConstantWords.end)
                    note(ShadowRaceClass::Constants, offset, before, after);
                if (offset >= kSceneClipPlaneWords.begin && offset < kSceneClipPlaneWords.end)
                    note(ShadowRaceClass::Clip, offset, before, after);
                std::uint8_t value = 0;
                if (entry.words.ByteAt(offset, value))
                    note(ShadowRaceClass::Key, offset, before, after);
                for (const auto& slot : entry.slots)
                    if (offset >= 0x480 + slot.slot * 24 && offset < 0x480 + slot.slot * 24 + 24)
                        note(ShadowRaceClass::Fetch, offset, before, after);
            }
        }
        std::array<std::uint8_t, kFastIndexHeaderBytes> masked;
        maskHeader(header, masked);
        for (std::size_t offset = 0; offset < kFastIndexHeaderBytes; offset += 4)
            if (std::memcmp(masked.data() + offset, copy.header.data() + offset, 4) != 0)
            {
                note(ShadowRaceClass::Header, offset, be32(copy.header.data() + offset), be32(masked.data() + offset));
                break;
            }
        NoteShadowRaceProbe(found);
    }

private:
    struct Held
    {
        std::array<std::uint8_t, kStateBytes>           shadow;
        std::array<std::uint8_t, kFastIndexHeaderBytes> header;
    };

    static Held& Copy() noexcept
    {
        static thread_local Held held;
        return held;
    }

    static std::uint32_t be32(const std::uint8_t* at) noexcept
    {
        return (std::uint32_t(at[0]) << 24) | (std::uint32_t(at[1]) << 16) | (std::uint32_t(at[2]) << 8) | at[3];
    }

    static void maskHeader(std::span<const std::uint8_t> header, std::array<std::uint8_t, kFastIndexHeaderBytes>& out) noexcept
    {
        std::memcpy(out.data(), header.data(), kFastIndexHeaderBytes);
        std::memset(out.data() + kFastHeaderUnreadBegin, 0, kFastHeaderUnreadEnd - kFastHeaderUnreadBegin);
    }

    bool armed = false;
};

void stageFastHit(const FastEntry& entry, std::span<const std::uint8_t> shadow, const ResolvedSlots& resolved, std::uint32_t graphics)
{
    auto&      hit  = StageNativeDrawHit();
    const auto root = CurrentNativeDrawRoot();
    CaptureHit(entry.plan, shadow, resolved, hit.block, root.hitDelta ? &root.hitDelta->producer : nullptr, graphics);
    hit.delta = root.hitDelta;
    PublishNativeDrawHit();
}

SuccessorHint successorHint(const FastEntry& entry)
{
    SuccessorHint hint;
    hint.entry  = reinterpret_cast<std::uintptr_t>(&entry);
    hint.serial = entry.serial;
    hint.AddLines(&entry, 2);
    hint.Add(entry.words.Runs().data());
    hint.AddLines(entry.words.Held().data(), 3);
    if (const auto* const held = entry.drawTemplate)
    {
        hint.Add(&held->facts);
        hint.Add(&held->idle);
    }
    hint.Add(entry.record.get());
    hint.Add(entry.plan.get());
    return hint;
}

// The previous entry is one the table holds (it forgets an entry as it removes it); the predicted entry is
// never reached through its address, which may be freed.
SuccessorOutcome noteSuccessor(SceneBuildCacheState& state, FastEntry& entry)
{
    auto outcome = SuccessorOutcome::None;
    if (FastEntry* const previous = state.fast.LastServed())
    {
        auto&      hint    = previous->successor;
        const auto address = reinterpret_cast<std::uintptr_t>(&entry);
        const bool same    = hint.entry == address && hint.serial == entry.serial;
        if (hint.entry)
            outcome = same ? SuccessorOutcome::Hit : SuccessorOutcome::Miss;
        if (!same)
            hint = successorHint(entry);
    }
    state.fast.Served(&entry);
    entry.successor.Issue();
    return outcome;
}

bool tallyFastHit(SceneBuildCacheState& state, FastTable::Bucket& bucket, FastEntry& entry, bool deferral)
{
    auto& counters     = state.fastCounters;
    auto& drawTemplate = *entry.drawTemplate;
    drawTemplate.idle  = 0;
    if (state.provenIdleSweeps)
        drawTemplate.proven = true;
    state.TouchGeometry(drawTemplate);
    state.fast.Touch(bucket, &entry);
    ++counters.hits;
    if (deferral)
        ++counters.deferredHits;
    const bool verify = state.fastVerify && ++state.fastHitsSeen % state.fastVerify == 0;
    verifyingClaimed  = verify && entry.leader;
    return verify;
}

bool commitFastHit(SceneBuildCacheState& state, FastTable::Bucket& bucket, FastEntry& entry, bool deferral)
{
    const bool verify = tallyFastHit(state, bucket, entry, deferral);
    if (!verify)
        state.Sweep(entry.drawTemplate);
    return verify;
}

enum class RebindWhy : std::uint8_t
{
    Accepted,
    Declaration,
    Size,
    Other,
};

constexpr std::array<const char*, 6> kScalarNames{ "caller", "r3", "r4", "r5", "r6", "r7" };

struct RebindDetail
{
    RebindFault   fault = RebindFault::Count;
    std::uint32_t where = 0;
    std::uint64_t had = 0, now = 0, at = 0;
};

std::string describeRebind(const RebindDetail& detail)
{
    const auto values = std::format("the companion's {:#x}, the draw's {:#x}", detail.had, detail.now);
    switch (detail.fault)
    {
        case RebindFault::CheckPack:
            return std::format("pack {}: {}", detail.where ? "stages" : "generation", values);
        case RebindFault::CheckRounding:
            return "rounding mode: " + values;
        case RebindFault::CheckScalar:
            return std::format("scalar {}: {}", detail.where < 6 ? kScalarNames[detail.where] : "?", values);
        case RebindFault::CheckHeader:
            return std::format("index header +{}: {}", detail.where, values);
        case RebindFault::CheckWord:
            return std::format("shadow word {:#x}: {}", detail.where, values);
        case RebindFault::CheckFetch:
            return "stream 0 fetch type byte: " + values;
        case RebindFault::CheckStamp:
            return std::format("texture stamp {}: {}", detail.where, values);
        case RebindFault::CheckHolds:
        {
            static constexpr std::array<const char*, 4> kinds{ "no record or view", "shader read at", "pixel constant bits of stage", "listed stage" };
            return std::format("hold {} {:#x}: {}", kinds[std::min<std::size_t>(detail.where, 3)], detail.at, values);
        }
        default:
            return "?";
    }
}

RebindWhy rebindCheck(const RebindKept& kept, const NativeCorpusPack& pack, const FastKey& key, std::span<const std::uint8_t> shadow, std::span<const std::uint8_t> header, RebindDetail* detail = nullptr)
{
    const auto fail = [&](RebindWhy why, RebindFault fault, std::uint32_t where, std::uint64_t had, std::uint64_t now)
    {
        if (detail)
            *detail = { fault, where, had, now };
        return why;
    };
    if (kept.generation != pack.generation())
        return fail(RebindWhy::Other, RebindFault::CheckPack, 0, std::uint32_t(kept.generation), std::uint32_t(pack.generation()));
    if (kept.stages != pack.PreparedVertexStages().data())
        return fail(RebindWhy::Other, RebindFault::CheckPack, 1, 0, 0);
    if (kept.rounding != FloatRoundingMode())
        return fail(RebindWhy::Other, RebindFault::CheckRounding, 0, kept.rounding, FloatRoundingMode());
    for (std::size_t i = 0; i < kept.scalars.size(); ++i)
        if (kept.scalars[i] != key.scalars[i])
            return fail(RebindWhy::Other, RebindFault::CheckScalar, std::uint32_t(i), kept.scalars[i], key.scalars[i]);
    const std::span<const std::uint8_t> held(kept.header);
    for (std::size_t offset = 0; offset < kFastIndexHeaderBytes; offset += 4)
        if ((offset < 24 || offset == 28) && std::memcmp(held.data() + offset, offset == 28 ? header.data() + offset : key.header.data() + offset, 4) != 0)
            return fail(RebindWhy::Size, RebindFault::CheckHeader, std::uint32_t(offset), word(held, offset), word(offset == 28 ? header : std::span<const std::uint8_t>(key.header), offset));
    if (const auto difference = kept.words.FirstDifference(shadow, kRebindWords); difference != ShadowWords::kNoDifference)
    {
        std::uint32_t had = 0;
        kept.words.WordAt(difference, had);
        return fail(difference == 0x2E2C ? RebindWhy::Declaration : difference == 0x77C ? RebindWhy::Size
                                                                                        : RebindWhy::Other,
                    RebindFault::CheckWord,
                    std::uint32_t(difference),
                    had,
                    word(shadow, difference));
    }
    std::uint8_t held0 = 0;
    if (!kept.words.ByteAt(0x778 + 3, held0) || ((held0 ^ shadow[0x778 + 3]) & 3) != 0)
        return fail(RebindWhy::Other, RebindFault::CheckFetch, 0x778, held0, shadow[0x778 + 3]);
    for (std::size_t i = 0; i < kept.stamps.size(); ++i)
        if (!kept.stamps[i].Current())
            return fail(RebindWhy::Other, RebindFault::CheckStamp, std::uint32_t(i), kept.stamps[i].value, kept.stamps[i].counter ? kept.stamps[i].counter->load(std::memory_order_acquire) : 0);
    return RebindWhy::Accepted;
}

// A newer kept entry that fails does not stand in the way of an older one that does not. The
// resolved-texture queries are asked on the hit path only: they cost a lookup each.
bool rebindHolds(const RebindKept& kept, const ReadMemory& read, const NativeCorpusFamily& family, std::span<const std::uint8_t> shadow, RebindDetail* detail = nullptr)
{
    const auto fail = [&](std::uint32_t kind, std::uint64_t at, std::uint64_t had, std::uint64_t now)
    {
        if (detail)
            *detail = { RebindFault::CheckHolds, kind, had, now, at };
        return false;
    };
    if (!kept.record || !read.view)
        return fail(0, 0, 0, 0);
    GuestReadJournal::Stale stale;
    if (kept.record->journal.FirstStale(read.view, stale))
        return fail(1, stale.address, stale.had, stale.now);
    const auto& drawTemplate = *kept.drawTemplate;
    if (templateFactsHold(drawTemplate, shadow, kept.record->vertexRegisters, kept.record->pixelRegisters, family))
        return true;
    for (std::size_t i = 0; i < drawTemplate.facts.c0x.size(); ++i)
        if (const auto& required = drawTemplate.facts.c0x[i]; required)
            if (const auto now = pixelC0x(shadow, kept.record->vertexRegisters, kept.record->pixelRegisters); *required != now)
                return fail(2, i, *required, now);
    return fail(3, 0, 0, 0);
}

constexpr std::uint64_t kRebindMaxGeometry = std::uint64_t(16) * 1024 * 1024;

bool rebindFaultLine(RebindFault fault) noexcept
{
    static std::array<std::atomic<std::uint32_t>, kRebindFaultCount> seen{};
    const auto                                                       count = seen[std::size_t(fault)].fetch_add(1, std::memory_order_relaxed);
    return count < 3 || count % 997 == 0;
}

bool sameDescriptor(const RebindKept& a, const RebindKept& b)
{
    return a.rounding == b.rounding && a.controls == b.controls && sameAttributes(a.attributes, b.attributes);
}

int contentRank(const LeaderContentTrace& trace)
{
    return trace.streamBytes ? 4 : (trace.streamDigest || trace.streamShort) ? 3
                               : trace.indexBytes                            ? 2
                               : trace.equalIndex                            ? 1
                                                                             : 0;
}

struct NearestKey
{
    std::size_t                                     seen = 0, differing = ~std::size_t(0);
    std::array<std::uint64_t, kRebindKeyFieldCount> had{}, now{};
    std::array<bool, kRebindKeyFieldCount>          differs{};
};

NearestKey nearestKey(const LeaderGeometryStore& store, const FastKey& key, std::span<const std::uint8_t> shadow, std::span<const std::uint8_t> header, std::uint64_t owner)
{
    NearestKey                                            best;
    const std::array<std::uint64_t, kRebindKeyFieldCount> now{ key.scalars[0], key.scalars[1], key.scalars[2], key.scalars[3], key.scalars[4], key.scalars[5], word(header, 0), word(header, 28), word(shadow, 0x3198), word(shadow, 0x3194), owner };
    store.Visit([&](const LeaderCompanion& item)
                {
                    if (typeid(item) != typeid(RebindKept))
                        return;
                    const auto&   kept   = static_cast<const RebindKept&>(item);
                    std::uint32_t vertex = 0, pixel = 0;
                    kept.words.WordAt(0x3198, vertex);
                    kept.words.WordAt(0x3194, pixel);
                    ++best.seen;
                    const std::span<const std::uint8_t>                   held(kept.header);
                    const std::array<std::uint64_t, kRebindKeyFieldCount> had{ kept.scalars[0], kept.scalars[1], kept.scalars[2], kept.scalars[3], kept.scalars[4], kept.scalars[5], word(held, 0), word(held, 28), vertex, pixel, kept.owner };
                    std::size_t                                           count = 0;
                    for (std::size_t i = 0; i < had.size(); ++i)
                        count += had[i] != now[i];
                    if (count < best.differing)
                    {
                        best.differing = count;
                        best.had       = had;
                        best.now       = now;
                        for (std::size_t i = 0; i < had.size(); ++i)
                            best.differs[i] = had[i] != now[i];
                    }
                });
    return best;
}

std::string describeNearest(const NearestKey& nearest)
{
    std::string text = std::format("nearest of {} companions in the store:", nearest.seen);
    if (!nearest.seen)
        return text + " none";
    if (!nearest.differing)
        return text + " equal in every key field";
    for (std::size_t i = 0; i < kRebindKeyFieldCount; ++i)
        if (nearest.differs[i])
            text += std::format(" {} {:#x} -> {:#x};", kRebindKeyFieldNames[i], nearest.had[i], nearest.now[i]);
    return text;
}

// Copy guest state before unlocking for the buffer search. After relocking, reacquire the views, reject
// changed inputs and repeat the table lookup.
FastEntry* rebindLeader(std::unique_lock<std::mutex>& lock, SceneBuildCacheState& state, const NativeDrawSubmission& submission, const ReadMemory& read, const NativeCorpusPack& pack, const NativeCorpusFamily& family, std::span<const std::uint8_t> liveShadow, std::span<const std::uint8_t> liveHeader, const FastKey& liveKey, std::uint64_t owner)
{
    auto& leader = state.fastCounters.leader;
    if (!read.mirroredResource || submission.deferral || liveShadow.size() != kStateBytes || liveHeader.size() != kFastIndexHeaderBytes)
        return nullptr;
    auto&      store    = LeaderContentStore();
    const auto liveWeak = rebindHashOf(liveKey.scalars, liveShadow, liveHeader, owner);
    if (!store.HasCompanion(liveWeak))
    {
        ++leader.rebindNoCandidate;
        const auto keyState = store.KeyState(liveWeak);
        const auto fault    = keyState.seen ? RebindFault(std::size_t(RebindFault::NoneReplaced) + std::size_t(keyState.last)) : keyState.unrecorded ? RebindFault::NoneUnrecorded
                                                                                                                                                     : RebindFault::NoneNever;
        ++leader.rebindFaults[std::size_t(fault)];
        try
        {
            const auto nearest = nearestKey(store, liveKey, liveShadow, liveHeader, owner);
            if (nearest.seen)
            {
                ++leader.rebindNearestLookups;
                for (std::size_t i = 0; i < kRebindKeyFieldCount; ++i)
                    leader.rebindNearest[i] += nearest.differs[i];
            }
            if (rebindFaultLine(fault))
                REXLOG_INFO("Native leader rebind: {}: key {:#x} of cache {} {}; {}", kRebindFaultNames[std::size_t(fault)], liveWeak, owner, keyState.seen ? "was kept before" : keyState.unrecorded ? "is not in the record of removed keys, which started over"
                                                                                                                                                                                                      : "was never kept",
                            describeNearest(nearest));
        }
        catch (const std::exception&)
        {
        }
        return nullptr;
    }

    std::array<std::uint8_t, kStateBytes>           shadowBytes;
    std::array<std::uint8_t, kFastIndexHeaderBytes> headerBytes;
    std::memcpy(shadowBytes.data(), liveShadow.data(), shadowBytes.size());
    std::memcpy(headerBytes.data(), liveHeader.data(), headerBytes.size());
    const std::span<const std::uint8_t> shadow(shadowBytes), header(headerBytes);
    FastKey                             key;
    makeFastKey(submission, shadow, header, key);
    const auto weak = rebindHashOf(key.scalars, shadow, header, owner);
    if (!sameFastKey(key, liveKey) || weak != liveWeak)
    {
        ++leader.rebindRaced;
        return nullptr;
    }

    struct Candidate
    {
        std::shared_ptr<const LeaderCompanion> companion;
        const RebindKept*                      kept = nullptr;
        NativeGameplayDecodedGeometry          geometry;
        bool                                   held = false;
    };

    std::vector<Candidate> candidates;
    {
        std::vector<std::shared_ptr<const LeaderCompanion>> bodies;
        RebindWhy                                           why = RebindWhy::Accepted;
        RebindDetail                                        first;
        try
        {
            store.FindCompanions(weak, bodies);
            candidates.reserve(bodies.size());
            for (auto it = bodies.rbegin(); it != bodies.rend(); ++it)
            {
                const auto* const body = dynamic_cast<const RebindKept*>(it->get());
                if (!body)
                    continue;
                RebindDetail detail;
                const auto   result = rebindCheck(*body, pack, key, shadow, header, &detail);
                if (result == RebindWhy::Accepted)
                    candidates.push_back({ *it, body, {}, false });
                else if (why == RebindWhy::Accepted || detail.fault > first.fault)
                {
                    why   = result;
                    first = detail;
                }
            }
        }
        catch (const std::exception&)
        {
            ++leader.rebindFailed;
            return nullptr;
        }
        if (candidates.empty())
        {
            if (first.fault == RebindFault::Count)
            {
                ++leader.rebindRaced;
                return nullptr;
            }
            ++(why == RebindWhy::Declaration ? leader.rebindDeclaration : why == RebindWhy::Size ? leader.rebindSize
                                                                                                 : leader.rebindWords);
            ++leader.rebindFaults[std::size_t(first.fault)];
            if (rebindFaultLine(first.fault))
                REXLOG_INFO("Native leader rebind: {}: key {:#x}; {}; {} companions of the key", kRebindFaultNames[std::size_t(first.fault)], weak, describeRebind(first), bodies.size());
            return nullptr;
        }
    }
    const auto width    = (word(header, 0) & 0x80000000U) ? 4U : 2U;
    const auto count    = std::uint64_t(submission.arguments[4]);
    const auto rawIndex = std::uint64_t(word(header, 24)) + std::uint64_t(submission.arguments[3]) * width;
    const auto fetch0 = word(shadow, 0x778), fetch1 = word(shadow, 0x77C);
    const auto streamSize = std::uint64_t((fetch1 >> 2) & 0xFFFFFF) * 4;
    if (rawIndex > UINT32_MAX || !count || count * width > kRebindMaxGeometry || (fetch0 & 3) != 3 || !streamSize || streamSize > kRebindMaxGeometry)
    {
        ++leader.rebindFailed;
        return nullptr;
    }
    const auto                indexAddress = static_cast<std::uint32_t>((rawIndex & 0x1FFFFFFFULL) + (((rawIndex >> 20) + 512) & 0x1000));
    GuestResourceStamp        indexStamp, streamStamp;
    GuestResourceRead         indexRead{ GuestResourceKind::IndexBuffer, indexAddress, static_cast<std::uint32_t>(count * width), word(shadow, 0x3094), { word(header, 24), word(header, 28) }, nullptr, &indexStamp };
    GuestResourceRead         streamRead{ GuestResourceKind::VertexBuffer, fetch0 & ~3U, static_cast<std::uint32_t>(streamSize), 0, { fetch0, fetch1 }, nullptr, &streamStamp };
    const auto                version = state.fastVersion;
    std::optional<GuestBytes> index, stream;
    LeaderContentTrace        trace;
    std::uint64_t             hashed = 0, compared = 0;
    bool                      traced = false;
    bool                      failed = false;

    struct Timed
    {
        std::unique_lock<std::mutex>&               lock;
        LeaderFastCounters&                         leader;
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

        ~Timed()
        {
            if (!lock.owns_lock())
                return;
            ++leader.rebindAttempts;
            leader.rebindNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        }
    } timed{ lock, leader };

    lock.unlock();
    try
    {
        runRebindHook(0);
        {
            const GuestReadSiteScope site(GuestResourceReadSite(GuestResourceKind::IndexBuffer, true));
            index = read.mirroredResource(indexRead);
        }
        {
            const GuestReadSiteScope site(GuestResourceReadSite(GuestResourceKind::VertexBuffer, true));
            stream = read.mirroredResource(streamRead);
        }
        // The digests are the store's, remembered by the retained buffers, so the build that follows a miss hashes
        // these bytes no more. Companions that look their geometry up alike search once.
        if (index && stream && index->Buffer() && stream->Buffer() && index->size() == indexRead.size && stream->size() == streamRead.size && indexStamp.counter && streamStamp.counter)
            for (std::size_t i = 0; i < candidates.size(); ++i)
            {
                auto&      candidate = candidates[i];
                const auto earlier   = std::find_if(candidates.begin(), candidates.begin() + std::ptrdiff_t(i), [&](const Candidate& other)
                                                    {
                                                      return sameDescriptor(*other.kept, *candidate.kept);
                                                    });
                if (earlier != candidates.begin() + std::ptrdiff_t(i))
                {
                    candidate.geometry = earlier->geometry;
                    candidate.held     = earlier->held;
                    continue;
                }
                const LeaderGeometryQuery query{ candidate.kept->controls, candidate.kept->attributes, candidate.kept->rounding, std::span<const std::uint8_t>(*index), std::span<const std::uint8_t>(*stream), index->Buffer(), stream->Buffer() };
                LeaderContentTrace        one;
                candidate.held = store.FindContent(query, candidate.geometry, hashed, compared, &one);
                if (!traced || contentRank(one) > contentRank(trace))
                    trace = one;
                traced = true;
            }
        runRebindHook(1);
    }
    catch (...)
    {
        failed = true;
    }
    lock.lock();
    leader.rebindHashed += hashed;
    leader.rebindCompared += compared;
    std::array<std::uint8_t, kStateBytes>           nowShadow;
    std::array<std::uint8_t, kFastIndexHeaderBytes> nowHeader;
    bool                                            viewed = false;
    try
    {
        const auto shadowView = read.view ? read.view(submission.arguments[0], kStateBytes, false) : std::span<const std::uint8_t>();
        if (shadowView.size() == kStateBytes)
        {
            std::memcpy(nowShadow.data(), shadowView.data(), nowShadow.size());
            const auto headerView = read.view(word(shadowView, 0x3094), kFastIndexHeaderBytes, false);
            if (headerView.size() == kFastIndexHeaderBytes)
            {
                std::memcpy(nowHeader.data(), headerView.data(), nowHeader.size());
                viewed = true;
            }
        }
    }
    catch (...)
    {
    }
    if (!viewed)
    {
        ++leader.rebindRaced;
        return nullptr;
    }
    // A word the guest wrote meanwhile makes this a race, whatever else the attempt found: the shadow and the key the
    // draw has now are revalidated against the copy before the draw is classified by what was found.
    FastKey again;
    makeFastKey(submission, nowShadow, nowHeader, again);
    if (!sameFastKey(again, key) || std::memcmp(shadow.data(), nowShadow.data(), kStateBytes) != 0)
    {
        ++leader.rebindRaced;
        return nullptr;
    }
    if (failed)
    {
        ++leader.rebindFailed;
        return nullptr;
    }
    if (!index || !stream || !index->Buffer() || !stream->Buffer() || index->size() != indexRead.size || stream->size() != streamRead.size || !indexStamp.counter || !streamStamp.counter)
    {
        ++leader.rebindUnmirrored;
        return nullptr;
    }
    if (state.fastVersion != version || !state.leaderFast || !state.fastOn)
    {
        ++leader.rebindRaced;
        return nullptr;
    }
    if (std::ranges::none_of(candidates, [](const Candidate& candidate)
                             {
                                 return candidate.held;
                             }))
    {
        ++leader.rebindContent;
        const auto fault = trace.indexBytes ? RebindFault::ContentIndexBytes : trace.streamBytes ? RebindFault::ContentStreamBytes
                                                                           : trace.streamShort   ? RebindFault::ContentStreamShort
                                                                           : trace.streamDigest  ? RebindFault::ContentNewStream
                                                                                                 : RebindFault::ContentNewIndex;
        ++leader.rebindFaults[std::size_t(fault)];
        if (rebindFaultLine(fault))
            REXLOG_INFO("Native leader rebind: {}: key {:#x}; the store holds no entry of the draw's bytes; of its {} entries of the descriptor equal in index digest, {} differ in the stream prefix digest, {} in the index bytes, {} in the stream bytes and {} keep a longer prefix than the draw's stream; draw index {} bytes, stream {} bytes; first failing entry: index {} bytes, prefix {} bytes", kRebindFaultNames[std::size_t(fault)], weak, trace.equalIndex, trace.streamDigest, trace.indexBytes, trace.streamBytes, trace.streamShort, trace.index, trace.stream, trace.entryIndex, trace.entryReach);
        return nullptr;
    }
    const RebindKept*                      twin = nullptr;
    std::shared_ptr<const LeaderCompanion> used;
    NativeGameplayDecodedGeometry          geometry;
    auto                                   why = RebindWhy::Accepted;
    RebindDetail                           first;
    for (auto it = candidates.begin(); it != candidates.end() && !twin; ++it)
    {
        if (!it->held)
            continue;
        RebindDetail detail;
        auto         result = rebindCheck(*it->kept, pack, key, shadow, header, &detail);
        if (result == RebindWhy::Accepted && !rebindHolds(*it->kept, read, family, nowShadow, &detail))
            result = RebindWhy::Other;
        if (result == RebindWhy::Accepted)
        {
            twin     = it->kept;
            used     = it->companion;
            geometry = it->geometry;
        }
        else if (why == RebindWhy::Accepted || detail.fault > first.fault)
        {
            why   = result;
            first = detail;
        }
    }
    if (!twin)
    {
        ++leader.rebindWords;
        const auto heldCount = std::ranges::count_if(candidates, [](const Candidate& candidate)
                                                     {
                                                         return candidate.held;
                                                     });
        if (first.fault != RebindFault::Count)
        {
            ++leader.rebindFaults[std::size_t(first.fault)];
            if (rebindFaultLine(first.fault))
                REXLOG_INFO("Native leader rebind: {}: key {:#x}; {}; {} companions held the draw's bytes", kRebindFaultNames[std::size_t(first.fault)], weak, describeRebind(first), heldCount);
        }
        return nullptr;
    }
    FastEntry item;
    try
    {
        runRebindHook(2);
        item.scalars = key.scalars;
        item.header  = key.header;
        item.words   = twin->words.Recaptured(shadow);
        item.stamps.reserve(twin->stamps.size() + 2);
        item.stamps.push_back(indexStamp);
        item.stamps.push_back(streamStamp);
        item.stamps.insert(item.stamps.end(), twin->stamps.begin(), twin->stamps.end());
        item.slots  = twin->slots;
        item.record = twin->record;
        auto native = std::make_shared<NativeDrawReplayRecipe>(*twin->drawTemplate->native);
        if (!geometry.indices || !geometry.vertices)
        {
            ++leader.rebindFailed;
            return nullptr;
        }
        native->sharedIndices    = geometry.indices;
        native->sharedVertexData = geometry.vertices;
        native->indexCount       = static_cast<std::uint32_t>(native->indexSpan().size());
        auto plan                = std::make_shared<HitPlan>(*twin->plan);
        plan->native             = native;
        item.plan                = std::move(plan);
        item.owned               = std::make_unique<DrawTemplate>(*twin->drawTemplate);
        item.owned->native       = std::move(native);
        item.owned->shadow       = twin->drawTemplate->shadow.Recaptured(shadow);
        item.drawTemplate        = item.owned.get();
        item.generation          = twin->generation;
        item.stages              = twin->stages;
        item.claimer             = twin->claimer;
        item.leader              = true;
        item.rounding            = twin->rounding;
    }
    catch (const std::exception&)
    {
        ++leader.rebindFailed;
        return nullptr;
    }
    const auto serial = state.fast.NextSerial();
    try
    {
        runRebindHook(3);
        ++state.fastVersion;
        if (state.fast.Size() >= kFastEntryLimit)
            state.fast.Clear();
        if (state.fast.File(key.hash, std::move(item), key, shadow))
            ++state.fastCounters.bucketOverflows;
    }
    catch (const std::exception&)
    {
        state.fast.Clear();
        state.fastRecords.clear();
        ++leader.rebindFailed;
        return nullptr;
    }
    ++leader.rebindFiled;
    LeaderContentStore().Use(used);
    leader.evicted += state.fast.TrimLeaders(kClaimedEntryLimit);
    if (const auto* const bucket = state.fast.Find(key.hash))
        for (const auto& held : *bucket)
            if (held->serial == serial)
                return held.get();
    return nullptr;
}

} // namespace

NativeDrawRepeatAnswer SceneCorpusFamily::IdentifyRepeat(const NativeDrawRepeatQuery& query) const
{
    NativeDrawRepeatAnswer answer;
    FastKey                key;
    if (keyRepeat(query, answer, key))
        identifyRepeatIn(*impl->build, query, key, answer);
    return answer;
}

NativeDrawRepeatAnswer SceneCorpusIdentifyRepeat(const NativeDrawRepeatQuery& query)
{
    NativeDrawRepeatAnswer answer;
    FastKey                key;
    if (!keyRepeat(query, answer, key))
        return answer;
    answer.cache = query.cache;
    // The registry's lock keeps the cache from ending during the lookup, which only tries its own.
    auto&           registry = cacheRegistry();
    std::lock_guard lock(registry.mutex);
    const auto      found = registry.caches.find(query.cache);
    if (found == registry.caches.end())
    {
        answer.outcome = NativeDrawRepeatOutcome::Unavailable;
        return answer;
    }
    identifyRepeatIn(*found->second, query, key, answer);
    return answer;
}

namespace
{

bool particleBuild(const SceneCorpusFamily::Impl& impl, const NativeDrawSubmission& submission, const FrozenParticle& frozen, SceneBuildCache* build, NativeDrawReplayRecipe& built, std::string& detail, bool swept = false)
{
    struct Open
    {
        const FrozenParticle* was;

        explicit Open(const FrozenParticle& frozen) noexcept
        : was(std::exchange(frozenParticle, &frozen))
        {
        }

        ~Open()
        {
            frozenParticle = was;
        }
    } open(frozen);

    IndexedBufferDrawInputs inputs;
    if (!impl.frozenReader(submission, inputs, detail))
        return false;
    frozen.identity = true;
    CorpusVertexIdentity identity;
    if (!ReadCorpusVertexIdentity(inputs.arguments.graphics, objectSnapshot(impl.frozenRead, inputs), identity, detail))
        return false;
    return buildSceneCorpusDraw<true>(inputs, identity, *impl.pack, impl.family, built, detail, impl.cache.get(), build, nullptr, PlanBuild{ false, swept });
}

FastEntry* fastEntryOf(FastTable& table, std::uint64_t hash, std::uint64_t serial, FastTable::Bucket*& bucket)
{
    bucket = table.Find(hash);
    if (bucket)
        for (const auto& held : *bucket)
            if (held->serial == serial)
                return held.get();
    return nullptr;
}

void tallyParticleHit(SceneBuildCacheState& state, FastTable::Bucket& bucket, FastEntry& entry)
{
    auto& drawTemplate = *entry.drawTemplate;
    drawTemplate.idle  = 0;
    if (state.provenIdleSweeps)
        drawTemplate.proven = true;
    state.particleFast.Touch(bucket, &entry);
}

// A particle batch from its template's fast entry (native_particle_plan), sampled in the full reader's order with the
// stamps last, as they only move forward; after the geometry copies a failure builds from the samples, not a new read.
ParticleServe serveParticle(SceneCorpusFamily::Impl& impl, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
{
    // Assumes no other guest thread writes a batch's inputs while the game thread is inside its commit; such a write
    // during one of the plan's waits may go unseen. ShaderPieces' rule also applies to the objects it names.
    const auto busy = [&impl]
    {
        if (impl.particleCounters)
        {
            ParticleCounterBlock::Add(impl.particleCounters->lookups);
            ParticleCounterBlock::Add(impl.particleCounters->busy);
        }
        return ParticleServe::Busy;
    };
    if (impl.Pending())
        return busy();
    const auto&             commit      = submission.commit;
    const auto&             read        = impl.read;
    const auto&             r           = submission.arguments;
    const auto              indexFormat = (r[5] >> 2) & 1, indexEndian = r[5] & 3;
    const auto              width          = indexFormat ? 4U : 2U;
    constexpr std::uint64_t kMaxBatchBytes = 16 * 1024 * 1024;
    const bool              checked        = !submission.deferral && submission.entryState && submission.entryState->size() == kStateBytes && commit && commit->read && read.view && commit->pendingEnd == commit->commitEnd &&
                                             commit->vertexOut == commit->vertexDest && commit->indexOut == commit->indexDest && commit->vertexShader == submission.vertexShader && commit->pixelShader == submission.pixelShader &&
                                             commit->declaration == submission.declaration && r[6] && r[6] % 4 == 0 && r[6] / 4 <= 0xFF && std::uint64_t(r[3]) * r[6] / 4 == commit->vertexDwords &&
                                             commit->indexDwords == (indexFormat ? r[4] : (std::uint64_t(r[4]) + 1) / 2) && r[4] && std::uint64_t(r[4]) * width <= kMaxBatchBytes && std::uint64_t(commit->vertexDwords) * 4 <= kMaxBatchBytes;
    const auto              hook           = particleHook.load(std::memory_order_relaxed);
    if (hook)
        hook(2);
    // The full reader takes this lock only after its last sample, so the plan does not wait for it before its first:
    // only a lock held at this try leaves the batch to the base build.
    auto lock = SceneBuildCacheAccess::TryLock(*impl.build);
    if (!lock.owns_lock())
        return busy();
    auto&      state = SceneBuildCacheAccess::State(*impl.build);
    const auto epoch = GuestShaderEpoch();
    if (!state.drawMemoOn || !state.fastOn || !state.particlePlan || !state.particleCounters)
        return ParticleServe::Miss;
    const auto counters = state.particleCounters;
    const auto miss     = [&counters]
    {
        ParticleCounterBlock::Add(counters->misses);
        return ParticleServe::Miss;
    };
    ParticleCounterBlock::Add(counters->lookups);
    if (!checked)
        return miss();
    const std::span<const std::uint8_t>     shadow = *submission.entryState;
    std::shared_ptr<const ParticleGeometry> plan;
    std::shared_ptr<ParticleRecord>         record;
    std::shared_ptr<const HitPlan>          hitPlan;
    std::vector<GuestResourceStamp>         stamps;
    std::optional<FastSlot>                 slot;
    std::uint64_t                           hash = 0, serial = 0;
    const bool                              compare = state.particleCompare;
    NativeDrawReplayRecipe                  served;
    std::string                             servedDetail;
    try
    {
        FastKey key;
        makeParticleFastKey(submission, shadow, key);
        FastEntry* entry = nullptr;
        if (auto* const bucket = state.particleFast.Find(key.hash))
            for (const auto& candidate : *bucket)
                if (candidate->Matches(key, shadow))
                {
                    entry = candidate.get();
                    break;
                }
        if (entry)
            plan = state.ParticlePlanHeld(*entry->drawTemplate);
        // One sampled slot at most: the stamps of several could not be compared between their queries, where the
        // full reader binds each slot's texture.
        if (!plan || !entry->plan || entryStale(*entry, *impl.pack) || !stampsCurrent(*entry) || entry->slots.size() > 1 ||
            !templateFactsHold(*entry->drawTemplate, shadow, entry->record->vertexRegisters, entry->record->pixelRegisters, impl.family))
            return miss();
        record  = std::static_pointer_cast<ParticleRecord>(entry->record);
        hitPlan = entry->plan;
        stamps  = entry->stamps;
        if (!entry->slots.empty())
            slot = entry->slots.front();
        hash   = entry->hash;
        serial = entry->serial;
        served = *hitPlan->native;
        patchConstants(*entry->drawTemplate, shadow, record->vertexRegisters, record->pixelRegisters, served, servedDetail);
    }
    catch (const std::exception&)
    {
        return miss();
    }
    lock.unlock();

    if (!record->shaders.Current(read.view))
    {
        ParticleCounterBlock::Add(counters->misses);
        return ParticleServe::Miss;
    }
    FrozenParticle frozen;
    frozen.record        = record.get();
    frozen.indexAddress  = commit->indexDest;
    frozen.indexSize     = std::uint64_t(r[4]) * width;
    frozen.vertexAddress = commit->vertexDest;
    frozen.vertexSize    = std::uint64_t(commit->vertexDwords) * 4;
    bool ok              = false;
    bool swept           = false;
    try
    {
        // The geometry, copied as the full reader copies it; from here a failure builds from the samples, and a copy
        // that throws throws again there, as the full reader's read would.
        const auto copy = [&](std::uint64_t address, std::uint64_t size)
        {
            try
            {
                return static_cast<std::vector<std::uint8_t>>(read(address, size, false));
            }
            catch (const std::exception& failure)
            {
                frozen.failedAddress = address;
                frozen.failure       = failure.what();
                throw;
            }
        };
        frozen.indices  = copy(frozen.indexAddress, frozen.indexSize);
        frozen.vertices = copy(frozen.vertexAddress, frozen.vertexSize);
        // 0x826A3334 emits fetch 95 only into PM4: {physical | 3, 0x10000002 | dwords << 2}.
        const std::uint64_t                vertexDest = commit->vertexDest;
        const auto                         physical   = (vertexDest & 0x1FFFFFFFULL) + (((vertexDest >> 20) + 512) & 0x1000);
        const std::array<std::uint32_t, 2> fetch{ static_cast<std::uint32_t>(physical) | 3U, 0x10000002U | ((commit->vertexDwords << 2) & 0x03FFFFFCU) };
        ok = frozen.indices.size() == frozen.indexSize && frozen.vertices.size() == frozen.vertexSize &&
             refreshParticle(*plan, r[1], r[4], indexFormat, indexEndian, frozen.indices, fetch, frozen.vertices, served);
        if (!ok)
            ParticleCounterBlock::Add(counters->refreshFailed);
        ResolvedSlots resolved;
        if (ok && slot)
        {
            std::array<std::uint32_t, 6> words{};
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = word(shadow, 0x480 + slot->slot * 24 + i * 4);
            auto missed = NativeResolvedTextureMiss::Unmodeled;
            auto answer = read.resolvedTexture ? read.resolvedTexture(words, submission.operationMark, missed) : std::nullopt;
            ok          = answer.has_value() == slot->present && (!answer || (resolvedWords(*answer) == slot->words && answer->frameTextureId));
            frozen.answers.emplace_back(words, answer);
            resolved[slot->slot] = std::move(answer);
        }
        ok = ok && record->identity.Current(read.view) && GuestShaderEpoch() == epoch;
        for (const auto& [at, bound] : hitPlan->resolved)
            ok = ok && at < resolved.size() && resolved[at] && resolved[at]->frameTextureId && bound < served.textures.size();
        if (ok)
            for (const auto& [at, bound] : hitPlan->resolved)
                served.textures[bound].frameTextureId = resolved[at]->frameTextureId;
    }
    catch (const std::exception&)
    {
        ok = false;
    }
    if (ok)
    {
        NativeDrawReplayRecipe built;
        std::string            builtDetail;
        bool                   referenced = false, moved = true;
        if (compare)
        {
            // Replay captured inputs where available. Skip comparison if the samples no longer match.
            frozen.identityFrozen = true;
            if (hook)
                hook(1);
            try
            {
                referenced = particleBuild(impl, submission, frozen, nullptr, built, builtDetail);
            }
            catch (const std::exception& failure)
            {
                builtDetail = failure.what();
            }
            moved = frozen.moved || frozen.asked != frozen.answers.size() || frozen.served[0] != record->shaders.reads.size() || frozen.served[1] != record->identity.reads.size() ||
                    GuestShaderEpoch() != epoch || !std::ranges::all_of(stamps, [](const GuestResourceStamp& stamp)
                                                                        {
                                                                            return stamp.Current();
                                                                        });
        }
        if (hook)
            hook(3);
        lock.lock();
        if (compare)
        {
            if (moved)
                ParticleCounterBlock::Add(counters->inputsMoved);
            else
                judgeParticle(*counters, served, servedDetail, built, builtDetail, referenced);
        }
        // The entry may have left the table meanwhile; the hit still counts toward the sweeps, which keep its template.
        // Compare mode is its own verification; else the families' build of a verified hit sweeps.
        bool               verify = false;
        FastTable::Bucket* bucket = nullptr;
        auto* const        entry  = fastEntryOf(state.particleFast, hash, serial, bucket);
        if (entry)
        {
            tallyParticleHit(state, *bucket, *entry);
            verify = !compare && state.fastVerify && ++state.particleHitsSeen % state.fastVerify == 0;
        }
        swept = !verify;
        if (swept)
            state.Sweep(entry ? entry->drawTemplate : nullptr);
        lock.unlock();
        if (std::ranges::all_of(stamps, [](const GuestResourceStamp& stamp)
                                {
                                    return stamp.Current();
                                }))
        {
            ParticleCounterBlock::Add(counters->hits);
            draw   = std::move(served);
            detail = std::move(servedDetail);
            return verify ? ParticleServe::Verify : ParticleServe::Served;
        }
    }
    ParticleCounterBlock::Add(counters->fallbacks);
    DrainNativeDrawHits();
    NativeDrawReplayRecipe built;
    std::string            builtDetail;
    const bool             rebuilt = particleBuild(impl, submission, frozen, impl.build.get(), built, builtDetail, swept);
    if (hook)
        hook(3);
    lock.lock();
    FastTable::Bucket* bucket = nullptr;
    if (const auto* const entry = fastEntryOf(state.particleFast, hash, serial, bucket))
        state.particleFast.Erase(entry);
    lock.unlock();
    detail = std::move(builtDetail);
    if (!rebuilt)
    {
        if (detail.empty())
            detail = "scene_recipe_rejected";
        return ParticleServe::Refused;
    }
    deliver(draw, std::move(built));
    return ParticleServe::Served;
}

} // namespace

SceneCorpusFamily::Repeat SceneCorpusFamily::ServeRepeat(const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail, std::size_t& claimant) const
{
    if (submission.hook != NativeDrawHook::IndexedBuffer || !sceneCaller(submission.caller))
    {
        noteRepeat(NativeDrawRepeatOutcome::NotScene, nullptr, 0, nullptr, 0);
        return Repeat::Miss;
    }
    impl->Apply();
    auto       lock    = SceneBuildCacheAccess::Lock(*impl->build);
    auto&      state   = SceneBuildCacheAccess::State(*impl->build);
    const auto cacheId = impl->build->Id();
    if (!state.drawMemoOn || !state.fastOn)
    {
        noteRepeat(NativeDrawRepeatOutcome::Ineligible, nullptr, 0, &state, cacheId);
        return Repeat::Miss;
    }
    FastLap     lap(state.fastStages);
    auto&       counters = state.fastCounters;
    LeaderTally tally(counters, state.leaderFast && submission.caller == kLeaderDrawCaller);
    verifyingClaimed = false;
    ++counters.lookups;
    if (submission.deferral)
        ++counters.deferredLookups;
    FastKey     key;
    LookupAudit audit{ state, &key };
    if (state.lastFrame != submission.frame)
    {
        state.lastFrame = submission.frame;
        ++counters.framesSeen;
    }
    const auto& read = impl->read;
    const auto& pack = *impl->pack;
    try
    {
        std::span<const std::uint8_t> shadow, header;
        if (submission.deferral)
        {
            if (const auto held = GuestReadSnapshotScope::Held(submission.arguments[0], kStateBytes))
            {
                shadow = *held;
                if (const auto buffer = word(shadow, 0x3094))
                    if (const auto index = GuestReadSnapshotScope::Held(buffer, kFastIndexHeaderBytes))
                        header = *index;
            }
        }
        else if (read.view)
        {
            shadow = read.view(submission.arguments[0], kStateBytes, false);
            if (shadow.size() == kStateBytes)
                header = read.view(word(shadow, 0x3094), kFastIndexHeaderBytes, false);
        }
        if (header.size() != kFastIndexHeaderBytes)
        {
            ++counters.ineligible;
            noteRepeat(NativeDrawRepeatOutcome::Ineligible, nullptr, 0, &state, cacheId);
            return Repeat::Miss;
        }
        lap(&SceneDrawFastStages::views);
        makeFastKey(submission, shadow, header, key);
        audit.keyed       = true;
        auto*      bucket = state.fast.Find(key.hash);
        FastEntry* entry  = nullptr;
        if (bucket)
            for (const auto& candidate : *bucket)
                if (candidate->Matches(key, shadow))
                {
                    entry = candidate.get();
                    break;
                }
        if (!entry && state.leaderFast && !state.classify && submission.caller == kLeaderDrawCaller && liveLeaderRebind.load(std::memory_order_relaxed))
        {
            const auto* const twin = rebindLeader(lock, state, submission, read, pack, impl->family, shadow, header, key, cacheId);
            // The lock was off meanwhile: no view, bucket or entry pointer from before it may be used. A draw that found
            // no twin is a miss.
            if (twin)
            {
                shadow = read.view(submission.arguments[0], kStateBytes, false);
                header = shadow.size() == kStateBytes ? read.view(word(shadow, 0x3094), kFastIndexHeaderBytes, false) : std::span<const std::uint8_t>();
                if (header.size() != kFastIndexHeaderBytes)
                {
                    ++counters.ineligible;
                    noteRepeat(NativeDrawRepeatOutcome::Ineligible, nullptr, 0, &state, cacheId);
                    return Repeat::Miss;
                }
                makeFastKey(submission, shadow, header, key);
                bucket = state.fast.Find(key.hash);
                if (bucket)
                    for (const auto& candidate : *bucket)
                        if (candidate->Matches(key, shadow))
                        {
                            entry = candidate.get();
                            break;
                        }
                tally.rebound = entry == twin;
            }
            else
                bucket = state.fast.Find(key.hash);
        }
        if (!entry && !bucket)
        {
            ++counters.noEntry;
            tally.result = LeaderTally::Result::NoEntry;
            noteRepeat(NativeDrawRepeatOutcome::NoBucket, &key, 0, &state, cacheId);
            return Repeat::Miss;
        }
        noteRepeat(entry ? NativeDrawRepeatOutcome::Matched : NativeDrawRepeatOutcome::NoEntry, &key, entry ? entry->serial : 0, &state, cacheId);
        if (!entry)
        {
            ++counters.keyBytes;
            tally.result = LeaderTally::Result::KeyBytes;
            if (state.classify && !state.keyDiff.empty())
                bucket->front()->CountDifferences(key, shadow, state.keyDiff.data());
            return Repeat::Miss;
        }
        lap(&SceneDrawFastStages::key);
        DrawProfileMark(DrawProfileStage::ServeKey);
        if (entryStale(*entry, pack))
        {
            ++counters.ineligible;
            return Repeat::Miss;
        }
        if (!stampsCurrent(*entry))
        {
            ++counters.stamp;
            tally.result = LeaderTally::Result::Stamp;
            return Repeat::Miss;
        }
        auto&      record   = *entry->record;
        const auto captured = submission.deferral ? GuestReadSnapshotScope::CleanEpoch() : std::optional<std::uint64_t>(GuestShaderEpoch());
        if (!captured)
        {
            ++counters.ineligible;
            return Repeat::Miss;
        }
        const auto epoch    = *captured;
        const bool unproved = record.hooks != epoch || record.frame != submission.frame;
        // An entry another family filed compares the record's bytes on every hit: there are few such draws,
        // and a literal or shader rewritten in place does not advance the epoch.
        if (unproved || entry->leader)
        {
            // A record the epoch or the frame left unproved renews in place when every byte its readers took still holds.
            // A deferred draw compares the shader objects' virtual bytes as its snapshot holds them.
            const GuestMemoryView compared = submission.deferral && read.view ? HeldReads(read).view : read.view;
            if (!compared || !record.journal.Current(compared))
            {
                ++(record.hooks != epoch || !unproved ? counters.shaderEpoch : counters.frameChange);
                return Repeat::Miss;
            }
            record.hooks = epoch;
            record.frame = submission.frame;
            counters.revalidated += unproved;
        }
        DrawProfileMark(DrawProfileStage::ServeRecord);
        auto* const drawTemplate = entry->drawTemplate;
        if (!templateFactsHold(*drawTemplate, shadow, record.vertexRegisters, record.pixelRegisters, impl->family))
        {
            ++counters.facts;
            return Repeat::Miss;
        }
        lap(&SceneDrawFastStages::checks);
        DrawProfileMark(DrawProfileStage::ServeChecks);

        // The recipe is copied and patched from the shadow now, as the reader snapshots the shadow before it asks
        // about any texture; what a guest write changes afterwards is not this draw's.
        static_assert(std::is_nothrow_default_constructible_v<NativeDrawReplayRecipe>);

        struct Emptied
        {
            NativeDrawReplayRecipe* draw;
            bool                    armed = true;

            ~Emptied()
            {
                if (armed)
                {
                    std::destroy_at(draw);
                    std::construct_at(draw);
                }
            }
        } emptied{ &draw };

        std::optional<NativeDrawSplitDecline> declined;
        bool                                  capture = false;
        switch (CurrentNativeDrawHitMode())
        {
            case NativeDrawHitMode::Off:
                break;
            case NativeDrawHitMode::Alias:
                declined = NativeDrawSplitDecline::Alias;
                break;
            case NativeDrawHitMode::Unsupported:
                declined = NativeDrawSplitDecline::Unexpressible;
                break;
            case NativeDrawHitMode::On:
                if (state.fastVerify && (state.fastHitsSeen + 1) % state.fastVerify == 0)
                    declined = NativeDrawSplitDecline::Verify;
                else
                    capture = !submission.deferral;
                break;
        }
        if (!capture)
        {
            std::destroy_at(&draw);
            try
            {
                std::construct_at(&draw, *drawTemplate->native);
            }
            catch (...)
            {
                std::construct_at(&draw);
                emptied.armed = false;
                throw;
            }
            lap(&SceneDrawFastStages::copy);
            patchConstants(*drawTemplate, shadow, record.vertexRegisters, record.pixelRegisters, draw, detail);
        }
        lap(&SceneDrawFastStages::serve);

        ResolvedSlots   resolved;
        ShadowRaceProbe probe;
        if (capture && !entry->slots.empty() && ShadowRaceProbeOn())
            probe.Arm(shadow, header);
        if (!entry->slots.empty())
        {
            switch (askSlots(lock, state, *entry, record, pack, read, submission.operationMark, shadow, resolved, false))
            {
                case SlotAsk::Same:
                    break;
                case SlotAsk::Pattern:
                    ++counters.slotPattern;
                    return Repeat::Miss;
                case SlotAsk::Table:
                    ++counters.ineligible;
                    return Repeat::Miss;
                case SlotAsk::Stamp:
                    ++counters.stamp;
                    tally.result = LeaderTally::Result::Stamp;
                    return Repeat::Miss;
                case SlotAsk::Epoch:
                    ++counters.shaderEpoch;
                    return Repeat::Miss;
            }
        }
        lap(&SceneDrawFastStages::slots);
        DrawProfileMark(DrawProfileStage::ServeSlots);
        if (!templateResolves(*drawTemplate, resolved))
        {
            ++counters.facts;
            return Repeat::Miss;
        }
        probe.Compare(*entry, shadow, header);
        if (capture)
            stageFastHit(*entry, shadow, resolved, submission.Graphics());
        else
            patchTextureIds(*drawTemplate, resolved, draw);
        emptied.armed = false;
        if (declined)
            CountNativeDrawSplitInline(*declined);
        tally.result = entry->leader ? LeaderTally::Result::Hit : LeaderTally::Result::SceneHit;
        if (entry->leader)
            claimant = entry->claimer;
        const bool verify = commitFastHit(state, *bucket, *entry, submission.deferral != nullptr);
        if (lap.Active() && state.fastStages)
        {
            lap(&SceneDrawFastStages::finish);
            lap.Add(*state.fastStages);
        }
        return verify ? Repeat::HitVerify : Repeat::Hit;
    }
    catch (const std::exception&)
    {
        ++counters.ineligible;
        return Repeat::Miss;
    }
}

SceneLaneServe SceneCorpusFamily::ServeLane(const NativeDrawSubmission& submission, SceneLaneClock& clock, SceneLaneEpochIo& epochIo, bool renew) const noexcept
{
    // The device word is read before anything the checks and queries read, the guest views included.
    const bool tracking = epochIo.on;
    const auto seen     = tracking ? SceneInputEpoch() : std::uint64_t(0);
    epochIo.fate        = SceneLaneEpochFate::Off;
    epochIo.counts      = {};
    epochIo.newFrame    = false;
    epochIo.movedBy     = SceneLaneMovedBy::None;
    epochIo.renewed     = false;
    epochIo.prefetch    = SuccessorOutcome::None;
    try
    {
        impl->Apply();
        auto  lock  = SceneBuildCacheAccess::Lock(*impl->build);
        auto& state = SceneBuildCacheAccess::State(*impl->build);
        // The audit, the stage timing and the lookup trail observe each lookup, which ServeRepeat alone makes.
        if (!state.drawMemoOn || !state.fastOn || state.classify || state.fastStages)
            return SceneLaneServe::Off;
        auto&       counters = state.fastCounters;
        const auto& read     = impl->read;
        const auto& pack     = *impl->pack;
        if (!read.view)
            return SceneLaneServe::NoViews;
        const auto shadow = read.view(submission.arguments[0], kStateBytes, false);
        if (shadow.size() != kStateBytes)
            return SceneLaneServe::NoViews;
        const auto header = read.view(word(shadow, 0x3094), kFastIndexHeaderBytes, false);
        if (header.size() != kFastIndexHeaderBytes)
            return SceneLaneServe::NoViews;
        clock.Mark(SceneLaneStage::Views);
        FastKey key;
        makeFastKey(submission, shadow, header, key);
        auto* const bucket = state.fast.Find(key.hash);
        if (!bucket)
            return SceneLaneServe::NoBucket;
        FastEntry* entry = nullptr;
        for (const auto& candidate : *bucket)
            if (candidate->Matches(key, shadow))
            {
                entry = candidate.get();
                break;
            }
        if (!entry)
            return SceneLaneServe::NoEntry;
        clock.Mark(SceneLaneStage::KeyMatch);
        // An entry that ran its resolved-texture queries under the device word and bucket words that stand now, with the same
        // target decoded and the same fetch words, replays their answers. The words are compared again after the replay,
        // before anything of it is used. The pack and the stamps are checked on every root.
        const FastLaneMemo* replay = nullptr;
        if (tracking)
        {
            const auto* const held = entry->lane.get();
            auto              fate = SceneLaneEpochFate::First;
            if (held && held->decoded == epochIo.decoded)
            {
                epochIo.newFrame = held->frame != submission.frame;
                if (held->excluded)
                    fate = SceneLaneEpochFate::Excluded;
                else if (held->epoch != seen || !SceneInputHolds(seen) || !memoBucketsHold(*held))
                {
                    fate            = SceneLaneEpochFate::Moved;
                    epochIo.movedBy = movedByOf(*held, seen);
                }
                else if (!memoFetchHolds(*held, shadow))
                    fate = SceneLaneEpochFate::Fetch;
                else
                    replay = held;
            }
            epochIo.fate = fate;
            if (!replay && entry->lane)
                entry->lane->epoch = 0;
        }
        if (entryStale(*entry, pack))
            return SceneLaneServe::Stale;
        if (!stampsCurrent(*entry))
            return SceneLaneServe::Stamp;
        auto&      record  = *entry->record;
        const auto epoch   = GuestShaderEpoch();
        bool       renewed = false;
        if (!renew || submission.deferral)
        {
            if (entry->leader || record.hooks != epoch || record.frame != submission.frame)
                return SceneLaneServe::Record;
        }
        else
        {
            if (entry->leader)
                return SceneLaneServe::RenewLeader;
            if (record.hooks != epoch)
                return SceneLaneServe::RenewEpoch;
            // Another thread may create or release a shader, and rewrite bytes already compared, while the journal is read:
            // the epoch is read again after it, and a move leaves the record unrenewed for the chain.
            if (record.frame != submission.frame)
            {
                // Leave this candidate to the chain's normal renewal and verification checks.
                if (state.fastVerify && ++state.renewSeen % state.fastVerify == 0)
                    return SceneLaneServe::RenewVerify;
                if (!read.view || !record.journal.Current(read.view))
                    return SceneLaneServe::RenewChanged;
                if (const auto hook = renewJournalHook.load(std::memory_order_relaxed))
                    hook();
                if (GuestShaderEpoch() != epoch)
                    return SceneLaneServe::RenewEpoch;
                renewed = true;
            }
        }
        auto* const drawTemplate = entry->drawTemplate;
        if (!templateFactsHold(*drawTemplate, shadow, record.vertexRegisters, record.pixelRegisters, impl->family, laneOptions.load(std::memory_order_relaxed) & kLaneListedMemo ? pack.generation() : 0))
            return SceneLaneServe::Facts;
        if (state.fastVerify && (state.fastHitsSeen + 1) % state.fastVerify == 0)
        {
            if (replay)
                epochIo.fate = SceneLaneEpochFate::Verify;
            return SceneLaneServe::Verify;
        }
        clock.Mark(SceneLaneStage::Checks);
        ResolvedSlots   resolved;
        SceneQueryNotes taken;
        if (replay)
        {
            for (const auto& answer : replay->answers)
                resolved[answer.slot] = answer.texture;
            epochIo.counts = replay->counts;
            if (const auto hook = sceneInputReplayHook.load(std::memory_order_relaxed))
                hook();
            // The replay stands only if no mutation began or finished since the words were read: the answers
            // are those a live check would give now. Otherwise they are dropped, and the root runs what it
            // skipped.
            if (SceneInputHolds(seen) && memoBucketsHold(*replay))
                epochIo.fate = SceneLaneEpochFate::Fast;
            else
            {
                resolved           = {};
                epochIo.counts     = {};
                epochIo.fate       = SceneLaneEpochFate::Moved;
                epochIo.movedBy    = movedByOf(*replay, seen);
                entry->lane->epoch = 0;
                replay             = nullptr;
            }
        }
        std::array<std::uint64_t, 32> stamps{};
        if (tracking && !replay)
            for (const auto& slot : entry->slots)
                stamps[slot.slot] = SceneInputBucketWord(slotBucketOf(shadow, slot.slot));
        ShadowRaceProbe probe;
        if (!replay && !entry->slots.empty())
        {
            if (ShadowRaceProbeOn())
                probe.Arm(shadow, header);
            const QueryNoted noted(tracking, taken);
            switch (askSlots(lock, state, *entry, record, pack, read, submission.operationMark, shadow, resolved, true))
            {
                case SlotAsk::Same:
                    break;
                case SlotAsk::Pattern:
                    return SceneLaneServe::Slots;
                case SlotAsk::Table:
                case SlotAsk::Stamp:
                case SlotAsk::Epoch:
                    return SceneLaneServe::Changed;
            }
        }
        clock.Mark(SceneLaneStage::Queries);
        if (!templateResolves(*drawTemplate, resolved))
            return SceneLaneServe::Facts;
        // The query waited with the lock off, so another thread may have counted hits: the interval is read
        // again under the lock the rest of this call keeps, where nothing else can move it.
        if (state.fastVerify && (state.fastHitsSeen + 1) % state.fastVerify == 0)
            return SceneLaneServe::Verify;
        // What the checks and queries came to is remembered when no input moved or was moving while they ran, which the
        // epoch read before the views says. It is built here, where it can throw before anything is staged, and takes
        // its entry's memo only after the hit is staged.
        thread_local FastLaneMemo scratch;
        FastLaneMemo*             built = nullptr;
        bool                      quiet = tracking && !replay && SceneInputHolds(seen);
        if (quiet)
            for (const auto& slot : entry->slots)
                quiet = quiet && SceneInputQuiet(stamps[slot.slot]) && SceneInputBucketWord(slotBucketOf(shadow, slot.slot)) == stamps[slot.slot];
        if (quiet)
        {
            if (!entry->lane)
                entry->lane = std::make_unique<FastLaneMemo>();
            built = &scratch;
            built->answers.clear();
            built->epoch    = 0;
            built->frame    = submission.frame;
            built->decoded  = epochIo.decoded;
            built->excluded = taken.impure || taken.asked != entry->slots.size();
            built->counts   = {};
            if (!built->excluded)
            {
                built->epoch  = seen;
                built->counts = taken.counts;
                for (const auto& slot : entry->slots)
                {
                    auto& answer = built->answers.emplace_back();
                    answer.slot  = slot.slot;
                    for (std::size_t i = 0; i < answer.fetch.size(); ++i)
                        answer.fetch[i] = word(shadow, 0x480 + slot.slot * 24 + i * 4);
                    answer.texture = resolved[slot.slot];
                    answer.bucket  = static_cast<std::uint32_t>(slotBucketOf(shadow, slot.slot));
                    answer.word    = stamps[slot.slot];
                }
            }
        }
        // CaptureHit numbers the hit in its chain of constants only after every step of it that can throw, so a throw
        // leaves the chain where it was and nothing counted: the draw goes to the chain, which stages it again.
        probe.Compare(*entry, shadow, header);
        try
        {
            stageFastHit(*entry, shadow, resolved, submission.Graphics());
        }
        catch (...)
        {
            return SceneLaneServe::Failed;
        }
        if (renewed)
        {
            record.frame = submission.frame;
            ++counters.revalidated;
        }
        if (built)
            entry->lane->Adopt(*built);
        else if (replay)
            entry->lane->frame = submission.frame;
        // From here the hit is published, and an exception ends as it does in ServeRepeat and the build
        // around it: a std::exception counts as ineligible and the hit stands, any other discards the hit.
        auto outcome = SuccessorOutcome::None;
        try
        {
            LeaderTally tally(counters, state.leaderFast && submission.caller == kLeaderDrawCaller);
            tally.result     = LeaderTally::Result::SceneHit;
            verifyingClaimed = false;
            ++counters.lookups;
            if (state.lastFrame != submission.frame)
            {
                state.lastFrame = submission.frame;
                ++counters.framesSeen;
            }
            if (laneOptions.load(std::memory_order_relaxed) & kLanePrefetch)
                outcome = noteSuccessor(state, *entry);
            epochIo.prefetch = outcome;
            commitFastHit(state, *bucket, *entry, false);
        }
        catch (const std::exception&)
        {
            ++counters.ineligible;
        }
        catch (...)
        {
            DiscardNativeDrawHit();
            return SceneLaneServe::Rejected;
        }
        clock.Mark(SceneLaneStage::Capture);
        epochIo.renewed = renewed;
        return SceneLaneServe::Hit;
    }
    catch (...)
    {
        return SceneLaneServe::Failed;
    }
}

void SceneCorpusFamily::EndLookup(std::optional<std::size_t> claimedBy) const
{
    if (!fastFate.open)
        return;
    const auto note = fastFate;
    fastFate        = {};
    auto  lock      = SceneBuildCacheAccess::Lock(*impl->build);
    auto& audit     = SceneBuildCacheAccess::State(*impl->build).fastCounters.audit;
    using Fate      = SceneDrawFastAudit::Fate;
    const auto fate = claimedBy ? Fate::ClaimedEarlier : note.fate;
    ++audit.fates[std::size_t(fate)][note.cause];
    if (claimedBy)
        ++audit.claimedBy[std::min(*claimedBy, SceneDrawFastAudit::kClaimers - 1)];
    if (fate == Fate::Filed)
        ++audit.filed[std::size_t(note.why)][note.cause];
}

void SetSceneLaneOptions(bool listedMemo, bool successorPrefetch) noexcept
{
    laneOptions.store((listedMemo ? kLaneListedMemo : 0U) | (successorPrefetch ? kLanePrefetch : 0U), std::memory_order_relaxed);
}

bool SceneLaneSuccessorPrefetchOn() noexcept
{
    return (laneOptions.load(std::memory_order_relaxed) & kLanePrefetch) != 0;
}

void SetSceneRenewJournalHook(SceneRenewJournalHook hook) noexcept
{
    renewJournalHook.store(hook, std::memory_order_relaxed);
}

void SceneDrawFastAudit::Subtract(const SceneDrawFastAudit& before)
{
    for (std::size_t i = 0; i < fates.size(); ++i)
        for (std::size_t c = 0; c < kCauses; ++c)
            fates[i][c] -= before.fates[i][c];
    for (std::size_t i = 0; i < filed.size(); ++i)
        for (std::size_t c = 0; c < kCauses; ++c)
            filed[i][c] -= before.filed[i][c];
    for (std::size_t i = 0; i < claimedBy.size(); ++i)
        claimedBy[i] -= before.claimedBy[i];
    for (std::size_t k = 0; k < unmirrored.size(); ++k)
        for (std::size_t s = 0; s < kSizeClasses; ++s)
            unmirrored[k][s] -= before.unmirrored[k][s];
}

void SceneDrawFastAudit::Add(const SceneDrawFastAudit& other)
{
    for (std::size_t i = 0; i < fates.size(); ++i)
        for (std::size_t c = 0; c < kCauses; ++c)
            fates[i][c] += other.fates[i][c];
    for (std::size_t i = 0; i < filed.size(); ++i)
        for (std::size_t c = 0; c < kCauses; ++c)
            filed[i][c] += other.filed[i][c];
    for (std::size_t i = 0; i < claimedBy.size(); ++i)
        claimedBy[i] += other.claimedBy[i];
    for (std::size_t k = 0; k < unmirrored.size(); ++k)
        for (std::size_t s = 0; s < kSizeClasses; ++s)
            unmirrored[k][s] += other.unmirrored[k][s];
}

std::string SceneDrawFastAudit::Format() const
{
    static constexpr const char* kFates[] = {
        "unset (no decision recorded)", "claimed by an earlier family", "scene reader declined (not a scene shape)", "scene reader refused", "shader identity refused", "depth only (no pixel shader)", "pixel code unusable", "draw memo off", "unkeyable inputs", "memo admission: first sighting, not kept", "template not stored (recipe ids)", "scene build refused the draw", "ineligible: no index header or view", "ineligible: unmirrored bytes", "ineligible: state or texture slots", "ineligible: pixel stage in an earlier family's list", "ineligible: no covering read scope", "ineligible: resolved texture id 0", "ineligible: shader journal unreadable", "ineligible: deferred read outside its snapshot", "ineligible: threw", "filed in the table"
    };
    static constexpr const char* kWhys[] = {
        "the hash held entries", "entries dropped by a template sweep", "entries dropped by a table clear", "hash met before, never filed", "new hash, only the caller differs", "new hash, only r3 differs", "new hash, only r4..r7 differ", "new hash, only the shaders or declaration differ", "new hash, only the index object differs", "new hash, only stream 0's fetch constant differs", "new hash, only the index header differs", "new hash, any of several single ingredients would explain it", "new hash, several ingredients differ"
    };
    static_assert(std::size(kFates) == std::size_t(Fate::Count) && std::size(kWhys) == std::size_t(Why::Count));
    static constexpr std::array<const char*, kGuestResourceKindCount> kKinds{ "texture", "vertex buffer", "index buffer", "surface" };
    std::array<std::uint64_t, kCauses>                                totals{};
    for (const auto& row : fates)
        for (std::size_t c = 0; c < kCauses; ++c)
            totals[c] += row[c];
    if (!totals[0] && !totals[1] && !totals[2])
        return {};
    std::string text = std::format("fast lookups that missed, by what became of the draw:                                   no_entry      key    other\n");
    const auto  row  = [&](const char* name, const std::array<std::uint64_t, kCauses>& counts)
    {
        if (counts[0] || counts[1] || counts[2])
            text += std::format("  {:<64}{:>9}{:>9}{:>9}\n", name, counts[0], counts[1], counts[2]);
    };
    for (std::size_t i = 1; i < fates.size(); ++i)
        row(kFates[i], fates[i]);
    row("unset (no decision recorded)", fates[0]);
    row("total", totals);
    for (std::size_t i = 0; i < claimedBy.size(); ++i)
        if (claimedBy[i])
            text += std::format("  claimed by family {} of the composition: {}\n", i, claimedBy[i]);
    text += "filed again, by why no entry served it:\n";
    for (std::size_t i = 0; i < filed.size(); ++i)
        row(kWhys[i], filed[i]);
    for (std::size_t k = 0; k < unmirrored.size(); ++k)
    {
        std::string sizes;
        for (std::size_t s = 0; s < kSizeClasses; ++s)
            if (unmirrored[k][s])
                sizes += std::format(" {}:{}", s == 0 ? std::string("<256") : s + 1 == kSizeClasses ? std::format(">={}", 1U << (s + 7))
                                                                                                    : std::format("{}..{}", 1U << (s + 7), (1U << (s + 8)) - 1),
                                     unmirrored[k][s]);
        if (!sizes.empty())
            text += std::format("unmirrored {} (first such read of a draw, by size):{}\n", kKinds[k], sizes);
    }
    return text;
}

void SceneCorpusFamily::TimeFastStages(SceneDrawFastStages* sink) const
{
    auto lock                                             = SceneBuildCacheAccess::Lock(*impl->build);
    SceneBuildCacheAccess::State(*impl->build).fastStages = sink;
}

SceneDrawFastCounters SceneCorpusFamily::Counters(bool reset) const
{
    return impl->build->FastCounters(reset);
}

std::uint64_t SceneCorpusFamily::LastServedSerial() const
{
    auto        lock = SceneBuildCacheAccess::Lock(*impl->build);
    const auto* last = SceneBuildCacheAccess::State(*impl->build).fast.LastServed();
    return last ? last->serial : 0;
}

bool SceneCorpusFamily::EraseEntry(std::uint64_t serial) const
{
    auto             lock  = SceneBuildCacheAccess::Lock(*impl->build);
    auto&            state = SceneBuildCacheAccess::State(*impl->build);
    const FastEntry* found = nullptr;
    state.fast.ForEach([&](const FastEntry& entry)
                       {
                           if (entry.serial == serial)
                               found = &entry;
                       });
    if (found)
        state.fast.Erase(found);
    return found != nullptr;
}

std::size_t SceneCorpusFamily::DrawMemoBytes() const
{
    return impl->build->DrawMemoBytes();
}

void SceneCorpusFamily::Judge(const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool wasBuilt) const
{
    const char* difference = nullptr;
    std::string cause;
    if (!wasBuilt)
        cause = "families built nothing: " + builtDetail.substr(0, 64);
    else if (servedDetail != builtDetail)
        cause = "detail";
    else if ((difference = recipeDifference(served, built)))
        cause = difference;
    auto  lock     = SceneBuildCacheAccess::Lock(*impl->build);
    auto& counters = SceneBuildCacheAccess::State(*impl->build).fastCounters;
    ++counters.verified;
    counters.leader.verified += verifyingClaimed;
    if (cause.empty())
        return;
    ++counters.mismatches;
    counters.leader.mismatches += verifyingClaimed;
    if (verifyingClaimed)
        cause = "leader: " + cause;
    constexpr std::size_t kMaxCauses = 32;
    if (counters.causes.size() < kMaxCauses && std::ranges::find(counters.causes, cause) == counters.causes.end())
    {
        counters.causes.push_back(cause);
        REXLOG_ERROR("Draw fast path served a draw the families build differently: {}", cause);
    }
}

namespace
{

struct ActiveClaim
{
    SceneCorpusFamily::Impl*    impl       = nullptr;
    const NativeDrawSubmission* submission = nullptr;
    std::uint64_t               epoch      = 0;
    std::size_t                 claimant   = 0;
};

thread_local ActiveClaim activeClaim;

bool constantsPatchable(const IndexedBufferDrawInputs& inputs, const NativeDrawReplayRecipe& native)
{
    std::vector<std::uint8_t> vertex, pixel;
    constantFiles(inputs.state, inputs.vertexLiteralRegisters, inputs.pixelLiteralRegisters, vertex, pixel);
    if (vertex != native.vertexConstants || pixel != native.pixelConstants)
        return false;
    if (!native.userClipPlane)
        return true;
    std::array<std::uint8_t, 16> plane;
    swapWords(plane.data(), inputs.state.data() + kSceneClipPlaneWords.begin, 4);
    return native.sharedConstants.size() >= kNativeGameplayUserClipPlaneOffset + plane.size() &&
           std::memcmp(native.sharedConstants.data() + kNativeGameplayUserClipPlaneOffset, plane.data(), plane.size()) == 0;
}

} // namespace

bool SceneShaderReadsMatch(const ReadMemory& read, const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity)
{
    GuestReadJournal   journal;
    const ShaderPieces pieces(inputs, identity);
    try
    {
        return journalShaderReads(read, inputs, journal, &pieces);
    }
    catch (const std::exception&)
    {
        return false;
    }
}

bool SceneClaimActive() noexcept
{
    return activeClaim.impl != nullptr;
}

bool SceneVerifyingClaimedHit() noexcept
{
    return verifyingClaimed;
}

SceneClaimScope::SceneClaimScope(const SceneCorpusFamily& scene, const NativeDrawSubmission& submission) noexcept
{
    auto& impl = *scene.impl;
    if (!liveLeaderFast.load(std::memory_order_relaxed) || submission.hook != NativeDrawHook::IndexedBuffer || submission.caller != kLeaderDrawCaller || activeClaim.impl ||
        impl.vouched.load(std::memory_order_relaxed) == SceneCorpusFamily::Impl::kUnvouched)
        return;
    activeClaim = { &impl, &submission, GuestShaderEpoch(), 0 };
    armed       = true;
}

SceneClaimScope::~SceneClaimScope()
{
    if (armed)
        activeClaim = {};
}

void SceneClaimScope::Claimant(std::size_t position) noexcept
{
    if (activeClaim.impl)
        activeClaim.claimant = position;
}

void OfferClaimedDraw(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeDrawReplayRecipe& native, ClaimedDrawFacts facts)
{
    const auto claim = activeClaim;
    if (!claim.impl || inputs.arguments.caller != kLeaderDrawCaller)
        return;
    auto& impl  = *claim.impl;
    auto  lock  = SceneBuildCacheAccess::Lock(*impl.build);
    auto& state = SceneBuildCacheAccess::State(*impl.build);
    if (!state.leaderFast || !state.fastOn || !state.drawMemoOn)
        return;
    auto& leader = state.fastCounters.leader;
    try
    {
        const bool resolved = std::ranges::all_of(facts.resolved, [&](const auto& slot)
                                                  {
                                                      const auto& answer = slot.first < inputs.textureResolved.size() ? inputs.textureResolved[slot.first] : std::nullopt;
                                                      return answer && answer->frameTextureId && slot.second < native.textures.size() && native.textures[slot.second].frameTextureId == answer->frameTextureId;
                                                  });
        if (!resolved || inputs.state.size() != kStateBytes || !constantsPatchable(inputs, native))
        {
            ++leader.notFiled;
            return;
        }
        auto owned    = std::make_unique<DrawTemplate>();
        owned->native = std::make_shared<NativeDrawReplayRecipe>(native);
        // The template owns its geometry as immutable shared payloads, so each hit's copy of the recipe
        // shares them and the renderer sees a stable owner. The draw built now keeps its own.
        if (!owned->native->sharedVertexData && !owned->native->vertexData.empty())
        {
            owned->native->sharedVertexData = std::make_shared<const std::vector<std::uint8_t>>(std::move(owned->native->vertexData));
            owned->native->vertexData       = {};
        }
        if (!owned->native->sharedIndices && !owned->native->indices.empty())
        {
            owned->native->sharedIndices = std::make_shared<const NativeDrawReplayIndices>(std::move(owned->native->indices));
            owned->native->indices       = {};
        }
        if (facts.geometry && owned->native->sharedIndices && owned->native->sharedVertexData)
            *facts.geometry = { owned->native->sharedIndices, owned->native->sharedVertexData };
        std::vector<std::uint8_t>().swap(owned->native->vertexConstants);
        std::vector<std::uint8_t>().swap(owned->native->pixelConstants);
        owned->facts.c0x                 = facts.c0x;
        owned->facts.resolved            = std::move(facts.resolved);
        auto&               drawTemplate = *owned;
        const FastRecording note{ claim.submission, &impl.read, &impl.excluded, claim.epoch };
        recordFast(state, note, inputs, identity, *impl.pack, drawTemplate, &owned, claim.claimant, facts.kept, facts.query, impl.build->Id());
    }
    catch (const std::exception&)
    {
        ++leader.notFiled;
    }
}

NativeDrawFamily MakeSceneCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack)
{
    const auto* manifest = pack ? pack->FindFamily("scene") : nullptr;
    if (!manifest)
        throw std::invalid_argument("scene_family_missing");
    auto cache = std::make_shared<LeaderTextureCache>();

    std::vector<std::string_view> depthOnly;
    for (const auto& id : manifest->stages)
        if (const auto* stage = pack->FindStage(id); stage && !stage->pixel)
            depthOnly.push_back(stage->wordDigest);
    PatchedVertexDigest resolved = [pack, read](const IndexedBufferDrawInputs& inputs, std::uint32_t) -> std::string
    {
        CorpusVertexIdentity identity;
        std::string          error;
        NativeCorpusDraw     draw;
        if (!ReadCorpusVertexIdentity(inputs.arguments.graphics, objectSnapshot(read, inputs), identity, error) || !MakeNativeCorpusDraw(*pack, inputs, identity, draw, error) || draw.pixel() || !draw.vertex())
            return {};
        return std::string(draw.vertex()->wordDigest);
    };
    const auto liveBuild = std::make_shared<SceneBuildCache>(std::shared_ptr<const SceneDrawCatalog>{});
    if (const auto bytes = drawMemoBytesSeam.load(std::memory_order_relaxed), particleBytes = particleMemoBytesSeam.load(std::memory_order_relaxed); bytes || particleBytes)
        liveBuild->SeamDrawMemoBytes(bytes, particleBytes);
    if (liveSightings.load(std::memory_order_relaxed))
        liveBuild->SetDrawMemoSightings(true);
    const auto                            particle = liveParticlePlan.load(std::memory_order_relaxed);
    std::shared_ptr<ParticleCounterBlock> particleCounters;
    if (particle & 1)
    {
        liveBuild->EnableParticlePlan(particle & 2);
        const auto lock  = SceneBuildCacheAccess::Lock(*liveBuild);
        particleCounters = SceneBuildCacheAccess::State(*liveBuild).particleCounters;
    }
    {
        std::lock_guard lock(liveMemoMutex);
        liveMemoCache        = liveBuild;
        liveParticleCounters = particleCounters;
    }
    auto impl              = std::make_shared<SceneCorpusFamily::Impl>();
    impl->read             = read;
    impl->pack             = pack;
    impl->family           = *manifest;
    impl->cache            = cache;
    impl->build            = liveBuild;
    auto shaders           = SceneCorpusPixelShaders(*pack, *manifest);
    impl->excluded         = earlierPixelStages(*pack, shaders);
    impl->particle         = particle & 1;
    impl->particleCounters = std::move(particleCounters);
    if (impl->particle)
    {
        impl->frozenRead   = frozenParticleReads(read);
        impl->frozenReader = sceneReader(impl->frozenRead, pack, shaders, depthOnly, resolved, "scene_corpus_pixel", true);
    }
    impl->reader = sceneReader(read, pack, std::move(shaders), std::move(depthOnly), std::move(resolved), "scene_corpus_pixel", true);
    return SceneCorpusFamily(std::move(impl));
}

NativeDrawFamilyRegistration SceneDrawFamily()
{
    return { "scene catalog", "scene", "scene shader catalog", [](const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 auto catalog = std::make_shared<SceneDrawCatalog>();
                 if (!LoadSceneDrawCatalog(source, *catalog, error))
                     return false;
                 summary = std::format("({} specializations of {} pixel shaders, {} depth-only)", catalog->entries.size(), ScenePixelShaders(*catalog).size(), catalog->depthOnly.size());
                 family  = MakeSceneDrawFamily(std::move(read), std::move(catalog));
                 return true;
             },
             [](std::shared_ptr<const NativeCorpusPack> packOwner, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 const auto& pack     = *packOwner;
                 const auto* manifest = pack.FindFamily("scene");
                 if (!manifest)
                 {
                     error = "scene_family_missing";
                     return false;
                 }
                 if (manifest->contract != kSceneFamilyContract)
                 {
                     error = "scene_family_contract: " + manifest->contract;
                     return false;
                 }
                 std::size_t vertex = 0, pixel = 0;
                 for (const auto& id : manifest->stages)
                 {
                     const auto* stage = pack.FindStage(id);
                     if (!stage)
                     {
                         error = "scene_family_stage: " + id;
                         return false;
                     }
                     for (const auto& texture : stage->requirements.textures)
                         if (stage->pixel ? texture.slot >= kVertexTextureSlot : (texture.slot != kVertexTextureSlot || !stage->requirements.vertexTextureFetch))
                         {
                             error = "scene_family_texture_slot: " + id;
                             return false;
                         }
                     if (stage->pixel && !NativeCorpusExportsBoundTargets(*stage, 1))
                     {
                         error = "scene_family_color_targets: " + id;
                         return false;
                     }
                     (stage->pixel ? pixel : vertex)++;
                 }
                 if (!vertex || !pixel)
                 {
                     error = "scene_family_stages: needs a vertex and a pixel stage";
                     return false;
                 }
                 summary = std::format("({} vertex and {} pixel stages)", vertex, pixel);
                 family  = MakeSceneCorpusDrawFamily(std::move(read), std::move(packOwner));
                 return true;
             } };
}

} // namespace rerevved::gpu::guest_d3d
