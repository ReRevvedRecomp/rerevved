#include "gpu/native_executor.h"

#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("native_executor_option", "[ctest][native-executor]")
{
    using rerevved::gpu::LatchNativeExecutor;
    using rerevved::gpu::NativeExecutor;
    using rerevved::gpu::NativeExecutorStartupError;
    using rerevved::gpu::ParseNativeExecutor;
    using rerevved::gpu::SelectedNativeExecutor;

    UNSCOPED_INFO("raw selection");
    REQUIRE(ParseNativeExecutor("raw") == NativeExecutor::Raw);
    UNSCOPED_INFO("plume selection");
    REQUIRE(ParseNativeExecutor("plume") == NativeExecutor::Plume);
    UNSCOPED_INFO("empty selection rejection");
    REQUIRE(ParseNativeExecutor("") == NativeExecutor::Invalid);
    UNSCOPED_INFO("case drift rejection");
    REQUIRE(ParseNativeExecutor("Plume") == NativeExecutor::Invalid);
    UNSCOPED_INFO("unknown selection rejection");
    REQUIRE(ParseNativeExecutor("vulkan") == NativeExecutor::Invalid);

    UNSCOPED_INFO("unlatched default is raw");
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Raw);
    UNSCOPED_INFO("invalid value is reported");
    REQUIRE(LatchNativeExecutor("vulkan") == NativeExecutor::Invalid);
    UNSCOPED_INFO("invalid value does not latch");
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Raw);
    UNSCOPED_INFO("plume latches");
    REQUIRE(LatchNativeExecutor("plume") == NativeExecutor::Plume);
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Plume);
    UNSCOPED_INFO("a later invalid value leaves the latch");
    REQUIRE(LatchNativeExecutor("") == NativeExecutor::Invalid);
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Plume);
    UNSCOPED_INFO("raw latches back");
    REQUIRE(LatchNativeExecutor("raw") == NativeExecutor::Raw);
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Raw);

    // The startup decision app.cpp makes from the cvar value. The cvar's own default
    // and the call site are in app.cpp, which this target does not compile, so they
    // are not asserted here.
    UNSCOPED_INFO("raw continues and stays latched");
    REQUIRE(NativeExecutorStartupError("raw").empty());
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Raw);
    UNSCOPED_INFO("plume continues and latches");
    REQUIRE(NativeExecutorStartupError("plume").empty());
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Plume);
    UNSCOPED_INFO("an unknown value stops startup naming the value");
    const std::string invalid = NativeExecutorStartupError("vulkan");
    REQUIRE(invalid.find("'vulkan'") != std::string::npos);
    REQUIRE(invalid.find("native_executor") != std::string::npos);
    REQUIRE(LatchNativeExecutor("raw") == NativeExecutor::Raw);
}

TEST_CASE("native_api_option", "[ctest][native-executor]")
{
    using rerevved::gpu::LatchNativeApi;
    using rerevved::gpu::NativeApi;
    using rerevved::gpu::NativeApiRefusal;
    using rerevved::gpu::NativeApiStartupError;
    using rerevved::gpu::NativeExecutor;
    using rerevved::gpu::ParseNativeApi;
    using rerevved::gpu::SelectedNativeApi;

    const auto missing = rerevved::gpu::NativeVulkanMissingParts();

    UNSCOPED_INFO("selection");
    REQUIRE(ParseNativeApi("d3d12") == NativeApi::D3D12);
    REQUIRE(ParseNativeApi("vulkan") == NativeApi::Vulkan);
    UNSCOPED_INFO("empty, case drift and unknown rejection");
    REQUIRE(ParseNativeApi("") == NativeApi::Invalid);
    REQUIRE(ParseNativeApi("Vulkan") == NativeApi::Invalid);
    REQUIRE(ParseNativeApi("metal") == NativeApi::Invalid);

    UNSCOPED_INFO("unlatched default is d3d12");
    REQUIRE(SelectedNativeApi() == NativeApi::D3D12);
    UNSCOPED_INFO("an invalid value is reported and does not latch");
    REQUIRE(LatchNativeApi("metal") == NativeApi::Invalid);
    REQUIRE(SelectedNativeApi() == NativeApi::D3D12);
    UNSCOPED_INFO("vulkan latches, a later invalid value leaves it, d3d12 latches back");
    REQUIRE(LatchNativeApi("vulkan") == NativeApi::Vulkan);
    REQUIRE(SelectedNativeApi() == NativeApi::Vulkan);
    REQUIRE(LatchNativeApi("") == NativeApi::Invalid);
    REQUIRE(SelectedNativeApi() == NativeApi::Vulkan);
    REQUIRE(LatchNativeApi("d3d12") == NativeApi::D3D12);
    REQUIRE(SelectedNativeApi() == NativeApi::D3D12);

    UNSCOPED_INFO("d3d12 continues for every executor and renderer, and stays latched");
    for (const NativeExecutor executor : { NativeExecutor::Raw, NativeExecutor::Plume })
    {
        REQUIRE(NativeApiStartupError("d3d12", executor, true, missing).empty());
        REQUIRE(NativeApiStartupError("d3d12", executor, false, missing).empty());
    }
    REQUIRE(SelectedNativeApi() == NativeApi::D3D12);
    UNSCOPED_INFO("an unknown value stops startup naming the value");
    const std::string invalid = NativeApiStartupError("metal", NativeExecutor::Raw, true, missing);
    REQUIRE(invalid.find("'metal'") != std::string::npos);
    REQUIRE(invalid.find("native_api") != std::string::npos);
    UNSCOPED_INFO("vulkan without the native renderer stops startup by name");
    REQUIRE(NativeApiStartupError("vulkan", NativeExecutor::Plume, false, missing).find("requires renderer=native") != std::string::npos);
    UNSCOPED_INFO("vulkan on the raw executor stops startup by name");
    REQUIRE(NativeApiStartupError("vulkan", NativeExecutor::Raw, true, missing).find("requires native_executor=plume") != std::string::npos);
    UNSCOPED_INFO("vulkan on plume and the native renderer stops startup with the refusal");
    REQUIRE(NativeApiStartupError("vulkan", NativeExecutor::Plume, true, missing) == NativeApiRefusal(NativeApi::Vulkan, rerevved::gpu::NativeVulkanMissingParts()));
    REQUIRE(LatchNativeApi("d3d12") == NativeApi::D3D12);

    UNSCOPED_INFO("d3d12 is never refused; vulkan is refused by name with the build's missing parts");
    REQUIRE(NativeApiRefusal(NativeApi::D3D12, missing).empty());
    const std::string refusal = NativeApiRefusal(NativeApi::Vulkan, rerevved::gpu::NativeVulkanMissingParts());
    const auto        parts   = rerevved::gpu::NativeVulkanMissingParts();
    REQUIRE(refusal.empty() == parts.empty());
    if (!parts.empty())
    {
        REQUIRE(refusal.find("native_api=vulkan") != std::string::npos);
        REQUIRE(refusal.find("native_api=d3d12") != std::string::npos);
        for (const char* part : parts)
        {
            UNSCOPED_INFO(part);
            REQUIRE(refusal.find(part) != std::string::npos);
        }
    }
}

