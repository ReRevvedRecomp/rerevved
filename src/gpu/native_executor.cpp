#include "native_executor.h"
#include "native_vulkan_parts.h"

#include <array>
#include <utility>

namespace rerevved::gpu
{

NativeExecutor ParseNativeExecutor(std::string_view value) noexcept
{
    if (value == "raw")
    {
        return NativeExecutor::Raw;
    }
    if (value == "plume")
    {
        return NativeExecutor::Plume;
    }
    return NativeExecutor::Invalid;
}

NativeExecutor LatchNativeExecutor(std::string_view value) noexcept
{
    const NativeExecutor executor = ParseNativeExecutor(value);
    if (executor != NativeExecutor::Invalid)
    {
        detail::selectedExecutor.store(executor, std::memory_order_release);
    }
    return executor;
}

std::string NativeExecutorStartupError(std::string_view configured)
{
    if (LatchNativeExecutor(configured) == NativeExecutor::Invalid)
    {
        return "Invalid ReRevved native_executor '" + std::string(configured) + "'; expected raw or plume";
    }
    return {};
}

NativeApi ParseNativeApi(std::string_view value) noexcept
{
    if (value == "d3d12")
    {
        return NativeApi::D3D12;
    }
    if (value == "vulkan")
    {
        return NativeApi::Vulkan;
    }
    return NativeApi::Invalid;
}

NativeApi LatchNativeApi(std::string_view value) noexcept
{
    const NativeApi api = ParseNativeApi(value);
    if (api != NativeApi::Invalid)
    {
        detail::selectedApi.store(api, std::memory_order_release);
    }
    return api;
}

std::span<const char* const> NativeVulkanMissingParts() noexcept
{
    static const auto parts = []
    {
        std::array<const char*, 3> list{};
        std::size_t                count = 0;
        if (!kNativeHelperSpirvBuilt)
            list[count++] = "SPIR-V helper shaders for the copy, gamma and resolve passes (the build compiles DXIL helpers only)";
        if (!kNativePresentSpirvBuilt)
            list[count++] = "SPIR-V presentation shaders (the build compiles the DXIL present pass only)";
        if (!kNativeDualPackPinned)
            list[count++] = "a promoted dual shader pack identity with SPIR-V (the dual pack pin is incomplete)";
        return std::pair{ list, count };
    }();
    return { parts.first.data(), parts.second };
}

std::string NativeApiRefusal(NativeApi api, std::span<const char* const> missing)
{
    if (api != NativeApi::Vulkan || missing.empty())
        return {};
    std::string text = "native_api=vulkan cannot run a guest frame yet. Missing: ";
    for (std::size_t index = 0; index < missing.size(); ++index)
    {
        text += index ? "; " : "";
        text += missing[index];
    }
    return text + ". Use native_api=d3d12.";
}

std::string NativeApiStartupError(std::string_view configured, NativeExecutor executor, bool nativeRenderer, std::span<const char* const> vulkanMissing)
{
    const NativeApi api = LatchNativeApi(configured);
    if (api == NativeApi::Invalid)
    {
        return "Invalid ReRevved native_api '" + std::string(configured) + "'; expected d3d12 or vulkan";
    }
    if (api == NativeApi::Vulkan && !nativeRenderer)
    {
        return "native_api=vulkan requires renderer=native.";
    }
    if (api == NativeApi::Vulkan && executor != NativeExecutor::Plume)
    {
        return "native_api=vulkan requires native_executor=plume.";
    }
    return NativeApiRefusal(api, vulkanMissing);
}

std::string NativeStartupError(std::string_view configuredExecutor, std::string_view configuredApi, bool nativeRenderer)
{
    return NativeStartupError(configuredExecutor, configuredApi, nativeRenderer, NativeVulkanMissingParts());
}

std::string NativeStartupError(std::string_view configuredExecutor, std::string_view configuredApi, bool nativeRenderer, std::span<const char* const> vulkanMissing)
{
    std::string       errors   = NativeExecutorStartupError(configuredExecutor);
    const std::string apiError = NativeApiStartupError(configuredApi, ParseNativeExecutor(configuredExecutor), nativeRenderer, vulkanMissing);
    if (!errors.empty() && !apiError.empty())
    {
        errors += '\n';
    }
    return errors + apiError;
}

} // namespace rerevved::gpu
