#pragma once

// Screenshots are PNG files in a screenshots folder inside the user data folder.

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <span>
#include <string>

namespace rerevved::screenshots
{

inline constexpr const char* kFolderName = "screenshots";
inline constexpr const char* kBindName   = "bind_screenshot";
inline constexpr const char* kDefaultKey = "PrintScreen";

std::filesystem::path Folder(const std::filesystem::path& userDataRoot);

// Creates the folder when it is missing; an existing folder keeps its files.
bool EnsureFolder(const std::filesystem::path& folder);

// "ReRevved_2026-01-31_18-04-09.png", so names sort by time; a later file of the same second ends in "_2", "_3".
std::string FileName(const std::tm& localTime, unsigned sequence = 1);

// The first name for this time that no entry in the folder uses.
std::filesystem::path NextPath(const std::filesystem::path& folder, const std::tm& localTime);

// Writes R8 G8 B8 X8 rows as a PNG. Fails rather than replace an existing file.
bool WritePng(const std::filesystem::path& path, uint32_t width, uint32_t height, size_t stride, std::span<const uint8_t> pixels);

// Saves the image under the user data root with the current local time; returns the file, or empty on failure.
std::filesystem::path Save(const std::filesystem::path& userDataRoot, uint32_t width, uint32_t height, size_t stride, std::span<const uint8_t> pixels);

} // namespace rerevved::screenshots
