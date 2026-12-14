#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace rerevved::gpu
{

inline constexpr const char* kVulkanPipelineCacheFileName = "native-vulkan-pipelines.bin";

inline constexpr std::uint64_t kMaxVulkanPipelineCacheBytes = 256ull * 1024 * 1024;

// The UUID changes with the driver build.
struct VulkanPipelineCacheIdentity
{
    std::uint32_t                vendorId = 0;
    std::uint32_t                deviceId = 0;
    std::array<std::uint8_t, 16> uuid{};
};

enum class VulkanPipelineCacheCheck
{
    Valid,
    Corrupt,
    Mismatched,
};

const char* VulkanPipelineCacheCheckName(VulkanPipelineCacheCheck check) noexcept;

VulkanPipelineCacheCheck CheckVulkanPipelineCacheHeader(std::span<const std::uint8_t> data, const VulkanPipelineCacheIdentity& device) noexcept;

std::vector<std::uint8_t> EncodeVulkanPipelineCacheFile(std::span<const std::uint8_t> data);

VulkanPipelineCacheCheck DecodeVulkanPipelineCacheFile(std::span<const std::uint8_t> file, const VulkanPipelineCacheIdentity& device, std::vector<std::uint8_t>& data);

enum class VulkanPipelineCacheLoad
{
    Loaded,
    Missing,
    // Removal of a rejected file is best effort.
    Dropped,
    Unreadable,
};

struct VulkanPipelineCacheLoadResult
{
    VulkanPipelineCacheLoad   status = VulkanPipelineCacheLoad::Missing;
    std::vector<std::uint8_t> data;
    std::string               detail;
};

VulkanPipelineCacheLoadResult LoadVulkanPipelineCacheFile(const std::filesystem::path& file, const VulkanPipelineCacheIdentity& device);

// Writes a temporary file and renames it over the old one.
bool SaveVulkanPipelineCacheFile(const std::filesystem::path& file, std::span<const std::uint8_t> data, const VulkanPipelineCacheIdentity& device, std::string& error);

} // namespace rerevved::gpu
