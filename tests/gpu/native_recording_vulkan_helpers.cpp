#include "native_recording_vulkan_helpers.h"

#include <plume_vulkan.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>

#include <cstdio>
#include <format>
#include <fstream>

namespace plume
{

std::unique_ptr<RenderInterface> CreateVulkanInterface();

}

namespace rerevved::tests::vulkan_bench
{

std::unique_ptr<plume::RenderInterface> CreateInterface()
{
    return plume::CreateVulkanInterface();
}

bool IsVulkanDevice(plume::RenderDevice& device)
{
    return dynamic_cast<plume::VulkanDevice*>(&device) != nullptr;
}

namespace
{

std::string versionText(std::uint32_t version)
{
    return std::format("{}.{}.{}", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version));
}

std::vector<std::string> layerNames()
{
    std::vector<std::string> names;
    std::uint32_t            count = 0;
    if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS)
        return names;
    std::vector<VkLayerProperties> layers(count);
    if (vkEnumerateInstanceLayerProperties(&count, layers.data()) != VK_SUCCESS)
        return names;
    for (const auto& layer : layers)
        names.emplace_back(layer.layerName);
    return names;
}

} // namespace

bool ValidationLayerPresent()
{
    for (const auto& name : layerNames())
        if (name == "VK_LAYER_KHRONOS_validation")
            return true;
    return false;
}

std::string DescribeDevice(plume::RenderDevice& device)
{
    auto* vulkan = dynamic_cast<plume::VulkanDevice*>(&device);
    if (!vulkan)
        return "not a Vulkan device\n";
    const auto& props = vulkan->physicalDeviceProperties;
    const auto& caps  = vulkan->capabilities;
    std::string text;
    text += std::format("device: {} (vendor 0x{:04x}, device 0x{:04x}, type {}), Vulkan API {}, driver version 0x{:08x}, instance API requested {}\n", props.deviceName, props.vendorID, props.deviceID, int(props.deviceType), versionText(props.apiVersion), props.driverVersion, versionText(vulkan->renderInterface->appInfo.apiVersion));
    text += std::format("limits: maxUniformBufferRange {}, minUniformBufferOffsetAlignment {}, maxBoundDescriptorSets {}, maxPerStageDescriptorSamplers {}, maxPerStageDescriptorSampledImages {}, maxColorAttachments {}, maxMemoryAllocationCount {}, nonCoherentAtomSize {}\n", props.limits.maxUniformBufferRange, props.limits.minUniformBufferOffsetAlignment, props.limits.maxBoundDescriptorSets, props.limits.maxPerStageDescriptorSamplers, props.limits.maxPerStageDescriptorSampledImages, props.limits.maxColorAttachments, props.limits.maxMemoryAllocationCount, props.limits.nonCoherentAtomSize);
    text += std::format("Plume capabilities: depth24Stencil8 {} (Vulkan format {}), dynamicStencilReference {}, scalarBlockLayout {}, descriptorIndexing {}, bufferDeviceAddress {}, samplerMirrorClampToEdge {}, sampleLocations {}, geometryShader {}, triangleFan {}, dynamicDepthBias {}, uma {}, maxTextureSize {}\n", caps.depth24Stencil8, int(vulkan->depth24Stencil8Format), caps.dynamicStencilReference, caps.scalarBlockLayout, caps.descriptorIndexing, caps.bufferDeviceAddress, caps.samplerMirrorClampToEdge, caps.sampleLocations, caps.geometryShader, caps.triangleFan, caps.dynamicDepthBias, caps.uma, caps.maxTextureSize);
    text += std::format("Plume device flags: nullDescriptorSupported {}, loadStoreOpNoneSupported {}\n", vulkan->nullDescriptorSupported, vulkan->loadStoreOpNoneSupported);

    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(vulkan->physicalDevice, &features);
    text += std::format("physical device features (Plume passes the whole reported set as pEnabledFeatures, so these are enabled): shaderClipDistance {}, independentBlend {}, robustBufferAccess {}, depthClamp {}, sampleRateShading {}, textureCompressionBC {}, samplerAnisotropy {}, dualSrcBlend {}, logicOp {}, fillModeNonSolid {}, multiViewport {}, geometryShader {}\n", features.shaderClipDistance, features.independentBlend, features.robustBufferAccess, features.depthClamp, features.sampleRateShading, features.textureCompressionBC, features.samplerAnisotropy, features.dualSrcBlend, features.logicOp, features.fillModeNonSolid, features.multiViewport, features.geometryShader);

    VkFormatProperties d24{}, d32s8{};
    vkGetPhysicalDeviceFormatProperties(vulkan->physicalDevice, VK_FORMAT_D24_UNORM_S8_UINT, &d24);
    vkGetPhysicalDeviceFormatProperties(vulkan->physicalDevice, VK_FORMAT_D32_SFLOAT_S8_UINT, &d32s8);
    text += std::format("format optimal-tiling features: D24_UNORM_S8_UINT 0x{:x}, D32_SFLOAT_S8_UINT 0x{:x}\n", std::uint32_t(d24.optimalTilingFeatures), std::uint32_t(d32s8.optimalTilingFeatures));

    std::string layers;
    for (const auto& name : layerNames())
        layers += name + " ";
    text += "instance layers: " + (layers.empty() ? std::string("none") : layers) + '\n';
    text += std::format("validation layer present: {}; Plume enables it only when built with VULKAN_VALIDATION_LAYER_ENABLED\n", ValidationLayerPresent());
    return text;
}

