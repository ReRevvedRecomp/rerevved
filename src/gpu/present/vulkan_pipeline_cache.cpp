#include "vulkan_pipeline_cache.h"

#include <cstring>
#include <fstream>
#include <system_error>

namespace rerevved::gpu
{

namespace
{

// Envelope: magic, format version, reserved zero, driver byte count, FNV-1a 64 of the driver bytes.
constexpr std::array<std::uint8_t, 8> kMagic         = { 'R', 'R', 'V', 'K', 'P', 'C', 'A', 'C' };
constexpr std::uint32_t               kFormatVersion = 1;
constexpr std::size_t                 kEnvelopeBytes = 8 + 4 + 4 + 8 + 8;
constexpr std::size_t                 kVersionOffset = 8;
constexpr std::size_t                 kSizeOffset    = 16;
constexpr std::size_t                 kHashOffset    = 24;

// VkPipelineCacheHeaderVersionOne: headerSize, headerVersion, vendorID, deviceID, pipelineCacheUUID, host byte order.
constexpr std::size_t   kHeaderBytes      = 32;
constexpr std::uint32_t kHeaderVersionOne = 1;

std::uint32_t readU32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept
{
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

std::uint64_t readU64(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept
{
    std::uint64_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

template <typename T>
void append(std::vector<std::uint8_t>& out, T value)
{
    const auto at = out.size();
    out.resize(at + sizeof(value));
    std::memcpy(out.data() + at, &value, sizeof(value));
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) noexcept
{
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto byte : bytes)
    {
        hash ^= byte;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

std::string pathText(const std::filesystem::path& path)
{
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

} // namespace

const char* VulkanPipelineCacheCheckName(VulkanPipelineCacheCheck check) noexcept
{
    switch (check)
    {
        case VulkanPipelineCacheCheck::Valid:
            return "valid";
        case VulkanPipelineCacheCheck::Corrupt:
            return "corrupt";
        case VulkanPipelineCacheCheck::Mismatched:
            return "for another device or driver";
    }
    return "unknown";
}

VulkanPipelineCacheCheck CheckVulkanPipelineCacheHeader(std::span<const std::uint8_t> data, const VulkanPipelineCacheIdentity& device) noexcept
{
    if (data.size() < kHeaderBytes)
        return VulkanPipelineCacheCheck::Corrupt;
    const std::uint32_t headerSize = readU32(data, 0);
    if (headerSize < kHeaderBytes || headerSize > data.size() || readU32(data, 4) != kHeaderVersionOne)
        return VulkanPipelineCacheCheck::Corrupt;
    if (readU32(data, 8) != device.vendorId || readU32(data, 12) != device.deviceId || std::memcmp(data.data() + 16, device.uuid.data(), device.uuid.size()) != 0)
        return VulkanPipelineCacheCheck::Mismatched;
    return VulkanPipelineCacheCheck::Valid;
}

std::vector<std::uint8_t> EncodeVulkanPipelineCacheFile(std::span<const std::uint8_t> data)
{
    std::vector<std::uint8_t> file;
    file.reserve(kEnvelopeBytes + data.size());
    file.insert(file.end(), kMagic.begin(), kMagic.end());
    append(file, kFormatVersion);
    append(file, std::uint32_t{ 0 });
    append(file, static_cast<std::uint64_t>(data.size()));
    append(file, fnv1a64(data));
    file.insert(file.end(), data.begin(), data.end());
    return file;
}

VulkanPipelineCacheCheck DecodeVulkanPipelineCacheFile(std::span<const std::uint8_t> file, const VulkanPipelineCacheIdentity& device, std::vector<std::uint8_t>& data)
{
    data.clear();
    if (file.size() < kEnvelopeBytes || std::memcmp(file.data(), kMagic.data(), kMagic.size()) != 0 || readU32(file, kVersionOffset) != kFormatVersion)
        return VulkanPipelineCacheCheck::Corrupt;
    const auto body = file.subspan(kEnvelopeBytes);
    if (readU64(file, kSizeOffset) != body.size() || readU64(file, kHashOffset) != fnv1a64(body))
        return VulkanPipelineCacheCheck::Corrupt;
    const auto check = CheckVulkanPipelineCacheHeader(body, device);
    if (check == VulkanPipelineCacheCheck::Valid)
        data.assign(body.begin(), body.end());
    return check;
}

VulkanPipelineCacheLoadResult LoadVulkanPipelineCacheFile(const std::filesystem::path& file, const VulkanPipelineCacheIdentity& device)
{
    VulkanPipelineCacheLoadResult result;
    std::error_code               error;
    const auto                    status = std::filesystem::status(file, error);
    if (!std::filesystem::exists(status))
    {
        result.status = VulkanPipelineCacheLoad::Missing;
        return result;
    }

    // A folder or other entry in its place is never removed.
    if (!std::filesystem::is_regular_file(status))
    {
        result.status = VulkanPipelineCacheLoad::Unreadable;
        result.detail = "it is not a regular file";
        return result;
    }
    const auto size = std::filesystem::file_size(file, error);
    if (error)
    {
        result.status = VulkanPipelineCacheLoad::Unreadable;
        result.detail = "could not read its size: " + error.message();
        return result;
    }
    const bool                oversized = size > kMaxVulkanPipelineCacheBytes;
    std::vector<std::uint8_t> bytes;
    if (!oversized)
    {
        std::ifstream in(file, std::ios::binary);
        bytes.resize(static_cast<std::size_t>(size));
        if (!in || !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        {
            result.status = VulkanPipelineCacheLoad::Unreadable;
            result.detail = "could not read it";
            return result;
        }
    }

    const auto check = oversized ? VulkanPipelineCacheCheck::Corrupt : DecodeVulkanPipelineCacheFile(bytes, device, result.data);
    if (check == VulkanPipelineCacheCheck::Valid)
    {
        result.status = VulkanPipelineCacheLoad::Loaded;
        return result;
    }
    result.status = VulkanPipelineCacheLoad::Dropped;
    result.detail = std::string("the file is ") + (oversized ? "larger than the cache limit" : VulkanPipelineCacheCheckName(check));
    if (!std::filesystem::remove(file, error) && error)
        result.detail += "; removing it failed: " + error.message();
    return result;
}

bool SaveVulkanPipelineCacheFile(const std::filesystem::path& file, std::span<const std::uint8_t> data, const VulkanPipelineCacheIdentity& device, std::string& error)
{
    error.clear();
    if (data.empty())
    {
        error = "the device returned no cache data";
        return false;
    }
    if (data.size() > kMaxVulkanPipelineCacheBytes)
    {
        error = "the cache data is larger than the cache limit";
        return false;
    }
    if (const auto check = CheckVulkanPipelineCacheHeader(data, device); check != VulkanPipelineCacheCheck::Valid)
    {
        error = std::string("the device returned cache data that is ") + VulkanPipelineCacheCheckName(check);
        return false;
    }

    std::error_code ec;
    if (file.has_parent_path())
    {
        std::filesystem::create_directories(file.parent_path(), ec);
        if (ec)
        {
            error = "could not create " + pathText(file.parent_path()) + ": " + ec.message();
            return false;
        }
    }

    auto temporary = file;
    temporary += ".tmp";
    const auto image = EncodeVulkanPipelineCacheFile(data);
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size())) || !out.flush())
        {
            out.close();
            std::filesystem::remove(temporary, ec);
            error = "could not write " + pathText(temporary);
            return false;
        }
    }
    std::filesystem::rename(temporary, file, ec);
    if (ec)
    {
        error = "could not replace " + pathText(file) + ": " + ec.message();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    return true;
}

} // namespace rerevved::gpu
