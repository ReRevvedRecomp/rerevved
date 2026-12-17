#include "native_gameplay_shaders.h"

#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_input_epoch.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>

#include <rex/crypto/sha256.h>
#include <toml++/toml.hpp>

namespace rerevved::gpu
{
namespace
{

std::string requiredString(const toml::table& table, std::string_view name)
{
    const auto value = table[name].value<std::string>();
    if (!value || value->empty())
        throw std::runtime_error("missing gameplay shader string: " + std::string(name));
    return *value;
}

std::uint32_t requiredWord(const toml::table& table, std::string_view name)
{
    const auto value = table[name].value<std::int64_t>();
    if (!value || *value < 0 || std::uint64_t(*value) > UINT32_MAX)
        throw std::runtime_error("invalid gameplay shader word: " + std::string(name));
    return static_cast<std::uint32_t>(*value);
}

std::uint32_t optionalWord(const toml::table& table, std::string_view name, std::uint32_t fallback)
{
    if (!table.contains(name))
        return fallback;
    const auto value = table[name].value<std::int64_t>();
    if (!value || *value < 0 || std::uint64_t(*value) > UINT32_MAX)
        throw std::runtime_error("invalid gameplay shader specialization word: " + std::string(name));
    return static_cast<std::uint32_t>(*value);
}

std::int32_t optionalSignedWord(const toml::table& table, std::string_view name, std::int32_t fallback)
{
    if (!table.contains(name))
        return fallback;
    const auto value = table[name].value<std::int64_t>();
    if (!value || *value < INT32_MIN || *value > INT32_MAX)
        throw std::runtime_error("invalid gameplay shader specialization value: " + std::string(name));
    return static_cast<std::int32_t>(*value);
}

bool requiredBool(const toml::table& table, std::string_view name)
{
    const auto value = table[name].value<bool>();
    if (!value)
        throw std::runtime_error("missing gameplay shader boolean: " + std::string(name));
    return *value;
}

std::uint64_t requiredHash(const toml::table& table, std::string_view name)
{
    const auto    text   = requiredString(table, name);
    std::uint64_t result = 0;
    const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), result, 16);
    if (text.size() != 16 || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !result)
        throw std::runtime_error("invalid gameplay shader identity");
    return result;
}

std::string requiredDigest(const toml::table& table, std::string_view name)
{
    const auto value = requiredString(table, name);
    if (value.size() != 64 || value.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::runtime_error("invalid gameplay shader digest");
    return value;
}

std::vector<std::uint8_t> loadArtifact(const std::filesystem::path& root,
                                       const toml::table&           table,
                                       std::string_view             field,
                                       const std::string&           expected,
                                       NativeShaderFormat           format)
{
    const std::string_view      formatName = format == NativeShaderFormat::Dxil ? "DXIL" : "SPIR-V";
    const std::filesystem::path name(requiredString(table, field));
    if (name.is_absolute())
        throw std::runtime_error("gameplay shader path must be relative");
    const auto path     = std::filesystem::canonical(root / name);
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
        throw std::runtime_error("gameplay shader path escapes its directory");
    const auto size = std::filesystem::file_size(path);
    if (!size || size > 4U * 1024U * 1024U)
        throw std::runtime_error("gameplay shader exceeds the " + std::string(formatName) + " byte bound");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    std::ifstream             file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
        rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())) != expected)
        throw std::runtime_error("gameplay " + std::string(formatName) + " does not match its interface digest");
    return bytes;
}

std::int64_t catalogSchema(const toml::table& table, std::string_view refusal)
{
    const auto schema = table["schema_version"].value_or<std::int64_t>(0);
    if (schema != 1 && schema != 2)
        throw std::runtime_error(std::string(refusal));
    return schema;
}

std::string entryName(const toml::table& entry)
{
    if (const auto id = entry["id"].value<std::string>())
        return *id;
    return entry["vertex_hash"].value_or<std::string>("") + "-" + entry["pixel_hash"].value_or<std::string>("");
}

struct StageArtifact
{
    std::string               digest;
    std::vector<std::uint8_t> bytes;
};

StageArtifact loadStage(const std::filesystem::path& root,
                        const toml::table&           entry,
                        std::int64_t                 schema,
                        std::string_view             stage,
                        NativeShaderFormat           format)
{
    const std::string prefix(stage);
    StageArtifact     artifact;
    if (schema == 1)
    {
        if (format != NativeShaderFormat::Dxil)
            throw std::runtime_error("shader_format_missing: " + entryName(entry));
        artifact.digest = requiredDigest(entry, prefix + "_dxil_sha256");
        artifact.bytes  = loadArtifact(root, entry, prefix + "_file", artifact.digest, format);
        return artifact;
    }
    if (entry.contains(prefix + "_file") || entry.contains(prefix + "_dxil_sha256"))
        throw std::runtime_error("gameplay shader schema 2 entry carries schema 1 artifact keys");
    const auto* table = entry[prefix + (format == NativeShaderFormat::Dxil ? "_dxil" : "_spirv")].as_table();
    if (!table || table->empty())
        throw std::runtime_error("shader_format_missing: " + entryName(entry));
    artifact.digest = requiredDigest(*table, "sha256");
    artifact.bytes  = loadArtifact(root, *table, "file", artifact.digest, format);
    return artifact;
}

} // namespace