bool PipelineValid(const plume::RenderPipeline* pipeline)
{
    const auto* graphics = dynamic_cast<const plume::VulkanGraphicsPipeline*>(pipeline);
    return graphics && graphics->vk != VK_NULL_HANDLE;
}

bool ShaderValid(const plume::RenderShader* shader)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanShader*>(shader);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderBuffer* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanBuffer*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE && vulkan->allocation != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderTexture* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanTexture*>(object);
    // Plume creates the default image view with the image and keeps going when it fails.
    return vulkan && vulkan->vk != VK_NULL_HANDLE && vulkan->allocation != VK_NULL_HANDLE && vulkan->imageView != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderTextureView* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanTextureView*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderSampler* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanSampler*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderDescriptorSet* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanDescriptorSet*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderPipelineLayout* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanPipelineLayout*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderFramebuffer* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanFramebuffer*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderCommandList* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanCommandList*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool NativeValid(const plume::RenderCommandFence* object)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanCommandFence*>(object);
    return vulkan && vulkan->vk != VK_NULL_HANDLE;
}

bool RuntimePresent()
{
    const HMODULE library = LoadLibraryA("vulkan-1.dll");
    if (!library)
        return false;
    FreeLibrary(library);
    return true;
}

DeviceNeeds CheckDeviceNeeds(plume::RenderDevice& device, std::uint32_t maxTextures, std::uint32_t maxAnisotropy)
{
    DeviceNeeds needs;
    auto*       vulkan = dynamic_cast<plume::VulkanDevice*>(&device);
    if (!vulkan)
    {
        needs.missing = "not a Vulkan device";
        return needs;
    }
    const auto&              limits = vulkan->physicalDeviceProperties.limits;
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(vulkan->physicalDevice, &features);
    const auto need = [&](bool met, const std::string& what)
    {
        if (!met)
            needs.missing += (needs.missing.empty() ? "" : "; ") + what;
    };
    need(limits.maxPerStageDescriptorSampledImages >= 2 * maxTextures, std::format("maxPerStageDescriptorSampledImages {} < {} (the 2D and cube arrays of {} slots)", limits.maxPerStageDescriptorSampledImages, 2 * maxTextures, maxTextures));
    need(limits.maxPerStageDescriptorSamplers >= maxTextures, std::format("maxPerStageDescriptorSamplers {} < {}", limits.maxPerStageDescriptorSamplers, maxTextures));
    if (maxAnisotropy > 1)
        need(features.samplerAnisotropy == VK_TRUE && limits.maxSamplerAnisotropy >= float(maxAnisotropy), std::format("samplerAnisotropy {} with maxSamplerAnisotropy {} < the capture's {}", features.samplerAnisotropy == VK_TRUE, limits.maxSamplerAnisotropy, maxAnisotropy));
    need(limits.maxBoundDescriptorSets >= 5, std::format("maxBoundDescriptorSets {} < 5", limits.maxBoundDescriptorSets));
    need(limits.maxUniformBufferRange >= 65536, std::format("maxUniformBufferRange {} < 65536", limits.maxUniformBufferRange));
    need(features.multiViewport == VK_TRUE && limits.maxViewports >= 4, std::format("multiViewport {} with maxViewports {} (Plume sets one viewport per render target, four here)", features.multiViewport == VK_TRUE, limits.maxViewports));
    need(vulkan->capabilities.depth24Stencil8, "no D24_UNORM_S8_UINT (Plume would substitute D32_SFLOAT_S8_UINT, so depth precision would differ from D3D12)");
    needs.depth24Supported = vulkan->capabilities.depth24Stencil8;
    needs.depthVkFormat    = std::uint32_t(vulkan->depth24Stencil8Format);
    needs.d24VkFormat      = std::uint32_t(VK_FORMAT_D24_UNORM_S8_UINT);
    return needs;
}

