#include "screenshots.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include <SDL3/SDL_surface.h>
#include <rex/filesystem.h>

#include "support/directory_removal.hpp"

namespace
{

namespace shots = rerevved::screenshots;
namespace fs    = std::filesystem;

fs::path TempRoot()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / ("rerevved_screenshots_test_" + std::to_string(stamp));
}

std::tm Time(int year, int month, int day, int hour, int minute, int second)
{
    std::tm time{};
    time.tm_year = year - 1900;
    time.tm_mon  = month - 1;
    time.tm_mday = day;
    time.tm_hour = hour;
    time.tm_min  = minute;
    time.tm_sec  = second;
    return time;
}

} // namespace

TEST_CASE("screenshots_folder_is_created_once_and_kept", "[ctest][screenshots]")
{
    const fs::path                          root = TempRoot();
    rerevved::tests::ScopedDirectoryRemoval cleanup(root);
    const fs::path                          folder = shots::Folder(root);
    CHECK(folder == root / "screenshots");

    CHECK(shots::EnsureFolder(folder));
    CHECK(fs::is_directory(folder));

    std::ofstream(folder / "kept.png") << "player file";
    CHECK(shots::EnsureFolder(folder));
    CHECK(fs::file_size(folder / "kept.png") == 11);

    UNSCOPED_INFO("a regular file in the folder's place is not a folder");
    std::ofstream(root / "blocker").close();
    CHECK(!shots::EnsureFolder(root / "blocker"));
}

TEST_CASE("screenshots_names_sort_by_time", "[ctest][screenshots]")
{
    const std::string morning = shots::FileName(Time(2026, 1, 31, 9, 4, 5));
    CHECK(morning == "ReRevved_2026-01-31_09-04-05.png");
    CHECK(shots::FileName(Time(2026, 1, 31, 9, 4, 5), 2) == "ReRevved_2026-01-31_09-04-05_2.png");

    CHECK(morning < shots::FileName(Time(2026, 1, 31, 9, 4, 5), 2));
    CHECK(shots::FileName(Time(2026, 1, 31, 9, 4, 5), 2) < shots::FileName(Time(2026, 1, 31, 9, 4, 6)));
    CHECK(shots::FileName(Time(2026, 1, 31, 23, 59, 59)) < shots::FileName(Time(2026, 2, 1, 0, 0, 0)));
    CHECK(shots::FileName(Time(2026, 12, 31, 23, 59, 59)) < shots::FileName(Time(2027, 1, 1, 0, 0, 0)));
}

TEST_CASE("screenshots_next_path_skips_used_names", "[ctest][screenshots]")
{
    const fs::path                          root = TempRoot();
    rerevved::tests::ScopedDirectoryRemoval cleanup(root);
    const fs::path                          folder = shots::Folder(root);
    REQUIRE(shots::EnsureFolder(folder));
    const std::tm time = Time(2026, 1, 31, 9, 4, 5);

    CHECK(shots::NextPath(folder, time) == folder / "ReRevved_2026-01-31_09-04-05.png");
    std::ofstream(folder / "ReRevved_2026-01-31_09-04-05.png").close();
    CHECK(shots::NextPath(folder, time) == folder / "ReRevved_2026-01-31_09-04-05_2.png");
    fs::create_directory(folder / "ReRevved_2026-01-31_09-04-05_2.png");
    CHECK(shots::NextPath(folder, time) == folder / "ReRevved_2026-01-31_09-04-05_3.png");
}

TEST_CASE("screenshots_png_keeps_channels_and_existing_files", "[ctest][screenshots]")
{
    const fs::path                          root = TempRoot();
    rerevved::tests::ScopedDirectoryRemoval cleanup(root);
    REQUIRE(shots::EnsureFolder(root));

    // Two rows of two pixels with a 12-byte stride; the last row stops at its final pixel.
    const std::array<uint8_t, 20> pixels{ 255, 0, 0, 0, 0, 255, 0, 0, 9, 9, 9, 9, 0, 0, 255, 0, 10, 20, 30, 0 };
    const fs::path                file = root / "shot.png";
    REQUIRE(shots::WritePng(file, 2, 2, 12, pixels));

    SDL_Surface* loaded = SDL_LoadPNG(rex::path_to_utf8(file).c_str());
    REQUIRE(loaded);
    CHECK(loaded->w == 2);
    CHECK(loaded->h == 2);
    const auto pixel = [loaded](int x, int y)
    {
        std::array<uint8_t, 4> value{};
        CHECK(SDL_ReadSurfacePixel(loaded, x, y, &value[0], &value[1], &value[2], &value[3]));
        return value;
    };
    CHECK(pixel(0, 0) == std::array<uint8_t, 4>{ 255, 0, 0, 255 });
    CHECK(pixel(1, 0) == std::array<uint8_t, 4>{ 0, 255, 0, 255 });
    CHECK(pixel(0, 1) == std::array<uint8_t, 4>{ 0, 0, 255, 255 });
    CHECK(pixel(1, 1) == std::array<uint8_t, 4>{ 10, 20, 30, 255 });
    SDL_DestroySurface(loaded);

    UNSCOPED_INFO("an existing file is never replaced");
    const auto size = fs::file_size(file);
    CHECK(!shots::WritePng(file, 2, 2, 12, pixels));
    CHECK(fs::file_size(file) == size);

    UNSCOPED_INFO("a buffer shorter than the image is refused");
    CHECK(!shots::WritePng(root / "short.png", 2, 2, 12, std::span(pixels).first(19)));
    CHECK(!fs::exists(root / "short.png"));
}

TEST_CASE("screenshots_save_creates_the_folder_and_never_overwrites", "[ctest][screenshots]")
{
    const fs::path                          root = TempRoot();
    rerevved::tests::ScopedDirectoryRemoval cleanup(root);
    const std::array<uint8_t, 4>            pixels{ 1, 2, 3, 0 };

    const fs::path first  = shots::Save(root, 1, 1, 4, pixels);
    const fs::path second = shots::Save(root, 1, 1, 4, pixels);
    REQUIRE(!first.empty());
    REQUIRE(!second.empty());
    CHECK(first.parent_path() == root / "screenshots");
    CHECK(first != second);
    CHECK(fs::is_regular_file(first));
    CHECK(fs::is_regular_file(second));
}