bool LoadNativeGameplayShaders(const std::filesystem::path&                directory,
                               std::vector<NativeGameplayShaderInterface>& shaders,
                               std::string&                                error,
                               NativeShaderFormat                          format)
{
    shaders.clear();
    error.clear();
    try
    {
        const auto root = std::filesystem::canonical(directory);
        const auto path = root / "shaders.toml";
        if (std::filesystem::file_size(path) > 1024U * 1024U)
            throw std::runtime_error("gameplay shader catalog exceeds the metadata bound");
        const auto        table   = toml::parse_file(path.string());
        const auto* const entries = table["shaders"].as_array();
        const auto        schema  = catalogSchema(table, "gameplay shader catalog requires schema 1 or 2 and shader entries");
        if (!entries || entries->empty())
            throw std::runtime_error("gameplay shader catalog requires schema 1 or 2 and shader entries");
        using Key = std::tuple<std::uint64_t,
                               std::uint64_t,
                               std::uint32_t,
                               std::uint32_t,
                               std::uint32_t,
                               bool,
                               std::uint32_t,
                               std::uint32_t,
                               std::int32_t,
                               std::uint32_t,
                               std::uint32_t,
                               std::uint32_t,
                               std::uint32_t,
                               bool,
                               bool>;
        std::set<Key> identities;
        for (const auto& node : *entries)
        {
            const auto* entry = node.as_table();
            if (!entry)
                throw std::runtime_error("gameplay shader entry must be a table");
            NativeGameplayShaderInterface shader;
            shader.vertexShaderHash      = requiredHash(*entry, "vertex_hash");
            shader.pixelShaderHash       = requiredHash(*entry, "pixel_hash");
            shader.vertexGuestWordDigest = requiredDigest(*entry, "vertex_word_sha256");
            shader.pixelGuestWordDigest  = requiredDigest(*entry, "pixel_word_sha256");
            auto vertex                  = loadStage(root, *entry, schema, "vertex", format);
            auto pixel                   = loadStage(root, *entry, schema, "pixel", format);
            if (format == NativeShaderFormat::Dxil)
            {
                shader.vertexDxilDigest = std::move(vertex.digest);
                shader.pixelDxilDigest  = std::move(pixel.digest);
                shader.vertexShaderDxil = std::move(vertex.bytes);
                shader.pixelShaderDxil  = std::move(pixel.bytes);
            }
            else
            {
                shader.vertexSpirvDigest = std::move(vertex.digest);
                shader.pixelSpirvDigest  = std::move(pixel.digest);
                shader.vertexShaderSpirv = std::move(vertex.bytes);
                shader.pixelShaderSpirv  = std::move(pixel.bytes);
            }
            shader.alphaTestEnabled    = requiredBool(*entry, "alpha_test");
            shader.alphaTestCompare    = requiredWord(*entry, "alpha_compare");
            shader.rasterizedDepth     = requiredBool(*entry, "rasterized_depth");
            shader.independentSamplers = requiredBool(*entry, "independent_samplers");
            if (!shader.independentSamplers)
                throw std::runtime_error("gameplay shaders require independent samplers");
            shader.colorTargetFormat = optionalWord(*entry, "color_format", 0);
            shader.colorExpBias      = optionalSignedWord(*entry, "color_exp_bias", 0);
            shader.sampleCount       = optionalWord(*entry, "sample_count", 4);
            shader.sampleMask        = optionalWord(*entry, "sample_mask", 9);
            if (shader.colorTargetFormat != 0 && shader.colorTargetFormat != 2 && shader.colorTargetFormat != 4)
                throw std::runtime_error("unsupported gameplay shader target format");
            if (shader.colorExpBias < -32 || shader.colorExpBias > 31 ||
                (shader.colorTargetFormat != 4 && shader.colorExpBias != 0))
                throw std::runtime_error("unsupported gameplay shader color exponent bias");
            if (!((shader.sampleCount == 1 && shader.sampleMask == 1) ||
                  (shader.sampleCount == 4 && shader.sampleMask == 9)))
                throw std::runtime_error("unsupported gameplay shader sample state");
            // build-native-shaders.py admits a second target of k_8_8_8_8 or
            // k_2_10_10_10; its format exists only with that target.
            shader.colorTargetCount = optionalWord(*entry, "color_targets", 1);
            shader.color1Format     = optionalWord(*entry, "color1_format", 0);
            if ((shader.colorTargetCount != 1 && shader.colorTargetCount != 2) ||
                (shader.colorTargetCount == 1 ? entry->contains("color1_format")
                                              : !entry->contains("color1_format") || (shader.color1Format != 0 && shader.color1Format != 2)))
                throw std::runtime_error("unsupported gameplay shader color targets");
            const auto program              = requiredWord(*entry, "program");
            const auto context              = requiredWord(*entry, "context");
            const auto interpolators        = requiredWord(*entry, "interpolators");
            shader.generatedPixelParameters = entry->contains("generated_pixel_parameters") &&
                                              requiredBool(*entry, "generated_pixel_parameters");
            if (shader.generatedPixelParameters != bool(program & (1U << 18)))
                throw std::runtime_error("gameplay shader generated pixel parameter specialization is missing or mismatched");
            // Absent means the VS expects the guest viewport transform.
            shader.screenSpacePosition = entry->contains("screen_space_position") &&
                                         requiredBool(*entry, "screen_space_position");
            // Absent means guest clipping without user clip planes.
            shader.userClipPlane = entry->contains("user_clip_plane") && requiredBool(*entry, "user_clip_plane");
            if (shader.userClipPlane && shader.screenSpacePosition)
                throw std::runtime_error("gameplay shader user clip plane requires guest clipping");
            shader.shaderProgram       = program;
            shader.shaderContext       = context;
            shader.shaderInterpolators = interpolators;
            if (!identities.emplace(shader.vertexShaderHash,
                                    shader.pixelShaderHash,
                                    program,
                                    context,
                                    interpolators,
                                    shader.alphaTestEnabled,
                                    shader.alphaTestCompare,
                                    shader.colorTargetFormat,
                                    shader.colorExpBias,
                                    shader.sampleCount,
                                    shader.sampleMask,
                                    shader.colorTargetCount,
                                    shader.color1Format,
                                    shader.screenSpacePosition,
                                    shader.userClipPlane)
                     .second)
                throw std::runtime_error("duplicate gameplay shader specialization");
            const auto* attributes = (*entry)["attributes"].as_array();
            const auto* slots      = (*entry)["texture_fetches"].as_array();
            const auto* dimensions = (*entry)["texture_dimensions"].as_array();
            if (!attributes || attributes->empty() || attributes->size() > 16 || !slots || slots->size() > kNativeDrawReplayTextureSlots ||
                !dimensions || dimensions->size() != slots->size())
                throw std::runtime_error("invalid gameplay shader input interface");
            for (const auto& attributeNode : *attributes)
            {
                const auto* attribute = attributeNode.as_table();
                if (!attribute)
                    throw std::runtime_error("gameplay vertex attribute must be a table");
                NativeGameplayVertexAttribute value;
                value.fetchConstant = requiredWord(*attribute, "fetch");
                value.strideBytes   = requiredWord(*attribute, "stride_bytes");
                value.format        = requiredWord(*attribute, "format");
                const auto offset   = (*attribute)["offset_bytes"].value<std::int64_t>();
                if (!offset || *offset < INT32_MIN || *offset > INT32_MAX)
                    throw std::runtime_error("invalid gameplay vertex attribute offset");
                value.offsetBytes = static_cast<std::int32_t>(*offset);
                value.isSigned    = requiredBool(*attribute, "signed");
                value.normalized  = requiredBool(*attribute, "normalized");
                shader.vertexAttributes.push_back(value);
            }
            std::uint32_t mask = 0;
            for (const auto& slotNode : *slots)
            {
                const auto slot = slotNode.value<std::int64_t>();
                if (!slot || *slot < 0 || *slot > 31 || (mask & (1U << *slot)))
                    throw std::runtime_error("invalid or duplicate gameplay texture slot");
                mask |= 1U << *slot;
                shader.textureFetchSlots.push_back(static_cast<std::uint32_t>(*slot));
            }
            for (const auto& dimensionNode : *dimensions)
            {
                const auto dimension = dimensionNode.value<std::string>();
                if (!dimension || (*dimension != "2d" && *dimension != "cube"))
                    throw std::runtime_error("unsupported gameplay texture dimension");
                shader.textureDimensions.push_back(*dimension == "cube" ? NativeDrawReplayTextureDimension::TextureCube
                                                                        : NativeDrawReplayTextureDimension::Texture2D);
            }
            shaders.push_back(std::move(shader));
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        shaders.clear();
        error = exception.what();
        return false;
    }
}

bool LoadNativeDepthOnlyShaders(const std::filesystem::path&                directory,
                                std::vector<NativeGameplayShaderInterface>& shaders,
                                std::string&                                error,
                                NativeShaderFormat                          format)
{
    shaders.clear();
    error.clear();
    try
    {
        const auto root = std::filesystem::canonical(directory);
        const auto path = root / "depth-only.toml";
        if (!std::filesystem::exists(path))
            return true;
        if (std::filesystem::file_size(path) > 1024U * 1024U)
            throw std::runtime_error("depth-only shader list exceeds the metadata bound");
        const auto        table   = toml::parse_file(path.string());
        const auto* const entries = table["depth_only"].as_array();
        const auto        schema  = catalogSchema(table, "depth-only shader list requires schema 1 or 2 and entries");
        if (!entries || entries->empty())
            throw std::runtime_error("depth-only shader list requires schema 1 or 2 and entries");
        std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t, std::uint32_t>> identities;
        for (const auto& node : *entries)
        {
            const auto* entry = node.as_table();
            if (!entry)
                throw std::runtime_error("depth-only shader entry must be a table");
            NativeGameplayShaderInterface shader;
            shader.depthOnly             = true;
            shader.vertexShaderHash      = requiredHash(*entry, "vertex_hash");
            shader.vertexGuestWordDigest = requiredDigest(*entry, "vertex_word_sha256");
            requiredString(*entry, "id");
            if (schema == 2 && (entry->contains("pixel_dxil") || entry->contains("pixel_spirv") || entry->contains("pixel_file") ||
                                entry->contains("pixel_dxil_sha256")))
                throw std::runtime_error("depth-only shader entry carries a pixel artifact");
            auto vertex = loadStage(root, *entry, schema, "vertex", format);
            if (format == NativeShaderFormat::Dxil)
            {
                shader.vertexDxilDigest = std::move(vertex.digest);
                shader.vertexShaderDxil = std::move(vertex.bytes);
            }
            else
            {
                shader.vertexSpirvDigest = std::move(vertex.digest);
                shader.vertexShaderSpirv = std::move(vertex.bytes);
            }
            requiredString(*entry, "caller");
            shader.rasterizedDepth     = true;
            shader.independentSamplers = true;
            shader.shaderProgram       = requiredWord(*entry, "program");
            shader.shaderContext       = requiredWord(*entry, "context");
            shader.shaderInterpolators = requiredWord(*entry, "interpolators");
            if (requiredWord(*entry, "mode_control") != 5 || requiredWord(*entry, "color_mask") != 0)
                throw std::runtime_error("depth-only shader entry requires mode_control 5 and color_mask 0");
            if (shader.shaderProgram & (1U << 18))
                throw std::runtime_error("depth-only shader entry generates pixel parameters");
            if (!identities.emplace(shader.vertexShaderHash, shader.shaderProgram, shader.shaderContext, shader.shaderInterpolators).second)
                throw std::runtime_error("duplicate depth-only shader entry");
            shaders.push_back(std::move(shader));
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        shaders.clear();
        error = exception.what();
        return false;
    }
}

NativeCorpusPack::NativeCorpusPack() noexcept                              = default;
NativeCorpusPack::~NativeCorpusPack()                                      = default;
NativeCorpusPack::NativeCorpusPack(NativeCorpusPack&&) noexcept            = default;
NativeCorpusPack& NativeCorpusPack::operator=(NativeCorpusPack&&) noexcept = default;

const NativeCorpusStage* NativeCorpusPack::FindStage(std::string_view id) const noexcept
{
    const auto found = std::ranges::find(stages_, id, &NativeCorpusStage::id);
    return found == stages_.end() ? nullptr : &*found;
}

const NativeCorpusStage* NativeCorpusPack::FindPixelStage(std::string_view wordDigest, bool* ambiguous) const noexcept
{
    const NativeCorpusStage* match = nullptr;
    bool                     many  = false;
    for (const auto& stage : stages_)
        if (stage.pixel && stage.wordDigest == wordDigest)
        {
            many  = many || match;
            match = &stage;
        }
    if (ambiguous)
        *ambiguous = many;
    return many ? nullptr : match;
}

const NativeCorpusFamily* NativeCorpusPack::FindFamily(std::string_view name) const noexcept
{
    const auto found = std::ranges::find(families_, name, &NativeCorpusFamily::name);
    return found == families_.end() ? nullptr : &*found;
}

std::span<const guest_d3d::PreparedCorpusVertexStage> NativeCorpusPack::PreparedVertexStages() const noexcept
{
    return prepared_;
}

const NativeCorpusStage* NativeCorpusPack::VertexStage(std::size_t candidate) const noexcept
{
    return candidate < vertexOrder_.size() ? &stages_[vertexOrder_[candidate]] : nullptr;
}

namespace
{

constexpr std::size_t kPackMetadataBound = 1024U * 1024U;
constexpr std::size_t kPackObjectBound   = 4U * 1024U * 1024U;
constexpr std::size_t kPackListBound     = 4096;

[[noreturn]] void refuse(const std::string& reason)
{
    throw std::runtime_error(reason);
}

void onlyKeys(const toml::table& table, std::initializer_list<std::string_view> allowed, const std::string& where)
{
    for (const auto& [key, value] : table)
        if (std::ranges::find(allowed, std::string_view(key.str())) == allowed.end())
            refuse("corpus_pack_unknown_key: " + where + ": " + std::string(key.str()));
}

const toml::table& tableAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto* value = table[name].as_table();
    if (!value)
        refuse("corpus_pack_field: " + where + ": " + std::string(name) + " must be a table");
    return *value;
}

const toml::array& arrayAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto* value = table[name].as_array();
    if (!value || value->size() > kPackListBound)
        refuse("corpus_pack_field: " + where + ": " + std::string(name) + " must be a bounded array");
    return *value;
}

std::string stringAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto value = table[name].value<std::string>();
    if (!value || value->empty() || value->size() > 256)
        refuse("corpus_pack_field: " + where + ": " + std::string(name) + " must be a short string");
    return *value;
}

