#pragma once

#include <atomic>
#include <span>
#include <string>
#include <string_view>

namespace rerevved::gpu
{

enum class NativeExecutor
{
    Raw,
    Plume,
    Invalid,
};

NativeExecutor ParseNativeExecutor(std::string_view value) noexcept;

// The choice latches at startup, so later overlay cvar reads cannot change it.
NativeExecutor LatchNativeExecutor(std::string_view value) noexcept;

std::string NativeExecutorStartupError(std::string_view configured);

enum class NativeApi
{
    D3D12,
    Vulkan,
    Invalid,
};

NativeApi ParseNativeApi(std::string_view value) noexcept;

NativeApi LatchNativeApi(std::string_view value) noexcept;

std::span<const char* const> NativeVulkanMissingParts() noexcept;

std::string NativeApiRefusal(NativeApi api, std::span<const char* const> missing);

std::string NativeApiStartupError(std::string_view configured, NativeExecutor executor, bool nativeRenderer, std::span<const char* const> vulkanMissing);

std::string NativeStartupError(std::string_view configuredExecutor, std::string_view configuredApi, bool nativeRenderer);
std::string NativeStartupError(std::string_view configuredExecutor, std::string_view configuredApi, bool nativeRenderer, std::span<const char* const> vulkanMissing);

namespace detail
{

// Inline so every target that compiles a reader needs no extra source.
inline std::atomic<NativeExecutor> selectedExecutor{ NativeExecutor::Raw };
inline std::atomic<NativeApi>      selectedApi{ NativeApi::D3D12 };

} // namespace detail

inline NativeExecutor SelectedNativeExecutor() noexcept
{
    return detail::selectedExecutor.load(std::memory_order_acquire);
}

inline NativeApi SelectedNativeApi() noexcept
{
    return detail::selectedApi.load(std::memory_order_acquire);
}

} // namespace rerevved::gpu
