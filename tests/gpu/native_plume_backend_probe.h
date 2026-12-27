#pragma once

// Which graphics APIs a machine has, for GPU cases that must fail rather than
// skip when a present API cannot be brought up through Plume.

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <d3d12.h>
#include <plume_vulkan.h>
#include <wrl/client.h>

namespace rerevved::tests::plume_probe
{

inline bool DebugLayerRequested()
{
    char value[8]{};
    return GetEnvironmentVariableA("REREVVED_TEST_D3D12_DEBUG_LAYER", value, sizeof(value)) == 1 && value[0] == '1';
}

// The layer applies only to devices created after it is enabled, so it is enabled when the
// process starts, before any case can create a device. Whether it could be is read by
// D3D12Present, which fails the case by name when it was requested and is not on.
inline const bool kDebugLayerEnabled = []
{
    if (!DebugLayerRequested())
        return false;
    Microsoft::WRL::ComPtr<ID3D12Debug> debug;
    if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        return false;
    debug->EnableDebugLayer();
    return true;
}();

inline bool D3D12Present()
{
    if (DebugLayerRequested() && !kDebugLayerEnabled)
        FAIL("REREVVED_TEST_D3D12_DEBUG_LAYER=1 was set and the D3D12 debug layer could not be enabled");
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    return SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
}

// The Vulkan loader is installed and a driver behind it exposes a physical device.
inline bool VulkanPresent()
{
    const HMODULE library = LoadLibraryA("vulkan-1.dll");
    if (!library)
        return false;
    bool       present = false;
    const auto getProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(library, "vkGetInstanceProcAddr"));
    if (getProc)
    {
        const auto           create = reinterpret_cast<PFN_vkCreateInstance>(getProc(nullptr, "vkCreateInstance"));
        VkInstanceCreateInfo info   = {};
        info.sType                  = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        VkInstance instance         = nullptr;
        if (create && create(&info, nullptr, &instance) == VK_SUCCESS)
        {
            const auto    enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(getProc(instance, "vkEnumeratePhysicalDevices"));
            const auto    destroy   = reinterpret_cast<PFN_vkDestroyInstance>(getProc(instance, "vkDestroyInstance"));
            std::uint32_t count     = 0;
            present                 = enumerate && enumerate(instance, &count, nullptr) == VK_SUCCESS && count > 0;
            if (destroy)
                destroy(instance, nullptr);
        }
    }
    FreeLibrary(library);
    return present;
}

} // namespace rerevved::tests::plume_probe