bool boolAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto value = table[name].value<bool>();
    if (!value)
        refuse("corpus_pack_field: " + where + ": " + std::string(name) + " must be a boolean");
    return *value;
}

bool optionalBoolAt(const toml::table& table, std::string_view name, const std::string& where)
{
    return table.contains(name) && boolAt(table, name, where);
}

std::uint32_t wordOf(const toml::node& node, const std::string& where)
{
    const auto value = node.value<std::int64_t>();
    if (!value || *value < 0 || std::uint64_t(*value) > UINT32_MAX)
        refuse("corpus_pack_field: " + where + ": expected a 32-bit word");
    return static_cast<std::uint32_t>(*value);
}

std::uint32_t wordAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto* node = table.get(name);
    if (!node)
        refuse("corpus_pack_field: " + where + ": missing " + std::string(name));
    return wordOf(*node, where + ": " + std::string(name));
}

std::vector<std::uint32_t> wordsOf(const toml::array& array, const std::string& where)
{
    std::vector<std::uint32_t> words;
    for (const auto& node : array)
        words.push_back(wordOf(node, where));
    return words;
}

std::vector<std::uint32_t> wordsAt(const toml::table& table, std::string_view name, const std::string& where)
{
    return wordsOf(arrayAt(table, name, where), where + ": " + std::string(name));
}

