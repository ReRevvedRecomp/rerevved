#pragma once

#include "native_draw_replay.h"

#include <array>
#include <cstdint>

namespace rerevved::gpu
{

enum class NativeTextureFormat : std::uint8_t
{
    Unknown,
    Rgba8,
    R8,
    Bc1,
    Bc2,
    Bc3,
    Rgba16Float,
    Rg16Float,
    R32Float,
    Rgb10a2,
    R32Uint,
    Rg16Snorm,
    Depth24Stencil8,
};

constexpr NativeTextureFormat NativeTextureFormatOf(NativeDrawReplayTextureFormat format)
{
    switch (format)
    {
        case NativeDrawReplayTextureFormat::Rgba8:
            return NativeTextureFormat::Rgba8;
        case NativeDrawReplayTextureFormat::R8:
            return NativeTextureFormat::R8;
        case NativeDrawReplayTextureFormat::Bc1:
            return NativeTextureFormat::Bc1;
        case NativeDrawReplayTextureFormat::Bc2:
            return NativeTextureFormat::Bc2;
        case NativeDrawReplayTextureFormat::Bc3:
            return NativeTextureFormat::Bc3;
        case NativeDrawReplayTextureFormat::Rgba16Float:
            return NativeTextureFormat::Rgba16Float;
        case NativeDrawReplayTextureFormat::Rg16Float:
            return NativeTextureFormat::Rg16Float;
        case NativeDrawReplayTextureFormat::R32Float:
            return NativeTextureFormat::R32Float;
        case NativeDrawReplayTextureFormat::Rgb10a2:
            return NativeTextureFormat::Rgb10a2;
        case NativeDrawReplayTextureFormat::R32Uint:
            return NativeTextureFormat::R32Uint;
    }
    return NativeTextureFormat::Unknown;
}

constexpr NativeTextureFormat NativeTextureFormatOf(NativeDrawReplayTargetFormat format)
{
    switch (format)
    {
        case NativeDrawReplayTargetFormat::Rgba8:
            return NativeTextureFormat::Rgba8;
        case NativeDrawReplayTargetFormat::Rgb10a2:
            return NativeTextureFormat::Rgb10a2;
        case NativeDrawReplayTargetFormat::Rg16Snorm:
            return NativeTextureFormat::Rg16Snorm;
    }
    return NativeTextureFormat::Unknown;
}

// What a texture is used for. Only the target bits shape an allocation a pool
// can hand to another request; the others declare use for a backend that needs it.
enum NativeTextureUsage : std::uint8_t
{
    kNativeTextureColorTarget = 1,
    kNativeTextureDepthTarget = 2,
    kNativeTextureSampled     = 4,
    kNativeTextureCopySource  = 8,
    kNativeTextureCopyDest    = 16,
};

enum class NativeTextureInitialUse : std::uint8_t
{
    CopyDestination,
    ColorTarget,
    DepthTarget,
};

struct NativeTextureDesc
{
    std::uint32_t           width = 0, height = 0;
    std::uint16_t           arraySize = 1, mipLevels = 1;
    std::uint32_t           sampleCount = 1;
    NativeTextureFormat     format      = NativeTextureFormat::Unknown;
    std::uint8_t            usage       = 0;
    NativeTextureInitialUse initialUse  = NativeTextureInitialUse::CopyDestination;
    bool                    castable    = false;
    // The placement alignment of an existing like resource, which a request
    // repeats; zero lets the backend choose.
    std::uint64_t        alignment     = 0;
    bool                 hasClearColor = false;
    std::array<float, 4> clearColor{};
};

} // namespace rerevved::gpu
