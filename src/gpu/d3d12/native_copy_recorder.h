#pragma once

#include "native_resource_use.h"
#include "native_texture_desc.h"

#include <cstdint>

namespace rerevved::gpu
{

struct NativeTextureRef
{
    void* object = nullptr;
};

struct NativeBufferRef
{
    void* object = nullptr;
};

struct NativeCopyLayout
{
    std::uint64_t       offset = 0;
    std::uint32_t       width = 0, height = 0, depth = 1, rowPitch = 0;
    NativeTextureFormat format = NativeTextureFormat::Unknown;
};

// A copy between one texture subresource and a buffer; for a copy into the texture, x and y are the texel the layout lands on.
// The subresource is the linear index mip + slice * mipLevels; mipLevels is the texture's mip count (zero means unsaid, valid
// only for subresource zero). imageWidth and imageHeight are the true texel extent, which Vulkan needs; zero takes the layout's.
struct NativeBufferTextureCopy
{
    NativeTextureRef texture;
    NativeBufferRef  buffer;
    NativeCopyLayout layout;
    std::uint32_t    subresource = 0;
    std::uint32_t    x = 0, y = 0;
    std::uint32_t    mipLevels  = 0;
    std::uint32_t    imageWidth = 0, imageHeight = 0;
};

struct NativeTextureCopy
{
    NativeTextureRef destination, source;
    std::uint32_t    x = 0, y = 0;
};

struct NativeBufferCopy
{
    NativeBufferRef destination, source;
    std::uint64_t   destinationOffset = 0, sourceOffset = 0, size = 0;
};

class NativeCopyRecorder
{
public:
    virtual ~NativeCopyRecorder()                                                                             = default;
    virtual void TransitionTexture(NativeTextureRef texture, NativeTextureUse before, NativeTextureUse after) = 0;
    virtual void TransitionBuffer(NativeBufferRef buffer, NativeBufferUse before, NativeBufferUse after)      = 0;
    virtual void CopyBuffer(const NativeBufferCopy& copy)                                                     = 0;
    virtual void CopyBufferToTexture(const NativeBufferTextureCopy& copy)                                     = 0;
    virtual void CopyTextureToBuffer(const NativeBufferTextureCopy& copy)                                     = 0;
    virtual void CopyTexture(const NativeTextureCopy& copy)                                                   = 0;
};

} // namespace rerevved::gpu