std::vector<std::uint32_t> uniqueAscending(std::vector<std::uint32_t> words, std::uint32_t limit, const std::string& where)
{
    for (std::size_t index = 0; index < words.size(); ++index)
        if (words[index] >= limit || (index && words[index] <= words[index - 1]))
            refuse("corpus_pack_field: " + where + ": expected ascending unique values below " + std::to_string(limit));
    return words;
}

std::string digestAt(const toml::table& table, std::string_view name, const std::string& where)
{
    const auto value = stringAt(table, name, where);
    if (value.size() != 64 || value.find_first_not_of("0123456789abcdef") != std::string::npos)
        refuse("corpus_pack_field: " + where + ": " + std::string(name) + " must be a SHA-256 digest");
    return value;
}

bool listedWord(std::span<const std::uint32_t> values, std::uint32_t value)
{
    return std::ranges::find(values, value) != values.end();
}

bool validId(std::string_view id)
{
    if (id.empty() || id.size() > 64 || id.find("..") != std::string_view::npos)
        return false;
    for (std::size_t index = 0; index < id.size(); ++index)
    {
        const char c = id[index];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (index && (c == '.' || c == '_' || c == '-'))))
            return false;
    }
    return true;
}

std::string idAt(const toml::node& node, const std::string& where)
{
    const auto value = node.value<std::string>();
    if (!value || !validId(*value))
        refuse("corpus_pack_id: " + where);
    return *value;
}

toml::table parseBounded(const std::filesystem::path& root, const std::filesystem::path& relative, std::string& manifest)
{
    const auto path = std::filesystem::canonical(root / relative);
    const auto rel  = path.lexically_relative(root);
    if (rel.empty() || rel.is_absolute() || *rel.begin() == "..")
        refuse("corpus_pack_path: " + relative.generic_string() + " escapes the pack");
    if (!std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) > kPackMetadataBound)
        refuse("corpus_pack_path: " + relative.generic_string() + " is not a bounded file");
    std::string   text(static_cast<std::size_t>(std::filesystem::file_size(path)), '\0');
    std::ifstream file(path, std::ios::binary);
    if (!file.read(text.data(), static_cast<std::streamsize>(text.size())))
        refuse("corpus_pack_path: " + relative.generic_string() + " could not be read");
    manifest += relative.generic_string() + " " + rex::crypto::sha256(text) + "\n";
    return toml::parse(text, path.string());
}

struct ObjectStore
{
    const std::filesystem::path&                                            root;
    std::map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> loaded;

    std::shared_ptr<const std::vector<std::uint8_t>> read(const std::string& digest, std::string_view extension, const std::string& where)
    {
        const std::string name = "objects/" + digest + std::string(extension);
        if (const auto found = loaded.find(name); found != loaded.end())
            return found->second;
        const auto path = std::filesystem::canonical(root / name);
        const auto rel  = path.lexically_relative(root);
        if (rel.empty() || rel.is_absolute() || *rel.begin() == "..")
            refuse("corpus_pack_path: " + name + " escapes the pack");
        const auto size = std::filesystem::file_size(path);
        if (!size || size > kPackObjectBound)
            refuse("corpus_pack_object: " + where + ": " + name + " is outside the byte bound");
        auto          bytes = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(size));
        std::ifstream file(path, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(bytes->data()), bytes->size()) ||
            rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size())) != digest)
            refuse("corpus_pack_object: " + where + ": " + name + " does not match its digest");
        return loaded.emplace(name, std::move(bytes)).first->second;
    }
};

