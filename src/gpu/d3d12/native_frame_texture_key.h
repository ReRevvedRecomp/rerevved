#pragma once

#include "native_draw_replay.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace rerevved::gpu
{

// Everything a frame draw's CPU texture slot resolves from: equal keys in a
// recording with no upload between name the same stored resource, view and serial.
struct FrameTextureSlotKey
{
    const void*                      version       = nullptr;
    const void*                      recipeVersion = nullptr;
    const void*                      payload       = nullptr;
    const void*                      identity      = nullptr;
    std::size_t                      payloadSize   = 0;
    std::uint32_t                    width = 0, height = 0, mipLevels = 0;
    NativeDrawReplayTextureFormat    format    = NativeDrawReplayTextureFormat::Rgba8;
    NativeDrawReplayTextureDimension dimension = NativeDrawReplayTextureDimension::Texture2D;
    std::array<std::uint8_t, 4>      swizzle{};

    bool operator==(const FrameTextureSlotKey&) const = default;
};

} // namespace rerevved::gpu