TEST_CASE("native_startup_decision", "[ctest][native-executor]")
{
    using rerevved::gpu::LatchNativeApi;
    using rerevved::gpu::LatchNativeExecutor;
    using rerevved::gpu::NativeApi;
    using rerevved::gpu::NativeApiRefusal;
    using rerevved::gpu::NativeExecutor;
    using rerevved::gpu::NativeStartupError;
    using rerevved::gpu::NativeVulkanMissingParts;
    using rerevved::gpu::SelectedNativeApi;
    using rerevved::gpu::SelectedNativeExecutor;

    const auto                         shipped  = NativeVulkanMissingParts();
    const char* const                  custom[] = { "alpha part", "beta part" };
    const std::span<const char* const> none;

    UNSCOPED_INFO("the defaults and plume on d3d12 continue on either renderer");
    REQUIRE(NativeStartupError("raw", "d3d12", true).empty());
    REQUIRE(NativeStartupError("raw", "d3d12", false).empty());
    REQUIRE(NativeStartupError("plume", "d3d12", true).empty());
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Plume);
    REQUIRE(SelectedNativeApi() == NativeApi::D3D12);
    UNSCOPED_INFO("vulkan is refused by name with the build's missing parts");
    REQUIRE(NativeStartupError("raw", "vulkan", true).find("requires native_executor=plume") != std::string::npos);
    REQUIRE(NativeStartupError("plume", "vulkan", true) == NativeApiRefusal(NativeApi::Vulkan, shipped));
    UNSCOPED_INFO("an invalid api value is reported");
    REQUIRE(NativeStartupError("plume", "metal", true).find("'metal'") != std::string::npos);
    UNSCOPED_INFO("an invalid executor with vulkan names the value and the api requirement");
    const std::string badExecutor = NativeStartupError("fast", "vulkan", true);
    REQUIRE(badExecutor.find("'fast'") != std::string::npos);
    REQUIRE(badExecutor.find("requires native_executor=plume") != std::string::npos);
    UNSCOPED_INFO("an invalid executor and an invalid api name both, one per line");
    const std::string bothInvalid = NativeStartupError("fast", "metal", true);
    REQUIRE(bothInvalid.find("'fast'") != std::string::npos);
    REQUIRE(bothInvalid.find("'metal'") != std::string::npos);
    REQUIRE(bothInvalid.find('\n') != std::string::npos);
    UNSCOPED_INFO("an explicit list refuses vulkan by name and an empty list unlocks it");
    REQUIRE(NativeStartupError("plume", "vulkan", true, custom) == NativeApiRefusal(NativeApi::Vulkan, custom));
    REQUIRE(NativeStartupError("plume", "vulkan", true, none).empty());
    REQUIRE(NativeStartupError("raw", "vulkan", true, none).find("requires native_executor=plume") != std::string::npos);
    REQUIRE(NativeStartupError("plume", "vulkan", false, none).find("requires renderer=native") != std::string::npos);
    UNSCOPED_INFO("both options latch");
    REQUIRE(NativeStartupError("plume", "vulkan", true, none).empty());
    REQUIRE(SelectedNativeExecutor() == NativeExecutor::Plume);
    REQUIRE(SelectedNativeApi() == NativeApi::Vulkan);
    REQUIRE(LatchNativeExecutor("raw") == NativeExecutor::Raw);
    REQUIRE(LatchNativeApi("d3d12") == NativeApi::D3D12);
}