// SHA-256 over the numeric words of big-endian microcode, little-endian.
std::string bigEndianWordDigest(const std::vector<std::uint8_t>& code)
{
    std::string swapped(code.size(), '\0');
    for (std::size_t index = 0; index + 3 < code.size(); index += 4)
        for (std::size_t byte = 0; byte < 4; ++byte)
            swapped[index + byte] = static_cast<char>(code[index + 3 - byte]);
    return rex::crypto::sha256(swapped);
}

// A texture's dimension; `volume` reports "3d", which the replay has no
// descriptor for (the returned dimension is then meaningless).
NativeDrawReplayTextureDimension dimensionAt(const toml::table& table, const std::string& where, bool* volume = nullptr)
{
    const auto value = table["dimension"].value<std::string>();
    if (!value || (*value != "1d" && *value != "2d" && *value != "cube" && !(volume && *value == "3d")))
        refuse("corpus_pack_texture_dimension: " + where);
    if (volume)
        *volume = *value == "3d";
    if (*value == "1d")
        return NativeDrawReplayTextureDimension::Texture1D;
    return *value == "cube" ? NativeDrawReplayTextureDimension::TextureCube : NativeDrawReplayTextureDimension::Texture2D;
}

const toml::table& elementTable(const toml::node& node, const std::string& where)
{
    const auto* table = node.as_table();
    if (!table)
        refuse("corpus_pack_field: " + where + ": entries must be tables");
    return *table;
}

void parseRequirements(const toml::table& table, bool pixel, NativeCorpusRequirements& out, const std::string& id)
{
    const std::string where = id + ": requirements";
    if (pixel)
        onlyKeys(table,
                 { "uses_loops", "textures", "zero_descriptor_bias_slots", "effective_ps_c0_x_bits", "inputs", "color_targets", "depth", "alpha_test_applicable", "supported_alpha_functions" },
                 where);
    else
        onlyKeys(table,
                 { "uses_loops", "textures", "zero_descriptor_bias_slots", "vertex_texture_fetch", "fetch_destination_registers", "fetch_sites", "export_sites" },
                 where);
    out.usesLoops          = boolAt(table, "uses_loops", where);
    std::uint32_t previous = 0;
    bool          seen     = false;
    for (const auto& node : arrayAt(table, "textures", where))
    {
        const auto&         entry = elementTable(node, where + ": textures");
        NativeCorpusTexture texture;
        bool                volume = false;
        onlyKeys(entry, { "slot", "dimension" }, where + ": textures");
        texture.slot      = wordAt(entry, "slot", where + ": textures");
        texture.dimension = dimensionAt(entry, where + ": textures", &volume);
        if (texture.slot >= kNativeDrawReplayTextureSlots || (seen && texture.slot <= previous))
            refuse("corpus_pack_field: " + where + ": texture slots must ascend below " + std::to_string(kNativeDrawReplayTextureSlots));
        previous = texture.slot;
        seen     = true;
        if (volume)
            out.volumeTextureSlots.push_back(texture.slot);
        else
            out.textures.push_back(texture);
    }
    out.zeroDescriptorBiasSlots = uniqueAscending(wordsAt(table, "zero_descriptor_bias_slots", where), kNativeDrawReplayTextureSlots, where + ": zero_descriptor_bias_slots");
    for (const auto slot : out.zeroDescriptorBiasSlots)
        if (!listedWord(out.volumeTextureSlots, slot) && std::ranges::none_of(out.textures, [&](const NativeCorpusTexture& texture)
                                                                              {
                                                                                  return texture.slot == slot;
                                                                              }))
            refuse("corpus_pack_field: " + where + ": a zero-bias slot is not a texture slot");
    if (pixel)
    {
        if (table.contains("effective_ps_c0_x_bits"))
        {
            // The only value the canonical cube chain accepts (README, metadata schema 1).
            if (wordAt(table, "effective_ps_c0_x_bits", where) != 0x3FC00000U)
                refuse("corpus_pack_field: " + where + ": effective_ps_c0_x_bits must be 1069547520");
            out.effectivePsC0xBits = 0x3FC00000U;
        }
        out.inputs                  = uniqueAscending(wordsAt(table, "inputs", where), 16, where + ": inputs");
        out.colorTargets            = uniqueAscending(wordsAt(table, "color_targets", where), 4, where + ": color_targets");
        out.depthExport             = boolAt(table, "depth", where);
        out.alphaTestApplicable     = boolAt(table, "alpha_test_applicable", where);
        out.supportedAlphaFunctions = uniqueAscending(wordsAt(table, "supported_alpha_functions", where), 8, where + ": supported_alpha_functions");
        if (std::ranges::any_of(out.supportedAlphaFunctions, [](std::uint32_t function)
                                {
                                    return function != 4 && function != 6;
                                }))
            refuse("corpus_pack_field: " + where + ": supported_alpha_functions admits only 4 and 6");
        return;
    }
    out.vertexTextureFetch        = boolAt(table, "vertex_texture_fetch", where);
    out.fetchDestinationRegisters = uniqueAscending(wordsAt(table, "fetch_destination_registers", where), 64, where + ": fetch_destination_registers");
    for (const auto& node : arrayAt(table, "fetch_sites", where))
    {
        const auto& entry = elementTable(node, where + ": fetch_sites");
        onlyKeys(entry, { "slot", "destination_register", "mini_fetch", "predicated", "predicate_condition" }, where + ": fetch_sites");
        NativeCorpusFetchSite site;
        site.slot                = wordAt(entry, "slot", where + ": fetch_sites");
        site.destinationRegister = wordAt(entry, "destination_register", where + ": fetch_sites");
        site.miniFetch           = boolAt(entry, "mini_fetch", where + ": fetch_sites");
        site.predicated          = boolAt(entry, "predicated", where + ": fetch_sites");
        site.predicateCondition  = boolAt(entry, "predicate_condition", where + ": fetch_sites");
        if (std::ranges::any_of(out.fetchSites, [&](const NativeCorpusFetchSite& other)
                                {
                                    return other.slot == site.slot;
                                }))
            refuse("corpus_pack_field: " + where + ": a fetch slot is listed twice");
        if (!listedWord(out.fetchDestinationRegisters, site.destinationRegister))
            refuse("corpus_pack_field: " + where + ": a fetch destination is not in fetch_destination_registers");
        out.fetchSites.push_back(site);
    }
    if (out.fetchSites.size() > kNativeCorpusMaxFetchSites)
        refuse("corpus_pack_field: " + where + ": fetch_sites holds 0.." + std::to_string(kNativeCorpusMaxFetchSites) + " sites");
    for (const auto& node : arrayAt(table, "export_sites", where))
    {
        const auto& entry = elementTable(node, where + ": export_sites");
        onlyKeys(entry, { "slot", "original_destination" }, where + ": export_sites");
        NativeCorpusExportSite site;
        site.slot                = wordAt(entry, "slot", where + ": export_sites");
        site.originalDestination = wordAt(entry, "original_destination", where + ": export_sites");
        if (site.originalDestination > 15)
            refuse("corpus_pack_field: " + where + ": an export destination exceeds the interpolators");
        out.exportSites.push_back(site);
    }
    if (out.exportSites.size() > kNativeCorpusMaxExportSites)
        refuse("corpus_pack_field: " + where + ": export_sites exceeds " + std::to_string(kNativeCorpusMaxExportSites));
}

