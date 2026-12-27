#include "gpu/plume/native_plume_recorder.h"

#include <plume_vulkan.h>

#include <algorithm>
#include <atomic>

namespace rerevved::gpu
{

using namespace plume;

namespace
{

std::atomic<std::uint32_t> nextRecording{ 1 };

} // namespace

NativePlumeFrameRecorder::NativePlumeFrameRecorder(NativePlumeResources& resources, std::unique_ptr<RenderCommandList> list)
: resources_(resources)
, list_(std::move(list))
{
}

template <class T>
bool NativePlumeFrameRecorder::Skipped(NativeTracked<T>& tracked, const T& next, NativeBindKind kind)
{
    if (tracked.Set(next, filtering_))
        return false;
    if (skips_)
        ++(*skips_)[static_cast<std::size_t>(kind)];
    return true;
}

void NativePlumeFrameRecorder::SetFramebufferDedupe(bool on) noexcept
{
    framebufferDedupe_ = on;
    vulkanList_        = on ? dynamic_cast<const VulkanCommandList*>(list_.get()) : nullptr;
    Forget();
}

const RenderFramebuffer* NativePlumeFrameRecorder::OpenPassFramebuffer() const noexcept
{
    return vulkanList_ && vulkanList_->activeRenderPass != VK_NULL_HANDLE ? vulkanList_->targetFramebuffer : nullptr;
}

bool NativePlumeFrameRecorder::RepeatsOpenPass(const RenderFramebuffer* framebuffer) noexcept
{
    // A pass ended or bound through a raw list does not clear held_, so the open pass is checked too.
    if (filtering_ && framebuffer && held_ == framebuffer && OpenPassFramebuffer() == framebuffer)
    {
        if (skips_)
            ++(*skips_)[static_cast<std::size_t>(NativeBindKind::RenderTargets)];
        return true;
    }
    held_ = framebuffer;
    return false;
}

void NativePlumeFrameRecorder::Begin()
{
    Forget();
    do
        recording_ = nextRecording.fetch_add(1, std::memory_order_relaxed);
    while (!recording_);
    Count(NativePlumeCall::Begin);
    list_->begin();
}

void NativePlumeFrameRecorder::End()
{
    Forget();
    Count(NativePlumeCall::End);
    list_->end();
}

void NativePlumeFrameRecorder::Transition(std::uint32_t target, bool write, bool depth)
{
    const auto&                         set  = resources_.Target(target);
    const Declared                      want = write ? kWrite : kRead;
    std::array<RenderTextureBarrier, 5> barriers;
    std::uint32_t                       count   = 0;
    const auto                          declare = [&](RenderTexture* texture, RenderTextureLayout layout)
    {
        auto& state = layouts_.try_emplace(texture, kUnknown).first->second;
        if (state == want)
            return;
        barriers[count++] = RenderTextureBarrier(texture, layout);
        state             = want;
    };
    for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
        declare(set.color[slot], write ? RenderTextureLayout::COLOR_WRITE : RenderTextureLayout::SHADER_READ);
    if (write && depth && set.depth)
        declare(set.depth, RenderTextureLayout::DEPTH_WRITE);
    if (count)
    {
        held_ = nullptr;
        Count(NativePlumeCall::Barriers);
        list_->barriers(RenderBarrierStage::GRAPHICS, nullptr, 0, barriers.data(), count);
    }
}

void NativePlumeFrameRecorder::BindTarget(std::uint32_t target, bool depth)
{
    const auto&              set         = resources_.Target(target);
    const RenderFramebuffer* framebuffer = depth && set.framebufferDepth ? set.framebufferDepth : set.framebufferColor;
    if (framebufferDedupe_ && RepeatsOpenPass(framebuffer))
        return;
    // A change from a known framebuffer also drops the viewport and scissor, which a backend's
    // framebuffer change may reset.
    if (bound_.framebuffer.valid && bound_.framebuffer.value != framebuffer)
    {
        bound_.viewport.Reset();
        bound_.scissor.Reset();
    }
    bound_.framebuffer.Set(framebuffer, true);
    Count(NativePlumeCall::SetFramebuffer);
    list_->setFramebuffer(framebuffer);
}

void NativePlumeFrameRecorder::Clear(std::uint32_t target, const NativeRenderFramePass::Clear& clear)
{
    Forget();
    const auto&      set = resources_.Target(target);
    const RenderRect rect(clear.rectangle.left, clear.rectangle.top, clear.rectangle.right, clear.rectangle.bottom);
    if (clear.color)
        for (std::uint32_t slot = 0; slot < set.colorCount; ++slot)
        {
            if (!(clear.colorTargets & (1U << slot)))
                continue;
            Count(NativePlumeCall::ClearColor);
            list_->clearColor(slot, RenderColor(clear.colorValue[0], clear.colorValue[1], clear.colorValue[2], clear.colorValue[3]), &rect, 1);
        }
    if ((clear.depth || clear.stencil) && set.depth)
    {
        Count(NativePlumeCall::ClearDepthStencil);
        list_->clearDepthStencil(clear.depth, clear.stencil, clear.depthValue, clear.stencilValue, &rect, 1);
    }
}

void NativePlumeFrameRecorder::SetViewport(const NativeRecordViewport& viewport)
{
    if (Skipped(bound_.viewport, NativeViewKey{ { viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth } }, NativeBindKind::Viewport))
        return;
    const RenderViewport value(viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth);
    Count(NativePlumeCall::SetViewports);
    list_->setViewports(&value, 1);
}

void NativePlumeFrameRecorder::SetScissor(const NativeRecordRect& scissor)
{
    if (Skipped(bound_.scissor, NativeRectKey{ { scissor.left, scissor.top, scissor.right, scissor.bottom } }, NativeBindKind::Scissor))
        return;
    const RenderRect value(scissor.left, scissor.top, scissor.right, scissor.bottom);
    Count(NativePlumeCall::SetScissors);
    list_->setScissors(&value, 1);
}

void NativePlumeFrameRecorder::SetLayout(std::uint32_t textureCount)
{
    const RenderPipelineLayout* const layout = resources_.Layout(textureCount);
    if (Skipped(bound_.layout, layout, NativeBindKind::RootSignature))
        return;
    for (auto& slot : bound_.cbv)
        slot.Reset();
    bound_.tables.Reset();
    Count(NativePlumeCall::SetGraphicsPipelineLayout);
    list_->setGraphicsPipelineLayout(layout);
}

std::uint32_t NativePlumeFrameRecorder::PipelineOf(const NativeDrawPlan& draw) const
{
    return draw.plumePipeline;
}

void NativePlumeFrameRecorder::SetPipeline(const NativeDrawPlan& draw)
{
    const RenderPipeline* const pipeline = resources_.Pipeline(draw);
    if (Skipped(bound_.pipeline, pipeline, NativeBindKind::Pipeline))
        return;
    Count(NativePlumeCall::SetPipeline);
    list_->setPipeline(pipeline);
}

void NativePlumeFrameRecorder::SetStencil(std::uint32_t reference)
{
    if (Skipped(bound_.stencil, reference, NativeBindKind::StencilRef))
        return;
    Count(NativePlumeCall::SetStencilReference);
    list_->setStencilReference(reference);
}

// A Plume pipeline carries its topology.
void NativePlumeFrameRecorder::SetTopology()
{
}

void NativePlumeFrameRecorder::SetVertex(const NativeDrawPlan& draw)
{
    const RenderBuffer* const buffer = resources_.Upload(draw.vertex.buffer);
    if (Skipped(bound_.vertex, RangeKey{ buffer, draw.vertex.offset, draw.vertex.size, draw.vertexStride }, NativeBindKind::VertexBuffer))
        return;
    const RenderVertexBufferView view(RenderBufferReference(buffer, draw.vertex.offset), static_cast<std::uint32_t>(draw.vertex.size));
    const RenderInputSlot        slot(0, draw.vertexStride);
    Count(NativePlumeCall::SetVertexBuffers);
    list_->setVertexBuffers(0, &view, 1, &slot);
}

void NativePlumeFrameRecorder::SetIndex(const NativeDrawPlan& draw)
{
    const RenderBuffer* const buffer = resources_.Upload(draw.index.buffer);
    if (Skipped(bound_.index, RangeKey{ buffer, draw.index.offset, draw.index.size, 0 }, NativeBindKind::IndexBuffer))
        return;
    const RenderIndexBufferView view(RenderBufferReference(buffer, draw.index.offset), static_cast<std::uint32_t>(draw.index.size), RenderFormat::R32_UINT);
    Count(NativePlumeCall::SetIndexBuffer);
    list_->setIndexBuffer(&view);
}

void NativePlumeFrameRecorder::SetConstants(std::uint32_t slot, const NativeUploadRef& where)
{
    const RenderBuffer* const buffer = resources_.Upload(where.buffer);
    if (Skipped(bound_.cbv[slot], RangeKey{ buffer, where.offset, 0, 0 }, static_cast<NativeBindKind>(static_cast<std::uint32_t>(NativeBindKind::CbvVertex) + slot)))
        return;
    Count(NativePlumeCall::SetGraphicsRootDescriptor);
    list_->setGraphicsRootDescriptor(RenderBufferReference(buffer, where.offset), slot);
}

void NativePlumeFrameRecorder::SetTables(const NativeDrawPlan& draw)
{
    const NativePlumeTables tables = resources_.Tables(draw, recording_);
    if (Skipped(bound_.tables, TablesKey{ tables.views, tables.cubes, tables.samplers }, NativeBindKind::TextureTable))
    {
        if (skips_)
            ++(*skips_)[static_cast<std::size_t>(NativeBindKind::SamplerTable)];
        return;
    }
    Count(NativePlumeCall::SetGraphicsDescriptorSet, 3);
    list_->setGraphicsDescriptorSet(tables.views, 0);
    list_->setGraphicsDescriptorSet(tables.cubes, 2);
    list_->setGraphicsDescriptorSet(tables.samplers, 3);
}

void NativePlumeFrameRecorder::Draw(const NativeDrawPlan& draw)
{
    if (draw.indexed)
    {
        Count(NativePlumeCall::DrawIndexedInstanced);
        list_->drawIndexedInstanced(draw.indexCount, 1, 0, 0, 0);
    }
    else
    {
        Count(NativePlumeCall::DrawInstanced);
        list_->drawInstanced(3, 1, 0, 0);
    }
}

} // namespace rerevved::gpu
