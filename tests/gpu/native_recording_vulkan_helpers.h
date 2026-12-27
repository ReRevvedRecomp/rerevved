#pragma once

#include <plume_render_interface.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Vulkan-side probes for the native recording bench. They live in their own
// translation unit because plume_vulkan.h pulls the Vulkan headers, which the
// D3D12 bench file does not include.
namespace rerevved::tests::vulkan_bench
{

std::unique_ptr<plume::RenderInterface> CreateInterface();

bool IsVulkanDevice(plume::RenderDevice& device);

// Device name, API and driver versions, Plume capabilities, the physical
// device features Plume enables (it enables every feature the device reports)
// and the instance layers present.
std::string DescribeDevice(plume::RenderDevice& device);

// Whether the Khronos validation layer is installed.
bool ValidationLayerPresent();

// Whether the pipeline or shader Plume returned holds a Vulkan handle. Plume
// returns an object even when vkCreate* fails, so only the handle tells.
bool PipelineValid(const plume::RenderPipeline* pipeline);
bool ShaderValid(const plume::RenderShader* shader);

// The same check for the other objects Plume wraps: true only when the native
// handle exists (and, for buffers and textures, its allocation).
bool NativeValid(const plume::RenderBuffer* object);
bool NativeValid(const plume::RenderTexture* object);
bool NativeValid(const plume::RenderTextureView* object);
bool NativeValid(const plume::RenderSampler* object);
bool NativeValid(const plume::RenderDescriptorSet* object);
bool NativeValid(const plume::RenderPipelineLayout* object);
bool NativeValid(const plume::RenderFramebuffer* object);
bool NativeValid(const plume::RenderCommandList* object);
bool NativeValid(const plume::RenderCommandFence* object);

// Whether the Vulkan loader library can be loaded at all.
bool RuntimePresent();

// What the bench needs from the device; Missing names every unmet need, or is
// empty when the device suffices.
struct DeviceNeeds
{
    std::string   missing;
    bool          depth24Supported = false;
    std::uint32_t depthVkFormat    = 0;
    std::uint32_t d24VkFormat      = 0;
};

// `maxTextures` is the most texture slots one draw samples and `maxAnisotropy` the highest anisotropy any sampler asks for.
DeviceNeeds CheckDeviceNeeds(plume::RenderDevice& device, std::uint32_t maxTextures, std::uint32_t maxAnisotropy);

// The VkFormat of a texture's image, to report which depth format ran.
std::uint32_t ImageFormat(const plume::RenderTexture& texture);

// The memory type of a buffer and whether it is host coherent.
std::string DescribeBufferMemory(plume::RenderBuffer& buffer);

// Records a transfer-write to host-read barrier on a buffer a copy has just written. Plume's barriers name no host stage.
bool RecordHostReadBarrier(plume::RenderCommandList& list, plume::RenderBuffer& buffer);

// Root descriptor sets the command list created in its last recording.
std::size_t RootSetCount(const plume::RenderCommandList& list);

// The layout Plume tracks for a texture, as its enum value.
int TrackedLayout(const plume::RenderTexture& texture);

// Root descriptor sets the command list created over its life.
std::uint64_t RootSetsCreated(const plume::RenderCommandList& list);

// The driver version of a Vulkan device.
std::uint32_t DriverVersion(plume::RenderDevice& device);

// maxDescriptorSetUniformBuffersDynamic of a Vulkan device.
std::uint32_t MaxDynamicUniformBuffers(plume::RenderDevice& device);

// Flushes a mapped buffer's memory so a non-coherent heap sees the writes.
bool FlushMappedBuffer(plume::RenderBuffer& buffer);

// Makes the GPU's writes to a mapped buffer visible to the host before a read.
bool InvalidateMappedBuffer(plume::RenderBuffer& buffer);

// Redirects the C runtime's stderr to a file while alive, where Plume's
// Vulkan backend prints its failures, and returns the lines on Stop.
class StderrCapture
{
public:
    explicit StderrCapture(const std::string& path);
    ~StderrCapture();
    StderrCapture(const StderrCapture&)            = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    std::vector<std::string> Stop();

private:
    std::string path_;
    int         saved_  = -1;
    bool        active_ = false;
};

} // namespace rerevved::tests::vulkan_bench