void parseDefinitions(const toml::table& table, guest_d3d::CorpusVertexDefinitions& out, const std::string& where)
{
    onlyKeys(table, { "present", "header", "trailing_words", "floats", "int4" }, where);
    out.present       = boolAt(table, "present", where);
    const auto header = wordsAt(table, "header", where);
    if (header.size() != out.header.size())
        refuse("corpus_pack_field: " + where + ": header must hold 4 words");
    std::ranges::copy(header, out.header.begin());
    out.trailingWords = wordsAt(table, "trailing_words", where);
    for (const auto& node : arrayAt(table, "floats", where))
    {
        const auto& entry = elementTable(node, where + ": floats");
        onlyKeys(entry, { "register", "values" }, where + ": floats");
        out.floats.push_back({ wordAt(entry, "register", where + ": floats"), wordsAt(entry, "values", where + ": floats") });
    }
    for (const auto& node : arrayAt(table, "int4", where))
    {
        const auto& entry = elementTable(node, where + ": int4");
        onlyKeys(entry, { "register", "values", "extra_word" }, where + ": int4");
        out.int4.push_back({ wordAt(entry, "register", where + ": int4"), wordsAt(entry, "values", where + ": int4"), wordAt(entry, "extra_word", where + ": int4") });
    }
    if (!out.present && (!out.floats.empty() || !out.int4.empty() || !out.trailingWords.empty() || std::ranges::any_of(out.header, [](std::uint32_t word)
                                                                                                                       {
                                                                                                                           return word != 0;
                                                                                                                       })))
        refuse("corpus_pack_field: " + where + ": an absent table carries records");
}

void parseReconstruction(const toml::table& table, guest_d3d::CorpusVertexStage& out, const std::string& id)
{
    const std::string where = id + ": reconstruction";
    onlyKeys(table, { "header", "field_words", "fetch_records", "interpolators", "linkage_lists", "definitions" }, where);
    const auto header = wordsAt(table, "header", where);
    if (header.size() != out.header.size())
        refuse("corpus_pack_field: " + where + ": header must hold 9 words");
    std::ranges::copy(header, out.header.begin());
    out.fieldWords    = wordsAt(table, "field_words", where);
    out.fetchRecords  = wordsAt(table, "fetch_records", where);
    out.interpolators = wordsAt(table, "interpolators", where);
    for (const auto& node : arrayAt(table, "linkage_lists", where))
    {
        const auto* list = node.as_array();
        if (!list || list->size() > kPackListBound)
            refuse("corpus_pack_field: " + where + ": linkage_lists entries must be bounded arrays");
        out.linkageLists.push_back(wordsOf(*list, where + ": linkage_lists"));
    }
    parseDefinitions(tableAt(table, "definitions", where), out.definitions, where + ": definitions");
}

std::vector<NativeCorpusTextureBinding> parseBindings(const toml::table& table, const NativeCorpusStage& stage)
{
    const std::string                       where = stage.id + ": variant texture_bindings";
    std::vector<NativeCorpusTextureBinding> bindings;
    for (const auto& node : arrayAt(table, "texture_bindings", where))
    {
        const auto& entry = elementTable(node, where);
        onlyKeys(entry, { "slot", "descriptor_index", "dimension" }, where);
        NativeCorpusTextureBinding binding;
        binding.slot            = wordAt(entry, "slot", where);
        binding.descriptorIndex = wordAt(entry, "descriptor_index", where);
        binding.dimension       = dimensionAt(entry, where);
        if (binding.slot >= kNativeDrawReplayTextureSlots || binding.descriptorIndex != bindings.size() ||
            (!bindings.empty() && binding.slot <= bindings.back().slot))
            refuse("corpus_pack_field: " + where + ": slots must ascend and descriptor_index equal the rank");
        bindings.push_back(binding);
    }
    for (const auto& texture : stage.requirements.textures)
        if (std::ranges::none_of(bindings, [&](const NativeCorpusTextureBinding& binding)
                                 {
                                     return binding.slot == texture.slot && binding.dimension == texture.dimension;
                                 }))
            refuse("corpus_pack_field: " + where + ": the table omits a texture of the stage");
    return bindings;
}