std::uint32_t ImageFormat(const plume::RenderTexture& texture)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanTexture*>(&texture);
    return vulkan ? std::uint32_t(vulkan->imageFormat) : 0;
}

std::string DescribeBufferMemory(plume::RenderBuffer& buffer)
{
    auto* vulkan = dynamic_cast<plume::VulkanBuffer*>(&buffer);
    if (!vulkan)
        return "not a Vulkan buffer";
    VkMemoryPropertyFlags flags = 0;
    vmaGetMemoryTypeProperties(vulkan->device->allocator, vulkan->allocationInfo.memoryType, &flags);
    return std::format("memory type {} flags 0x{:x} (host visible {}, host coherent {}, device local {})", vulkan->allocationInfo.memoryType, std::uint32_t(flags), (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0, (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0, (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0);
}

bool RecordHostReadBarrier(plume::RenderCommandList& list, plume::RenderBuffer& buffer)
{
    auto* commands = dynamic_cast<plume::VulkanCommandList*>(&list);
    auto* target   = dynamic_cast<plume::VulkanBuffer*>(&buffer);
    if (!commands || !target || commands->recordingResult != VK_SUCCESS)
        return false;
    // Without this the fence wait does not make the transfer write visible to host reads.
    VkBufferMemoryBarrier toHost{};
    toHost.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    toHost.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
    toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.buffer              = target->vk;
    toHost.size                = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(commands->vk, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &toHost, 0, nullptr);
    return true;
}

bool FlushMappedBuffer(plume::RenderBuffer& buffer)
{
    auto* vulkan = dynamic_cast<plume::VulkanBuffer*>(&buffer);
    return vulkan && vmaFlushAllocation(vulkan->device->allocator, vulkan->allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS;
}

bool InvalidateMappedBuffer(plume::RenderBuffer& buffer)
{
    auto* vulkan = dynamic_cast<plume::VulkanBuffer*>(&buffer);
    return vulkan && vmaInvalidateAllocation(vulkan->device->allocator, vulkan->allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS;
}

StderrCapture::StderrCapture(const std::string& path)
: path_(path)
{
    std::fflush(stderr);
    const int file = _open(path.c_str(), _O_CREAT | _O_TRUNC | _O_WRONLY | _O_BINARY, 0600);
    if (file < 0)
        return;
    saved_ = _dup(2);
    if (saved_ >= 0 && _dup2(file, 2) == 0)
        active_ = true;
    _close(file);
}

StderrCapture::~StderrCapture()
{
    Stop();
}

std::vector<std::string> StderrCapture::Stop()
{
    std::vector<std::string> lines;
    if (active_)
    {
        std::fflush(stderr);
        _dup2(saved_, 2);
        _close(saved_);
        active_ = false;
    }
    std::ifstream file(path_);
    for (std::string line; std::getline(file, line);)
        lines.push_back(line);
    return lines;
}

} // namespace rerevved::tests::vulkan_bench

namespace rerevved::tests::vulkan_bench
{

std::size_t RootSetCount(const plume::RenderCommandList& list)
{
    const auto* commands = dynamic_cast<const plume::VulkanCommandList*>(&list);
    return commands ? commands->rootSets.size() : 0;
}

std::uint32_t MaxDynamicUniformBuffers(plume::RenderDevice& device)
{
    auto* vulkan = dynamic_cast<plume::VulkanDevice*>(&device);
    return vulkan ? vulkan->physicalDeviceProperties.limits.maxDescriptorSetUniformBuffersDynamic : 0;
}

} // namespace rerevved::tests::vulkan_bench

namespace rerevved::tests::vulkan_bench
{

int TrackedLayout(const plume::RenderTexture& texture)
{
    const auto* vulkan = dynamic_cast<const plume::VulkanTexture*>(&texture);
    return vulkan ? int(vulkan->textureLayout) : -1;
}

} // namespace rerevved::tests::vulkan_bench

namespace rerevved::tests::vulkan_bench
{

std::uint64_t RootSetsCreated(const plume::RenderCommandList& list)
{
    const auto* commands = dynamic_cast<const plume::VulkanCommandList*>(&list);
    return commands ? commands->rootSetsCreated : 0;
}

std::uint32_t DriverVersion(plume::RenderDevice& device)
{
    auto* vulkan = dynamic_cast<plume::VulkanDevice*>(&device);
    return vulkan ? vulkan->physicalDeviceProperties.driverVersion : 0;
}

} // namespace rerevved::tests::vulkan_bench
