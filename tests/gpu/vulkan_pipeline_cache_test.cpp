// The Vulkan pipeline cache file: header checks against the device, the
// envelope that catches damage, and loading that drops a bad file.

#include "gpu/present/vulkan_pipeline_cache.h"

#include "directory_removal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace rerevved::gpu;
namespace fs = std::filesystem;

namespace
{

VulkanPipelineCacheIdentity testDevice()
{
    VulkanPipelineCacheIdentity device;
    device.vendorId = 0x10DE;
    device.deviceId = 0x2D05;
    for (std::size_t i = 0; i < device.uuid.size(); ++i)
        device.uuid[i] = static_cast<std::uint8_t>(0xA0 + i);
    return device;
}

void putU32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

// Driver bytes: a VkPipelineCacheHeaderVersionOne for the device, then an opaque body.
std::vector<std::uint8_t> driverBytes(const VulkanPipelineCacheIdentity& device, std::size_t body = 40)
{
    std::vector<std::uint8_t> bytes(32 + body);
    putU32(bytes, 0, 32);
    putU32(bytes, 4, 1);
    putU32(bytes, 8, device.vendorId);
    putU32(bytes, 12, device.deviceId);
    std::memcpy(bytes.data() + 16, device.uuid.data(), device.uuid.size());
    for (std::size_t i = 32; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(i * 7);
    return bytes;
}

fs::path uniqueFolder()
{
    static std::atomic<int> counter{ 0 };
    const auto              stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / ("rerevved_vulkan_pipeline_cache_test_" + std::to_string(stamp) + "_" + std::to_string(counter++));
}

void writeFile(const fs::path& path, const std::vector<std::uint8_t>& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

TEST_CASE("vulkan_pipeline_cache_header_check", "[ctest][vulkan-pipeline-cache]")
{
    const auto device = testDevice();
    CHECK(CheckVulkanPipelineCacheHeader(driverBytes(device), device) == VulkanPipelineCacheCheck::Valid);
    CHECK(CheckVulkanPipelineCacheHeader(driverBytes(device, 0), device) == VulkanPipelineCacheCheck::Valid);

    UNSCOPED_INFO("another vendor, device or driver build is a mismatch");
    auto other     = device;
    other.vendorId = 0x1002;
    CHECK(CheckVulkanPipelineCacheHeader(driverBytes(device), other) == VulkanPipelineCacheCheck::Mismatched);
    other          = device;
    other.deviceId = 0x2D04;
    CHECK(CheckVulkanPipelineCacheHeader(driverBytes(device), other) == VulkanPipelineCacheCheck::Mismatched);
    other = device;
    other.uuid[15] ^= 1;
    CHECK(CheckVulkanPipelineCacheHeader(driverBytes(device), other) == VulkanPipelineCacheCheck::Mismatched);

    UNSCOPED_INFO("a short buffer, header size or unknown header version is corrupt");
    auto bytes = driverBytes(device);
    CHECK(CheckVulkanPipelineCacheHeader(std::span(bytes).first(31), device) == VulkanPipelineCacheCheck::Corrupt);
    putU32(bytes, 0, 16);
    CHECK(CheckVulkanPipelineCacheHeader(bytes, device) == VulkanPipelineCacheCheck::Corrupt);
    putU32(bytes, 0, static_cast<std::uint32_t>(bytes.size() + 1));
    CHECK(CheckVulkanPipelineCacheHeader(bytes, device) == VulkanPipelineCacheCheck::Corrupt);
    bytes = driverBytes(device);
    putU32(bytes, 4, 2);
    CHECK(CheckVulkanPipelineCacheHeader(bytes, device) == VulkanPipelineCacheCheck::Corrupt);
}

TEST_CASE("vulkan_pipeline_cache_envelope", "[ctest][vulkan-pipeline-cache]")
{
    const auto                device = testDevice();
    const auto                bytes  = driverBytes(device);
    const auto                file   = EncodeVulkanPipelineCacheFile(bytes);
    std::vector<std::uint8_t> decoded;
    REQUIRE(DecodeVulkanPipelineCacheFile(file, device, decoded) == VulkanPipelineCacheCheck::Valid);
    CHECK(decoded == bytes);

    UNSCOPED_INFO("a truncated, extended or flipped file is corrupt and yields no bytes");
    CHECK(DecodeVulkanPipelineCacheFile(std::span(file).first(file.size() - 1), device, decoded) == VulkanPipelineCacheCheck::Corrupt);
    CHECK(decoded.empty());
    auto extended = file;
    extended.push_back(0);
    CHECK(DecodeVulkanPipelineCacheFile(extended, device, decoded) == VulkanPipelineCacheCheck::Corrupt);
    auto flipped = file;
    flipped.back() ^= 0x40;
    CHECK(DecodeVulkanPipelineCacheFile(flipped, device, decoded) == VulkanPipelineCacheCheck::Corrupt);
    auto badMagic = file;
    badMagic[0]   = 'X';
    CHECK(DecodeVulkanPipelineCacheFile(badMagic, device, decoded) == VulkanPipelineCacheCheck::Corrupt);
    CHECK(DecodeVulkanPipelineCacheFile({}, device, decoded) == VulkanPipelineCacheCheck::Corrupt);

    UNSCOPED_INFO("a sound file for another device is a mismatch, not corruption");
    auto other     = device;
    other.deviceId = 1;
    CHECK(DecodeVulkanPipelineCacheFile(file, other, decoded) == VulkanPipelineCacheCheck::Mismatched);
    CHECK(decoded.empty());
}

TEST_CASE("vulkan_pipeline_cache_save_and_load", "[ctest][vulkan-pipeline-cache]")
{
    const auto                              folder = uniqueFolder();
    rerevved::tests::ScopedDirectoryRemoval removal(folder);
    const auto                              path   = folder / "cache" / kVulkanPipelineCacheFileName;
    const auto                              device = testDevice();

    const auto missing = LoadVulkanPipelineCacheFile(path, device);
    CHECK(missing.status == VulkanPipelineCacheLoad::Missing);
    CHECK(missing.data.empty());

    UNSCOPED_INFO("a save creates the folder and leaves no temporary file");
    const auto  bytes = driverBytes(device);
    std::string error;
    REQUIRE(SaveVulkanPipelineCacheFile(path, bytes, device, error));
    CHECK(error.empty());
    CHECK_FALSE(fs::exists(fs::path(path).concat(".tmp")));
    const auto loaded = LoadVulkanPipelineCacheFile(path, device);
    CHECK(loaded.status == VulkanPipelineCacheLoad::Loaded);
    CHECK(loaded.data == bytes);

    UNSCOPED_INFO("a later save replaces the file");
    const auto larger = driverBytes(device, 200);
    REQUIRE(SaveVulkanPipelineCacheFile(path, larger, device, error));
    CHECK(LoadVulkanPipelineCacheFile(path, device).data == larger);

    UNSCOPED_INFO("empty data or data for another device is refused and the file kept");
    CHECK_FALSE(SaveVulkanPipelineCacheFile(path, {}, device, error));
    CHECK_FALSE(error.empty());
    auto other     = device;
    other.vendorId = 0x8086;
    CHECK_FALSE(SaveVulkanPipelineCacheFile(path, driverBytes(other), device, error));
    CHECK(LoadVulkanPipelineCacheFile(path, device).data == larger);
}

TEST_CASE("vulkan_pipeline_cache_drops_bad_files", "[ctest][vulkan-pipeline-cache]")
{
    const auto                              folder = uniqueFolder();
    rerevved::tests::ScopedDirectoryRemoval removal(folder);
    fs::create_directories(folder);
    const auto path   = folder / kVulkanPipelineCacheFileName;
    const auto device = testDevice();

    UNSCOPED_INFO("a damaged file is removed");
    auto damaged = EncodeVulkanPipelineCacheFile(driverBytes(device));
    damaged[damaged.size() / 2] ^= 0xFF;
    writeFile(path, damaged);
    const auto corrupt = LoadVulkanPipelineCacheFile(path, device);
    CHECK(corrupt.status == VulkanPipelineCacheLoad::Dropped);
    CHECK(corrupt.detail.find("the file is corrupt") != std::string::npos);
    CHECK(corrupt.data.empty());
    CHECK_FALSE(fs::exists(path));

    UNSCOPED_INFO("a cache from another device is removed");
    auto other     = device;
    other.deviceId = 7;
    writeFile(path, EncodeVulkanPipelineCacheFile(driverBytes(other)));
    const auto mismatched = LoadVulkanPipelineCacheFile(path, device);
    CHECK(mismatched.status == VulkanPipelineCacheLoad::Dropped);
    CHECK(mismatched.detail.find("for another device or driver") != std::string::npos);
    CHECK_FALSE(fs::exists(path));

    UNSCOPED_INFO("a folder in the file's place is left alone");
    fs::create_directories(path / "kept");
    CHECK(LoadVulkanPipelineCacheFile(path, device).status == VulkanPipelineCacheLoad::Unreadable);
    CHECK(fs::is_directory(path / "kept"));
}