void parseVariants(const toml::table& table, NativeCorpusStage& stage, const NativeCorpusPackOptions& options, ObjectStore& objects)
{
    const auto& list = arrayAt(table, "variants", stage.id);
    if (list.empty() || list.size() > kNativeCorpusMaxVariants)
        refuse("corpus_pack_field: " + stage.id + ": variants holds 1.." + std::to_string(kNativeCorpusMaxVariants) + " entries");
    for (const auto& node : list)
    {
        const auto& entry = elementTable(node, stage.id + ": variants");
        if (stage.pixel)
            onlyKeys(entry, { "dxil", "spirv", "centroid_inputs", "texture_bindings" }, stage.id + ": variant");
        else
            onlyKeys(entry, { "dxil", "spirv", "screen_space_position", "user_clip_plane", "texture_bindings" }, stage.id + ": variant");
        NativeCorpusVariant variant;
        if (stage.pixel)
        {
            variant.centroidInputs = uniqueAscending(wordsAt(entry, "centroid_inputs", stage.id + ": variant"), 16, stage.id + ": centroid_inputs");
            for (const auto input : variant.centroidInputs)
                if (!listedWord(stage.requirements.inputs, input))
                    refuse("corpus_pack_field: " + stage.id + ": a centroid input is not declared");
        }
        else
        {
            variant.screenSpacePosition = optionalBoolAt(entry, "screen_space_position", stage.id + ": variant");
            variant.userClipPlane       = optionalBoolAt(entry, "user_clip_plane", stage.id + ": variant");
            if (variant.screenSpacePosition && variant.userClipPlane)
                refuse("corpus_pack_field: " + stage.id + ": a user clip plane requires guest clipping");
        }
        variant.textureBindings = parseBindings(entry, stage);
        if (!entry.contains("dxil") && !entry.contains("spirv"))
            refuse("corpus_pack_field: " + stage.id + ": a variant needs a dxil or spirv artifact");
        if (entry.contains("dxil"))
        {
            variant.dxilDigest = digestAt(entry, "dxil", stage.id + ": variant");
            if (options.format == NativeShaderFormat::Dxil)
                variant.dxil = objects.read(variant.dxilDigest, ".dxil", stage.id);
        }
        if (entry.contains("spirv"))
        {
            variant.spirvDigest = digestAt(entry, "spirv", stage.id + ": variant");
            if (options.format == NativeShaderFormat::Spirv)
                variant.spirv = objects.read(variant.spirvDigest, ".spv", stage.id);
        }
        if (options.format == NativeShaderFormat::Dxil ? !variant.dxil : !variant.spirv)
            refuse("shader_format_missing: " + stage.id);
        for (const auto& known : stage.variants)
            if (known.centroidInputs == variant.centroidInputs && known.screenSpacePosition == variant.screenSpacePosition &&
                known.userClipPlane == variant.userClipPlane && known.textureBindings == variant.textureBindings)
                refuse("duplicate_stage_variant: " + stage.id);
        stage.variants.push_back(std::move(variant));
    }
}

void loadStageRecord(const std::filesystem::path&          root,
                     std::string&                          manifest,
                     const std::string&                    id,
                     const NativeCorpusPackOptions&        options,
                     ObjectStore&                          objects,
                     NativeCorpusStage&                    stage,
                     guest_d3d::PreparedCorpusVertexStage& prepared)
{
    const auto table = parseBounded(root, std::filesystem::path("stages") / id / "stage.toml", manifest);
    const auto kind  = stringAt(table, "stage", id);
    if (kind != "vs" && kind != "ps")
        refuse("corpus_pack_field: " + id + ": stage must be vs or ps");
    if (kind == "vs")
        onlyKeys(table, { "schema_version", "id", "stage", "word_sha256", "code_sha256", "container_sha256", "translation_sha256", "requirements", "reconstruction", "variants" }, id);
    else
        onlyKeys(table, { "schema_version", "id", "stage", "word_sha256", "code_sha256", "container_sha256", "translation_sha256", "requirements", "variants" }, id);
    if (wordAt(table, "schema_version", id) != kNativeCorpusPackSchema)
        refuse("corpus_pack_schema: " + id);
    if (stringAt(table, "id", id) != id)
        refuse("corpus_pack_id: " + id + ": id differs from its directory");
    stage.id                                = id;
    stage.pixel                             = kind == "ps";
    stage.wordDigest                        = digestAt(table, "word_sha256", id);
    stage.containerDigest                   = digestAt(table, "container_sha256", id);
    stage.translationDigest                 = digestAt(table, "translation_sha256", id);
    const auto                   codeDigest = digestAt(table, "code_sha256", id);
    guest_d3d::CorpusVertexStage vertex;
    if (options.source == NativeShaderSource::OfflinePack)
    {
        const auto code = objects.read(codeDigest, ".ucode.be.bin", id);
        if (code->size() % 12 != 0 || bigEndianWordDigest(*code) != stage.wordDigest)
            refuse("corpus_pack_object: " + id + ": the microcode does not match word_sha256");
        if (!stage.pixel)
            vertex.code = *code;
    }
    else
        vertex.guestCodeDigest = codeDigest;
    parseRequirements(tableAt(table, "requirements", id), stage.pixel, stage.requirements, id);
    parseVariants(table, stage, options, objects);
    if (stage.pixel)
        return;
    vertex.id         = id;
    vertex.wordDigest = stage.wordDigest;
    parseReconstruction(tableAt(table, "reconstruction", id), vertex, id);
    std::string reason;
    if (!options.prepareVertex(vertex, prepared, reason))
        refuse("corpus_stage_prepare: " + id + ": " + reason);
}

