#pragma once

#include "gpu/d3d12/native_frame_recorder.h"

#include <plume_render_interface.h>

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace plume
{

struct VulkanCommandList;

}

namespace rerevved::gpu
{

enum class NativePlumeCall : std::uint32_t
{
    Begin,
    End,
    Barriers,
    SetViewports,
    SetScissors,
    SetGraphicsPipelineLayout,
    SetPipeline,
    SetFramebuffer,
    SetVertexBuffers,
    SetIndexBuffer,
    SetGraphicsRootDescriptor,
    SetGraphicsDescriptorSet,
    DrawIndexedInstanced,
    DrawInstanced,
    ClearColor,
    ClearDepthStencil,
    SetStencilReference,
    Count
};

using NativePlumeCallCounts = std::array<std::uint64_t, static_cast<std::size_t>(NativePlumeCall::Count)>;

struct NativePlumeTarget
{
    std::uint32_t                        colorCount = 0;
    std::array<plume::RenderTexture*, 4> color{};
    plume::RenderTexture*                depth            = nullptr;
    plume::RenderFramebuffer*            framebufferColor = nullptr;
    plume::RenderFramebuffer*            framebufferDepth = nullptr;
};

struct NativePlumeTables
{
    plume::RenderDescriptorSet *views = nullptr, *cubes = nullptr, *samplers = nullptr;
};

// Upload(0) is the frame's upload arena; another id is a buffer an upload reference names.
class NativePlumeResources
{
public:
    virtual ~NativePlumeResources() = default;

    virtual const NativePlumeTarget&           Target(std::uint32_t target) const                          = 0;
    virtual const plume::RenderPipelineLayout* Layout(std::uint32_t textureCount)                          = 0;
    virtual const plume::RenderPipeline*       Pipeline(const NativeDrawPlan& draw) const                  = 0;
    virtual const plume::RenderBuffer*         Upload(std::uint32_t buffer) const                          = 0;
    virtual NativePlumeTables                  Tables(const NativeDrawPlan& draw, std::uint32_t recording) = 0;
};

// Texture layouts are tracked per texture, so targets that share a texture share its layout; a Begin over a
// recording that never ended forgets them. Tracked draw state skips repeats and is dropped by Begin, Clear
// and CommandList(), since whatever records through the list itself may change any of it.
class NativePlumeFrameRecorder : public NativeFrameRecorder
{
public:
    NativePlumeFrameRecorder(NativePlumeResources& resources, std::unique_ptr<plume::RenderCommandList> list);

    const plume::RenderCommandList* List() const noexcept
    {
        return list_.get();
    }

    plume::RenderCommandList& CommandList() noexcept
    {
        Forget();
        return *list_;
    }

    void SetCallCounts(NativePlumeCallCounts* counts) noexcept
    {
        counts_ = counts;
    }

    void SetBindSkips(NativeBindSkips* skips) noexcept
    {
        skips_ = skips;
    }

    void SetStateFiltering(bool on) noexcept
    {
        filtering_ = on;
        Forget();
    }

    // With filtering, skips a framebuffer bind the recorder made since its last barrier, Begin, End, Clear or
    // CommandList() while the list still has its render pass open on it.
    void SetFramebufferDedupe(bool on) noexcept;

    // Call when something outside the recorder changed a layout, and whenever a list that declared layouts
    // is discarded instead of submitted.
    void ResetLayoutCache()
    {
        layouts_.clear();
    }

    void          Begin() override;
    void          End() override;
    void          Transition(std::uint32_t target, bool write, bool depth) override;
    void          Clear(std::uint32_t target, const NativeRenderFramePass::Clear& clear) override;
    void          BindTarget(std::uint32_t target, bool depth) override;
    void          SetViewport(const NativeRecordViewport& viewport) override;
    void          SetScissor(const NativeRecordRect& scissor) override;
    void          SetLayout(std::uint32_t textureCount) override;
    std::uint32_t PipelineOf(const NativeDrawPlan& draw) const override;
    void          SetPipeline(const NativeDrawPlan& draw) override;
    void          SetStencil(std::uint32_t reference) override;
    void          SetTopology() override;
    void          SetVertex(const NativeDrawPlan& draw) override;
    void          SetIndex(const NativeDrawPlan& draw) override;
    void          SetConstants(std::uint32_t slot, const NativeUploadRef& where) override;
    void          SetTables(const NativeDrawPlan& draw) override;
    void          Draw(const NativeDrawPlan& draw) override;

protected:
    // Null when the open pass cannot be read (not a Vulkan list), so nothing is skipped.
    virtual const plume::RenderFramebuffer* OpenPassFramebuffer() const noexcept;

    void Count(NativePlumeCall call, std::uint64_t times = 1) noexcept
    {
        if (counts_)
            (*counts_)[static_cast<std::size_t>(call)] += times;
    }

    NativePlumeResources&                     resources_;
    std::unique_ptr<plume::RenderCommandList> list_;

private:
    enum Declared : std::uint8_t
    {
        kUnknown,
        kWrite,
        kRead
    };

    struct RangeKey
    {
        const plume::RenderBuffer* buffer = nullptr;
        std::uint64_t              offset = 0, size = 0, stride = 0;
        bool                       operator==(const RangeKey&) const = default;
    };

    struct TablesKey
    {
        const plume::RenderDescriptorSet *views = nullptr, *cubes = nullptr, *samplers = nullptr;
        bool                              operator==(const TablesKey&) const = default;
    };

    struct Bound
    {
        NativeTracked<NativeViewKey>                      viewport;
        NativeTracked<NativeRectKey>                      scissor;
        NativeTracked<const plume::RenderPipelineLayout*> layout;
        NativeTracked<const plume::RenderPipeline*>       pipeline;
        NativeTracked<const plume::RenderFramebuffer*>    framebuffer;
        NativeTracked<std::uint32_t>                      stencil;
        NativeTracked<RangeKey>                           vertex, index;
        std::array<NativeTracked<RangeKey>, 3>            cbv;
        NativeTracked<TablesKey>                          tables;

        void Reset()
        {
            *this = Bound{};
        }
    };

    template <class T>
    bool Skipped(NativeTracked<T>& tracked, const T& next, NativeBindKind kind);

    void Forget() noexcept
    {
        bound_.Reset();
        held_ = nullptr;
    }

    bool RepeatsOpenPass(const plume::RenderFramebuffer* framebuffer) noexcept;

    NativePlumeCallCounts*                                    counts_            = nullptr;
    NativeBindSkips*                                          skips_             = nullptr;
    std::uint32_t                                             recording_         = 0;
    bool                                                      filtering_         = true;
    bool                                                      framebufferDedupe_ = false;
    Bound                                                     bound_;
    const plume::RenderFramebuffer*                           held_       = nullptr;
    const plume::VulkanCommandList*                           vulkanList_ = nullptr;
    std::unordered_map<const plume::RenderTexture*, Declared> layouts_;
};

} // namespace rerevved::gpu
