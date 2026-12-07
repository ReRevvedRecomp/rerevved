#include "screenshots.h"

#include <cstring>
#include <system_error>

#include <SDL3/SDL_surface.h>
#include <fmt/format.h>
#include <rex/filesystem.h>

namespace rerevved::screenshots
{

std::filesystem::path Folder(const std::filesystem::path& userDataRoot)
{
    return userDataRoot / kFolderName;
}

bool EnsureFolder(const std::filesystem::path& folder)
{
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    return std::filesystem::is_directory(folder, error);
}

std::string FileName(const std::tm& localTime, unsigned sequence)
{
    std::string name = fmt::format("ReRevved_{:04}-{:02}-{:02}_{:02}-{:02}-{:02}",
                                   localTime.tm_year + 1900,
                                   localTime.tm_mon + 1,
                                   localTime.tm_mday,
                                   localTime.tm_hour,
                                   localTime.tm_min,
                                   localTime.tm_sec);
    if (sequence > 1)
        name += fmt::format("_{}", sequence);
    return name + ".png";
}

std::filesystem::path NextPath(const std::filesystem::path& folder, const std::tm& localTime)
{
    for (unsigned sequence = 1;; ++sequence)
    {
        std::filesystem::path path = folder / FileName(localTime, sequence);
        std::error_code       error;
        // A name whose status cannot be read is returned too; the write then fails.
        if (!std::filesystem::exists(std::filesystem::symlink_status(path, error)))
            return path;
    }
}

bool WritePng(const std::filesystem::path& path, uint32_t width, uint32_t height, size_t stride, std::span<const uint8_t> pixels)
{
    // The last row may end at its final pixel instead of the stride.
    const size_t row = size_t{ width } * 4;
    if (!width || !height || stride < row || pixels.size() < stride * (height - 1) + row)
        return false;
    std::error_code error;
    if (std::filesystem::exists(std::filesystem::symlink_status(path, error)))
        return false;

    SDL_Surface* surface = SDL_CreateSurface(static_cast<int>(width), static_cast<int>(height), SDL_PIXELFORMAT_RGBX32);
    if (!surface)
        return false;
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(static_cast<uint8_t*>(surface->pixels) + size_t{ y } * surface->pitch, pixels.data() + size_t{ y } * stride, row);
    const bool saved = SDL_SavePNG(surface, rex::path_to_utf8(path).c_str());
    SDL_DestroySurface(surface);
    return saved;
}

std::filesystem::path Save(const std::filesystem::path& userDataRoot, uint32_t width, uint32_t height, size_t stride, std::span<const uint8_t> pixels)
{
    const std::filesystem::path folder = Folder(userDataRoot);
    if (!EnsureFolder(folder))
        return {};
    const std::time_t now = std::time(nullptr);
    std::tm           local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    std::filesystem::path path = NextPath(folder, local);
    return WritePng(path, width, height, stride, pixels) ? path : std::filesystem::path{};
}

} // namespace rerevved::screenshots
