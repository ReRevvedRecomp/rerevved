#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// Pixel comparison of two images for the cross-API parity bench: counts, error statistics, a bounding box of the
// differing pixels and image writers. Images are tightly packed rows of width * 4 bytes; a texel is compared per real
// channel of its format.
namespace rerevved::tests::parity
{

// The channel layout of a 4 byte texel.
enum class Layout
{
    Rgba8,
    Rgb10a2,
    Rg16,
    // One 24-bit depth word per texel (the top byte is cleared), and one stencil byte widened to a word.
    Depth24,
    Stencil8,
};

// The channels of one texel (R, G, B, A or R, G) as signed integers in their own units, and how many there are.
inline int Channels(const std::uint8_t* texel, Layout layout, std::array<std::int32_t, 4>& out)
{
    switch (layout)
    {
        case Layout::Rgb10a2:
        {
            const std::uint32_t word = texel[0] | texel[1] << 8 | texel[2] << 16 | std::uint32_t(texel[3]) << 24;
            out                      = { std::int32_t(word & 1023), std::int32_t((word >> 10) & 1023), std::int32_t((word >> 20) & 1023), std::int32_t(word >> 30) };
            return 4;
        }
        case Layout::Rg16:
            out = { std::int16_t(texel[0] | texel[1] << 8), std::int16_t(texel[2] | texel[3] << 8), 0, 0 };
            return 2;
        case Layout::Depth24:
            out = { std::int32_t(texel[0] | texel[1] << 8 | texel[2] << 16), 0, 0, 0 };
            return 1;
        case Layout::Stencil8:
            out = { texel[0], 0, 0, 0 };
            return 1;
        default:
            out = { texel[0], texel[1], texel[2], texel[3] };
            return 4;
    }
}

struct ImageDiff
{
    std::uint64_t pixels = 0, equal = 0, over1 = 0, over8 = 0;
    // Per channel (R, G, B, A in memory order) maximum and sum of absolute differences.
    std::array<std::uint32_t, 4> maxDiff{};
    std::array<std::uint64_t, 4> sumDiff{};
    // Bounding box of the pixels that differ at all (left, top, right, bottom exclusive); empty when none do.
    std::uint32_t left = 0, top = 0, right = 0, bottom = 0;
    // The number of real channels of the compared format.
    int channels = 4;

    double MeanDiff() const
    {
        const double total = double(pixels) * channels;
        return total > 0 ? double(sumDiff[0] + sumDiff[1] + sumDiff[2] + sumDiff[3]) / total : 0.0;
    }

    // "max [..] mean [..]" per real channel.
    std::string PerChannel() const
    {
        std::string text = "per-channel max [";
        for (int channel = 0; channel < channels; ++channel)
            text += (channel ? " " : "") + std::to_string(maxDiff[channel]);
        text += "] mean [";
        for (int channel = 0; channel < channels; ++channel)
        {
            char number[32];
            std::snprintf(number, sizeof(number), "%s%.4f", channel ? " " : "", pixels ? double(sumDiff[channel]) / double(pixels) : 0.0);
            text += number;
        }
        return text + "]";
    }

    std::uint32_t MaxOverall() const
    {
        return std::max(std::max(maxDiff[0], maxDiff[1]), std::max(maxDiff[2], maxDiff[3]));
    }
};

// The largest per-channel absolute difference of one pixel.
inline std::uint32_t PixelDelta(const std::uint8_t* a, const std::uint8_t* b, Layout layout = Layout::Rgba8)
{
    std::array<std::int32_t, 4> ca{}, cb{};
    const int                   count = Channels(a, layout, ca);
    Channels(b, layout, cb);
    std::uint32_t delta = 0;
    for (int channel = 0; channel < count; ++channel)
        delta = std::max<std::uint32_t>(delta, std::uint32_t(std::abs(ca[channel] - cb[channel])));
    return delta;
}

inline ImageDiff Compare(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint32_t width, std::uint32_t height, Layout layout = Layout::Rgba8)
{
    ImageDiff diff;
    diff.channels = layout == Layout::Rg16 ? 2 : layout == Layout::Depth24 || layout == Layout::Stencil8 ? 1
                                                                                                         : 4;
    diff.pixels   = std::uint64_t(width) * height;
    if (a.size() != diff.pixels * 4 || b.size() != a.size())
        return diff;
    std::uint32_t left = width, top = height, right = 0, bottom = 0;
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x)
        {
            const auto*                 pa    = &a[(std::size_t(y) * width + x) * 4];
            const auto*                 pb    = &b[(std::size_t(y) * width + x) * 4];
            std::uint32_t               delta = 0;
            std::array<std::int32_t, 4> ca{}, cb{};
            Channels(pa, layout, ca);
            Channels(pb, layout, cb);
            for (int channel = 0; channel < diff.channels; ++channel)
            {
                const auto d          = std::uint32_t(std::abs(ca[channel] - cb[channel]));
                diff.maxDiff[channel] = std::max(diff.maxDiff[channel], d);
                diff.sumDiff[channel] += d;
                delta = std::max(delta, d);
            }
            diff.equal += delta == 0;
            diff.over1 += delta > 1;
            diff.over8 += delta > 8;
            if (delta)
            {
                left   = std::min(left, x);
                top    = std::min(top, y);
                right  = std::max(right, x + 1);
                bottom = std::max(bottom, y + 1);
            }
        }
    if (right > left)
    {
        diff.left   = left;
        diff.top    = top;
        diff.right  = right;
        diff.bottom = bottom;
    }
    return diff;
}

// A top-down 32-bit BMP of RGBA8 texels (red and blue swapped into BGRA).
inline bool WriteBmp(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba)
{
    if (rgba.size() != std::size_t(width) * height * 4)
        return false;
    std::array<std::uint8_t, 54> header{};
    const auto                   put = [&](std::size_t at, std::uint32_t value, std::size_t count)
    {
        for (std::size_t byte = 0; byte < count; ++byte)
            header[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
    };
    header[0] = 'B';
    header[1] = 'M';
    put(2, std::uint32_t(54 + rgba.size()), 4);
    put(10, 54, 4);
    put(14, 40, 4);
    put(18, width, 4);
    put(22, static_cast<std::uint32_t>(-std::int32_t(height)), 4);
    put(26, 1, 2);
    put(28, 32, 2);
    std::vector<std::uint8_t> swapped(rgba);
    for (std::size_t texel = 0; texel + 3 < swapped.size(); texel += 4)
        std::swap(swapped[texel], swapped[texel + 2]);
    std::ofstream file(path, std::ios::binary);
    if (!file)
        return false;
    file.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
    file.write(reinterpret_cast<const char*>(swapped.data()), std::streamsize(swapped.size()));
    return bool(file);
}

// The absolute per-channel difference, amplified so that a one-step difference is visible, with alpha forced opaque.
inline std::vector<std::uint8_t> DifferenceImage(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b)
{
    std::vector<std::uint8_t> out(a.size());
    for (std::size_t index = 0; index + 3 < a.size(); index += 4)
    {
        for (int channel = 0; channel < 3; ++channel)
        {
            const int d          = std::abs(int(a[index + channel]) - int(b[index + channel]));
            out[index + channel] = d ? std::uint8_t(std::min(255, 64 + d * 4)) : 0;
        }
        out[index + 3] = 255;
    }
    return out;
}

// splitmix64: the seeded generator behind the deterministic texture content.
inline std::uint64_t Mix(std::uint64_t value)
{
    value += 0x9E3779B97F4A7C15ULL;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

} // namespace rerevved::tests::parity
