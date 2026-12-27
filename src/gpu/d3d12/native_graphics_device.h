#pragma once

#include <cstdint>

namespace plume
{

struct RenderDevice;
struct RenderCommandQueue;

} // namespace plume

namespace rerevved::gpu
{

enum class NativeGraphicsBackend : std::uint8_t
{
    D3D12,
    Vulkan
};

struct NativeGraphicsDevice
{
    NativeGraphicsBackend backend = NativeGraphicsBackend::D3D12;
    void*                 device  = nullptr;
    void*                 queue   = nullptr;
    // The host's Plume device, shared with a Plume executor so it needs no
    // second device. Borrowed: valid only while the host that returned this
    // descriptor is alive, so a holder must be destroyed before that host.
    plume::RenderDevice* plumeDevice = nullptr;
    // Vulkan: the host's direct queue, which a Plume producer records on instead of
    // creating its own, so the presenter and the producer submit in one order on one
    // queue. Borrowed like plumeDevice. Null on D3D12.
    plume::RenderCommandQueue* plumeQueue = nullptr;
};

} // namespace rerevved::gpu