NativeCorpusFamily loadFamily(const std::filesystem::path& root, std::string& manifest, const std::string& name, const std::vector<NativeCorpusStage>& stages)
{
    const auto table = parseBounded(root, std::filesystem::path(name) / "family.toml", manifest);
    onlyKeys(table, { "schema_version", "family", "contract", "stages", "pairs" }, name);
    if (wordAt(table, "schema_version", name) != kNativeCorpusPackSchema)
        refuse("corpus_pack_schema: " + name);
    if (stringAt(table, "family", name) != name)
        refuse("corpus_pack_id: " + name + ": family differs from its directory");
    NativeCorpusFamily family;
    family.name     = name;
    family.contract = stringAt(table, "contract", name);
    const auto find = [&](const std::string& id) -> const NativeCorpusStage*
    {
        const auto found = std::ranges::find(stages, id, &NativeCorpusStage::id);
        return found == stages.end() ? nullptr : &*found;
    };
    for (const auto& node : arrayAt(table, "stages", name))
    {
        auto id = idAt(node, name + ": stages");
        if (!find(id) || std::ranges::find(family.stages, id) != family.stages.end())
            refuse("corpus_pack_family: " + name + ": stage " + id + " is unindexed or repeated");
        family.stages.push_back(std::move(id));
    }
    if (family.stages.empty())
        refuse("corpus_pack_family: " + name + ": no stages");
    if (table.contains("pairs"))
        for (const auto& node : arrayAt(table, "pairs", name))
        {
            const auto& entry = elementTable(node, name + ": pairs");
            onlyKeys(entry, { "vertex", "pixel" }, name + ": pairs");
            NativeCorpusFamilyPair pair;
            if (!entry.contains("vertex"))
                refuse("corpus_pack_family: " + name + ": a pair needs a vertex");
            pair.vertex = idAt(*entry.get("vertex"), name + ": pairs");
            if (entry.contains("pixel"))
                pair.pixel = idAt(*entry.get("pixel"), name + ": pairs");
            const auto* vertex = find(pair.vertex);
            const auto* pixel  = pair.pixel.empty() ? nullptr : find(pair.pixel);
            if (!vertex || vertex->pixel || (!pair.pixel.empty() && (!pixel || !pixel->pixel)) ||
                std::ranges::find(family.stages, pair.vertex) == family.stages.end() ||
                (!pair.pixel.empty() && std::ranges::find(family.stages, pair.pixel) == family.stages.end()))
                refuse("corpus_pack_family: " + name + ": a pair names a missing or mis-kinded stage");
            family.pairs.push_back(std::move(pair));
        }
    return family;
}

} // namespace

bool LoadNativeCorpusPack(const std::filesystem::path&   directory,
                          NativeCorpusPack&              pack,
                          std::string&                   error,
                          const NativeCorpusPackOptions& options)
{
    // The pack's generation and stage list change here, and again when the loaded pack takes its place;
    // the lane's remembered checks name the pack they ran against, so the scene input epoch is in progress
    // from before the first store to the return, a refusal included.
    const guest_d3d::SceneInputMutation moved(guest_d3d::SceneInputSource::Pack);
    pack = NativeCorpusPack{};
    error.clear();

    try
    {
        if (options.source == NativeShaderSource::Guest && options.expected.packDigest.empty())
            refuse("corpus_pack_identity_unpinned: guest shader lookup requires a pinned manifest");
        if (!options.prepareVertex)
            refuse("corpus_pack_options: a vertex preparer is required");
        const auto  root = std::filesystem::canonical(directory);
        std::string manifest;
        const auto  table = parseBounded(root, "pack.toml", manifest);
        onlyKeys(table, { "schema_version", "control_abi_version", "metadata_schema_version", "corpus_sha256", "stages", "families", "toolchain" }, "pack.toml");
        if (wordAt(table, "schema_version", "pack.toml") != kNativeCorpusPackSchema)
            refuse("corpus_pack_schema: pack.toml");
        if (wordAt(table, "control_abi_version", "pack.toml") != kNativeCorpusControlAbi)
            refuse("corpus_pack_abi: pack.toml");
        if (wordAt(table, "metadata_schema_version", "pack.toml") != kNativeCorpusMetadataSchema)
            refuse("corpus_pack_metadata_schema: pack.toml");
        NativeCorpusPack loaded;
        loaded.format_                = options.format;
        loaded.identity_.corpusDigest = digestAt(table, "corpus_sha256", "pack.toml");
        const auto& toolchain         = tableAt(table, "toolchain", "pack.toml");
        onlyKeys(toolchain, { "adapter_sha256", "compiler" }, "pack.toml: toolchain");
        loaded.identity_.adapterDigest = digestAt(toolchain, "adapter_sha256", "pack.toml: toolchain");
        loaded.identity_.compiler      = stringAt(toolchain, "compiler", "pack.toml: toolchain");
        const auto& expected           = options.expected;
        if ((!expected.corpusDigest.empty() && expected.corpusDigest != loaded.identity_.corpusDigest) ||
            (!expected.adapterDigest.empty() && expected.adapterDigest != loaded.identity_.adapterDigest) ||
            (!expected.compiler.empty() && expected.compiler != loaded.identity_.compiler))
            refuse("corpus_pack_identity: the pack does not carry the pinned corpus or toolchain identity");

        const auto* index = table["stages"].as_array();
        if (!index || index->empty() || index->size() > kNativeCorpusMaxStages)
            refuse("corpus_pack_field: pack.toml: stages must hold 1.." + std::to_string(kNativeCorpusMaxStages) + " ids");
        std::set<std::string> seen;
        ObjectStore           objects{ root, {} };
        loaded.stages_.reserve(index->size());
        for (const auto& node : *index)
        {
            auto id = idAt(node, "pack.toml: stages");
            if (!seen.insert(id).second)
                refuse("corpus_pack_id: " + id + " is indexed twice");
            NativeCorpusStage                    stage;
            guest_d3d::PreparedCorpusVertexStage prepared;
            loadStageRecord(root, manifest, id, options, objects, stage, prepared);
            if (!stage.pixel)
            {
                stage.preparedIndex = loaded.prepared_.size();
                loaded.vertexOrder_.push_back(loaded.stages_.size());
                loaded.prepared_.push_back(std::move(prepared));
            }
            loaded.stages_.push_back(std::move(stage));
        }

        std::set<std::string> familyNames;
        for (const auto& node : arrayAt(table, "families", "pack.toml"))
        {
            auto name = idAt(node, "pack.toml: families");
            if (!familyNames.insert(name).second)
                refuse("corpus_pack_id: family " + name + " is listed twice");
            loaded.families_.push_back(loadFamily(root, manifest, name, loaded.stages_));
        }
        loaded.identity_.packDigest = rex::crypto::sha256(manifest);
        if (!expected.packDigest.empty() && expected.packDigest != loaded.identity_.packDigest)
            refuse("corpus_pack_identity: the pack's stage and family manifests are not the pinned ones");
        for (const auto& required : options.requiredFamilies)
            if (!familyNames.contains(required))
                refuse("corpus_pack_family: " + required + " is missing");
        loaded.loaded_ = true;
        pack           = std::move(loaded);
        return true;
    }
    catch (const std::exception& exception)
    {
        pack  = NativeCorpusPack{};
        error = exception.what();
        return false;
    }
}

} // namespace rerevved::gpu
