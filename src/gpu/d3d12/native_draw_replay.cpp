#include "native_draw_replay.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

#include <toml++/toml.hpp>

namespace rerevved::gpu
{
namespace
{

constexpr std::size_t   kMaxShaderBytes     = 4U * 1024U * 1024U;
constexpr std::size_t   kMaxGeometryBytes   = 16U * 1024U * 1024U;
constexpr std::size_t   kMaxConstantBytes   = 64U * 1024U;
constexpr std::size_t   kMaxTextureBytes    = 64U * 1024U * 1024U;
constexpr std::size_t   kMinVertexConstants = 256U * 16U;
constexpr std::size_t   kMinPixelConstants  = 224U * 16U;
constexpr std::size_t   kMinSharedConstants = 336U;
constexpr std::uint32_t kMaxTargetExtent    = 8192;
constexpr std::uint32_t kMaxTextureExtent   = 4096;
constexpr std::uint64_t kMaxTargetBytes     = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t   kMaxCombinedTargetBytes =
    static_cast<std::size_t>(2ULL * kMaxTargetBytes);
// The replay initializes and reads guest sample planes at host samples 0 and 3.
// Schema 2 also admits four-sample raster coverage when the supplied pixel
// shader restricts output coverage to 0x9 after attribute interpolation.
constexpr std::uint32_t kExpectedSampleMask = 0x9;
constexpr std::uint64_t kExpectedVertexHash = 0x11213E38D7154104ULL;
constexpr std::uint64_t kExpectedPixelHash  = 0x3A92D78FE55C7B83ULL;

template <typename T>
bool readRequired(const toml::table& table,
                  std::string_view   key,
                  T&                 result,
                  std::string&       error)
{
    const auto value = table[key].value<T>();
    if (!value)
    {
        error = "missing or invalid TOML key '" + std::string(key) + "'";
        return false;
    }
    result = *value;
    return true;
}

bool readRequiredPath(const toml::table&     table,
                      std::string_view       key,
                      std::filesystem::path& result,
                      std::string&           error)
{
    std::string value;
    if (!readRequired(table, key, value, error))
    {
        return false;
    }
    if (value.empty())
    {
        error = "TOML path '" + std::string(key) + "' is empty";
        return false;
    }
    result = std::filesystem::path(value);
    return true;
}

bool readFloat(const toml::table& table,
               std::string_view   key,
               float&             result,
               std::string&       error)
{
    double value = 0.0;
    if (!readRequired(table, key, value, error) || !std::isfinite(value))
    {
        if (error.empty())
        {
            error = "TOML float '" + std::string(key) + "' is not finite";
        }
        return false;
    }
    result = static_cast<float>(value);
    if (!std::isfinite(result))
    {
        error = "TOML float '" + std::string(key) + "' exceeds the float32 range";
        return false;
    }
    return true;
}

bool readColor(const toml::table&           table,
               std::string_view             key,
               std::array<std::uint8_t, 4>& result,
               std::string&                 error)
{
    const toml::array* values = table[key].as_array();
    if (!values || values->size() != result.size())
    {
        error = "TOML key '" + std::string(key) + "' must contain four byte values";
        return false;
    }
    for (std::size_t index = 0; index < result.size(); ++index)
    {
        const auto value = (*values)[index].value<std::int64_t>();
        if (!value || *value < 0 || *value > 255)
        {
            error = "TOML key '" + std::string(key) + "' contains an invalid byte";
            return false;
        }
        result[index] = static_cast<std::uint8_t>(*value);
    }
    return true;
}

bool readHash(const toml::table& table,
              std::string_view   key,
              std::uint64_t&     result,
              std::string&       error)
{
    std::string text;
    if (!readRequired(table, key, text, error))
    {
        return false;
    }
    if (text.starts_with("0x") || text.starts_with("0X"))
    {
        text.erase(0, 2);
    }
    if (text.empty() || text.size() > 16)
    {
        error = "TOML shader hash '" + std::string(key) + "' is not a 64-bit hexadecimal value";
        return false;
    }
    const auto* first  = text.data();
    const auto* last   = first + text.size();
    const auto  parsed = std::from_chars(first, last, result, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != last)
    {
        error = "TOML shader hash '" + std::string(key) + "' is not a 64-bit hexadecimal value";
        return false;
    }
    return true;
}

bool resolveRecipePath(const std::filesystem::path& root,
                       const std::filesystem::path& relative,
                       std::filesystem::path&       resolved,
                       std::string&                 error)
{
    if (relative.empty() || relative.is_absolute())
    {
        error = "recipe paths must be non-empty and relative to the recipe directory";
        return false;
    }
    const auto normalized = relative.lexically_normal();
    for (const auto& component : normalized)
    {
        if (component == "..")
        {
            error = "recipe paths may not escape the recipe directory";
            return false;
        }
    }
    resolved = root / normalized;
    return true;
}

bool readBytes(const std::filesystem::path& path,
               std::size_t                  maxBytes,
               std::vector<std::uint8_t>&   result,
               std::string&                 error)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
    {
        error = "could not open input file '" + path.string() + "'";
        return false;
    }
    const std::streampos end = file.tellg();
    if (end < 0 || static_cast<std::uintmax_t>(end) > maxBytes)
    {
        error = "input file exceeds the replay byte bound: '" + path.string() + "'";
        return false;
    }
    result.resize(static_cast<std::size_t>(end));
    file.seekg(0, std::ios::beg);
    if (!result.empty())
    {
        file.read(reinterpret_cast<char*>(result.data()), static_cast<std::streamsize>(result.size()));
    }
    if (!file)
    {
        error = "could not read input file '" + path.string() + "'";
        result.clear();
        return false;
    }
    return true;
}

std::pair<std::size_t, std::uint32_t> textureMipShape(std::uint32_t width, std::uint32_t height, std::uint32_t mip, std::size_t bytesPerBlock, bool compressed) noexcept
{
    const auto mipWidth = std::max(1U, width >> mip), mipHeight = std::max(1U, height >> mip);
    return { std::size_t(compressed ? (mipWidth + 3U) / 4U : mipWidth) * bytesPerBlock, compressed ? (mipHeight + 3U) / 4U : mipHeight };
}

bool getTexturePayloadBytes(const NativeDrawReplayTexture&                   texture,
                            std::uint64_t&                                   payloadBytes,
                            std::string&                                     error,
                            std::vector<NativeDrawReplayTextureSubresource>* subresources = nullptr)
{
    if (texture.width == 0 || texture.height == 0 ||
        texture.width > kMaxTextureExtent || texture.height > kMaxTextureExtent)
    {
        error = "replay texture extent is outside the supported range";
        return false;
    }

    std::uint32_t arraySize = 0;
    switch (texture.dimension)
    {
        case NativeDrawReplayTextureDimension::Texture2D:
            arraySize = 1;
            break;
        case NativeDrawReplayTextureDimension::TextureCube:
            if (texture.width != texture.height)
            {
                error = "replay cube textures must be square";
                return false;
            }
            arraySize = 6;
            break;
        default:
            error = "unsupported replay texture dimension";
            return false;
    }

    std::uint32_t maxMipLevels = 1;
    for (std::uint32_t extent = std::max(texture.width, texture.height); extent > 1; extent >>= 1)
    {
        ++maxMipLevels;
    }
    if (texture.mipLevels == 0 || texture.mipLevels > maxMipLevels)
    {
        error = "replay texture mip count is outside the extent-derived range";
        return false;
    }

    std::uint32_t bytesPerBlock = 0;
    bool          compressed    = false;
    switch (texture.format)
    {
        case NativeDrawReplayTextureFormat::Rgba8:
        case NativeDrawReplayTextureFormat::Rgb10a2:
            bytesPerBlock = 4;
            break;
        case NativeDrawReplayTextureFormat::R8:
        case NativeDrawReplayTextureFormat::R32Float:
            bytesPerBlock = texture.format == NativeDrawReplayTextureFormat::R8 ? 1 : 4;
            break;
        case NativeDrawReplayTextureFormat::Rgba16Float:
            bytesPerBlock = 8;
            break;
        case NativeDrawReplayTextureFormat::Rg16Float:
            bytesPerBlock = 4;
            break;
        case NativeDrawReplayTextureFormat::Bc1:
            bytesPerBlock = 8;
            compressed    = true;
            break;
        case NativeDrawReplayTextureFormat::Bc2:
        case NativeDrawReplayTextureFormat::Bc3:
            bytesPerBlock = 16;
            compressed    = true;
            break;
        default:
            error = "unsupported replay texture format";
            return false;
    }

    payloadBytes = 0;
    if (subresources)
    {
        subresources->clear();
        subresources->reserve(arraySize * texture.mipLevels);
    }
    for (std::uint32_t arraySlice = 0; arraySlice < arraySize; ++arraySlice)
    {
        for (std::uint32_t mip = 0; mip < texture.mipLevels; ++mip)
        {
            const auto [rowBytes, unitsHigh] = textureMipShape(texture.width, texture.height, mip, bytesPerBlock, compressed);
            if (subresources)
                subresources->push_back({ arraySlice, mip, static_cast<std::size_t>(payloadBytes), rowBytes, unitsHigh });
            payloadBytes += static_cast<std::uint64_t>(rowBytes) * unitsHigh;
        }
    }
    return true;
}

bool readU32File(const std::filesystem::path& path,
                 std::vector<std::uint32_t>&  result,
                 std::string&                 error)
{
    std::vector<std::uint8_t> bytes;
    if (!readBytes(path, kMaxGeometryBytes, bytes, error))
    {
        return false;
    }
    if (bytes.empty() || (bytes.size() % sizeof(std::uint32_t)) != 0)
    {
        error = "decoded index input must contain a non-empty uint32 little-endian stream";
        return false;
    }
    result.resize(bytes.size() / sizeof(std::uint32_t));
    for (std::size_t index = 0; index < result.size(); ++index)
    {
        const auto offset = index * sizeof(std::uint32_t);
        result[index]     = static_cast<std::uint32_t>(bytes[offset]) |
                            (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
                            (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
                            (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
    }
    return true;
}

bool parseBlendFactor(std::string_view             text,
                      NativeDrawReplayBlendFactor& result,
                      std::string&                 error)
{
    if (text == "zero")
        result = NativeDrawReplayBlendFactor::Zero;
    else if (text == "one")
        result = NativeDrawReplayBlendFactor::One;
    else if (text == "source_color")
        result = NativeDrawReplayBlendFactor::SourceColor;
    else if (text == "inverse_source_color")
        result = NativeDrawReplayBlendFactor::InverseSourceColor;
    else if (text == "source_alpha")
        result = NativeDrawReplayBlendFactor::SourceAlpha;
    else if (text == "inverse_source_alpha")
        result = NativeDrawReplayBlendFactor::InverseSourceAlpha;
    else if (text == "destination_alpha")
        result = NativeDrawReplayBlendFactor::DestinationAlpha;
    else if (text == "inverse_destination_alpha")
        result = NativeDrawReplayBlendFactor::InverseDestinationAlpha;
    else if (text == "destination_color")
        result = NativeDrawReplayBlendFactor::DestinationColor;
    else if (text == "inverse_destination_color")
        result = NativeDrawReplayBlendFactor::InverseDestinationColor;
    else if (text == "source_alpha_saturated")
        result = NativeDrawReplayBlendFactor::SourceAlphaSaturated;
    else if (text == "blend_factor")
        result = NativeDrawReplayBlendFactor::BlendFactor;
    else if (text == "inverse_blend_factor")
        result = NativeDrawReplayBlendFactor::InverseBlendFactor;
    else
    {
        error = "unsupported blend factor '" + std::string(text) + "'";
        return false;
    }
    return true;
}

bool parseBlendOp(std::string_view         text,
                  NativeDrawReplayBlendOp& result,
                  std::string&             error)
{
    if (text == "add")
        result = NativeDrawReplayBlendOp::Add;
    else if (text == "subtract")
        result = NativeDrawReplayBlendOp::Subtract;
    else if (text == "reverse_subtract")
        result = NativeDrawReplayBlendOp::ReverseSubtract;
    else if (text == "minimum")
        result = NativeDrawReplayBlendOp::Minimum;
    else if (text == "maximum")
        result = NativeDrawReplayBlendOp::Maximum;
    else
    {
        error = "unsupported blend operation '" + std::string(text) + "'";
        return false;
    }
    return true;
}

bool readBlendFactor(const toml::table&           table,
                     std::string_view             key,
                     NativeDrawReplayBlendFactor& result,
                     std::string&                 error)
{
    std::string text;
    return readRequired(table, key, text, error) && parseBlendFactor(text, result, error);
}

bool readBlendOp(const toml::table&       table,
                 std::string_view         key,
                 NativeDrawReplayBlendOp& result,
                 std::string&             error)
{
    std::string text;
    return readRequired(table, key, text, error) && parseBlendOp(text, result, error);
}

bool readSampler(const toml::table& table, NativeDrawReplaySampler& sampler, std::string& error)
{
    if (!readRequired(table, "min_linear", sampler.minLinear, error) ||
        !readRequired(table, "mag_linear", sampler.magLinear, error) ||
        !readRequired(table, "mip_linear", sampler.mipLinear, error) ||
        !readFloat(table, "min_lod", sampler.minLod, error) ||
        !readFloat(table, "max_lod", sampler.maxLod, error) ||
        !readFloat(table, "mip_bias", sampler.mipBias, error))
        return false;
    if (table.contains("anisotropy"))
    {
        std::int64_t value = 0;
        if (!readRequired(table, "anisotropy", value, error) || value < 0 || value > 5)
        {
            if (error.empty())
                error = "sampler anisotropy must be a Xenos enum from 0 to 5";
            return false;
        }
        sampler.anisotropy = static_cast<std::uint8_t>(value);
    }
    const std::array<std::string_view, 3> addressKeys = { "address_u", "address_v", "address_w" };
    for (std::size_t axis = 0; axis < addressKeys.size(); ++axis)
    {
        std::int64_t value = 0;
        if (!readRequired(table, addressKeys[axis], value, error))
            return false;
        if (value < 1 || value > 5)
        {
            error = "sampler '" + std::string(addressKeys[axis]) + "' must be a D3D12 address mode from 1 to 5";
            return false;
        }
        sampler.address[axis] = static_cast<std::uint32_t>(value);
    }
    const auto* border = table["border"].as_array();
    if (!border || border->size() != 4)
    {
        error = "sampler border must contain four finite floats";
        return false;
    }
    for (std::size_t component = 0; component < 4; ++component)
    {
        const auto number = (*border)[component].value<double>();
        if (!number || !std::isfinite(*number))
        {
            error = "sampler border must contain four finite floats";
            return false;
        }
        sampler.border[component] = static_cast<float>(*number);
    }
    return true;
}

NativeDrawReplayPipelineStateKey preparePipelineStateKey(const NativeDrawReplayRecipe& recipe)
{
    std::array<std::uint8_t, 34> extraTargets{};
    if (recipe.extraTargetCount)
    {
        extraTargets[0] = recipe.extraTargetCount;
        for (std::size_t index = 0; index < recipe.extraTargets.size(); ++index)
        {
            const auto&                        target = recipe.extraTargets[index];
            const auto&                        blend  = target.blend;
            const std::array<std::uint8_t, 11> fields{
                static_cast<std::uint8_t>(target.format), static_cast<std::uint8_t>(blend.enabled), static_cast<std::uint8_t>(blend.alphaToCoverage), static_cast<std::uint8_t>(blend.logicOpEnabled), static_cast<std::uint8_t>(blend.sourceColor), static_cast<std::uint8_t>(blend.destinationColor), static_cast<std::uint8_t>(blend.colorOp), static_cast<std::uint8_t>(blend.sourceAlpha), static_cast<std::uint8_t>(blend.destinationAlpha), static_cast<std::uint8_t>(blend.alphaOp), blend.writeMask
            };
            std::copy(fields.begin(), fields.end(), extraTargets.begin() + 1 + index * fields.size());
        }
    }
    if (recipe.maskUnboundTargets)
        extraTargets[0] |= 0x80;
    return {
        { recipe.sampleMask, recipe.sampleCount, recipe.vertexAttributeCount, static_cast<std::uint32_t>(std::popcount(recipe.textureMask)), static_cast<std::uint32_t>(recipe.targetFormat), recipe.rasterizer.cull, recipe.depth.compare },
        { static_cast<std::uint8_t>(recipe.blend.enabled),
          static_cast<std::uint8_t>(recipe.blend.alphaToCoverage),
          static_cast<std::uint8_t>(recipe.blend.logicOpEnabled),
          static_cast<std::uint8_t>(recipe.blend.sourceColor),
          static_cast<std::uint8_t>(recipe.blend.destinationColor),
          static_cast<std::uint8_t>(recipe.blend.colorOp),
          static_cast<std::uint8_t>(recipe.blend.sourceAlpha),
          static_cast<std::uint8_t>(recipe.blend.destinationAlpha),
          static_cast<std::uint8_t>(recipe.blend.alphaOp),
          recipe.blend.writeMask,
          static_cast<std::uint8_t>(recipe.rasterizer.frontCounterClockwise),
          static_cast<std::uint8_t>(recipe.depth.enabled),
          static_cast<std::uint8_t>(recipe.depth.writeEnabled),
          static_cast<std::uint8_t>(recipe.stencil.enabled),
          recipe.stencil.readMask,
          recipe.stencil.writeMask,
          recipe.stencil.front.compare,
          recipe.stencil.front.fail,
          recipe.stencil.front.depthFail,
          recipe.stencil.front.pass,
          recipe.stencil.back.compare,
          recipe.stencil.back.fail,
          recipe.stencil.back.depthFail,
          recipe.stencil.back.pass,
          static_cast<std::uint8_t>(recipe.rasterizer.depthClip),
          static_cast<std::uint8_t>(recipe.depthOnly) },
        extraTargets
    };
}

std::vector<NativeDrawReplayTextureBinding> prepareTextureBindings(const NativeDrawReplayRecipe& recipe)
{
    const auto                                  count = static_cast<std::size_t>(std::popcount(recipe.textureMask));
    std::vector<NativeDrawReplayTextureBinding> bindings;
    bindings.reserve(count);
    for (std::size_t slot = 0; slot < count; ++slot)
    {
        const auto& texture = recipe.textures[slot];
        bindings.emplace_back(texture.frameTextureId ? NativeDrawReplayTextureSource::FrameTexture : NativeDrawReplayTextureSource::CpuPayload,
                              NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension },
                              texture.textureVersion,
                              texture.frameTextureId,
                              texture.swizzle,
                              recipe.samplers.empty() ? recipe.sampler : recipe.samplers[slot]);
    }
    return bindings;
}

} // namespace

std::size_t NativeDrawReplayLegacyKeyCapacity(const NativeDrawReplayRecipe& recipe)
{
    return recipe.vertexShaderBytes().size() + recipe.pixelShaderBytes().size() +
           2 * sizeof(std::uint64_t) + 5 * sizeof(std::uint32_t) +
           sizeof(NativeDrawReplayBlendState) + sizeof(NativeDrawReplayRasterizer) +
           sizeof(NativeDrawReplayDepthState) + sizeof(NativeDrawReplayStencilState) +
           (recipe.extraTargetCount ? 1 + sizeof(recipe.extraTargets) : 0) + (recipe.maskUnboundTargets ? 1 : 0);
}

NativeDrawReplayForecast ForecastAdmittedNativeDrawReplayRecipe(const NativeDrawReplayRecipe& recipe)
{
    NativeDrawReplayForecast forecast;
    forecast.occurrences = 7 + (recipe.sharedIndices ? 1 : 0) + 3 * recipe.textures.size();
    forecast.textures    = recipe.textures.size();
    if (!recipe.shaderVersion)
        forecast.legacyKeyCapacity = NativeDrawReplayLegacyKeyCapacity(recipe);
    const void* const draw[] = { recipe.shaderVersion.get(), recipe.sharedVertexData.get(), recipe.sharedVertexShaderDxil.get(), recipe.sharedPixelShaderDxil.get(), recipe.sharedIndices.get() };
    forecast.owners          = 1 + static_cast<std::uint64_t>(std::ranges::count_if(draw, [](const void* owner)
                                                                                    {
                                                                               return owner != nullptr;
                                                                                    }));
    const auto declared      = static_cast<std::size_t>(std::popcount(recipe.textureMask));
    for (std::size_t slot = 0; slot < recipe.textures.size(); ++slot)
    {
        const auto& texture = recipe.textures[slot];
        forecast.owners += (texture.textureVersion ? 1 : 0) + (texture.sharedBytes ? 1 : 0);
        if (!texture.frameTextureId && (texture.width || slot < declared))
        {
            ++forecast.cpuKeys;
            forecast.subresources += static_cast<std::uint64_t>(texture.mipLevels) * (texture.dimension == NativeDrawReplayTextureDimension::TextureCube ? 6 : 1);
        }
    }
    return forecast;
}

bool SizeNativeDrawReplayTextureLayout(const NativeDrawReplayTextureLayout& layout, std::size_t& bytes, std::size_t& subresources) noexcept
{
    bytes = subresources = 0;
    if (!layout.width || !layout.height || layout.width > kMaxTextureExtent || layout.height > kMaxTextureExtent)
        return false;
    const auto    slices = layout.dimension == NativeDrawReplayTextureDimension::Texture2D ? 1U : layout.dimension == NativeDrawReplayTextureDimension::TextureCube && layout.width == layout.height ? 6U
                                                                                                                                                                                                     : 0U;
    std::uint32_t levels = 1;
    for (auto extent = std::max(layout.width, layout.height); extent > 1; extent >>= 1)
        ++levels;
    if (!slices || !layout.mipLevels || layout.mipLevels > levels)
        return false;
    std::size_t unit       = 0;
    bool        compressed = false;
    switch (layout.format)
    {
        case NativeDrawReplayTextureFormat::Rgba8:
        case NativeDrawReplayTextureFormat::Rgb10a2:
        case NativeDrawReplayTextureFormat::R32Float:
        case NativeDrawReplayTextureFormat::Rg16Float:
            unit = 4;
            break;
        case NativeDrawReplayTextureFormat::R8:
            unit = 1;
            break;
        case NativeDrawReplayTextureFormat::Rgba16Float:
            unit = 8;
            break;
        case NativeDrawReplayTextureFormat::Bc1:
            unit       = 8;
            compressed = true;
            break;
        case NativeDrawReplayTextureFormat::Bc2:
        case NativeDrawReplayTextureFormat::Bc3:
            unit       = 16;
            compressed = true;
            break;
        default:
            return false;
    }
    subresources = slices * layout.mipLevels;
    for (std::uint32_t mip = 0; mip < layout.mipLevels; ++mip)
    {
        const auto [rowBytes, rowCount] = textureMipShape(layout.width, layout.height, mip, unit, compressed);
        const auto size                 = rowBytes * rowCount * slices;
        if (size > kMaxTextureBytes - bytes)
            return false;
        bytes += size;
    }
    return true;
}

NativeDrawReplayTextureVersion::NativeDrawReplayTextureVersion(std::shared_ptr<const std::vector<std::uint8_t>> payload,
                                                               NativeDrawReplayTextureLayout                    layout,
                                                               std::vector<NativeDrawReplayTextureSubresource>  subresources)
: payload_(std::move(payload))
, layout_(layout)
, subresources_(std::move(subresources))
{
}

bool NativeDrawReplayTextureVersion::AdoptStaging(NativeDrawReplayTexture& texture, std::string& error)
{
    std::uint64_t                                   expectedBytes = 0;
    std::vector<NativeDrawReplayTextureSubresource> subresources;
    if (!getTexturePayloadBytes(texture, expectedBytes, error, &subresources))
        return false;
    if (expectedBytes > kMaxTextureBytes || texture.bytes.size() != expectedBytes || texture.sharedBytes || texture.frameTextureId || texture.textureVersion)
    {
        error = "immutable texture staging requires one complete bounded CPU payload";
        return false;
    }
    const NativeDrawReplayTextureLayout layout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
    auto                                payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(texture.bytes));
    auto                                version = std::shared_ptr<NativeDrawReplayTextureVersion>(new NativeDrawReplayTextureVersion(payload, layout, std::move(subresources)));
    version->owner_                             = version;
    texture.textureVersion                      = std::move(version);
    texture.sharedBytes                         = std::move(payload);
    return true;
}

bool CopyNativeDrawReplayTextureVersion(NativeDrawReplayTexture& texture, std::string& error)
{
    error.clear();
    std::uint64_t expectedBytes = 0;
    if (!getTexturePayloadBytes(texture, expectedBytes, error))
        return false;
    if (expectedBytes > kMaxTextureBytes || texture.payloadBytes().size() != expectedBytes ||
        texture.frameTextureId || (texture.sharedBytes && !texture.bytes.empty()))
    {
        error = "immutable texture copy requires one complete bounded CPU payload";
        return false;
    }
    NativeDrawReplayTexture staging;
    staging.width     = texture.width;
    staging.height    = texture.height;
    staging.format    = texture.format;
    staging.mipLevels = texture.mipLevels;
    staging.dimension = texture.dimension;
    staging.swizzle   = texture.swizzle;
    const auto source = texture.payloadBytes();
    staging.bytes.assign(source.begin(), source.end());
    if (!NativeDrawReplayTextureVersion::AdoptStaging(staging, error))
        return false;
    texture = std::move(staging);
    return true;
}

bool PackNativeDrawReplayTextureVersion(const NativeDrawReplayTextureLayout&           layout,
                                        std::span<const std::span<const std::uint8_t>> sources,
                                        NativeDrawReplayTexture&                       texture,
                                        std::string&                                   error)
{
    error.clear();
    NativeDrawReplayTexture staging;
    staging.width                                                 = layout.width;
    staging.height                                                = layout.height;
    staging.format                                                = layout.format;
    staging.mipLevels                                             = layout.mipLevels;
    staging.dimension                                             = layout.dimension;
    std::uint64_t                                   expectedBytes = 0;
    std::vector<NativeDrawReplayTextureSubresource> subresources;
    if (!getTexturePayloadBytes(staging, expectedBytes, error, &subresources))
    {
        texture = {};
        return false;
    }
    if (expectedBytes > kMaxTextureBytes || sources.size() != subresources.size())
    {
        texture = {};
        error   = "immutable texture packing requires bounded complete subresources";
        return false;
    }
    for (std::size_t index = 0; index < sources.size(); ++index)
        if (sources[index].size() != subresources[index].rowBytes * subresources[index].rowCount)
        {
            texture = {};
            error   = "immutable texture packing source does not match its tight layout";
            return false;
        }
    staging.bytes.reserve(static_cast<std::size_t>(expectedBytes));
    for (const auto source : sources)
        staging.bytes.insert(staging.bytes.end(), source.begin(), source.end());
    if (!NativeDrawReplayTextureVersion::AdoptStaging(staging, error))
    {
        texture = {};
        return false;
    }
    texture = std::move(staging);
    return true;
}

namespace
{

constexpr std::size_t kNativeConstantFileBatch = 256;

struct ConstantFilePool
{
    std::mutex                             mutex;
    std::vector<std::vector<std::uint8_t>> files;
};

// Never destroyed, so a late admission release at exit stays safe.
ConstantFilePool& constantFilePool()
{
    static auto* const pool = []
    {
        auto* created = new ConstantFilePool;
        created->files.reserve(kNativeConstantFilePoolLimit);
        return created;
    }();
    return *pool;
}

// Retired files for the prepare worker. Both sides only try its lock, so neither can wait on the other.
struct ConstantFileSupply
{
    std::mutex                             mutex;
    std::vector<std::vector<std::uint8_t>> files;
    unsigned                               open = 0;
    // Closes a removal could not make for want of the lock; whoever next holds it applies them.
    std::atomic<unsigned> pendingCloses{ 0 };
};

ConstantFileSupply& constantFileSupply()
{
    static auto* const supply = []
    {
        auto* created = new ConstantFileSupply;
        created->files.reserve(kNativeConstantFileSupplyLimit);
        return created;
    }();
    return *supply;
}

thread_local NativeConstantFileRole constantFileRole = NativeConstantFileRole::Shared;

std::atomic<bool> constantSupplyActive{ false };

void applyPendingCloses(ConstantFileSupply& supply) noexcept
{
    for (auto pending = supply.pendingCloses.exchange(0, std::memory_order_acq_rel); pending && supply.open; --pending)
        if (!--supply.open)
        {
            constantSupplyActive.store(false, std::memory_order_relaxed);
            supply.files.clear();
        }
}

// Holds the supply's lock, by try or by wait, and leaves nothing pending behind it. A close that misses the lock counts
// itself first and tries once more; a holder applies the count as its last act under the lock and looks again once
// unlocked, so whichever of the two runs last sees the count and the final close cannot be left behind.
class SupplyHold
{
public:
    explicit SupplyHold(ConstantFileSupply& supply)
    : supply_(supply)
    , lock_(supply.mutex)
    {
    }

