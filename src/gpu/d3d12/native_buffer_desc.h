#pragma once

#include <cstdint>

namespace rerevved::gpu
{

// What a buffer is used for. Only the memory kind shapes an allocation; the
// bits declare use for a backend that needs it.
enum NativeBufferUsage : std::uint8_t
{
    kNativeBufferVertex     = 1,
    kNativeBufferIndex      = 2,
    kNativeBufferConstant   = 4,
    kNativeBufferCopySource = 8,
    kNativeBufferCopyDest   = 16,
};

inline constexpr std::uint8_t kNativeUploadBufferUsage = kNativeBufferVertex | kNativeBufferIndex | kNativeBufferConstant | kNativeBufferCopySource;

enum class NativeBufferMemory : std::uint8_t
{
    DeviceLocal,
    Upload,
    Readback,
};

struct NativeBufferDesc
{
    std::uint64_t      size   = 0;
    std::uint8_t       usage  = 0;
    NativeBufferMemory memory = NativeBufferMemory::DeviceLocal;
};

struct NativeBufferRange
{
    std::uint64_t begin = 0, end = 0;
};

} // namespace rerevved::gpu