    SupplyHold(ConstantFileSupply& supply, std::try_to_lock_t)
    : supply_(supply)
    , lock_(supply.mutex, std::try_to_lock)
    {
    }

    SupplyHold(const SupplyHold&)            = delete;
    SupplyHold& operator=(const SupplyHold&) = delete;

    ~SupplyHold()
    {
        if (!lock_.owns_lock())
            return;
        applyPendingCloses(supply_);
        lock_.unlock();
        while (supply_.pendingCloses.load(std::memory_order_seq_cst))
        {
            std::unique_lock again(supply_.mutex, std::try_to_lock);
            if (!again.owns_lock())
                return;
            applyPendingCloses(supply_);
        }
    }

    bool owns() const noexcept
    {
        return lock_.owns_lock();
    }

private:
    ConstantFileSupply&          supply_;
    std::unique_lock<std::mutex> lock_;
};

// The list is reserved to its limit, so a return never allocates.
void returnConstantFile(std::vector<std::uint8_t>& file) noexcept
{
    if (file.size() != kNativeConstantFileBytes || file.capacity() != kNativeConstantFileBytes)
        return;
    if (constantSupplyActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        // Any thread but the prepare worker offers the file to the supply first, wherever the admission ends.
        if (constantFileRole == NativeConstantFileRole::PrepareWorker)
            return;
        auto&      supply = constantFileSupply();
        SupplyHold hold(supply, std::try_to_lock);
        if (hold.owns())
            applyPendingCloses(supply);
        if (hold.owns() && supply.open && supply.files.size() < kNativeConstantFileSupplyLimit)
        {
            supply.files.push_back(std::move(file));
            return;
        }
    }
    auto&                             pool = constantFilePool();
    const std::lock_guard<std::mutex> lock(pool.mutex);
    if (pool.files.size() < kNativeConstantFilePoolLimit)
        pool.files.push_back(std::move(file));
}

} // namespace

void ReturnNativeConstantFile(std::vector<std::uint8_t>& file) noexcept
{
    returnConstantFile(file);
}

void SetNativeConstantFileRole(NativeConstantFileRole role) noexcept
{
    constantFileRole = role;
}

void OpenNativeConstantFileSupply() noexcept
{
    auto&      supply = constantFileSupply();
    SupplyHold hold(supply);
    applyPendingCloses(supply);
    ++supply.open;
    constantSupplyActive.store(true, std::memory_order_relaxed);
}

void CloseNativeConstantFileSupply() noexcept
{
    auto& supply = constantFileSupply();
    supply.pendingCloses.fetch_add(1, std::memory_order_seq_cst);
    SupplyHold hold(supply, std::try_to_lock);
}

bool NativeConstantFileSupplyOpen() noexcept
{
    auto&      supply = constantFileSupply();
    SupplyHold hold(supply);
    applyPendingCloses(supply);
    return supply.open != 0;
}

unsigned NativeConstantFileSupplyOpenCountRawForTest() noexcept
{
    auto&                             supply = constantFileSupply();
    const std::lock_guard<std::mutex> lock(supply.mutex);
    return supply.open;
}

void NativeConstantFileSupplyHoldForTest(void (*inside)(void*), void* context)
{
    auto&      supply = constantFileSupply();
    SupplyHold hold(supply);
    inside(context);
}

std::size_t NativeConstantFileSupplySize() noexcept
{
    auto&      supply = constantFileSupply();
    SupplyHold hold(supply);
    applyPendingCloses(supply);
    return supply.files.size();
}

std::mutex& NativeConstantFileSupplyMutexForTest() noexcept
{
    return constantFileSupply().mutex;
}

std::vector<std::uint8_t> TakeNativeConstantFile()
{
    // Refilled in bulk so the shared lock stays off the per-draw path.
    thread_local std::vector<std::vector<std::uint8_t>> stash;
    if (stash.empty())
    {
        if (constantFileRole == NativeConstantFileRole::PrepareWorker) [[unlikely]]
        {
            auto&      supply = constantFileSupply();
            SupplyHold hold(supply, std::try_to_lock);
            if (hold.owns())
            {
                applyPendingCloses(supply);
                const auto taken = std::min(supply.files.size(), kNativeConstantFileBatch);
                stash.reserve(kNativeConstantFileBatch);
                std::move(supply.files.end() - taken, supply.files.end(), std::back_inserter(stash));
                supply.files.resize(supply.files.size() - taken);
            }
            if (stash.empty())
                return std::vector<std::uint8_t>(kNativeConstantFileBytes);
            auto file = std::move(stash.back());
            stash.pop_back();
            return file;
        }
        auto&                             pool = constantFilePool();
        const std::lock_guard<std::mutex> lock(pool.mutex);
        const auto                        taken = std::min(pool.files.size(), kNativeConstantFileBatch);
        stash.reserve(kNativeConstantFileBatch);
        std::move(pool.files.end() - taken, pool.files.end(), std::back_inserter(stash));
        pool.files.resize(pool.files.size() - taken);
    }
    if (stash.empty())
        return std::vector<std::uint8_t>(kNativeConstantFileBytes);
    auto file = std::move(stash.back());
    stash.pop_back();
    return file;
}

NativeDrawReplayAdmission::~NativeDrawReplayAdmission()
{
    returnConstantFile(recipe_.vertexConstants);
    returnConstantFile(recipe_.pixelConstants);
}

NativeDrawReplayAdmission::NativeDrawReplayAdmission(NativeDrawReplayRecipe&& recipe)
: recipe_(std::move(recipe))
, pipelineStateKey_(preparePipelineStateKey(recipe_))
, textureBindings_(prepareTextureBindings(recipe_))
, forecast_(ForecastAdmittedNativeDrawReplayRecipe(recipe_))
{
    sharedExtents_[0] = recipe_.sharedVertexShaderDxil ? recipe_.sharedVertexShaderDxil->size() : 0;
    sharedExtents_[1] = recipe_.sharedPixelShaderDxil ? recipe_.sharedPixelShaderDxil->size() : 0;
    sharedExtents_[2] = recipe_.sharedVertexData ? recipe_.sharedVertexData->size() : 0;
    for (std::size_t slot = 0; slot < recipe_.textures.size(); ++slot)
        sharedExtents_[3 + slot] = recipe_.textures[slot].sharedBytes ? recipe_.textures[slot].sharedBytes->size() : 0;
}

namespace
{

NativeDrawReplayPipelineStateKey editedPipelineStateKey(NativeDrawReplayRecipe& recipe, NativeDrawReplayEdit edit, std::string& error, bool& valid)
{
    edit(recipe);
    valid = ValidateNativeDrawReplayRecipe(recipe, error);
    return valid ? preparePipelineStateKey(recipe) : NativeDrawReplayPipelineStateKey{};
}

} // namespace

NativeDrawReplayAdmission::NativeDrawReplayAdmission(const NativeDrawReplayRecipe& source, NativeDrawReplayEdit edit, std::string& error, bool& valid)
: recipe_(source)
, pipelineStateKey_(editedPipelineStateKey(recipe_, edit, error, valid))
, textureBindings_(valid ? prepareTextureBindings(recipe_) : std::vector<NativeDrawReplayTextureBinding>{})
, forecast_(valid ? ForecastAdmittedNativeDrawReplayRecipe(recipe_) : NativeDrawReplayForecast{})
{
    if (!valid)
        return;
    sharedExtents_[0] = recipe_.sharedVertexShaderDxil ? recipe_.sharedVertexShaderDxil->size() : 0;
    sharedExtents_[1] = recipe_.sharedPixelShaderDxil ? recipe_.sharedPixelShaderDxil->size() : 0;
    sharedExtents_[2] = recipe_.sharedVertexData ? recipe_.sharedVertexData->size() : 0;
    for (std::size_t slot = 0; slot < recipe_.textures.size(); ++slot)
        sharedExtents_[3 + slot] = recipe_.textures[slot].sharedBytes ? recipe_.textures[slot].sharedBytes->size() : 0;
}

namespace
{

// Every member of a recipe but its textures, by reference. The binding lists them all, so a member added to the recipe
// stops this compiling until the lean copy takes it.
template <typename Recipe>
auto recipeBody(Recipe& recipe)
{
    [[maybe_unused]] auto& [schemaVersion, sourcePath, outputPath, vertexShaderDxil, pixelShaderDxil, vertexData, sharedVertexData, indices, sharedIndices, vertexConstants, pixelConstants, sharedConstants, initialSample0, initialSample1, clearColor, viewport, scissor, blend, textures, sampler, samplers, depth, rasterizer, targetFormat, extraTargetCount, extraTargets, width, height, sampleCount, sampleMask, vertexStrideBytes, vertexAttributeCount, indexCount, textureMask, vertexShaderHash, pixelShaderHash, stencil, depthOnly, sharedVertexShaderDxil, sharedPixelShaderDxil, shaderVersion, maskUnboundTargets, userClipPlane] = recipe;
    return std::tie(schemaVersion, sourcePath, outputPath, vertexShaderDxil, pixelShaderDxil, vertexData, sharedVertexData, indices, sharedIndices, vertexConstants, pixelConstants, sharedConstants, initialSample0, initialSample1, clearColor, viewport, scissor, blend, sampler, samplers, depth, rasterizer, targetFormat, extraTargetCount, extraTargets, width, height, sampleCount, sampleMask, vertexStrideBytes, vertexAttributeCount, indexCount, textureMask, vertexShaderHash, pixelShaderHash, stencil, depthOnly, sharedVertexShaderDxil, sharedPixelShaderDxil, shaderVersion, maskUnboundTargets, userClipPlane);
}

std::array<std::size_t, 4> payloadSizesOf(const NativeDrawReplayRecipe& recipe)
{
    return { recipe.vertexBytes().size(), recipe.vertexShaderBytes().size(), recipe.pixelShaderBytes().size(), recipe.indexSpan().size() };
}

bool sharedExtentsMatch(const NativeDrawReplayRecipe& recipe, const NativeDrawReplayPrepared& prepared)
{
    const auto& extents = prepared.extents;
    if (extents[0] != (recipe.sharedVertexShaderDxil ? recipe.sharedVertexShaderDxil->size() : 0) || extents[1] != (recipe.sharedPixelShaderDxil ? recipe.sharedPixelShaderDxil->size() : 0) ||
        extents[2] != (recipe.sharedVertexData ? recipe.sharedVertexData->size() : 0))
        return false;
    for (std::size_t slot = 0; slot < prepared.bindings.size(); ++slot)
        if (extents[3 + slot] != (recipe.textures[slot].sharedBytes ? recipe.textures[slot].sharedBytes->size() : 0))
            return false;
    return true;
}

NativeDrawReplayPipelineStateKey leanEditedKey(NativeDrawReplayRecipe& recipe, const NativeDrawReplayPrepared& prepared, NativeDrawReplayEdit edit, bool& valid)
{
    const auto& source = *prepared.source;
    recipeBody(recipe) = recipeBody(source);
    for (std::size_t slot = 0; slot < prepared.bindings.size(); ++slot)
        recipe.textures[slot] = source.textures[slot];
    edit(recipe);
    valid = recipe.vertexConstants.size() == prepared.vertexConstantBytes && recipe.pixelConstants.size() == prepared.pixelConstantBytes &&
            payloadSizesOf(recipe) == prepared.payloadSizes && sharedExtentsMatch(recipe, prepared);
    return prepared.key;
}

std::vector<NativeDrawReplayTextureBinding> leanBindings(const NativeDrawReplayPrepared& prepared, const NativeDrawReplayRecipe& recipe, bool& valid)
{
    auto bindings = prepared.bindings;
    for (std::size_t slot = 0; slot < bindings.size(); ++slot)
    {
        const auto id = recipe.textures[slot].frameTextureId;
        if ((id != 0) != (bindings[slot].source == NativeDrawReplayTextureSource::FrameTexture))
        {
            valid = false;
            return {};
        }
        bindings[slot].frameTextureId = id;
    }
    return bindings;
}

bool sameSamplerBits(const NativeDrawReplaySampler& a, const NativeDrawReplaySampler& b)
{
    const auto bits = [](float value)
    {
        return std::bit_cast<std::uint32_t>(value);
    };
    return a.minLinear == b.minLinear && a.magLinear == b.magLinear && a.mipLinear == b.mipLinear && a.anisotropy == b.anisotropy && a.address == b.address &&
           std::ranges::equal(a.border, b.border, [&](float x, float y)
                              {
                                  return bits(x) == bits(y);
                              }) &&
           bits(a.minLod) == bits(b.minLod) && bits(a.maxLod) == bits(b.maxLod) && bits(a.mipBias) == bits(b.mipBias);
}

} // namespace

NativeDrawReplayAdmission::NativeDrawReplayAdmission(const NativeDrawReplayPrepared& prepared, NativeDrawReplayEdit edit, bool& valid)
: pipelineStateKey_(leanEditedKey(recipe_, prepared, edit, valid))
, textureBindings_(valid ? leanBindings(prepared, recipe_, valid) : std::vector<NativeDrawReplayTextureBinding>{})
, forecast_(prepared.forecast)
, sharedExtents_(prepared.extents)
{
}

std::unique_ptr<const NativeDrawReplayPrepared> PrepareNativeDrawReplayAdmission(std::shared_ptr<const NativeDrawReplayRecipe> source, const NativeDrawReplayAdmission& admission, std::size_t editedSlotEnd)
{
    auto prepared = std::make_unique<NativeDrawReplayPrepared>();
    if (!source)
        return prepared;
    const auto bound = admission.textureBindings_.size();
    // The lean copy leaves every slot past the bound ones default, so the source's must be.
    const NativeDrawReplayTexture none{};
    const auto                    unbound = [&](const NativeDrawReplayTexture& texture)
    {
        return texture.bytes.empty() && texture.width == none.width && texture.height == none.height && texture.format == none.format && texture.swizzle == none.swizzle && texture.mipLevels == none.mipLevels &&
               texture.dimension == none.dimension && !texture.sharedBytes && !texture.frameTextureId && !texture.textureVersion;
    };
    prepared->usable              = bound <= source->textures.size() && editedSlotEnd <= bound && bound == static_cast<std::size_t>(std::popcount(source->textureMask)) && !admission.chargeEachOccurrence_ &&
                                    std::all_of(source->textures.begin() + static_cast<std::ptrdiff_t>(bound), source->textures.end(), unbound);
    prepared->source              = std::move(source);
    prepared->key                 = admission.pipelineStateKey_;
    prepared->forecast            = admission.forecast_;
    prepared->bindings            = admission.textureBindings_;
    prepared->extents             = admission.sharedExtents_;
    prepared->vertexConstantBytes = admission.recipe_.vertexConstants.size();
    prepared->pixelConstantBytes  = admission.recipe_.pixelConstants.size();
    prepared->payloadSizes        = payloadSizesOf(admission.recipe_);
    return prepared;
}

bool AdmitLeanNativeDrawReplayRecipe(const NativeDrawReplayPrepared&                   prepared,
                                     NativeDrawReplayEdit                              edit,
                                     std::shared_ptr<const NativeDrawReplayAdmission>& admission)
{
    admission.reset();
    if (!prepared.usable || !prepared.source)
        return false;
    bool       valid = false;
    const auto built = std::allocate_shared<NativeDrawReplayAdmission>(NativeDrawReplayAdmission::LeanAllocator<NativeDrawReplayAdmission>{}, prepared, edit, valid);
    if (!valid)
        return false;
    admission = built;
    return true;
}

const char* NativeDrawReplayAdmissionDifference(const NativeDrawReplayAdmission& a, const NativeDrawReplayAdmission& b)
{
    if (!(a.pipelineStateKey_ == b.pipelineStateKey_))
        return "pipelineStateKey";
    const auto& f = a.forecast_;
    const auto& g = b.forecast_;
    if (std::tie(f.occurrences, f.owners, f.cpuKeys, f.subresources, f.textures, f.legacyKeyCapacity) != std::tie(g.occurrences, g.owners, g.cpuKeys, g.subresources, g.textures, g.legacyKeyCapacity))
        return "forecast";
    if (a.textureBindings_.size() != b.textureBindings_.size() || a.textureBindings_.capacity() != b.textureBindings_.capacity())
        return "textureBindings";
    for (std::size_t slot = 0; slot < a.textureBindings_.size(); ++slot)
    {
        const auto& x = a.textureBindings_[slot];
        const auto& y = b.textureBindings_[slot];
        if (x.source != y.source || !(x.layout == y.layout) || x.textureVersion != y.textureVersion || x.frameTextureId != y.frameTextureId || x.swizzle != y.swizzle || !sameSamplerBits(x.sampler, y.sampler))
            return "textureBindings";
    }
    if (a.sharedExtents_ != b.sharedExtents_)
        return "sharedExtents";
    if (a.chargeEachOccurrence_ != b.chargeEachOccurrence_)
        return "chargeEachOccurrence";
    std::string errorA, errorB;
    if (a.ValidateSharedPayloads(errorA) != b.ValidateSharedPayloads(errorB))
        return "sharedPayloads";
    return nullptr;
}

bool NativeDrawReplayAdmission::ValidateSharedPayloads(std::string& error) const
{
    error.clear();
    if ((recipe_.sharedVertexShaderDxil && recipe_.sharedVertexShaderDxil->size() != sharedExtents_[0]) ||
        (recipe_.sharedPixelShaderDxil && recipe_.sharedPixelShaderDxil->size() != sharedExtents_[1]) ||
        (recipe_.sharedVertexData && recipe_.sharedVertexData->size() != sharedExtents_[2]))
    {
        error = "admitted draw shared shader or geometry extent changed";
        return false;
    }
    for (std::size_t slot = 0; slot < recipe_.textures.size(); ++slot)
        if (recipe_.textures[slot].sharedBytes && recipe_.textures[slot].sharedBytes->size() != sharedExtents_[3 + slot])
        {
            error = "admitted draw shared texture extent changed";
            return false;
        }
    return true;
}

bool AdmitNativeDrawReplayRecipe(NativeDrawReplayRecipe                            recipe,
                                 std::shared_ptr<const NativeDrawReplayAdmission>& admission,
                                 std::string&                                      error)
{
    admission.reset();
    error.clear();
    if (!ValidateNativeDrawReplayRecipe(recipe, error))
        return false;
    admission = std::shared_ptr<const NativeDrawReplayAdmission>(new NativeDrawReplayAdmission(std::move(recipe)));
    return true;
}

bool TryAdmitNativeDrawReplayRecipe(NativeDrawReplayRecipe&                           recipe,
                                    std::shared_ptr<const NativeDrawReplayAdmission>& admission,
                                    std::string&                                      error,
                                    bool                                              chargeEachOccurrence)
{
    admission.reset();
    error.clear();
    if (!ValidateNativeDrawReplayRecipe(recipe, error))
        return false;
    auto made                   = std::unique_ptr<NativeDrawReplayAdmission>(new NativeDrawReplayAdmission(std::move(recipe)));
    made->chargeEachOccurrence_ = chargeEachOccurrence;
    admission                   = std::shared_ptr<const NativeDrawReplayAdmission>(std::move(made));
    return true;
}

bool AdmitEditedNativeDrawReplayRecipe(const NativeDrawReplayRecipe&                     source,
                                       NativeDrawReplayEdit                              edit,
                                       std::shared_ptr<const NativeDrawReplayAdmission>& admission,
                                       std::shared_ptr<const NativeDrawReplayRecipe>&    refused,
                                       std::string&                                      error)
{
    admission.reset();
    refused.reset();
    error.clear();
    bool       valid = false;
    const auto built = std::shared_ptr<NativeDrawReplayAdmission>(new NativeDrawReplayAdmission(source, edit, error, valid));
    if (valid)
    {
        admission = built;
        return true;
    }
    refused = std::make_shared<const NativeDrawReplayRecipe>(std::move(built->recipe_));
    return false;
}

NativeDrawReplaySlotBlends NativeDrawReplayPsoBlends(const NativeDrawReplayRecipe& recipe)
{
    return NativeDrawReplayPsoBlends(recipe.blend, recipe.extraTargetCount, recipe.extraTargets, recipe.maskUnboundTargets);
}

NativeDrawReplaySlotBlends NativeDrawReplayPsoBlends(const NativeDrawReplayBlendState&                 blend,
                                                     std::uint8_t                                      extraTargetCount,
                                                     const std::array<NativeDrawReplayExtraTarget, 3>& extraTargets,
                                                     bool                                              maskUnboundTargets)
{
    NativeDrawReplaySlotBlends result;
    result.independent = extraTargetCount || maskUnboundTargets;
    NativeDrawReplayBlendState unused;
    unused.writeMask = 0;
    for (std::size_t index = 0; index < result.slots.size(); ++index)
        result.slots[index] = !result.independent || index == 0 ? blend
                              : index <= extraTargetCount       ? extraTargets[index - 1].blend
                                                                : unused;
    return result;
}

bool ValidateNativeDrawReplayRecipe(const NativeDrawReplayRecipe& recipe,
                                    std::string&                  error)
{
    if (recipe.width == 0 || recipe.height == 0 ||
        recipe.width > kMaxTargetExtent || recipe.height > kMaxTargetExtent)
    {
        error = "replay target extent is outside the bounded color range";
        return false;
    }
    const std::uint64_t targetBytes =
        static_cast<std::uint64_t>(recipe.width) * recipe.height * 4ULL;
    if (targetBytes > kMaxTargetBytes)
    {
        error = "replay target extent exceeds the bounded color byte range";
        return false;
    }
    const bool supportedSamples =
        (recipe.sampleCount == 4 &&
         (recipe.sampleMask == kExpectedSampleMask ||
          (recipe.schemaVersion == 2 && recipe.sampleMask == 0xF))) ||
        (recipe.schemaVersion == 2 && recipe.sampleCount == 1 && recipe.sampleMask == 1);
    if (!supportedSamples)
    {
        error = "unsupported replay sample count or coverage mask";
        return false;
    }
    // The diagnostic file keeps two planes. A single-sample target cannot
    // initialize them independently, so require one unambiguous source value.
    if (recipe.sampleCount == 1 && recipe.initialSample0 != recipe.initialSample1)
    {
        error = "single-sample color initialization requires identical planes";
        return false;
    }
    if (recipe.schemaVersion != 1 && recipe.schemaVersion != 2)
    {
        error = "unsupported replay recipe schema";
        return false;
    }
    if ((recipe.targetFormat != NativeDrawReplayTargetFormat::Rgba8 &&
         recipe.targetFormat != NativeDrawReplayTargetFormat::Rgb10a2 &&
         recipe.targetFormat != NativeDrawReplayTargetFormat::Rg16Snorm) ||
        ((recipe.schemaVersion == 1 || recipe.depth.enabled) &&
         recipe.targetFormat != NativeDrawReplayTargetFormat::Rgba8))
    {
        error = "unsupported replay target format";
        return false;
    }
    // Extra targets come only from guest MRT draws inside native frames. Their
    // blend shares the RT0 limits; alpha-to-coverage belongs to RT0 alone.
    bool supportedExtras = recipe.extraTargetCount <= recipe.extraTargets.size() &&
                           (!recipe.extraTargetCount ||
                            (recipe.schemaVersion == 2 && recipe.initialSample0.empty() && recipe.initialSample1.empty()));
    for (std::size_t index = 0; index < recipe.extraTargets.size(); ++index)
    {
        const auto& target = recipe.extraTargets[index];
        if (index >= recipe.extraTargetCount)
        {
            supportedExtras &= target == NativeDrawReplayExtraTarget{};
            continue;
        }
        const auto constant = [](NativeDrawReplayBlendFactor factor)
        {
            return factor == NativeDrawReplayBlendFactor::BlendFactor || factor == NativeDrawReplayBlendFactor::InverseBlendFactor;
        };
        const auto& blend = target.blend;
        supportedExtras &= (target.format == NativeDrawReplayTargetFormat::Rgba8 || target.format == NativeDrawReplayTargetFormat::Rgb10a2) &&
                           blend.writeMask <= 0x0F && !blend.alphaToCoverage && !blend.logicOpEnabled &&
                           !constant(blend.sourceColor) && !constant(blend.destinationColor) && !constant(blend.sourceAlpha) &&
                           !constant(blend.destinationAlpha);
    }
    if (!supportedExtras)
    {
        error = "render frame MRT attachments are unsupported";
        return false;
    }
    if (recipe.rasterizer.cull > 2 || recipe.depth.compare < 1 || recipe.depth.compare > 8 ||
        !std::isfinite(recipe.depth.initialClear) || recipe.depth.initialClear < 0.0F ||
        recipe.depth.initialClear > 1.0F ||
        (!recipe.depth.enabled && (recipe.depth.writeEnabled || !recipe.depth.initialSamples.empty())) ||
        (recipe.schemaVersion == 1 && (recipe.depth.enabled || recipe.rasterizer.cull != 0 ||
                                       recipe.rasterizer.frontCounterClockwise || !recipe.rasterizer.depthClip)))
    {
        error = "unsupported replay depth or rasterizer state";
        return false;
    }
    if (!recipe.depth.initialSamples.empty())
    {
        if (recipe.depth.initialSamples.size() != targetBytes * 2)
        {
            error = "initial depth samples must contain two complete packed depth24 planes";
            return false;
        }
        if (recipe.sampleCount == 1 &&
            !std::equal(recipe.depth.initialSamples.begin(),
                        recipe.depth.initialSamples.begin() + targetBytes,
                        recipe.depth.initialSamples.begin() + targetBytes))
        {
            error = "single-sample depth initialization requires identical planes";
            return false;
        }
        for (std::size_t offset = 0; offset < recipe.depth.initialSamples.size(); offset += 4)
        {
            if (recipe.depth.initialSamples[offset] != 0)
            {
                error = "stencil input is outside the supported depth-only replay subset";
                return false;
            }
        }
    }
    const auto validStencilFace = [](const NativeDrawReplayStencilState::Face& face)
    {
        return face.compare >= 1 && face.compare <= 8 && face.fail >= 1 && face.fail <= 8 &&
               face.depthFail >= 1 && face.depthFail <= 8 && face.pass >= 1 && face.pass <= 8;
    };
    if (!validStencilFace(recipe.stencil.front) || !validStencilFace(recipe.stencil.back) ||
        (recipe.stencil.enabled && recipe.schemaVersion != 2))
    {
        error = "unsupported replay stencil state";
        return false;
    }
    if ((recipe.schemaVersion == 1 &&
         (recipe.textureMask != 0 || recipe.vertexShaderHash != kExpectedVertexHash ||
          recipe.pixelShaderHash != kExpectedPixelHash)) ||
        recipe.vertexShaderHash == 0 || (recipe.pixelShaderHash == 0) != recipe.depthOnly)
    {
        error = "recipe shader hashes do not match the supported captured draw";
        return false;
    }
    if ((recipe.textureMask & (recipe.textureMask + 1U)) != 0)
    {
        error = "replay texture bindings must be contiguous from slot zero";
        return false;
    }
    const auto textureCount = static_cast<std::size_t>(std::popcount(recipe.textureMask));
    if (!recipe.samplers.empty() && recipe.samplers.size() != textureCount)
    {
        error = "replay requires one independent sampler per bound texture";
        return false;
    }
    for (std::size_t slot = 0; slot < recipe.textures.size(); ++slot)
    {
        const auto& texture = recipe.textures[slot];
        if (!(recipe.textureMask & (1U << slot)))
        {
            if (!texture.bytes.empty() || texture.sharedBytes || texture.frameTextureId || texture.textureVersion)
            {
                error = "replay contains an unbound texture payload";
                return false;
            }
            continue;
        }
        if (texture.sharedBytes && !texture.bytes.empty())
        {
            error = "replay texture supplies both legacy and shared payloads";
            return false;
        }
        if (texture.textureVersion)
        {
            const auto&                         owner = texture.textureVersion->Payload();
            const NativeDrawReplayTextureLayout layout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
            if (!texture.textureVersion->MatchesOwner(texture.textureVersion) || !texture.bytes.empty() || texture.frameTextureId || !texture.sharedBytes ||
                owner.get() != texture.sharedBytes.get() || owner.owner_before(texture.sharedBytes) || texture.sharedBytes.owner_before(owner) ||
                texture.textureVersion->Layout() != layout)
            {
                error = "replay texture version does not match its exact CPU owner and layout";
                return false;
            }
        }
        if (texture.frameTextureId &&
            (!texture.bytes.empty() || texture.sharedBytes || texture.mipLevels != 1 ||
             texture.dimension != NativeDrawReplayTextureDimension::Texture2D))
        {
            error = "frame texture reference requires one 2D level without a CPU payload";
            return false;
        }
        // A version's own payload and layout, matched above, were sized and
        // bounded when AdoptStaging made it, and neither can change.
        std::uint64_t expectedBytes = 0;
        if (texture.textureVersion)
            expectedBytes = texture.textureVersion->Payload()->size();
        else if (!getTexturePayloadBytes(texture, expectedBytes, error))
        {
            return false;
        }
        const auto payload = texture.payloadBytes();
        if (expectedBytes > kMaxTextureBytes || (!texture.frameTextureId && payload.size() != expectedBytes) ||
            std::any_of(texture.swizzle.begin(), texture.swizzle.end(), [](auto value)
                        {
                            return value > 5;
                        }))
        {
            error = "replay texture payload or component mapping is invalid";
            return false;
        }
        const auto invalidAddress = [](auto value)
        {
            return value < 1 || value > 5;
        };
        const auto nonFinite = [](auto value)
        {
            return !std::isfinite(value);
        };
        const auto& sampler = recipe.samplers.empty() ? recipe.sampler : recipe.samplers[slot];
        if (sampler.anisotropy > 5 || std::any_of(sampler.address.begin(), sampler.address.end(), invalidAddress) ||
            !std::isfinite(sampler.minLod) || !std::isfinite(sampler.maxLod) ||
            !std::isfinite(sampler.mipBias) || sampler.minLod > sampler.maxLod ||
            sampler.mipBias < -16.0F || sampler.mipBias > 15.99F ||
            std::any_of(sampler.border.begin(), sampler.border.end(), nonFinite))
        {
            error = "replay sampler state is invalid";
            return false;
        }
    }
    if ((recipe.sharedVertexShaderDxil && !recipe.vertexShaderDxil.empty()) ||
        (recipe.sharedPixelShaderDxil && !recipe.pixelShaderDxil.empty()) ||
        recipe.vertexShaderBytes().empty() || recipe.pixelShaderBytes().empty() != recipe.depthOnly ||
        recipe.vertexShaderBytes().size() > kMaxShaderBytes ||
        recipe.pixelShaderBytes().size() > kMaxShaderBytes ||
        (recipe.vertexShaderBytes().size() % 4) != 0 ||
        (recipe.pixelShaderBytes().size() % 4) != 0)
    {
        error = "DXIL input is empty or exceeds the shader byte bound";
        return false;
    }
    if (recipe.depthOnly &&
        (recipe.schemaVersion != 2 || recipe.textureMask || recipe.blend.writeMask || recipe.blend.alphaToCoverage || recipe.extraTargetCount ||
         (!recipe.depth.enabled && !recipe.stencil.enabled)))
    {
        error = "depth-only replay writes color, samples textures or has no depth or stencil state";
        return false;
    }
    const auto sameOwner = [](const auto& effective, const auto& owned)
    {
        return effective && effective == owned && !effective.owner_before(owned) && !owned.owner_before(effective);
    };
    if (recipe.shaderVersion &&
        (!sameOwner(recipe.sharedVertexShaderDxil, recipe.shaderVersion->VertexBytecode()) ||
         !sameOwner(recipe.sharedPixelShaderDxil, recipe.shaderVersion->PixelBytecode())))
    {
        error = "replay shader version does not own both effective bytecode payloads";
        return false;
    }
    if (recipe.vertexAttributeCount == 0 || recipe.vertexAttributeCount > 16 ||
        recipe.vertexStrideBytes != recipe.vertexAttributeCount * 16 ||
        (recipe.schemaVersion == 1 && recipe.vertexAttributeCount != 2) ||
        (recipe.sharedVertexData && !recipe.vertexData.empty()) || recipe.vertexBytes().empty() || recipe.vertexBytes().size() > kMaxGeometryBytes ||
        recipe.vertexBytes().size() % recipe.vertexStrideBytes != 0)
    {
        error = "replay vertex input must contain one to sixteen packed float4 attributes";
        return false;
    }
    const auto indices = recipe.indexSpan();
    if ((recipe.sharedIndices && !recipe.indices.empty()) || indices.empty() || recipe.indexCount != indices.size() ||
        recipe.indexCount > (kMaxGeometryBytes / sizeof(std::uint32_t)))
    {
        error = "replay index input is empty, mismatched, or exceeds the geometry bound";
        return false;
    }
    const auto vertexCount = recipe.vertexBytes().size() / recipe.vertexStrideBytes;
    // Guest float attributes may contain NaNs consumed by the shader. Preserve
    // their payload bits; only interpreted recipe state requires finite values.
    std::uint32_t maximumIndex = 0;
    if (recipe.sharedIndices)
        maximumIndex = recipe.sharedIndices->Maximum();
    else
        for (const std::uint32_t index : indices)
            maximumIndex = std::max(maximumIndex, index);
    if (maximumIndex >= vertexCount)
    {
        error = "replay index references a vertex outside the decoded vertex array";
        return false;
    }
    if (recipe.indexCount < 3 || (recipe.indexCount % 3) != 0)
    {
        error = "triangle-list replay index count must be a positive multiple of three";
        return false;
    }
    if (recipe.vertexConstants.empty() || recipe.pixelConstants.empty() ||
        recipe.sharedConstants.empty() ||
        recipe.vertexConstants.size() < kMinVertexConstants ||
        recipe.pixelConstants.size() < kMinPixelConstants ||
        recipe.sharedConstants.size() < kMinSharedConstants ||
        recipe.vertexConstants.size() > kMaxConstantBytes ||
        recipe.pixelConstants.size() > kMaxConstantBytes ||
        recipe.sharedConstants.size() > kMaxConstantBytes)
    {
        error = "stage and shared constant files must be present and bounded";
        return false;
    }
    if ((recipe.vertexConstants.size() % 16) != 0 ||
        (recipe.pixelConstants.size() % 16) != 0 ||
        (recipe.sharedConstants.size() % 16) != 0)
    {
        error = "stage and shared constant files must contain complete float4 register values";
        return false;
    }
    const bool nativeClear = recipe.schemaVersion == 2 &&
                             recipe.initialSample0.empty() && recipe.initialSample1.empty();
    if (!nativeClear && (recipe.initialSample0.size() != targetBytes ||
                         recipe.initialSample1.size() != targetBytes))
    {
        error = "initial sample files must be exactly width * height * 4 color bytes";
        return false;
    }
    if (!std::isfinite(recipe.viewport.x) || !std::isfinite(recipe.viewport.y) ||
        !std::isfinite(recipe.viewport.width) || !std::isfinite(recipe.viewport.height) ||
        !std::isfinite(recipe.viewport.minDepth) || !std::isfinite(recipe.viewport.maxDepth) ||
        recipe.viewport.width <= 0.0F || recipe.viewport.height <= 0.0F ||
        recipe.viewport.minDepth < 0.0F || recipe.viewport.maxDepth > 1.0F ||
        recipe.viewport.minDepth > recipe.viewport.maxDepth)
    {
        error = "captured viewport is invalid";
        return false;
    }
    if (recipe.scissor.left < 0 || recipe.scissor.top < 0 ||
        recipe.scissor.right < recipe.scissor.left || recipe.scissor.bottom < recipe.scissor.top ||
        static_cast<std::uint32_t>(recipe.scissor.right) > recipe.width ||
        static_cast<std::uint32_t>(recipe.scissor.bottom) > recipe.height)
    {
        error = "captured scissor is outside the replay target";
        return false;
    }
    if (recipe.blend.writeMask > 0x0F)
    {
        error = "captured blend write mask contains unsupported bits";
        return false;
    }
    if (recipe.blend.logicOpEnabled)
    {
        error = "logic-op blending is outside the supported replay subset";
        return false;
    }
    const auto usesUncapturedBlendFactor = [](NativeDrawReplayBlendFactor factor)
    {
        return factor == NativeDrawReplayBlendFactor::BlendFactor ||
               factor == NativeDrawReplayBlendFactor::InverseBlendFactor;
    };
    if (usesUncapturedBlendFactor(recipe.blend.sourceColor) ||
        usesUncapturedBlendFactor(recipe.blend.destinationColor) ||
        usesUncapturedBlendFactor(recipe.blend.sourceAlpha) ||
        usesUncapturedBlendFactor(recipe.blend.destinationAlpha))
    {
        error = "constant blend factors are outside the captured replay state";
        return false;
    }
    return true;
}

bool LoadNativeDrawReplayRecipe(const std::filesystem::path& recipePath,
                                NativeDrawReplayRecipe&      recipe,
                                std::string&                 error)
{
    recipe = {};
    error.clear();
    toml::table table;
    try
    {
        table = toml::parse_file(recipePath.string());
    }
    catch (const toml::parse_error& parseError)
    {
        error = "could not parse replay recipe: " + std::string(parseError.description());
        return false;
    }

    std::int64_t schemaVersion = 0;
    if (!readRequired(table, "schema_version", schemaVersion, error) ||
        (schemaVersion != 1 && schemaVersion != 2))
    {
        if (error.empty())
        {
            error = "replay recipe schema_version must be 1 or 2";
        }
        return false;
    }
    recipe.schemaVersion = static_cast<std::uint32_t>(schemaVersion);

    const toml::table* paths    = table["paths"].as_table();
    const toml::table* target   = table["target"].as_table();
    const toml::table* draw     = table["draw"].as_table();
    const toml::table* shader   = table["shader"].as_table();
    const toml::table* viewport = table["viewport"].as_table();
    const toml::table* scissor  = table["scissor"].as_table();
    const toml::table* blend    = table["blend"].as_table();
    if (!paths || !target || !draw || !shader || !viewport || !scissor || !blend)
    {
        error = "replay recipe is missing one or more required TOML tables";
        return false;
    }

    std::int64_t value = 0;
    if (!readRequired(*target, "width", value, error) || value <= 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.width = static_cast<std::uint32_t>(value);
    if (!readRequired(*target, "height", value, error) || value <= 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.height = static_cast<std::uint32_t>(value);
    if (recipe.width == 0 || recipe.height == 0 ||
        recipe.width > kMaxTargetExtent || recipe.height > kMaxTargetExtent)
    {
        error = "replay target extent is outside the bounded color range";
        return false;
    }
    const auto targetBytes =
        static_cast<std::uint64_t>(recipe.width) * recipe.height * 4ULL;
    if (targetBytes > kMaxTargetBytes)
    {
        error = "replay target extent exceeds the bounded color byte range";
        return false;
    }
    if (!readRequired(*target, "sample_count", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.sampleCount = static_cast<std::uint32_t>(value);
    if (!readRequired(*target, "sample_mask", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.sampleMask = static_cast<std::uint32_t>(value);
    if (!readColor(*target, "clear_color_rgba8", recipe.clearColor, error))
        return false;
    if (target->contains("format"))
    {
        std::string format;
        if (!readRequired(*target, "format", format, error))
            return false;
        if (format == "rgba8_unorm")
            recipe.targetFormat = NativeDrawReplayTargetFormat::Rgba8;
        else if (format == "rgb10a2_unorm")
            recipe.targetFormat = NativeDrawReplayTargetFormat::Rgb10a2;
        else if (format == "rg16_snorm")
            recipe.targetFormat = NativeDrawReplayTargetFormat::Rg16Snorm;
        else
        {
            error = "unsupported replay target format";
            return false;
        }
    }

    std::string topology;
    bool        indexed = false;
    if (!readRequired(*draw, "topology", topology, error) || topology != "triangle_list")
        return false;
    if (!readRequired(*draw, "indexed", indexed, error) || !indexed)
        return false;
    if (!readRequired(*draw, "vertex_stride_bytes", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.vertexStrideBytes = static_cast<std::uint32_t>(value);
    if (!readRequired(*draw, "vertex_attribute_count", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.vertexAttributeCount = static_cast<std::uint32_t>(value);
    if (!readRequired(*draw, "index_count", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.indexCount = static_cast<std::uint32_t>(value);
    if (!readRequired(*draw, "texture_mask", value, error) || value < 0 || value > std::numeric_limits<std::uint32_t>::max())
        return false;
    recipe.textureMask = static_cast<std::uint32_t>(value);

    if (!readHash(*shader, "vertex_hash", recipe.vertexShaderHash, error) ||
        !readHash(*shader, "pixel_hash", recipe.pixelShaderHash, error))
        return false;

    if (!readFloat(*viewport, "x", recipe.viewport.x, error) ||
        !readFloat(*viewport, "y", recipe.viewport.y, error) ||
        !readFloat(*viewport, "width", recipe.viewport.width, error) ||
        !readFloat(*viewport, "height", recipe.viewport.height, error) ||
        !readFloat(*viewport, "min_depth", recipe.viewport.minDepth, error) ||
        !readFloat(*viewport, "max_depth", recipe.viewport.maxDepth, error))
        return false;
    std::int64_t scissorValue = 0;
    if (!readRequired(*scissor, "left", scissorValue, error) ||
        scissorValue < std::numeric_limits<std::int32_t>::min() ||
        scissorValue > std::numeric_limits<std::int32_t>::max())
        return false;
    recipe.scissor.left = static_cast<std::int32_t>(scissorValue);
    if (!readRequired(*scissor, "top", scissorValue, error) ||
        scissorValue < std::numeric_limits<std::int32_t>::min() ||
        scissorValue > std::numeric_limits<std::int32_t>::max())
        return false;
    recipe.scissor.top = static_cast<std::int32_t>(scissorValue);
    if (!readRequired(*scissor, "right", scissorValue, error) ||
        scissorValue < std::numeric_limits<std::int32_t>::min() ||
        scissorValue > std::numeric_limits<std::int32_t>::max())
        return false;
    recipe.scissor.right = static_cast<std::int32_t>(scissorValue);
    if (!readRequired(*scissor, "bottom", scissorValue, error) ||
        scissorValue < std::numeric_limits<std::int32_t>::min() ||
        scissorValue > std::numeric_limits<std::int32_t>::max())
        return false;
    recipe.scissor.bottom = static_cast<std::int32_t>(scissorValue);

    if (!readRequired(*blend, "enabled", recipe.blend.enabled, error) ||
        !readRequired(*blend, "alpha_to_coverage", recipe.blend.alphaToCoverage, error) ||
        !readRequired(*blend, "logic_op_enabled", recipe.blend.logicOpEnabled, error) ||
        !readBlendFactor(*blend, "source_color", recipe.blend.sourceColor, error) ||
        !readBlendFactor(*blend, "destination_color", recipe.blend.destinationColor, error) ||
        !readBlendOp(*blend, "color_op", recipe.blend.colorOp, error) ||
        !readBlendFactor(*blend, "source_alpha", recipe.blend.sourceAlpha, error) ||
        !readBlendFactor(*blend, "destination_alpha", recipe.blend.destinationAlpha, error) ||
        !readBlendOp(*blend, "alpha_op", recipe.blend.alphaOp, error))
        return false;
    if (!readRequired(*blend, "write_mask", value, error) || value < 0 || value > 255)
        return false;
    recipe.blend.writeMask = static_cast<std::uint8_t>(value);

    const auto            root = std::filesystem::absolute(recipePath).parent_path();
    std::filesystem::path vertexDxilPath;
    std::filesystem::path pixelDxilPath;
    std::filesystem::path verticesPath;
    std::filesystem::path indicesPath;
    std::filesystem::path vertexConstantsPath;
    std::filesystem::path pixelConstantsPath;
    std::filesystem::path sharedConstantsPath;
    std::filesystem::path initialSample0Path;
    std::filesystem::path initialSample1Path;
    std::filesystem::path initialSamplesPath;
    if (!readRequiredPath(*paths, "vertex_dxil", vertexDxilPath, error) ||
        !readRequiredPath(*paths, "pixel_dxil", pixelDxilPath, error) ||
        !readRequiredPath(*paths, "vertices", verticesPath, error) ||
        !readRequiredPath(*paths, "indices_u32", indicesPath, error) ||
        !readRequiredPath(*paths, "vertex_constants", vertexConstantsPath, error) ||
        !readRequiredPath(*paths, "pixel_constants", pixelConstantsPath, error) ||
        !readRequiredPath(*paths, "shared_constants", sharedConstantsPath, error))
        return false;
    std::filesystem::path resolved;
    if (const auto* rasterizer = table["rasterizer"].as_table())
    {
        std::string cull;
        if (!readRequired(*rasterizer, "cull", cull, error) ||
            !readRequired(*rasterizer, "front_counter_clockwise", recipe.rasterizer.frontCounterClockwise, error))
            return false;
        if (cull == "none")
            recipe.rasterizer.cull = 0;
        else if (cull == "front")
            recipe.rasterizer.cull = 1;
        else if (cull == "back")
            recipe.rasterizer.cull = 2;
        else
        {
            error = "unsupported replay cull mode";
            return false;
        }
    }
    else if (table.contains("rasterizer"))
    {
        error = "replay rasterizer must be a table";
        return false;
    }
    if (const auto* depth = table["depth"].as_table())
    {
        std::string compare;
        if (!readRequired(*depth, "enabled", recipe.depth.enabled, error) ||
            !readRequired(*depth, "write_enabled", recipe.depth.writeEnabled, error) ||
            !readRequired(*depth, "compare", compare, error) ||
            !readFloat(*depth, "initial_clear", recipe.depth.initialClear, error))
            return false;
        constexpr std::array<std::string_view, 8> comparisons = {
            "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always"
        };
        const auto found = std::find(comparisons.begin(), comparisons.end(), compare);
        if (found == comparisons.end())
        {
            error = "unsupported replay depth comparison";
            return false;
        }
        recipe.depth.compare = static_cast<std::uint32_t>(found - comparisons.begin()) + 1;
        if (depth->contains("initial_samples"))
        {
            std::filesystem::path input;
            if (!readRequiredPath(*depth, "initial_samples", input, error) ||
                !resolveRecipePath(root, input, resolved, error) ||
                !readBytes(resolved, kMaxCombinedTargetBytes, recipe.depth.initialSamples, error))
                return false;
            if (recipe.depth.initialSamples.empty())
            {
                error = "initial depth samples must not be empty";
                return false;
            }
        }
    }
    else if (table.contains("depth"))
    {
        error = "replay depth must be a table";
        return false;
    }
    if (recipe.textureMask != 0)
    {
        const auto* single              = table["texture"].as_table();
        const auto* multiple            = table["textures"].as_array();
        const auto* sampler             = table["sampler"].as_table();
        const auto* samplers            = table["samplers"].as_array();
        const auto  count               = static_cast<std::size_t>(std::popcount(recipe.textureMask));
        const bool  sharedSampler       = sampler && !table.contains("samplers");
        const bool  independentSamplers = samplers && samplers->size() == count && !table.contains("sampler");
        if (recipe.schemaVersion != 2 || (!sharedSampler && !independentSamplers) ||
            (recipe.textureMask & (recipe.textureMask + 1U)) != 0 ||
            (count == 1 && (!single || table.contains("textures"))) ||
            (count > 1 && (table.contains("texture") || !multiple || multiple->size() != count)))
        {
            error = "textured replay requires schema 2, matching samplers, and exactly the bound textures";
            return false;
        }
        for (std::size_t slot = 0; slot < count; ++slot)
        {
            const auto* texture = count == 1 ? single : (*multiple)[slot].as_table();
            if (!texture)
            {
                error = "each replay texture must be a table";
                return false;
            }
            auto&                 output = recipe.textures[slot];
            std::filesystem::path texturePath;
            std::string           format;
            if (!readRequiredPath(*texture, "file", texturePath, error) ||
                !resolveRecipePath(root, texturePath, resolved, error) ||
                !readBytes(resolved, kMaxTextureBytes, output.bytes, error) ||
                !readRequired(*texture, "format", format, error))
                return false;
            if (format == "rgba8_unorm")
                output.format = NativeDrawReplayTextureFormat::Rgba8;
            else if (format == "r8_unorm")
                output.format = NativeDrawReplayTextureFormat::R8;
            else if (format == "bc1_unorm")
                output.format = NativeDrawReplayTextureFormat::Bc1;
            else if (format == "bc2_unorm")
                output.format = NativeDrawReplayTextureFormat::Bc2;
            else if (format == "bc3_unorm")
                output.format = NativeDrawReplayTextureFormat::Bc3;
            else if (format == "rgba16_float")
                output.format = NativeDrawReplayTextureFormat::Rgba16Float;
            else if (format == "rg16_float")
                output.format = NativeDrawReplayTextureFormat::Rg16Float;
            else if (format == "r32_float")
                output.format = NativeDrawReplayTextureFormat::R32Float;
            else
            {
                error = "unsupported replay texture format";
                return false;
            }
            if (!readRequired(*texture, "width", value, error))
                return false;
            if (value <= 0 || value > kMaxTextureExtent)
            {
                error = "texture width is outside the supported range";
                return false;
            }
            output.width = static_cast<std::uint32_t>(value);
            if (!readRequired(*texture, "height", value, error))
                return false;
            if (value <= 0 || value > kMaxTextureExtent)
            {
                error = "texture height is outside the supported range";
                return false;
            }
            output.height = static_cast<std::uint32_t>(value);
            if (!readColor(*texture, "swizzle", output.swizzle, error))
                return false;
            if (texture->contains("mip_levels"))
            {
                if (!readRequired(*texture, "mip_levels", value, error) || value <= 0 ||
                    value > std::numeric_limits<std::uint32_t>::max())
                    return false;
                output.mipLevels = static_cast<std::uint32_t>(value);
            }
            if (texture->contains("dimension"))
            {
                std::string dimension;
                if (!readRequired(*texture, "dimension", dimension, error))
                    return false;
                if (dimension == "2d")
                    output.dimension = NativeDrawReplayTextureDimension::Texture2D;
                else if (dimension == "cube")
                    output.dimension = NativeDrawReplayTextureDimension::TextureCube;
                else
                {
                    error = "unsupported replay texture dimension";
                    return false;
                }
            }
        }
        if (sharedSampler)
        {
            if (!readSampler(*sampler, recipe.sampler, error))
                return false;
        }
        else
        {
            recipe.samplers.resize(count);
            for (std::size_t slot = 0; slot < count; ++slot)
            {
                const auto* entry = (*samplers)[slot].as_table();
                if (!entry)
                {
                    error = "each independent sampler must be a table";
                    return false;
                }
                if (!readSampler(*entry, recipe.samplers[slot], error))
                    return false;
            }
        }
    }
    else if (table.contains("texture") || table.contains("textures") || table.contains("sampler") || table.contains("samplers"))
    {
        error = "untextured replay must not supply texture or sampler tables";
        return false;
    }
    if (!resolveRecipePath(root, vertexDxilPath, resolved, error) || !readBytes(resolved, kMaxShaderBytes, recipe.vertexShaderDxil, error))
        return false;
    if (!resolveRecipePath(root, pixelDxilPath, resolved, error) || !readBytes(resolved, kMaxShaderBytes, recipe.pixelShaderDxil, error))
        return false;
    if (!resolveRecipePath(root, verticesPath, resolved, error) || !readBytes(resolved, kMaxGeometryBytes, recipe.vertexData, error))
        return false;
    if (!resolveRecipePath(root, indicesPath, resolved, error) || !readU32File(resolved, recipe.indices, error))
        return false;
    if (!resolveRecipePath(root, vertexConstantsPath, resolved, error) || !readBytes(resolved, kMaxConstantBytes, recipe.vertexConstants, error))
        return false;
    if (!resolveRecipePath(root, pixelConstantsPath, resolved, error) || !readBytes(resolved, kMaxConstantBytes, recipe.pixelConstants, error))
        return false;
    if (!resolveRecipePath(root, sharedConstantsPath, resolved, error) || !readBytes(resolved, kMaxConstantBytes, recipe.sharedConstants, error))
        return false;
    const auto* combinedSamplesNode = paths->get("initial_samples");
    const auto  combinedSamples     = combinedSamplesNode
                                          ? combinedSamplesNode->value<std::string>()
                                          : std::optional<std::string>{};
    if (combinedSamples)
    {
        initialSamplesPath = std::filesystem::path(*combinedSamples);
        if (!resolveRecipePath(root, initialSamplesPath, resolved, error))
            return false;
        std::vector<std::uint8_t> combined;
        const std::uint64_t       combinedBytes =
            static_cast<std::uint64_t>(recipe.width) * recipe.height * 8ULL;
        if (!readBytes(resolved, kMaxCombinedTargetBytes, combined, error) ||
            combined.size() != combinedBytes)
        {
            error = "combined initial_samples must contain two complete color planes";
            return false;
        }
        const auto planeBytes = combined.size() / 2;
        recipe.initialSample0.assign(combined.begin(), combined.begin() + planeBytes);
        recipe.initialSample1.assign(combined.begin() + planeBytes, combined.end());
    }
    else if (recipe.schemaVersion == 1 || paths->contains("initial_sample0") || paths->contains("initial_sample1"))
    {
        if (!readRequiredPath(*paths, "initial_sample0", initialSample0Path, error) ||
            !readRequiredPath(*paths, "initial_sample1", initialSample1Path, error))
            return false;
        if (!resolveRecipePath(root, initialSample0Path, resolved, error) ||
            !readBytes(resolved, static_cast<std::size_t>(kMaxTargetBytes), recipe.initialSample0, error))
            return false;
        if (!resolveRecipePath(root, initialSample1Path, resolved, error) ||
            !readBytes(resolved, static_cast<std::size_t>(kMaxTargetBytes), recipe.initialSample1, error))
            return false;
    }
    // The destination is deliberately absent from recipe state. The harness
    // supplies it from the mandatory second CLI argument before replay.
    recipe.sourcePath = std::filesystem::absolute(recipePath);

    if (!ValidateNativeDrawReplayRecipe(recipe, error))
    {
        return false;
    }
    return true;
}

} // namespace rerevved::gpu
