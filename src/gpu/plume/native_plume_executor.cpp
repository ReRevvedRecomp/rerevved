#include "gpu/plume/native_plume_executor.h"

#include "gpu/d3d12/native_graphics_pipeline_desc.h"
#include "gpu/d3d12/native_texture_desc.h"
#include "gpu/native_texture_footprint.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_executor_internal.h"
#include "gpu/plume/native_plume_objects.h"

#if defined(_WIN32)
#include <plume_d3d12.h>
#endif
#include <plume_vulkan.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace rerevved::gpu
{

using namespace plume;
using namespace plume_exec;

namespace
{

// Plume does not synchronize queue creation and destruction with the device's
// other users; executors at least serialize among themselves.
std::mutex& QueueMutex()
{
    static std::mutex mutex;
    return mutex;
}

// Plume returns a wrapper even when the native queue could not be created.
bool QueueUsable(plume::RenderCommandQueue& queue)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const plume::D3D12CommandQueue*>(&queue))
        return native->d3d != nullptr;
#endif
    // The fork offers no more than the queue family slot on Vulkan.
    if (const auto* native = dynamic_cast<const plume::VulkanCommandQueue*>(&queue))
        return native->queue != nullptr;
    return true;
}

// Plume returns a wrapper even when the native buffer could not be created.
bool BufferUsable(const plume::RenderBuffer& buffer)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const plume::D3D12Buffer*>(&buffer))
        return native->d3d != nullptr;
#endif
    if (const auto* native = dynamic_cast<const plume::VulkanBuffer*>(&buffer))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool SameShape(const NativeRenderFramePass::Target& left, const NativeRenderFramePass::Target& right)
{
    if (left.width != right.width || left.height != right.height || left.sampleCount != right.sampleCount)
        return false;
    for (std::uint32_t slot = 0; slot < kColorSlots; ++slot)
        if (NativeRenderFrameSlotFormat(left, slot) != NativeRenderFrameSlotFormat(right, slot))
            return false;
    return true;
}

NativeTextureDesc SlotDesc(const NativeRenderFramePass::Target& target, std::uint32_t slot)
{
    NativeTextureDesc desc;
    desc.width       = target.width;
    desc.height      = target.height;
    desc.sampleCount = target.sampleCount;
    desc.format      = NativeTextureFormatOf(NativeRenderFrameSlotFormat(target, slot));
    desc.usage       = kNativeTextureColorTarget;
    desc.initialUse  = NativeTextureInitialUse::ColorTarget;
    return desc;
}

template <class T>
void AppendRaw(std::string& key, const T& value)
{
    key.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

struct SlotSource
{
    const NativeDrawReplayTexture*        texture = nullptr;
    const NativeDrawReplayTextureBinding* binding = nullptr;

    std::uint64_t FrameTextureId() const
    {
        return binding ? binding->frameTextureId : texture->frameTextureId;
    }

    NativeDrawReplayTextureLayout Layout() const
    {
        return binding ? binding->ResourceLayout() : NativeDrawReplayTextureLayout{ texture->width, texture->height, texture->format, texture->mipLevels, texture->dimension };
    }

    const std::array<std::uint8_t, 4>& Swizzle() const
    {
        return binding ? binding->swizzle : texture->swizzle;
    }
};

SlotSource SourceOf(const NativeDrawReplayRecipe& recipe, const NativeDrawReplayAdmission* admission, std::uint32_t slot)
{
    return { &recipe.textures[slot], admission ? &admission->TextureBindings()[slot] : nullptr };
}

const std::shared_ptr<const NativeDrawReplayTextureVersion>* StoredVersionOf(const NativeDrawReplayTexture& texture, const NativeDrawReplayTextureBinding* binding) noexcept
{
    const auto& version = binding ? binding->textureVersion : texture.textureVersion;
    if (!version || !version->MatchesOwner(version) || texture.textureVersion.get() != version.get() || texture.textureVersion.owner_before(version) || version.owner_before(texture.textureVersion))
        return nullptr;
    const auto  layout  = binding ? binding->ResourceLayout() : NativeDrawReplayTextureLayout{ texture.width, texture.height, texture.format, texture.mipLevels, texture.dimension };
    const auto  payload = texture.payloadBytes();
    const auto& kept    = *version->Payload();
    if (!(version->Layout() == layout) || payload.data() != kept.data() || payload.size() != kept.size())
        return nullptr;
    return &version;
}

const NativeDrawReplaySampler& SamplerOf(const NativeDrawReplayRecipe& recipe, const NativeDrawReplayAdmission* admission, std::uint32_t slot)
{
    if (admission)
        return admission->TextureBindings()[slot].sampler;
    return recipe.samplers.empty() ? recipe.sampler : recipe.samplers[slot];
}

void AppendSampler(std::string& key, const NativeDrawReplaySampler& sampler)
{
    AppendRaw(key, sampler.minLinear);
    AppendRaw(key, sampler.magLinear);
    AppendRaw(key, sampler.mipLinear);
    AppendRaw(key, sampler.anisotropy);
    for (const auto mode : sampler.address)
        AppendRaw(key, mode);
    for (const auto value : sampler.border)
        AppendRaw(key, value);
    AppendRaw(key, sampler.minLod);
    AppendRaw(key, sampler.maxLod);
    AppendRaw(key, sampler.mipBias);
}

bool FrameTextureView(const NativeDrawReplayTextureLayout& layout, const NativeTextureDesc& produced, NativeTextureFormat& view)
{
    view = NativeTextureFormat::Unknown;
    if (layout.width != produced.width || layout.height != produced.height || layout.mipLevels != 1 || layout.dimension != NativeDrawReplayTextureDimension::Texture2D)
        return false;
    const auto wanted = NativeTextureFormatOf(layout.format);
    if (wanted == produced.format)
        return true;
    if (produced.format != NativeTextureFormat::R32Uint || !produced.castable)
        return false;
    if (wanted != NativeTextureFormat::Rgba8 && wanted != NativeTextureFormat::Rgb10a2 && wanted != NativeTextureFormat::Rg16Float)
        return false;
    view = wanted;
    return true;
}

} // namespace

NativePlumeDrawLimits NativePlumeDeviceDrawLimits(plume::RenderDevice& device)
{
    NativePlumeDrawLimits limits;
    limits.depth24Stencil8 = device.getCapabilities().depth24Stencil8;
    // Plume keeps the Vulkan limits it was created with in the device, but
    // reports neither them nor the features as capabilities.
    if (auto* native = dynamic_cast<plume::VulkanDevice*>(&device))
    {
        limits.constantWindow = std::min<std::uint64_t>(limits.constantWindow, native->physicalDeviceProperties.limits.maxUniformBufferRange);
        VkPhysicalDeviceFeatures features{};
        vkGetPhysicalDeviceFeatures(native->physicalDevice, &features);
        limits.independentBlend = features.independentBlend != VK_FALSE;
        limits.depthClamp       = features.depthClamp != VK_FALSE;
    }
    return limits;
}

const char* NativePlumeDrawRefusal(const NativeDrawReplayRecipe& recipe, const NativePlumeDrawLimits& limits)
{
    for (const auto* block : { &recipe.vertexConstants, &recipe.pixelConstants, &recipe.sharedConstants })
        if (AlignUp(block->size(), kNativePlumeConstantAlignment) > limits.constantWindow)
            return "a constant block larger than the constant window";
    if (!limits.independentBlend)
    {
        const auto blends = NativeDrawReplayPsoBlends(recipe);
        for (std::size_t slot = 1; slot < kColorSlots; ++slot)
            if (!(blends.slots[slot] == blends.slots[0]))
                return "independent blend";
    }
    if (!limits.depthClamp && !recipe.rasterizer.depthClip)
        return "disabled depth clip";
    if (!limits.depth24Stencil8 && (recipe.depth.enabled || recipe.stencil.enabled))
        return "24-bit depth and stencil";
    return nullptr;
}

const char* NativePlumeFrameRefusal(const NativeRenderFrame& frame)
{
    if (frame.returnRawOutput && !frame.retainOnly)
        return "a raw output readback without a retained frame";
    if (frame.returnRawOutput && !frame.outputTextureId)
        return "a raw output readback without a declared texture";
    // A tail may use a texture its prefix declared; the chain is checked when it runs.
    if (frame.returnRawOutput && !frame.continuedPrefixPasses && !FindDeclared(frame, frame.outputTextureId))
        return "a raw output readback without a declared texture";
    if (!frame.outputPath.empty())
        return "a frame output file";
    if (frame.returnResolvedOutput && !frame.returnGpuOutput)
        return "a resolved output readback without a GPU output";
    if (frame.retainOnly && frame.returnGpuOutput)
        return "a retained frame with a GPU output";
    if (frame.outputTextureId && !frame.returnGpuOutput && !frame.retainOnly)
        return "a frame output without a GPU destination";
    if (frame.returnGpuOutput)
    {
        if (!frame.outputTextureId)
            return "a GPU output without a declared texture";
        if (!frame.continuedPrefixPasses)
        {
            const auto* output = FindDeclared(frame, frame.outputTextureId);
            if (!output)
                return "a GPU output without a declared texture";
            if (output->width != kOutputWidth || output->height != kOutputHeight || output->format != NativeDrawReplayTextureFormat::Rgba8)
                return "a GPU output that is not a 1280x720 Rgba8 texture";
        }
    }
    for (std::size_t index = 0; index < frame.surfaces.size(); ++index)
    {
        const auto& surface  = frame.surfaces[index];
        const auto* declared = surface.width ? nullptr : FindDeclared(frame, surface.textureId);
        if (!declared || declared->imported)
            continue;
        for (std::size_t other = 0; other < index; ++other)
            if (!frame.surfaces[other].width && frame.surfaces[other].textureId == surface.textureId && frame.surfaces[other].key != surface.key)
                return "one texture under two surface keys";
    }
    for (const auto& pass : frame.passes)
    {
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
        {
            const auto& recipe    = pass.Draw(index);
            const auto* admission = pass.admittedDraws.empty() ? nullptr : pass.admittedDraws[index].get();
            if (!recipe.initialSample0.empty() || !recipe.initialSample1.empty() || !recipe.depth.initialSamples.empty())
                return "initial samples";
            const auto count = static_cast<std::uint32_t>(std::popcount(recipe.textureMask));
            for (std::uint32_t slot = 0; slot < count; ++slot)
            {
                const auto source = SourceOf(recipe, admission, slot);
                if (source.Layout().dimension == NativeDrawReplayTextureDimension::Texture1D)
                    return "one-dimensional textures";
            }
        }
    }
    return nullptr;
}

NativeTextureDesc NativePlumeOutputTextureDesc()
{
    NativeTextureDesc desc;
    desc.width      = kOutputWidth;
    desc.height     = kOutputHeight;
    desc.format     = NativeTextureFormat::Rgb10a2;
    desc.usage      = kNativeTextureColorTarget | kNativeTextureCopySource;
    desc.initialUse = NativeTextureInitialUse::ColorTarget;
    return desc;
}

NativePlumeExecutor::NativePlumeExecutor(RenderDevice& device, const Options& options)
: device_(device)
, options_(options)
, limits_(options.drawLimits ? *options.drawLimits : NativePlumeDeviceDrawLimits(device))
{
}

NativePlumeCreated<NativePlumeExecutor> NativePlumeExecutor::Create(RenderDevice& device, const Options& options)
{
    std::unique_ptr<NativePlumeExecutor> self(new NativePlumeExecutor(device, options));
    auto                                 resourceOptions = options.resources;
    if (!dynamic_cast<plume::VulkanDevice*>(&device))
    {
        self->options_.framebufferDedupe = false;
        resourceOptions.viewCache        = false;
    }
    if (options.sharedQueue)
    {
        self->queue_ = NativePlumeQueuePtr(options.sharedQueue, NativePlumeQueueDeleter{ false });
    }
    else
    {
        std::lock_guard lock(QueueMutex());
        self->queue_ = NativePlumeQueuePtr(device.createCommandQueue(RenderCommandListType::DIRECT).release(), NativePlumeQueueDeleter{ true });
    }
    if (!self->queue_)
        return {};
    if (!QueueUsable(*self->queue_))
        return { nullptr, "command queue creation" };
    auto resources = NativePlumeFrameResources::Create(device, *self->queue_, resourceOptions);
    if (!resources.object)
        return { nullptr, resources.refusal };
    self->resources_ = std::move(resources.object);
    if (options.pipelineLog)
    {
        self->pipelineLog_ = std::make_unique<NativePipelineBuildLog>();
        self->resources_->SetPipelineSource(self->pipelineLog_.get());
    }
    self->timeline_  = std::make_unique<NativePlumeTimeline>(*self->queue_, device);
    self->readbacks_ = std::make_shared<NativePlumeReadbackHub>(options.readbackPoolFrames, self->timeline_.get());
    self->InitResidency();
    self->InitIndexResidency();
    return { std::move(self), nullptr };
}

NativePlumeExecutor::~NativePlumeExecutor()
{
    if (!shutDown_)
        Shutdown();
}

bool NativePlumeExecutor::Shutdown()
{
    if (inCallback_)
        return false;
    if (shutDown_)
        return !leaked_;
    shutDown_ = true;
    // The pool goes first: it reads the resources' layouts, and what it built was never bound.
    if (precache_)
        precache_->Stop();
    if ((precache_ || pipelineLog_) && resources_)
        resources_->SetPipelineSource(nullptr);
    // The payloads are CPU memory the GPU never reads, so they go on every path, proven or not.
    DropPipelineMemo();
    if (!timeline_)
    {
        freeRecorders_.clear();
        resources_.reset();
        std::lock_guard lock(QueueMutex());
        queue_.reset();
        released_ = true;
        return true;
    }
    Observe();
    const auto deadline = std::chrono::steady_clock::now() + options_.waitTimeout;
    bool       idle     = !lost_ && Drain(deadline);
    if (idle)
    {
        // Signals taken straight from the timeline are not frames, so the
        // timeline itself must have reached everything it submitted.
        const auto submitted = timeline_->Submitted();
        if (submitted)
        {
            const auto done = timeline_->Wait(submitted, deadline);
            idle            = done != kNativeGpuTimelineLost && done >= submitted;
        }
    }
    if (idle)
    {
        for (auto& slot : outputs_)
        {
            // A publisher that threw may have handed the texture over.
            if (slot.unproven)
                idle = false;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (slot.lease && !slot.lease->AwaitReuse(std::max(left, std::chrono::milliseconds(0))))
                idle = false;
        }
    }
    // A handle that cannot keep its bytes would lose the readback, so the shutdown is not proven.
    if (idle && readbacks_ && !readbacks_->Preserve())
        idle = false;
    if (idle)
    {
        // The handles and the pool give up their buffers before the timeline they check goes.
        if (readbacks_)
            readbacks_->Close(true);
        // Lists first, then what they used, then the queue.
        freeRecorders_.clear();
        chain_.reset();
        retained_.clear();
        surfaces_.clear();
        for (auto& slot : outputs_)
        {
            slot.lease.reset();
            slot.texture.reset();
        }
        helpers_.reset();
        // Destroyed before the resources, whose view cache and tally they update.
        versionTextures_.clear();
        versionTextureBytes_ = 0;
        ReleaseResidency(true);
        ReleaseIndexResidency(true);
        resources_.reset();
        timeline_.reset();
        released_ = true;
        std::lock_guard lock(QueueMutex());
        queue_.reset();
        return true;
    }
    leaked_ = true;
    if (readbacks_)
        readbacks_->Close(false);
    Lose("native plume executor shut down before the GPU finished");
    for (auto& entry : inFlight_)
    {
        entry.recorder.release();
        for (auto& held : entry.held)
            held.texture.release();
        for (auto& [key, owner] : entry.retain)
            LeakShared(owner);
        for (auto& buffer : entry.buffers)
            buffer.release();
        for (auto& handle : entry.readbacks)
            handle->Close(false);
        entry.rawOutput.buffer.release();
    }
    if (chain_)
    {
        for (auto& held : chain_->textures)
            held.texture.release();
        for (auto& [id, texture] : chain_->frameTextures)
            LeakShared(texture.owner);
    }
    for (auto& [key, owner] : retained_)
        LeakShared(owner);
    for (auto& recorder : freeRecorders_)
        recorder.release();
    for (auto& [key, owner] : surfaces_)
        LeakShared(owner);
    for (auto& [key, entry] : versionTextures_)
        entry.texture.release();
    ReleaseResidency(false);
    ReleaseIndexResidency(false);
    for (auto& slot : outputs_)
        slot.texture.release();
    helpers_.release();
    resources_.release();
    timeline_.release();
    queue_.release();
    released_ = true;
    std::fprintf(stderr, "native plume executor: GPU work was not proven idle; its queue, lists and resources are leaked and the device must not be destroyed.\n");
    return false;
}

void NativePlumeExecutor::SetCallCountsForTest(NativePlumeCallCounts* counts) noexcept
{
    counts_ = counts;
    for (auto& recorder : freeRecorders_)
        recorder->SetCallCounts(counts);
    for (auto& entry : inFlight_)
        if (entry.recorder)
            entry.recorder->SetCallCounts(counts);
}

void NativePlumeExecutor::SetTiming(bool enabled) noexcept
{
    timing_      = enabled;
    clocked_     = false;
    clockDepth_  = 0;
    sampleSeen_  = 0;
    sampleState_ = 0;
    stage_       = NativePlumeStage::Other;
    stageSince_ = markAt_ = std::chrono::steady_clock::now();
}

void NativePlumeExecutor::ChargeStage(std::chrono::steady_clock::time_point now) noexcept
{
    stats_.timing.stageNs[static_cast<std::size_t>(stage_)] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - stageSince_).count());
    stageSince_ = now;
}

NativePlumeExecutor::StageScope::StageScope(NativePlumeExecutor& executor, NativePlumeStage stage) noexcept
{
    if (!executor.timing_)
        return;
    executor_      = &executor;
    previous_      = executor.stage_;
    const auto now = std::chrono::steady_clock::now();
    executor.ChargeStage(now);
    executor.stage_ = stage;
    if (executor.clocked_)
    {
        inClock_ = true;
        if (executor.clockDepth_++ == 0)
            executor.clockScopeStart_ = now;
    }
}

NativePlumeExecutor::StageScope::~StageScope()
{
    if (!executor_)
        return;
    const auto now = std::chrono::steady_clock::now();
    executor_->ChargeStage(now);
    executor_->stage_ = previous_;
    if (inClock_ && --executor_->clockDepth_ == 0 && executor_->clocked_)
        executor_->markAt_ += now - executor_->clockScopeStart_;
}

void NativePlumeExecutor::StartMarks() noexcept
{
    clocked_ = false;
    if (!timing_)
        return;
    // One draw per block, at a position that moves from block to block, so that no draw
    // pattern stays in phase with it.
    if (sampleSeen_ % kNativePlumeSampleEvery == 0)
    {
        sampleState_ = sampleState_ * 6364136223846793005ULL + 1442695040888963407ULL;
        samplePick_  = static_cast<std::uint32_t>((sampleState_ >> 33) % kNativePlumeSampleEvery);
    }
    clocked_ = sampleSeen_++ % kNativePlumeSampleEvery == samplePick_;
    if (clocked_)
    {
        clockDepth_ = 0;
        markAt_     = std::chrono::steady_clock::now();
    }
}

std::uint64_t NativePlumeExecutor::Mark(NativePlumePhase phase) noexcept
{
    if (!clocked_)
        return 0;
    const auto          now   = std::chrono::steady_clock::now();
    const std::uint64_t spent = kNativePlumeSampleEvery * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - markAt_).count());
    markAt_                   = now;
    stats_.timing.phaseNs[phase] += spent;
    stats_.timing.recordingNs += spent;
    return spent;
}

void NativePlumeExecutor::AddExact(NativePlumePhase phase, std::uint64_t nanoseconds) noexcept
{
    stats_.timing.phaseNs[phase] += nanoseconds;
    stats_.timing.recordingNs += nanoseconds;
    if (clocked_)
        markAt_ += std::chrono::nanoseconds(nanoseconds);
}

std::uint64_t NativePlumeExecutor::WaitTimeline(std::uint64_t value, std::chrono::steady_clock::time_point deadline)
{
    if (!timing_)
        return timeline_->Wait(value, deadline);
    const StageScope scope(*this, NativePlumeStage::Wait);
    const auto       start = std::chrono::steady_clock::now();
    const auto       done  = timeline_->Wait(value, deadline);
    stats_.timing.fenceWaitNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    return done;
}

std::unique_ptr<NativePlumeFrameRecorder> NativePlumeExecutor::AcquireRecorder()
{
    std::unique_ptr<NativePlumeFrameRecorder> recorder;
    if (!freeRecorders_.empty())
    {
        recorder = std::move(freeRecorders_.back());
        freeRecorders_.pop_back();
    }
    else
    {
        auto list = queue_->createCommandList();
        if (!list || !NativePlumeListUsable(*list))
            return nullptr;
        recorder = std::make_unique<NativePlumeFrameRecorder>(*resources_, std::move(list));
        ++stats_.recordersCreated;
    }
    recorder->SetCallCounts(counts_);
    recorder->SetBindSkips(timing_ ? &stats_.timing.bindSkips : nullptr);
    recorder->SetFramebufferDedupe(options_.framebufferDedupe);
    return recorder;
}

void NativePlumeExecutor::Complete(Pending& entry, bool success, std::string error)
{
    if (!entry.value || !entry.frame)
        return;
    auto completion  = std::move(entry.completion);
    entry.completion = nullptr;
    ++stats_.framesRetired;
    NativePlumeFrameOutcome outcome;
    // Read before the output is offered, so a frame whose readback failed is never displayed.
    // A lost frame keeps its buffer for Shutdown.
    if (success && entry.rawOutput.buffer && !ReadRawOutput(entry, outcome, error))
        success = false;
    std::uint64_t token = 0;
    if (auto* const slot = std::exchange(entry.output, nullptr))
    {
        slot->pending = false;
        if (success && !PublishOutput(*slot, entry.value, token, error))
            success = false;
    }
    if (success && !entry.prefix)
        ReplaceRetained(entry);
    if (completion)
    {
        outcome.success        = success;
        outcome.error          = std::move(error);
        outcome.value          = entry.value;
        outcome.presenterToken = token;
        if (!success)
        {
            outcome.rawOutput.clear();
            outcome.resolvedOutput.clear();
            outcome.rawRowPitch = 0;
        }
        const CallbackScope scope(inCallback_);
        completion(outcome);
    }
}

bool NativePlumeExecutor::PublishOutput(OutputSlot& slot, std::uint64_t value, std::uint64_t& token, std::string& error)
{
    std::shared_ptr<NativeOutputLease> lease;
    // The slot is the presenter's from the call; only a normal return that
    // refused the offer gives it back.
    slot.unproven = true;
    try
    {
        const CallbackScope scope(inCallback_);
        lease = publisher_(slot.texture.get(), NativeOutputCompletion{ timeline_.get(), value, NativeOutputKind::PlumeTexture });
    }
    catch (...)
    {
        error = "native plume output publisher threw; its texture is not reused";
        return false;
    }
    slot.unproven = false;
    if (!lease || !lease->Token())
    {
        ++stats_.outputsRejected;
        error = "title presentation rejected the completed native GPU output";
        return false;
    }
    token      = lease->Token();
    slot.lease = std::move(lease);
    ++stats_.outputsPublished;
    return true;
}

void NativePlumeExecutor::Lose(const char* why)
{
    if (lost_)
        return;
    lost_ = true;
    // The chunks are never reused: the GPU may still read them.
    if (residency_)
        residency_->DetachAll();
    if (indexResidency_)
        indexResidency_->DetachAll();
    for (auto& entry : inFlight_)
        Complete(entry, false, why);
}

bool NativePlumeExecutor::Observe()
{
    if (released_)
        return lost_;
    if (!lost_ && (device_.isDeviceLost() || resources_->Lost() || timeline_->Completed() == kNativeGpuTimelineLost))
        Lose(kLostText);
    return lost_;
}

NativePlumeRetired NativePlumeExecutor::Retire(bool wait, std::chrono::steady_clock::time_point deadline)
{
    NativePlumeRetired result;
    if (inCallback_)
        return result;
    if (released_)
    {
        result.lost = leaked_;
        return result;
    }
    const StageScope retireScope(*this, NativePlumeStage::Retire);
    if (Observe())
    {
        result.lost = true;
        return result;
    }
    std::uint64_t done = 0;
    while (!inFlight_.empty())
    {
        const auto value = inFlight_.front().value;
        done             = timeline_->Completed();
        if (done != kNativeGpuTimelineLost && done < value && wait)
            done = WaitTimeline(value, deadline);
        if (done == kNativeGpuTimelineLost)
        {
            Lose(kLostText);
            result.lost = true;
            return result;
        }
        if (done < value)
        {
            result.timedOut = wait;
            break;
        }
        Pending entry = std::move(inFlight_.front());
        inFlight_.pop_front();
        freeRecorders_.push_back(std::move(entry.recorder));
        entry.held.clear();
        ++result.retired;
        resources_->Reclaim(done);
        Complete(entry, true, {});
        wait = false;
    }
    return result;
}

bool NativePlumeExecutor::Drain(std::chrono::steady_clock::time_point deadline)
{
    if (inCallback_)
        return false;
    if (released_)
        return !leaked_;
    if (Observe())
        return false;
    while (!inFlight_.empty())
    {
        const auto result = Retire(true, deadline);
        if (result.lost || result.timedOut || !result.retired)
            return false;
    }
    return true;
}

void NativePlumeExecutor::Discard(Recording& recording) noexcept
{
    if (recording.recorder)
    {
        if (recording.open)
            recording.recorder->End();
        recording.open = false;
        recording.recorder->ResetLayoutCache();
        freeRecorders_.push_back(std::move(recording.recorder));
    }
    // A queued list of this frame, or of the chain's packets, still uses these textures: they wait for it
    // and are destroyed rather than pooled, since their tracked layouts are wrong.
    const bool queued = !inFlight_.empty() && ((recording.lastValue && inFlight_.back().value == recording.lastValue) || recording.fromChain);
    recording.retain.clear();
    if (queued)
    {
        auto& entry = inFlight_.back();
        HandOver(recording, entry);
    }
    else
    {
        recording.textures.clear();
        recording.frameTextures.clear();
        recording.staged.clear();
        recording.spent.clear();
        recording.snapshots.clear();
        recording.readbacks.clear();
        recording.rawOutput = {};
    }
    if (recording.output && recording.outputTouched)
        recording.output->texture.reset();
    resources_->AbandonBatch();
    DiscardStore(recording);
}

RenderTexture* NativePlumeExecutor::Take(const NativeTextureDesc& desc, Recording& recording, std::string& error, bool* fresh)
{
    ++stats_.texturesTaken;
    auto taken = resources_->TakeTexture(desc, recording.completed);
    if (!taken.texture)
    {
        error = taken.refusal ? CannotCreate(taken.refusal) : std::string("native plume texture creation failed");
        return nullptr;
    }
    if (fresh)
        *fresh = taken.fresh;
    recording.textures.push_back({ desc, std::move(taken.texture), taken.bytes });
    return recording.textures.back().texture.get();
}

NativePlumeExecutor::Shared NativePlumeExecutor::TakeShared(const NativeTextureDesc& desc, Recording& recording, std::string& error)
{
    ++stats_.texturesTaken;
    auto taken = resources_->TakeTexture(desc, recording.completed);
    if (!taken.texture)
    {
        error = taken.refusal ? CannotCreate(taken.refusal) : std::string("native plume texture creation failed");
        return nullptr;
    }
    return std::make_shared<SharedTexture>(SharedTexture{ desc, std::move(taken.texture), taken.bytes });
}

std::optional<NativePlumeExecutor::HeldTexture> NativePlumeExecutor::ReleaseShared(Shared& owner, std::uint64_t value) noexcept
{
    std::optional<HeldTexture> refused;
    if (owner && owner.use_count() == 1 && owner->texture)
        if (!resources_->ReturnTexture(owner->desc, owner->texture, value, owner->bytes))
            refused.emplace(HeldTexture{ owner->desc, std::move(owner->texture), owner->bytes });
    owner.reset();
    return refused;
}

void NativePlumeExecutor::ReleaseLate(Shared& owner) noexcept
{
    if (!owner)
        return;
    auto refused = ReleaseShared(owner, timeline_->Submitted());
    if (!refused)
        return;
    if (inFlight_.empty())
        return;
    try
    {
        inFlight_.back().held.push_back(std::move(*refused));
    }
    catch (...)
    {
        refused->texture.release();
    }
}

void NativePlumeExecutor::LeakShared(Shared& owner) noexcept
{
    if (owner)
        owner->texture.release();
}

std::size_t NativePlumeExecutor::HeldUploadBuffers() const noexcept
{
    std::size_t count = 0;
    for (const auto& pending : inFlight_)
        count += pending.buffers.size();
    return count;
}

const RenderTexture* NativePlumeExecutor::RetainedTexture(std::uint64_t key) const noexcept
{
    const auto found = retained_.find(key);
    return found != retained_.end() && found->second ? found->second->texture.get() : nullptr;
}

void NativePlumeExecutor::ReplaceRetained(Pending& entry) noexcept
{
    auto earlier = std::move(retained_);
    retained_    = std::move(entry.retain);
    entry.retain.clear();
    for (auto& [key, owner] : earlier)
        ReleaseLate(owner);
}

void NativePlumeExecutor::PrepareRetention(Recording& recording)
{
    recording.retain.reserve(recording.frameTextures.size());
    recording.ForEachDeclared([&](const NativeRenderFrameTexture& texture)
                              {
                                  if (!texture.persistentKey)
                                      return;
                                  const auto found = recording.frameTextures.find(texture.id);
                                  if (found != recording.frameTextures.end() && found->second.owner && found->second.owner->texture)
                                      recording.retain[texture.persistentKey] = found->second.owner;
                              });
}

void NativePlumeExecutor::HandOver(Recording& recording, Pending& entry) noexcept
{
    auto&      held    = entry.held;
    auto&      buffers = entry.buffers;
    const auto sink    = [&](Shared& owner)
    {
        if (owner && owner.use_count() == 1 && owner->texture)
            held.push_back(HeldTexture{ owner->desc, std::move(owner->texture), owner->bytes });
        owner.reset();
    };
    try
    {
        held.reserve(held.size() + recording.textures.size() + recording.frameTextures.size() + recording.staged.size() + recording.spent.size());
        buffers.reserve(buffers.size() + recording.snapshots.size() + 1);
        entry.readbacks.reserve(entry.readbacks.size() + recording.readbacks.size());
    }
    catch (...)
    {
        for (auto& texture : recording.textures)
            texture.texture.release();
        for (auto& [id, texture] : recording.frameTextures)
            LeakShared(texture.owner);
        for (auto& staged : recording.staged)
            LeakShared(staged.owner);
        for (auto& owner : recording.spent)
            LeakShared(owner);
        for (auto& snapshot : recording.snapshots)
            snapshot.buffer.release();
        for (auto& [id, handle] : recording.readbacks)
            handle->Close(false);
        recording.rawOutput.buffer.release();
        recording.readbacks.clear();
        recording.textures.clear();
        recording.frameTextures.clear();
        recording.staged.clear();
        recording.spent.clear();
        recording.snapshots.clear();
        return;
    }
    for (auto& texture : recording.textures)
        held.push_back(std::move(texture));
    for (auto& [id, texture] : recording.frameTextures)
        sink(texture.owner);
    for (auto& staged : recording.staged)
        sink(staged.owner);
    for (auto& owner : recording.spent)
        sink(owner);
    for (auto& snapshot : recording.snapshots)
        if (snapshot.buffer)
            buffers.push_back(std::move(snapshot.buffer));
    recording.textures.clear();
    recording.frameTextures.clear();
    recording.staged.clear();
    recording.spent.clear();
    recording.snapshots.clear();
    if (recording.rawOutput.buffer)
        buffers.push_back(std::move(recording.rawOutput.buffer));
    for (auto& [id, handle] : recording.readbacks)
        entry.readbacks.push_back(std::move(handle));
    recording.readbacks.clear();
}

void NativePlumeExecutor::RestoreChain(Recording& recording)
{
    auto& chain             = *chain_;
    recording.fromChain     = chain.passCount != 0;
    recording.chainDeclared = &chain.declared;
    recording.textures      = std::move(chain.textures);
    recording.current       = std::move(chain.current);
    recording.parked        = std::move(chain.parked);
    recording.depths        = std::move(chain.depths);
    recording.frameTextures = std::move(chain.frameTextures);
    chain.textures.clear();
    chain.parked.clear();
    chain.depths.clear();
    chain.frameTextures.clear();
    chain.current = {};
    // A target belongs to the batch that made it; none of this one has.
    recording.current.targetBatch = 0;
    for (auto& set : recording.parked)
        set.targetBatch = 0;
}

void NativePlumeExecutor::PrepareAttachmentCache(const NativeRenderFrame& frame, Recording& recording)
{
    recording.caching = false;

    struct Key
    {
        NativeRenderFramePass::Target target;
        bool                          presented;
    };

    std::vector<Key> colors;
    const auto       add = [&](const NativeRenderFramePass::Target& target, bool presented)
    {
        if (std::none_of(colors.begin(), colors.end(), [&](const Key& key)
                         {
                             return key.presented == presented && SameShape(key.target, target);
                         }))
            colors.push_back({ target, presented });
    };
    if (chain_)
    {
        if (recording.current.valid)
            add(recording.current.key, recording.current.presented);
        for (const auto& set : recording.parked)
            add(set.key, set.presented);
    }
    for (const auto& pass : frame.passes)
        add(GetNativeRenderFrameTarget(pass), frame.identityAttachments && pass.presented);
    if (!frame.retainOnly)
    {
        NativeRenderFramePass::Target output;
        output.width       = kOutputWidth;
        output.height      = kOutputHeight;
        output.sampleCount = 1;
        add(output, false);
    }
    const bool       outputs = frame.returnGpuOutput || std::any_of(outputs_.begin(), outputs_.end(), [](const auto& slot)
                                                                    {
                                                                  return bool(slot.texture);
                                                                    });
    std::vector<Key> depths;
    for (const auto& key : colors)
    {
        if (std::none_of(depths.begin(), depths.end(), [&](const Key& depth)
                         {
                             return depth.presented == key.presented && depth.target.width == key.target.width && depth.target.height == key.target.height && depth.target.sampleCount == key.target.sampleCount;
                         }))
            depths.push_back(key);
    }
    const bool bounded = colors.size() * kColorSlots + depths.size() + (outputs ? outputs_.size() : 0) <= NativeRenderBatchCommands;
    recording.caching  = bounded;
    if (!bounded)
    {
        recording.parked.clear();
    }
}

void NativePlumeExecutor::PrepareChain(Recording& recording)
{
    // Everything that can throw is done before the packet is submitted.
    auto&       chain = *chain_;
    const auto& frame = *recording.frame;
    chain.declared.reserve(chain.declared.size() + frame.textures.size());
    for (const auto& texture : frame.textures)
        if (std::none_of(chain.declared.begin(), chain.declared.end(), [&](const auto& prior)
                         {
                             return prior.id == texture.id;
                         }))
            chain.declared.push_back(texture);
    for (const auto& surface : frame.surfaces)
        if (!surface.width)
            chain.surfaceKeys.emplace(surface.textureId, surface.key);
    chain.passCount += frame.passes.size();
}

const char* NativePlumeExecutor::ChainSurfaceRefusal(const NativeRenderFrame& frame) const
{
    if (!chain_)
        return nullptr;
    for (const auto& surface : frame.surfaces)
    {
        if (surface.width)
            continue;
        const auto prior = chain_->surfaceKeys.find(surface.textureId);
        if (prior != chain_->surfaceKeys.end() && prior->second != surface.key)
            return "one texture under two surface keys";
    }
    return nullptr;
}

void NativePlumeExecutor::KeepChain(Recording& recording) noexcept
{
    auto& chain         = *chain_;
    chain.textures      = std::move(recording.textures);
    chain.current       = std::move(recording.current);
    chain.parked        = std::move(recording.parked);
    chain.depths        = std::move(recording.depths);
    chain.frameTextures = std::move(recording.frameTextures);
    recording.textures.clear();
    recording.parked.clear();
    recording.depths.clear();
    recording.frameTextures.clear();
    recording.current = {};
}

void NativePlumeExecutor::AbandonChain() noexcept
{
    if (!chain_)
        return;
    // Its queued packets may still use what it kept: hold it for the newest.
    Recording leftover;
    leftover.textures      = std::move(chain_->textures);
    leftover.frameTextures = std::move(chain_->frameTextures);
    chain_.reset();
    if (!inFlight_.empty())
    {
        auto& entry = inFlight_.back();
        HandOver(leftover, entry);
    }
}

RenderTexture* NativePlumeExecutor::TakeDepth(const NativeRenderFramePass::Target& target, bool presented, Recording& recording, std::string& error)
{
    if (!limits_.depth24Stencil8)
    {
        error = Cannot("24-bit depth and stencil");
        return nullptr;
    }
    for (const auto& image : recording.depths)
        if (image->width == target.width && image->height == target.height && image->sampleCount == target.sampleCount && image->presented == presented)
        {
            recording.depthTaken = image.get();
            return image->texture;
        }
    recording.depths.reserve(recording.depths.size() + 1);
    NativeTextureDesc desc;
    desc.width          = target.width;
    desc.height         = target.height;
    desc.sampleCount    = target.sampleCount;
    desc.format         = NativeTextureFormat::Depth24Stencil8;
    desc.usage          = kNativeTextureDepthTarget;
    desc.initialUse     = NativeTextureInitialUse::DepthTarget;
    auto* const texture = Take(desc, recording, error);
    if (!texture)
        return nullptr;
    auto image           = std::make_unique<Recording::DepthImage>();
    image->texture       = texture;
    image->width         = target.width;
    image->height        = target.height;
    image->sampleCount   = target.sampleCount;
    image->presented     = presented;
    recording.depthTaken = image.get();
    recording.depths.push_back(std::move(image));
    return texture;
}

bool NativePlumeExecutor::AddTarget(Recording& recording, std::string& error)
{
    auto&                 set = recording.current;
    NativePlumeTargetDesc desc;
    desc.colorCount  = set.colorCount;
    desc.color       = set.color;
    desc.depth       = set.depth;
    const auto added = resources_->AddTarget(desc);
    if (added.id == kNativeRecordNone)
    {
        error = added.refusal ? CannotCreate(added.refusal) : std::string("native plume target creation failed");
        return false;
    }
    set.id          = added.id;
    set.targetBatch = recording.batchSerial;
    return true;
}

bool NativePlumeExecutor::EnsureTarget(Recording& recording, std::string& error)
{
    return recording.current.targetBatch == recording.batchSerial || AddTarget(recording, error);
}

bool NativePlumeExecutor::PrepareAttachments(const NativeRenderFramePass::Target& target, bool presented, bool preserve, bool needsDepth, Recording& recording, std::string& error)
{
    auto& current = recording.current;
    if (preserve)
    {
        if (!current.valid)
        {
            error = Cannot("preserved attachments without an earlier pass");
            return false;
        }
        if (!(current.key == target))
        {
            error = Cannot("preserved attachments of another target");
            return false;
        }
        if (needsDepth && !current.depth)
        {
            if (!(current.depth = TakeDepth(target, current.presented, recording, error)) || !AddTarget(recording, error))
                return false;
            current.depthImage = recording.depthTaken;
        }
        return true;
    }
    const auto matches = [&](const Recording::Attachments& set)
    {
        return set.valid && set.presented == presented && SameShape(set.key, target);
    };
    if (!matches(current))
    {
        if (current.valid)
        {
            if (recording.caching)
                recording.parked.push_back(std::move(current));
            current = Recording::Attachments{};
        }
        const auto found = std::find_if(recording.parked.begin(), recording.parked.end(), matches);
        if (found != recording.parked.end())
        {
            current = std::move(*found);
            recording.parked.erase(found);
        }
    }
    if (current.valid)
    {
        current.key = target;
        if (needsDepth && !current.depth)
        {
            if (!(current.depth = TakeDepth(target, current.presented, recording, error)))
                return false;
            current.depthImage = recording.depthTaken;
            if (!AddTarget(recording, error))
                return false;
        }
        if (current.depthImage)
            current.depthImage->init = false;
        return true;
    }
    Recording::Attachments fresh;
    fresh.valid      = true;
    fresh.presented  = presented;
    fresh.key        = target;
    fresh.colorCount = kColorSlots;
    for (std::uint32_t slot = 0; slot < kColorSlots; ++slot)
        if (!(fresh.color[slot] = Take(SlotDesc(target, slot), recording, error)))
            return false;
    if (needsDepth)
    {
        if (!(fresh.depth = TakeDepth(target, presented, recording, error)))
            return false;
        fresh.depthImage = recording.depthTaken;
    }
    if (fresh.depthImage)
        fresh.depthImage->init = false;
    current = fresh;
    return AddTarget(recording, error);
}

bool NativePlumeExecutor::ResumeAttachments(const NativeRenderFramePass::Target& target, bool presented, Recording& recording, std::string& error)
{
    // The assembler resumes only attachments this chain recorded; a missing one
    // is a refusal, never a silently fresh target.
    if (!presented || !recording.caching)
    {
        error = "native resume requires identity attachment caching";
        return false;
    }
    auto&      current = recording.current;
    const auto matches = [&](const Recording::Attachments& set)
    {
        return set.valid && set.presented == presented && SameShape(set.key, target);
    };
    if (!matches(current))
    {
        const auto found = std::find_if(recording.parked.begin(), recording.parked.end(), matches);
        if (found == recording.parked.end())
        {
            error = "native resume found no presented attachments";
            return false;
        }
        auto set = std::move(*found);
        recording.parked.erase(found);
        if (current.valid)
            recording.parked.push_back(std::move(current));
        current = std::move(set);
    }
    current.key = target;
    return true;
}

bool NativePlumeExecutor::RecordClearPass(const NativeRenderFramePass& pass, bool preserve, Recording& recording, std::string& error)
{
    const StageScope clearing(*this, NativePlumeStage::Clears);
    const auto       target = GetNativeRenderFrameTarget(pass);
    if (preserve && pass.clears.empty())
        return true;
    if (!ReserveCommands(recording, std::max<std::size_t>(pass.clears.size(), 1), error))
        return false;

    const bool needsDepth = std::any_of(pass.clears.begin(), pass.clears.end(), [](const auto& clear)
                                        {
                                            return clear.depth || clear.stencil;
                                        });
    const bool presented  = recording.frame->identityAttachments && pass.presented;
    if (!PrepareAttachments(target, presented, preserve, needsDepth, recording, error) || !EnsureTarget(recording, error))
        return false;

    auto&      current  = recording.current;
    auto&      recorder = *recording.recorder;
    const bool depth    = current.depth != nullptr;
    recorder.Transition(current.id, true, depth);
    recorder.BindTarget(current.id, depth);
    const NativeDrawReplayScissor full{ 0, 0, static_cast<std::int32_t>(target.width), static_cast<std::int32_t>(target.height) };
    if (!preserve)
    {
        NativeRenderFramePass::Clear zero;
        zero.rectangle    = full;
        zero.color        = true;
        zero.colorTargets = 0xFF;
        recorder.Clear(current.id, zero);
    }
    if (needsDepth && !current.depthImage->init)
    {
        NativeRenderFramePass::Clear depthInit;
        depthInit.rectangle = full;
        depthInit.depth     = true;
        depthInit.stencil   = true;
        recorder.Clear(current.id, depthInit);
        current.depthImage->init = true;
    }
    for (const auto& clear : pass.clears)
        recorder.Clear(current.id, clear);
    return true;
}

bool NativePlumeExecutor::SaveColorBits(std::uint32_t sourcePass, Recording& recording, std::string& error)
{
    const auto& current = recording.current;
    const auto  format  = NativeRenderFrameSlotFormat(current.key, 0);
    if (current.key.sampleCount != 1 || (format != NativeDrawReplayTargetFormat::Rgba8 && format != NativeDrawReplayTargetFormat::Rg16Snorm))
    {
        error = "native color alias requires a single-sample 32-bit color format";
        return false;
    }
    const auto                          desc = SlotDesc(current.key, 0);
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       bytes = 0;
    if (const char* refusal = NativeTextureFootprints(desc, 0, 1, 0, footprints, bytes))
    {
        error = Cannot(refusal);
        return false;
    }
    if (!ReserveCommands(recording, 1, error))
        return false;
    auto created = CreateNativePlumeBuffer(device_, NativeBufferDesc{ bytes, kNativeBufferCopySource | kNativeBufferCopyDest, NativeBufferMemory::DeviceLocal });
    if (!created.object || !BufferUsable(*created.object))
    {
        error = "could not allocate native color alias bytes";
        return false;
    }
    recording.snapshots.push_back({ sourcePass, std::move(created.object), bytes });
    auto* const buffer = recording.snapshots.back().buffer.get();

    // Slot 0 is the pass's colour as the raw executor reads it; the buffer keeps the raw words.
    auto&                   recorder = *recording.recorder;
    NativePlumeCopyRecorder copies(recorder.CommandList());
    const NativeTextureRef  color{ recording.current.color[0] };
    copies.TransitionBuffer({ buffer }, NativeBufferUse::CopySource, NativeBufferUse::CopyDestination);
    copies.TransitionTexture(color, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
    NativeBufferTextureCopy copy;
    copy.texture = color;
    copy.buffer  = { buffer };
    copy.layout  = footprints[0].layout;
    copies.CopyTextureToBuffer(copy);
    copies.TransitionTexture(color, NativeTextureUse::CopySource, NativeTextureUse::ColorTarget);
    copies.TransitionBuffer({ buffer }, NativeBufferUse::CopyDestination, NativeBufferUse::CopySource);
    return true;
}

bool NativePlumeExecutor::RestoreColorBits(std::uint32_t sourcePass, Recording& recording, std::string& error)
{
    const auto& current = recording.current;
    const auto  format  = NativeRenderFrameSlotFormat(current.key, 0);
    if (current.key.sampleCount != 1 || (format != NativeDrawReplayTargetFormat::Rgba8 && format != NativeDrawReplayTargetFormat::Rg16Snorm))
    {
        error = "native color alias requires a single-sample 32-bit color format";
        return false;
    }
    const auto                          desc = SlotDesc(current.key, 0);
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       bytes = 0;
    if (const char* refusal = NativeTextureFootprints(desc, 0, 1, 0, footprints, bytes))
    {
        error = Cannot(refusal);
        return false;
    }
    const auto snapshot = std::find_if(recording.snapshots.begin(), recording.snapshots.end(), [&](const auto& saved)
                                       {
                                           return saved.sourcePass == sourcePass;
                                       });
    if (snapshot == recording.snapshots.end())
    {
        error = "native color alias has no complete saved bytes";
        return false;
    }
    if (!ReserveCommands(recording, 1, error))
        return false;
    auto&                   recorder = *recording.recorder;
    NativePlumeCopyRecorder copies(recorder.CommandList());
    const NativeTextureRef  color{ recording.current.color[0] };
    copies.TransitionBuffer({ snapshot->buffer.get() }, NativeBufferUse::CopySource, NativeBufferUse::CopySource);
    copies.TransitionTexture(color, NativeTextureUse::ColorTarget, NativeTextureUse::CopyDestination);
    NativeBufferTextureCopy copy;
    copy.texture = color;
    copy.buffer  = { snapshot->buffer.get() };
    copy.layout  = footprints[0].layout;
    copies.CopyBufferToTexture(copy);
    copies.TransitionTexture(color, NativeTextureUse::CopyDestination, NativeTextureUse::ColorTarget);
    return true;
}

bool NativePlumeExecutor::RecordColorSourcePass(const NativeRenderFramePass& pass, Recording& recording, std::string& error)
{
    // The raw order: an initializing clear of every slot, the saved bytes over
    // slot 0, then the pass's own clears as a preserving pass.
    NativeRenderFramePass initialize;
    initialize.target    = GetNativeRenderFrameTarget(pass);
    initialize.presented = pass.presented;
    if (!RecordClearPass(initialize, false, recording, error) || !RestoreColorBits(pass.colorSourcePass, recording, error))
        return false;
    return pass.clears.empty() || RecordClearPass(pass, true, recording, error);
}

bool NativePlumeExecutor::RecordDrawPass(const NativeRenderFramePass& pass, Recording& recording, std::string& error)
{
    const bool preserve       = pass.preservePreviousAttachments || pass.resumeAttachments;
    bool       reserved       = false;
    recording.lastBinds.valid = false;
    if (pass.colorSourcePass)
    {
        if (!RecordColorSourcePass(pass, recording, error))
            return false;
    }
    else if (!pass.clears.empty())
    {
        if (!RecordClearPass(pass, preserve, recording, error))
            return false;
    }
    else
    {
        const auto target    = GetNativeRenderFrameTarget(pass);
        const bool presented = recording.frame->identityAttachments && pass.presented;
        // The raw executor clears inside its first draw, so that clear counts for
        // no command of its own; here it is made before the draw and counted with it.
        if ((!preserve && !ReserveCommands(recording, 1, error)) || !PrepareAttachments(target, presented, preserve, false, recording, error) || !EnsureTarget(recording, error))
            return false;
        reserved = !preserve;
        if (!preserve)
        {
            const auto&                  first    = pass.Draw(0);
            auto&                        current  = recording.current;
            auto&                        recorder = *recording.recorder;
            NativeRenderFramePass::Clear clear;
            clear.rectangle    = { 0, 0, static_cast<std::int32_t>(target.width), static_cast<std::int32_t>(target.height) };
            clear.color        = true;
            clear.colorTargets = 0xFF;
            for (std::size_t component = 0; component < 4; ++component)
                clear.colorValue[component] = first.clearColor[component] / 255.0F;
            recorder.Transition(current.id, true, current.depth != nullptr);
            recorder.BindTarget(current.id, false);
            recorder.Clear(current.id, clear);
        }
    }
    for (std::size_t index = 0; index < pass.DrawCount(); ++index)
    {
        const StageScope drawing(*this, NativePlumeStage::Draw);
        if (!RecordDraw(pass, index, index == 0 && reserved, recording, error))
            return false;
    }
    return true;
}

bool NativePlumeExecutor::UploadTexture(const NativeDrawReplayTexture& texture, const NativeDrawReplayTextureBinding* binding, Recording& recording, RenderTexture*& out, NativeTextureDesc& outDesc, std::string& error)
{
    const SlotSource source{ &texture, binding };
    if (const auto id = source.FrameTextureId())
    {
        const auto found = recording.frameTextures.find(id);
        if (found == recording.frameTextures.end() || !found->second.texture)
        {
            error = "native plume draw samples a frame texture that no resolve or import made";
            return false;
        }
        out     = found->second.texture;
        outDesc = found->second.desc;
        if (timing_)
            ++stats_.timing.frameTextureSamples;
        return true;
    }
    const auto  layout      = source.Layout();
    const auto  payloadSize = texture.payloadBytes().size();
    const auto& version     = binding ? binding->textureVersion : texture.textureVersion;

    const auto* stored = StoredVersionOf(texture, binding);
    if (stored)
    {
        if (auto* const found = FindStored(*stored))
        {
            UseStored(recording, stored->get(), *found);
            recording.storePins.push_back(stored->get());
            ++stats_.versionTextureHits;
            if (found->recording == recording.serial)
                ++stats_.textureUploadReuses;
            else
            {
                ++stats_.textureStoreMatches;
                found->recording = recording.serial;
            }
            out     = found->texture.get();
            outDesc = found->desc;
            return true;
        }
        // A list that has not run holds an entry of an expired version at this address:
        // the version is this frame's own upload.
        if (versionTextures_.contains(stored->get()))
            stored = nullptr;
    }

    std::string key;
    {
        const void* owner = version.get();
        AppendRaw(key, owner);
        const void* data = texture.payloadBytes().data();
        AppendRaw(key, data);
        AppendRaw(key, payloadSize);
        AppendRaw(key, layout.width);
        AppendRaw(key, layout.height);
        AppendRaw(key, static_cast<std::uint32_t>(layout.format));
        AppendRaw(key, layout.mipLevels);
        AppendRaw(key, static_cast<std::uint32_t>(layout.dimension));
    }
    if (const auto found = recording.sampled.find(key); !stored && found != recording.sampled.end())
    {
        ++stats_.textureUploadReuses;
        out     = found->second.texture;
        outDesc = found->second.desc;
        return true;
    }

    NativeTextureDesc desc;
    desc.width      = layout.width;
    desc.height     = layout.height;
    desc.arraySize  = layout.dimension == NativeDrawReplayTextureDimension::TextureCube ? 6 : 1;
    desc.mipLevels  = static_cast<std::uint16_t>(layout.mipLevels);
    desc.format     = NativeTextureFormatOf(layout.format);
    desc.usage      = kNativeTextureSampled | kNativeTextureCopyDest;
    desc.initialUse = NativeTextureInitialUse::CopyDestination;
    if (layout.mipLevels != desc.mipLevels)
    {
        error = Cannot("a texture with that many mip levels");
        return false;
    }
    const std::uint32_t                 subresources = static_cast<std::uint32_t>(desc.arraySize) * desc.mipLevels;
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       total = 0;
    if (const char* refusal = NativeTextureFootprints(desc, 0, subresources, 0, footprints, total))
    {
        error = Cannot(refusal);
        return false;
    }
    std::uint64_t packed = 0;
    for (const auto& footprint : footprints)
        packed += static_cast<std::uint64_t>(footprint.rowBytes) * footprint.rows;
    if (packed != payloadSize)
    {
        error = "native plume texture upload footprint does not match the decoded payload";
        return false;
    }
    if (version)
    {
        const auto layouts = version->Subresources();
        if (layouts.size() != footprints.size())
        {
            error = "native plume texture version has incompatible native subresources";
            return false;
        }
        std::size_t sourceOffset = 0;
        for (std::uint32_t index = 0; index < subresources; ++index)
        {
            const auto& part = layouts[index];
            if (part.arraySlice != index / desc.mipLevels || part.mipLevel != index % desc.mipLevels || part.sourceOffset != sourceOffset || part.rowBytes != footprints[index].rowBytes || part.rowCount != footprints[index].rows)
            {
                error = "native plume texture version source layout does not match native footprints";
                return false;
            }
            sourceOffset += part.rowBytes * part.rowCount;
        }
    }

    Mark(kPlumePhaseTextures);
    constexpr std::uint32_t kPlacement = 512;
    const std::uint64_t     size       = total;
    const std::uint32_t     alignment  = kPlacement;
    // A texture the ring cannot hold gets an upload buffer of its own, held until the batch
    // retires, up to the raw executor's bound on a texture's bytes.
    constexpr std::uint64_t kOneOffBound = 64ULL * 1024 * 1024;
    const bool              oneOff       = !FitsEmptyRing(&size, &alignment, 1, resources_->UploadCapacity());
    if (oneOff && payloadSize > kOneOffBound)
    {
        error = Cannot("a texture larger than 64 MiB");
        return false;
    }
    NativeUploadRef range;
    RenderBuffer*   uploadBuffer = nullptr;
    if (oneOff)
    {
        auto created = CreateNativePlumeBuffer(device_, NativeBufferDesc{ size, kNativeBufferCopySource, NativeBufferMemory::Upload });
        if (!created.object || !BufferUsable(*created.object))
        {
            error = "native plume upload buffer creation failed";
            return false;
        }
        uploadBuffer = created.object.get();
        if (timing_)
            ++stats_.timing.uploadBuffersCreated;
        recording.snapshots.push_back({ 0, std::move(created.object), size });
    }
    else if (!AllocateUploads(recording, &size, &alignment, &range, 1, error))
        return false;
    // Allocating can wait, and a completion that runs meanwhile may change what the
    // frame's payloads alias. The payload is read only now, after the last wait.
    const auto payload = texture.payloadBytes();
    if (payload.size() != payloadSize)
    {
        error = "native plume frame changed while it was recorded";
        return false;
    }
    bool                  fresh = false;
    NativePlumeTexturePtr resident;
    RenderTexture*        taken = nullptr;
    if (stored)
    {
        // A lost timeline's value completes everything, so it is never passed to the pool.
        const auto now = timeline_->Completed();
        ++stats_.texturesTaken;
        auto made = resources_->TakeTexture(desc, now == kNativeGpuTimelineLost ? recording.completed : std::max(recording.completed, now));
        if (!made.texture)
        {
            error = made.refusal ? CannotCreate(made.refusal) : std::string("native plume texture creation failed");
            return false;
        }
        fresh    = made.fresh;
        resident = std::move(made.texture);
        taken    = resident.get();
    }
    else if (!(taken = Take(desc, recording, error, &fresh)))
        return false;
    ++stats_.textureUploads;
    if (timing_ && fresh)
        ++stats_.timing.texturesCreated;

    // The whole footprint, padding included, is written so that a texture's
    // bytes do not depend on what the ring held before.
    std::uint8_t* const bytes = oneOff ? static_cast<std::uint8_t*>(uploadBuffer->map()) : resources_->Data(range);
    if (!bytes)
    {
        error = "native plume upload buffer map failed";
        return false;
    }
    const auto fillStart = timing_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::memset(bytes, 0, static_cast<std::size_t>(total));
    std::size_t sourceOffset = 0;
    for (const auto& footprint : footprints)
        for (std::uint32_t row = 0; row < footprint.rows; ++row)
        {
            std::memcpy(bytes + footprint.layout.offset + static_cast<std::size_t>(row) * footprint.layout.rowPitch, payload.data() + sourceOffset, footprint.rowBytes);
            sourceOffset += footprint.rowBytes;
        }
    if (oneOff)
    {
        const bool flushed = uploadBuffer->flushMappedRange(0, size);
        uploadBuffer->unmap();
        if (!flushed)
        {
            error = "native plume upload buffer flush failed";
            return false;
        }
    }
    if (timing_)
    {
        const auto span = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - fillStart).count());
        stats_.timing.textureUploadNs += span;
        AddExact(kPlumePhaseTextureUpload, span);
    }

    auto&                   recorder = *recording.recorder;
    NativePlumeCopyRecorder copies(recorder.CommandList(), [&recorder]
                                   {
                                       recorder.ResetLayoutCache();
                                   });
    const NativeTextureRef  destination{ taken };
    copies.TransitionTexture(destination, NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
    NativeBufferTextureCopy copy;
    copy.texture   = destination;
    copy.buffer    = { oneOff ? uploadBuffer : const_cast<RenderBuffer*>(resources_->Upload(0)) };
    copy.mipLevels = desc.mipLevels;
    for (std::uint32_t index = 0; index < subresources; ++index)
    {
        copy.layout = footprints[index].layout;
        copy.layout.offset += range.offset;
        copy.subresource = index;
        copy.imageWidth  = footprints[index].mipWidth;
        copy.imageHeight = footprints[index].mipHeight;
        copies.CopyBufferToTexture(copy);
    }
    copies.TransitionTexture(destination, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
    if (const char* refusal = copies.Refusal())
    {
        error = Cannot(refusal);
        return false;
    }
    recording.batchDirty = true;
    if (stored)
    {
        const auto* const entryKey = stored->get();
        recording.storeOpen.push_back(entryKey);
        recording.storePins.push_back(entryKey);
        auto& entry     = versionTextures_[entryKey];
        entry.version   = *stored;
        entry.desc      = desc;
        entry.texture   = std::move(resident);
        entry.bytes     = NativePlumeStoreBytes(desc);
        entry.lastValue = 0;
        entry.recording = recording.serial;
        entry.staged = entry.open = true;
        versionTextureBytes_ += entry.bytes;
        ++stats_.versionTextureUploads;
        stats_.versionTextureBytes = versionTextureBytes_;
    }
    else
        recording.sampled.emplace(std::move(key), Recording::CachedTexture{ taken, desc });
    if (timing_)
        stats_.timing.textureUploadBytes += payloadSize;
    out     = taken;
    outDesc = desc;
    return true;
}

NativePlumeExecutor::StoredTexture* NativePlumeExecutor::FindStored(const std::shared_ptr<const NativeDrawReplayTextureVersion>& version) noexcept
{
    const auto found = versionTextures_.find(version.get());
    if (found == versionTextures_.end())
        return nullptr;
    auto& entry = found->second;
    if (!entry.version.expired() && !entry.version.owner_before(version) && !version.owner_before(entry.version))
        return &entry;
    if (!entry.open)
        EvictStored(found);
    return nullptr;
}

void NativePlumeExecutor::UseStored(Recording& recording, const NativeDrawReplayTextureVersion* key, StoredTexture& entry)
{
    // Listed first, so a refusal to grow the list leaves the entry as it was.
    if (!entry.open)
        recording.storeOpen.push_back(key);
    entry.open = true;
}

void NativePlumeExecutor::ReturnStored(StoredTexture& entry) noexcept
{
    if (!entry.texture)
        return;
    if (lost_ || entry.lastValue == kNativeGpuTimelineLost)
    {
        entry.texture.release();
        return;
    }
    if (resources_->ReturnTexture(entry.desc, entry.texture, entry.lastValue, entry.bytes))
        return;
    if (inFlight_.empty())
    {
        entry.texture.reset();
        return;
    }
    try
    {
        inFlight_.back().held.push_back(HeldTexture{ entry.desc, std::move(entry.texture), entry.bytes });
    }
    catch (...)
    {
        entry.texture.release();
    }
}

void NativePlumeExecutor::EvictStored(StoredTextures::iterator found) noexcept
{
    auto& entry = found->second;
    versionTextureBytes_ -= entry.bytes;
    ReturnStored(entry);
    versionTextures_.erase(found);
    ++stats_.versionTextureEvictions;
    stats_.versionTextureBytes = versionTextureBytes_;
}

ResourcePoolStats NativePlumeExecutor::SeamReadbackPoolStats() const noexcept
{
    return readbacks_->pool.Stats();
}

std::uint64_t NativePlumeExecutor::SeamReadbackReturnedBytes() const noexcept
{
    return readbacks_->returns.QueuedBytes();
}

void NativePlumeExecutor::SeamVersionTextureBytes(std::uint64_t bytes) noexcept
{
    versionTextureBytes_ += bytes;
    stats_.versionTextureBytes = versionTextureBytes_;
}

void NativePlumeExecutor::SweepStore() noexcept
{
    for (auto entry = versionTextures_.begin(); entry != versionTextures_.end();)
        if (!entry->second.open && entry->second.version.expired())
            EvictStored(entry++);
        else
            ++entry;
}

void NativePlumeExecutor::PublishStore(Recording& recording, std::uint64_t value) noexcept
{
    for (const auto* key : recording.storeOpen)
        if (const auto found = versionTextures_.find(key); found != versionTextures_.end())
        {
            found->second.open = found->second.staged = false;
            found->second.lastValue                   = value;
        }
    recording.storeOpen.clear();
}

void NativePlumeExecutor::DiscardStore(Recording& recording) noexcept
{
    for (const auto* key : recording.storeOpen)
        if (const auto found = versionTextures_.find(key); found != versionTextures_.end())
        {
            if (found->second.staged)
            {
                versionTextureBytes_ -= found->second.bytes;
                versionTextures_.erase(found);
            }
            else
                found->second.open = false;
        }
    recording.storeOpen.clear();
    recording.storePins.clear();
    stats_.versionTextureBytes = versionTextureBytes_;
}

void NativePlumeExecutor::AttachPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache)
{
    if (!precache || precache_ || shutDown_ || !resources_)
        return;
    precache_ = std::move(precache);
    if (pipelineLog_)
    {
        pipelineLog_->Replay(*precache_);
        pipelineLog_.reset();
    }
    resources_->SetPipelineSource(precache_.get());
    precache_->Start(device_, [this](std::uint32_t textureCount)
                     {
                         return resources_->Layout(textureCount);
                     });
}

void NativePlumeExecutor::DropPipelineMemo() noexcept
{
    pipelineMemo_.clear();
}

void NativePlumeExecutor::RememberPipeline(const std::string& memo, const NativeDrawReplayRecipe& recipe, std::uint32_t id)
{
    if (pipelineMemo_.size() >= kPipelineMemoBound)
        DropPipelineMemo();
    pipelineMemo_.emplace(memo, PipelineMemoEntry{ recipe.sharedVertexShaderDxil, recipe.sharedPixelShaderDxil, id });
}

void NativePlumeExecutor::InitResidency()
{
    if (!options_.vertexResidency)
        return;
    const auto fail = [&]
    {
        ReleaseResidency(true);
        ++stats_.residentInitFailures;
    };
    try
    {
        auto limits    = options_.vertexResidencyLimits;
        limits.batches = 1;
        residency_     = std::make_unique<vertex_residency::VertexResidency>(options_.vertexResidencyExact ? vertex_residency::Mode::Exact : vertex_residency::Mode::Owner, limits);
        residency_->SetGeneration(++residencyGeneration_);
        residentChunks_.resize(residency_->chunkCount());
    }
    catch (const std::exception&)
    {
        fail();
        return;
    }
    for (std::uint32_t index = 0; index < residency_->chunkCount(); ++index)
    {
        auto created = CreateNativePlumeBuffer(device_, NativeBufferDesc{ residency_->limits().chunkBytes, kNativeUploadBufferUsage, NativeBufferMemory::Upload });
        if (!created.object || !BufferUsable(*created.object))
        {
            fail();
            return;
        }
        auto* const mapped = static_cast<std::uint8_t*>(created.object->map());
        if (!mapped)
        {
            fail();
            return;
        }
        residentChunks_[index].buffer = std::move(created.object);
        residentChunks_[index].mapped = mapped;
        resources_->RegisterUpload(1U + index, residentChunks_[index].buffer.get());
    }
    PublishResidency();
}

constexpr std::uint32_t kIndexChunkUploadBase = 1U + vertex_residency::kMaxChunks;

void NativePlumeExecutor::InitIndexResidency()
{
    indexInitFailed_ = false;
    if (!options_.indexResidency)
        return;
    const auto fail = [&]
    {
        ReleaseIndexResidency(true);
        indexInitFailed_ = true;
        ++stats_.residentIndexInitFailures;
    };
    try
    {
        auto limits     = options_.indexResidencyLimits;
        limits.batches  = 1;
        indexResidency_ = std::make_unique<vertex_residency::IndexResidency>(vertex_residency::Mode::Owner, limits);
        indexResidency_->SetGeneration(++indexResidencyGeneration_);
        indexChunks_.resize(indexResidency_->chunkCount());
    }
    catch (const std::exception&)
    {
        fail();
        return;
    }
    for (std::uint32_t index = 0; index < indexResidency_->chunkCount(); ++index)
    {
        auto created = CreateNativePlumeBuffer(device_, NativeBufferDesc{ indexResidency_->limits().chunkBytes, kNativeUploadBufferUsage, NativeBufferMemory::Upload });
        if (!created.object || !BufferUsable(*created.object))
        {
            fail();
            return;
        }
        auto* const mapped = static_cast<std::uint8_t*>(created.object->map());
        if (!mapped)
        {
            fail();
            return;
        }
        indexChunks_[index].buffer = std::move(created.object);
        indexChunks_[index].mapped = mapped;
        resources_->RegisterUpload(kIndexChunkUploadBase + index, indexChunks_[index].buffer.get());
    }
    PublishResidency();
}

void NativePlumeExecutor::ReleaseIndexResidency(bool idle) noexcept
{
    for (std::size_t index = 0; index < indexChunks_.size(); ++index)
    {
        auto& chunk = indexChunks_[index];
        resources_->RegisterUpload(kIndexChunkUploadBase + static_cast<std::uint32_t>(index), nullptr);
        if (!chunk.buffer)
            continue;
        if (idle)
        {
            chunk.buffer->unmap();
            chunk.buffer.reset();
        }
        else
            (void)chunk.buffer.release();
    }
    indexChunks_.clear();
    indexResidency_.reset();
    PublishResidency();
}

void NativePlumeExecutor::ReleaseResidency(bool idle) noexcept
{
    for (std::size_t index = 0; index < residentChunks_.size(); ++index)
    {
        auto& chunk = residentChunks_[index];
        resources_->RegisterUpload(1U + static_cast<std::uint32_t>(index), nullptr);
        if (!chunk.buffer)
            continue;
        if (idle)
        {
            chunk.buffer->unmap();
            chunk.buffer.reset();
        }
        else
            (void)chunk.buffer.release();
    }
    residentChunks_.clear();
    residency_.reset();
    PublishResidency();
}

void NativePlumeExecutor::PublishResidency() noexcept
{
    const auto counters         = residency_ ? residency_->counters() : vertex_residency::Counters{};
    stats_.residentEvictions    = counters.evictions;
    stats_.residentExpiries     = counters.expiries;
    stats_.residentClears       = counters.clears;
    stats_.residentMode         = residency_ ? (options_.vertexResidencyExact ? 2 : 1) : 0;
    stats_.residentBytes        = residency_ ? residency_->FootprintBytes() : 0;
    stats_.residentEntries      = residency_ ? residency_->Entries() : 0;
    stats_.residentPayloadBytes = residency_ ? residency_->PayloadBytes() : 0;
    stats_.residentRetiredBytes = residency_ ? residency_->RetiredBytes() : 0;

    const auto indexCounters         = indexResidency_ ? indexResidency_->counters() : vertex_residency::Counters{};
    stats_.residentIndexEvictions    = indexCounters.evictions;
    stats_.residentIndexExpiries     = indexCounters.expiries;
    stats_.residentIndexClears       = indexCounters.clears;
    stats_.residentIndexBytes        = indexResidency_ ? indexResidency_->FootprintBytes() : 0;
    stats_.residentIndexEntries      = indexResidency_ ? indexResidency_->Entries() : 0;
    stats_.residentIndexPayloadBytes = indexResidency_ ? indexResidency_->PayloadBytes() : 0;
    stats_.residentIndexRetiredBytes = indexResidency_ ? indexResidency_->RetiredBytes() : 0;
}

void NativePlumeExecutor::EndResidencyPacket(bool success, bool swap) noexcept
{
    const auto end = [&](auto& table)
    {
        if (!table)
            return;
        if (success)
            table->EndPacket(lost_ ? kNativeGpuTimelineLost : timeline_->Completed());
        else
            table->FailPacket();
        if (swap)
            table->AdvanceSwap();
    };
    end(residency_);
    end(indexResidency_);
    if (residency_ || indexResidency_)
        PublishResidency();
}

bool NativePlumeExecutor::RecordDraw(const NativeRenderFramePass& pass, std::size_t index, bool reserved, Recording& recording, std::string& error)
{
    StartMarks();

    struct ClockGuard
    {
        NativePlumeExecutor& executor;

        ~ClockGuard()
        {
            executor.StopMarks();
        }
    } const clockGuard{ *this };

    const auto&         recipe       = pass.Draw(index);
    const auto*         admission    = pass.admittedDraws.empty() ? nullptr : pass.admittedDraws[index].get();
    const std::uint32_t textureCount = static_cast<std::uint32_t>(std::popcount(recipe.textureMask));
    if (const char* refusal = NativePlumeDrawRefusal(recipe, limits_))
    {
        error = Cannot(refusal);
        return false;
    }
    if (!reserved && !ReserveCommands(recording, 1, error))
        return false;
    // An upload below may submit the batch, which leaves this draw in a new one
    // that has not counted it.
    const auto serial = recording.batchSerial;
    recording.storePins.clear();
    Mark(kPlumePhaseSetup);

    // Everything that takes ring space comes first, since that is where a batch
    // may end. The textures a draw samples are uploaded into earlier lists or
    // this one, in order before the draw.
    struct Sampled
    {
        RenderTexture*      texture = nullptr;
        NativeTextureDesc   desc;
        NativeTextureFormat format = NativeTextureFormat::Unknown;
    };

    std::array<Sampled, kNativeDrawReplayTextureSlots> sampled;
    for (std::uint32_t slot = 0; slot < textureCount; ++slot)
    {
        if (!UploadTexture(recipe.textures[slot], admission ? &admission->TextureBindings()[slot] : nullptr, recording, sampled[slot].texture, sampled[slot].desc, error))
            return false;
        const auto source = SourceOf(recipe, admission, slot);
        if (source.FrameTextureId() && !FrameTextureView(source.Layout(), sampled[slot].desc, sampled[slot].format))
        {
            error = "native plume draw frame texture reference has incompatible storage";
            return false;
        }
    }
    Mark(kPlumePhaseTextures);

    const std::array<const std::vector<std::uint8_t>*, 3> blocks{ &recipe.vertexConstants, &recipe.pixelConstants, &recipe.sharedConstants };
    std::array<std::uint64_t, 5>                          sizes{};
    std::array<std::uint32_t, 5>                          alignments{};
    const auto                                            measure = [&](std::array<std::uint64_t, 5>& out)
    {
        for (std::size_t block = 0; block < 3; ++block)
            out[block] = AlignUp(blocks[block]->size(), kNativePlumeConstantAlignment);
        out[3] = recipe.vertexBytes().size();
        out[4] = recipe.indexSpan().size() * sizeof(std::uint32_t);
    };
    alignments         = { kNativePlumeConstantAlignment, kNativePlumeConstantAlignment, kNativePlumeConstantAlignment, 16, 16 };
    const auto repeats = [&](std::size_t block)
    {
        const auto& previous = recording.constants[block];
        return previous.source && previous.source->size() == blocks[block]->size() && (blocks[block]->empty() || std::memcmp(previous.source->data(), blocks[block]->data(), blocks[block]->size()) == 0);
    };
    std::array<NativeUploadRef, 5> ranges;
    std::array<bool, 3>            repeated{};
    vertex_residency::Decision     decision, indexDecision;
    std::uint64_t                  planNs        = 0;
    const auto                     abandonVertex = [&]() noexcept
    {
        if (decision.kind == vertex_residency::Decision::Kind::Miss)
            residency_->Abandon(decision);
        decision = {};
    };
    const auto abandonIndex = [&]() noexcept
    {
        if (indexDecision.kind == vertex_residency::Decision::Kind::Miss)
            indexResidency_->Abandon(indexDecision);
        indexDecision = {};
    };
    const auto abandon = [&]() noexcept
    {
        abandonVertex();
        abandonIndex();
    };

    // The residency decision, read from the owner. It is taken before the room is sized, because a
    // span that is resident, or reserved a place in a chunk, needs no ring bytes of its own.
    const auto planResidency = [&]
    {
        if (!residency_)
            return;
        const auto                planStart = clocked_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        vertex_residency::Request request;
        request.owner      = recipe.sharedVertexData ? &recipe.sharedVertexData : nullptr;
        request.length     = recipe.vertexBytes().size();
        request.generation = residencyGeneration_;
        request.batch      = 0;
        request.frameDraw  = true;
        request.frameBatch = true;
        decision           = residency_->Plan(request, [this]
                                              {
                                        return timeline_->Completed();
                                              });
        if (clocked_)
        {
            const auto spent = kNativePlumeSampleEvery * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - planStart).count());
            stats_.timing.uploadSplitNs[1] += spent;
            planNs += spent;
        }
    };

    // The index span's decision, read from the shared payload: its whole span, as little-endian
    // R32_UINT words. A recipe without a shared payload falls back as `owner`.
    const auto planIndexResidency = [&]
    {
        if (!indexResidency_)
            return;
        const auto                     planStart = clocked_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        vertex_residency::IndexRequest request;
        request.owner      = recipe.sharedIndices ? &recipe.sharedIndices : nullptr;
        request.length     = recipe.indexSpan().size() * sizeof(std::uint32_t);
        request.generation = indexResidencyGeneration_;
        request.variant    = vertex_residency::kIndexVariantR32Little;
        request.batch      = 0;
        request.frameDraw  = true;
        request.frameBatch = true;
        indexDecision      = indexResidency_->Plan(request, [this]
                                                   {
                                                  return timeline_->Completed();
                                                   });
        if (clocked_)
        {
            const auto spent = kNativePlumeSampleEvery * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - planStart).count());
            stats_.timing.uploadSplitNs[1] += spent;
            planNs += spent;
        }
    };

    // Everything that can retire a list, run a completion or split the batch happens in this loop and nowhere
    // after it, so each pass re-reads the sizes, repeats, owner bytes and decisions. The loop ends within the
    // lists in flight plus two passes, or refuses by name when the draw cannot fit an empty ring.
    bool planned = false, indexPlanned = false;
    for (;;)
    {
        measure(sizes);
        if (!planned)
        {
            planResidency();
            planned = true;
        }
        if (!indexPlanned)
        {
            planIndexResidency();
            indexPlanned = true;
        }
        // A resident or reserved span takes no ring bytes: raw accepts such a draw however large the span.
        const bool                   inChunk      = decision.kind == vertex_residency::Decision::Kind::Hit || decision.kind == vertex_residency::Decision::Kind::Miss;
        const bool                   inIndexChunk = indexDecision.kind == vertex_residency::Decision::Kind::Hit || indexDecision.kind == vertex_residency::Decision::Kind::Miss;
        std::array<std::uint64_t, 5> ringSizes    = sizes;
        if (inChunk)
            ringSizes[3] = 0;
        if (inIndexChunk)
            ringSizes[4] = 0;
        if (!FitsEmptyRing(ringSizes.data(), alignments.data(), ringSizes.size(), resources_->UploadCapacity()))
        {
            abandon();
            error = Cannot("a draw the upload ring cannot hold");
            return false;
        }
        std::array<std::uint64_t, 5> order{};
        std::array<std::uint32_t, 5> orderAlignment{};
        std::size_t                  count = 0;
        const auto                   add   = [&](std::size_t what)
        {
            order[count]          = ringSizes[what];
            orderAlignment[count] = alignments[what];
            ++count;
        };
        for (std::size_t block = 0; block < 3; ++block)
        {
            repeated[block] = repeats(block);
            if (!repeated[block])
                add(block);
        }
        if (!inChunk)
            add(3);
        if (!inIndexChunk)
            add(4);
        if (resources_->CanAllocate(order.data(), orderAlignment.data(), count))
            break;
        // A hit pinned its chunk in the open batch, which the table cannot undo, so it stays the decision;
        // a miss gives its reservation back. Both are read again once the batch has been split.
        if (decision.kind != vertex_residency::Decision::Kind::Hit)
        {
            abandonVertex();
            planned = false;
        }
        if (indexDecision.kind != vertex_residency::Decision::Kind::Hit)
        {
            abandonIndex();
            indexPlanned = false;
        }
        if (!MakeRoom(recording, error))
            return false;
        if (recording.batchSerial != serial)
        {
            abandon();
            planned = indexPlanned = false;
        }
    }
    const std::uint64_t indexBytes = sizes[4];
    if (recording.batchSerial != serial)
        recording.batchCommands = 1;
    const bool hit       = decision.kind == vertex_residency::Decision::Kind::Hit;
    const bool miss      = decision.kind == vertex_residency::Decision::Kind::Miss;
    const bool indexHit  = indexDecision.kind == vertex_residency::Decision::Kind::Hit;
    const bool indexMiss = indexDecision.kind == vertex_residency::Decision::Kind::Miss;
    const auto take      = [&](std::size_t what)
    {
        const auto range = resources_->Allocate(sizes[what], alignments[what]);
        if (!range)
        {
            abandon();
            error = "native plume upload ring lost the room it had found";
            return false;
        }
        ranges[what] = *range;
        return true;
    };
    for (std::size_t block = 0; block < 3; ++block)
    {
        if (repeated[block])
            ranges[block] = recording.constants[block].range;
        else if (!take(block))
            return false;
    }
    if (hit || miss)
        ranges[3] = { decision.where.offset, decision.length, 1U + decision.where.chunk };
    else if (!take(3))
        return false;
    if (indexHit || indexMiss)
        ranges[4] = { indexDecision.where.offset, indexDecision.length, kIndexChunkUploadBase + indexDecision.where.chunk };
    else if (!take(4))
        return false;
    recording.batchDirty = true;
    auto          lapAt  = clocked_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::uint64_t copyNs = planNs;
    const auto    lap    = [&](std::size_t what)
    {
        if (!clocked_)
            return;
        const auto          now   = std::chrono::steady_clock::now();
        const std::uint64_t spent = kNativePlumeSampleEvery * static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - lapAt).count());
        stats_.timing.uploadSplitNs[what] += spent;
        copyNs += spent;
        lapAt = now;
    };
    for (std::size_t block = 0; block < 3; ++block)
    {
        if (repeated[block])
        {
            if (timing_)
                stats_.timing.constantRepeatPreviousBytes[block] += sizes[block];
            continue;
        }
        auto* const bytes = resources_->Data(ranges[block]);
        if (!blocks[block]->empty())
            std::memcpy(bytes, blocks[block]->data(), blocks[block]->size());
        std::memset(bytes + blocks[block]->size(), 0, static_cast<std::size_t>(sizes[block] - blocks[block]->size()));
    }
    for (std::size_t block = 0; block < 3; ++block)
        recording.constants[block] = { blocks[block], ranges[block] };
    lap(0);
    if (miss)
    {
        // Written into mapped upload memory with no GPU copy, so the chunk's buffer state never changes.
        auto&               chunk = residentChunks_[decision.where.chunk];
        const std::uint64_t atom  = resources_->FlushAtomBytes();
        const std::uint64_t first = decision.where.offset / atom * atom;
        const std::uint64_t end   = std::min<std::uint64_t>(residency_->limits().chunkBytes, AlignUp(decision.where.offset + decision.length, atom));
        std::memcpy(chunk.mapped + decision.where.offset, recipe.vertexBytes().data(), static_cast<std::size_t>(decision.length));
        if (!chunk.buffer->flushMappedRange(first, end - first))
        {
            abandon();
            error = "native plume resident vertex flush failed";
            return false;
        }
        if (!residency_->Commit(decision, 0))
        {
            abandon();
            error = "native plume resident vertex commit failed";
            return false;
        }
    }
    lap(1);
    const auto writeIndices = [&](std::uint8_t* bytes)
    {
        if constexpr (std::endian::native == std::endian::little)
            std::memcpy(bytes, recipe.indexSpan().data(), indexBytes);
        else
            for (std::size_t at = 0; at < recipe.indexSpan().size(); ++at)
            {
                const std::uint32_t value = recipe.indexSpan()[at];
                bytes[at * 4 + 0]         = static_cast<std::uint8_t>(value);
                bytes[at * 4 + 1]         = static_cast<std::uint8_t>(value >> 8);
                bytes[at * 4 + 2]         = static_cast<std::uint8_t>(value >> 16);
                bytes[at * 4 + 3]         = static_cast<std::uint8_t>(value >> 24);
            }
    };

    // A span copied and committed whose draw is never recorded counts as an upload failure, as raw does.
    struct CopiedUnrecorded
    {
        std::uint64_t& failures;
        bool           armed = false;

        ~CopiedUnrecorded()
        {
            if (armed)
                ++failures;
        }
    } copiedUnrecorded{ stats_.residentIndexUploadFailures };

    if (indexMiss)
    {
        auto&               chunk = indexChunks_[indexDecision.where.chunk];
        const std::uint64_t atom  = resources_->FlushAtomBytes();
        const std::uint64_t first = indexDecision.where.offset / atom * atom;
        const std::uint64_t end   = std::min<std::uint64_t>(indexResidency_->limits().chunkBytes, AlignUp(indexDecision.where.offset + indexDecision.length, atom));
        writeIndices(chunk.mapped + indexDecision.where.offset);
        if (!chunk.buffer->flushMappedRange(first, end - first))
        {
            ++stats_.residentIndexUploadFailures;
            abandon();
            error = "native plume resident index flush failed";
            return false;
        }
        if (!indexResidency_->Commit(indexDecision, 0))
        {
            ++stats_.residentIndexUploadFailures;
            abandon();
            error = "native plume resident index commit failed";
            return false;
        }
        copiedUnrecorded.armed = true;
    }
    lap(3);
    if (!hit && !miss && !recipe.vertexBytes().empty())
        std::memcpy(resources_->Data(ranges[3]), recipe.vertexBytes().data(), recipe.vertexBytes().size());
    lap(2);
    if (indexBytes && !indexHit && !indexMiss)
        writeIndices(resources_->Data(ranges[4]));
    lap(3);
    if (timing_)
    {
        stats_.timing.drawUploadNs += copyNs;
        Mark(kPlumePhaseDrawUpload);
        for (std::size_t block = 0; block < 3; ++block)
            stats_.timing.uploadBytes[0] += repeated[block] ? 0 : sizes[block];
        stats_.timing.uploadBytes[1] += hit ? 0 : sizes[3];
        stats_.timing.uploadBytes[2] += indexHit ? 0 : sizes[4];
        if (residency_)
        {
            stats_.timing.residentHits += hit;
            stats_.timing.residentBytesAvoided += hit ? decision.length : 0;
            stats_.timing.residentMisses += miss;
            stats_.timing.residentCopyBytes += miss ? decision.length : 0;
            if (decision.kind == vertex_residency::Decision::Kind::Fallback)
            {
                ++stats_.timing.residentFallbacks;
                ++stats_.timing.residentFallbackReasons[static_cast<std::size_t>(decision.reason)];
            }
        }
    }
    // The draw's textures belong to the batch it is recorded in, which taking ring space may have changed.
    for (const auto* key : recording.storePins)
        if (const auto found = versionTextures_.find(key); found != versionTextures_.end() && !found->second.open)
        {
            recording.storeOpen.push_back(key);
            found->second.open = true;
        }

    const bool drawDepth = recipe.depth.enabled || recipe.stencil.enabled;
    auto&      current   = recording.current;
    auto&      recorder  = *recording.recorder;
    if (drawDepth && !current.depth)
    {
        if (!(current.depth = TakeDepth(current.key, current.presented, recording, error)))
            return false;
        current.depthImage = recording.depthTaken;
        if (!AddTarget(recording, error))
            return false;
    }
    if (!EnsureTarget(recording, error))
        return false;
    recorder.Transition(current.id, true, current.depth != nullptr);
    if (drawDepth && !current.depthImage->init)
    {
        NativeRenderFramePass::Clear init;
        init.rectangle    = { 0, 0, static_cast<std::int32_t>(current.key.width), static_cast<std::int32_t>(current.key.height) };
        init.depth        = true;
        init.stencil      = true;
        init.depthValue   = recipe.depth.initialClear;
        init.stencilValue = 0;
        recorder.BindTarget(current.id, true);
        recorder.Clear(current.id, init);
        current.depthImage->init = true;
    }
    Mark(kPlumePhaseViews);

    NativeDrawPlan plan;
    plan.depth        = drawDepth;
    plan.textureCount = textureCount;
    plan.target       = current.id;
    plan.viewport     = { recipe.viewport.x, recipe.viewport.y, recipe.viewport.width, recipe.viewport.height, recipe.viewport.minDepth, recipe.viewport.maxDepth };
    plan.scissor      = { recipe.scissor.left, recipe.scissor.top, recipe.scissor.right, recipe.scissor.bottom };
    plan.stencilRef   = recipe.stencil.reference;
    plan.vertexStride = recipe.vertexStrideBytes;
    plan.indexCount   = recipe.indexCount;
    plan.vertex       = ranges[3];
    plan.index        = ranges[4];
    for (std::size_t block = 0; block < 3; ++block)
        plan.cbv[block] = ranges[block];

    if (textureCount)
    {
        std::array<NativePlumeTableSlot, kNativeDrawReplayTextureSlots> slots;
        auto&                                                           tableKey = recording.tableKeyScratch;
        tableKey.clear();
        for (std::uint32_t slot = 0; slot < textureCount; ++slot)
        {
            const auto source   = SourceOf(recipe, admission, slot);
            auto&      entry    = slots[slot];
            entry.texture       = sampled[slot].texture;
            entry.desc          = sampled[slot].desc;
            entry.format        = sampled[slot].format;
            entry.cube          = source.Layout().dimension == NativeDrawReplayTextureDimension::TextureCube;
            entry.swizzle       = source.Swizzle();
            const void* texture = entry.texture;
            AppendRaw(tableKey, texture);
            AppendRaw(tableKey, entry.format);
            AppendRaw(tableKey, entry.cube);
            for (const auto lane : entry.swizzle)
                AppendRaw(tableKey, lane);
        }
        auto found = recording.tables.find(tableKey);
        if (found == recording.tables.end())
        {
            const auto added = resources_->AddTable({ slots.data(), textureCount });
            if (added.id == kNativeRecordNone)
            {
                error = added.refusal ? Cannot(added.refusal) : std::string("native plume table creation failed");
                return false;
            }
            if (timing_)
            {
                ++stats_.timing.tableAdds;
                stats_.timing.textureSrvWrites += 2ULL * textureCount;
            }
            found = recording.tables.emplace(std::move(tableKey), added.id).first;
        }
        else if (timing_)
            ++stats_.timing.tableReuses;
        plan.tableId = found->second;
        Mark(kPlumePhaseViews);

        std::array<NativeDrawReplaySampler, kNativeDrawReplayTextureSlots> samplers;
        auto&                                                              samplerKey = recording.samplerKeyScratch;
        samplerKey.clear();
        std::uint32_t integerSlots = 0;
        for (std::uint32_t slot = 0; slot < textureCount; ++slot)
        {
            samplers[slot] = SamplerOf(recipe, admission, slot);
            AppendSampler(samplerKey, samplers[slot]);
            if (NativePlumeSlotIsInteger(slots[slot]))
                integerSlots |= 1U << slot;
        }
        AppendRaw(samplerKey, integerSlots);
        auto foundSamplers = recording.samplerTables.find(samplerKey);
        if (foundSamplers == recording.samplerTables.end())
        {
            if (timing_)
                ++stats_.timing.samplerTableAdds;
            const auto added = resources_->AddSamplerTable({ samplers.data(), textureCount }, integerSlots);
            if (added.id == kNativeRecordNone)
            {
                error = added.refusal ? Cannot(added.refusal) : std::string("native plume sampler table creation failed");
                return false;
            }
            foundSamplers = recording.samplerTables.emplace(std::move(samplerKey), added.id).first;
        }
        else if (timing_)
            ++stats_.timing.samplerTableReuses;
        plan.samplerTableId = foundSamplers->second;
    }
    Mark(kPlumePhaseSamplers);

    auto& memo = recording.pipelineKeyScratch;
    memo.clear();
    {
        const void* vertexData = recipe.vertexShaderBytes().data();
        const void* pixelData  = recipe.pixelShaderBytes().data();
        AppendRaw(memo, vertexData);
        AppendRaw(memo, recipe.vertexShaderBytes().size());
        AppendRaw(memo, pixelData);
        AppendRaw(memo, recipe.pixelShaderBytes().size());
    }
    auto& state = recording.pipelineStateScratch;
    state.clear();
    AppendNativePipelineLookupState(state, recipe, textureCount);
    memo.append(reinterpret_cast<const char*>(state.data()), state.size());
    if (timing_)
        ++stats_.timing.pipelineLookups;
    const bool shared = recipe.sharedVertexShaderDxil && recipe.sharedPixelShaderDxil;
    if (!plume_exec::FindPipeline(recording.pipelines, pipelineMemo_, shared, memo, plan.plumePipeline))
    {
        // The key layout a pipeline key file records (kNativePipelineKeyLayoutVersion).
        const auto    key        = NativePipelineLookupKey(recipe.vertexShaderBytes(), recipe.depthOnly ? std::span<const std::uint8_t>{} : recipe.pixelShaderBytes(), state);
        const auto    built      = timing_ ? resources_->Stats().pipelinesCreated : 0;
        const auto    start      = timing_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::uint64_t describeNs = 0;
        const auto    added      = resources_->AddPipeline(key,
                                                           [&]
                                                           {
                                                       const auto described = timing_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                                       auto       desc      = NativePipelineGuestDesc(recipe, textureCount);
                                                       if (timing_)
                                                           describeNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - described).count());
                                                       return desc;
                                                           });
        if (timing_ && resources_->Stats().pipelinesCreated != built)
        {
            const auto total = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            stats_.timing.pipelineNs += total - std::min(total, describeNs);
            ++stats_.timing.pipelines;
        }
        if (added.id == kNativeRecordNone)
        {
            error = added.refusal ? Cannot(added.refusal) : std::string("native plume pipeline creation failed");
            return false;
        }
        if (shared)
            RememberPipeline(memo, recipe, added.id);
        recording.pipelines.emplace(std::move(memo), added.id);
        plan.plumePipeline = added.id;
    }
    Mark(kPlumePhasePipeline);

    recorder.SetViewport(plan.viewport);
    recorder.SetScissor(plan.scissor);
    recorder.SetLayout(textureCount);
    recorder.SetPipeline(plan);
    recorder.BindTarget(plan.target, drawDepth);
    recorder.SetStencil(plan.stencilRef);
    recorder.SetTopology();
    recorder.SetVertex(plan);
    recorder.SetIndex(plan);
    for (std::uint32_t slot = 0; slot < 3; ++slot)
        recorder.SetConstants(slot, plan.cbv[slot]);
    if (textureCount)
        recorder.SetTables(plan);
    recorder.Draw(plan);
    copiedUnrecorded.armed = false;
    Mark(kPlumePhaseDraw);
    if (timing_ && (indexResidency_ || indexInitFailed_))
    {
        stats_.timing.residentIndexHits += indexHit;
        stats_.timing.residentIndexBytesAvoided += indexHit ? indexDecision.length : 0;
        stats_.timing.residentIndexMisses += indexMiss;
        stats_.timing.residentIndexCopyBytes += indexMiss ? indexDecision.length : 0;
        const bool disabled = !indexResidency_;
        if (disabled || indexDecision.kind == vertex_residency::Decision::Kind::Fallback)
        {
            ++stats_.timing.residentIndexFallbacks;
            ++stats_.timing.residentIndexFallbackReasons[static_cast<std::size_t>(disabled ? vertex_residency::Reason::DisabledAfterInitFailure : indexDecision.reason)];
        }
    }
    if (timing_)
    {
        auto&      last          = recording.lastBinds;
        auto&      counts        = stats_.timing.bindCounts;
        auto&      same          = stats_.timing.bindRepeats;
        const auto viewportEqual = [](const NativeRecordViewport& a, const NativeRecordViewport& b)
        {
            return a.TopLeftX == b.TopLeftX && a.TopLeftY == b.TopLeftY && a.Width == b.Width && a.Height == b.Height && a.MinDepth == b.MinDepth && a.MaxDepth == b.MaxDepth;
        };
        const auto rangeEqual = [](const NativeUploadRef& a, const NativeUploadRef& b)
        {
            return a.offset == b.offset && a.size == b.size && a.buffer == b.buffer;
        };
        const auto&                                   before = last.plan;
        const std::array<bool, kNativePlumeBindKinds> equal{
            viewportEqual(plan.viewport, before.viewport),
            plan.scissor.left == before.scissor.left && plan.scissor.top == before.scissor.top && plan.scissor.right == before.scissor.right && plan.scissor.bottom == before.scissor.bottom,
            plan.textureCount == before.textureCount,
            plan.plumePipeline == before.plumePipeline,
            plan.target == before.target && drawDepth == last.depth,
            plan.stencilRef == before.stencilRef,
            true,
            rangeEqual(plan.vertex, before.vertex) && plan.vertexStride == before.vertexStride,
            rangeEqual(plan.index, before.index),
            rangeEqual(plan.cbv[0], before.cbv[0]),
            rangeEqual(plan.cbv[1], before.cbv[1]),
            rangeEqual(plan.cbv[2], before.cbv[2]),
            plan.tableId == before.tableId,
            plan.samplerTableId == before.samplerTableId,
        };
        for (std::size_t kind = 0; kind < kNativePlumeBindKinds; ++kind)
        {
            ++counts[kind];
            if (last.valid && equal[kind])
                ++same[kind];
        }
        last.valid = true;
        last.plan  = plan;
        last.depth = drawDepth;
    }
    ++stats_.drawsRecorded;
    Mark(kPlumePhaseTail);
    return true;
}

bool NativePlumeExecutor::RecordFrame(const NativeRenderFrame& frame, Recording& recording, std::string& error)
{
    recording.frame    = &frame;
    recording.released = frame.releasedSurfaces;
    if (frame.returnGpuOutput && frame.continuedPrefixPasses)
    {
        const auto* output = recording.Declared(frame.outputTextureId);
        if (!output)
        {
            error = Cannot("a GPU output without a declared texture");
            return false;
        }
        if (output->width != kOutputWidth || output->height != kOutputHeight || output->format != NativeDrawReplayTextureFormat::Rgba8)
        {
            error = Cannot("a GPU output that is not a 1280x720 Rgba8 texture");
            return false;
        }
    }
    for (const auto& pass : frame.passes)
        if (pass.colorSourcePass && std::find(recording.snapshotSources.begin(), recording.snapshotSources.end(), pass.colorSourcePass) == recording.snapshotSources.end())
            recording.snapshotSources.push_back(pass.colorSourcePass);
    if (!ImportFrameTextures(frame, recording, error))
        return false;
    for (std::size_t passIndex = 0; passIndex < frame.passes.size(); ++passIndex)
    {
        const auto& pass      = frame.passes[passIndex];
        const bool  presented = frame.identityAttachments && pass.presented;
        if (pass.resumeAttachments && !ResumeAttachments(GetNativeRenderFrameTarget(pass), presented, recording, error))
            return false;
        const bool preserve = pass.preservePreviousAttachments || pass.resumeAttachments;
        const bool recorded = pass.DrawCount() || pass.colorSourcePass ? RecordDrawPass(pass, recording, error) : RecordClearPass(pass, preserve, recording, error);
        if (!recorded)
            return false;
        for (const auto& resolve : pass.resolves)
        {
            const auto* destination = recording.Declared(resolve.textureId);
            {
                const StageScope resolving(*this, NativePlumeStage::Resolves);
                if (!RecordResolve(resolve, recording, error))
                    return false;
            }
            if (resolve.readback && !RecordResolveReadback(resolve, recording, error))
                return false;
            for (const auto& surface : frame.surfaces)
            {
                if (surface.textureId != resolve.textureId)
                    continue;
                if (surface.width && !RecordSurfaceAssembly(surface, *destination, recording, error))
                    return false;
                if (surface.depthKey && !RecordSurfaceConversion(surface, *destination, recording, error))
                    return false;
            }
        }
        const auto index = static_cast<std::uint32_t>(passIndex + 1);
        if (std::find(recording.snapshotSources.begin(), recording.snapshotSources.end(), index) != recording.snapshotSources.end() && !SaveColorBits(index, recording, error))
            return false;
    }
    if (frame.returnRawOutput && !RecordRawOutput(frame, recording, error))
        return false;
    if (frame.returnGpuOutput && !RecordOutput(frame, recording, error))
        return false;
    return StageAdoptedSurfaces(frame, recording, error);
}

bool NativePlumeExecutor::ReserveCommands(Recording& recording, std::size_t commands, std::string& error)
{
    if (recording.batchCommands && recording.batchCommands + commands > NativeRenderBatchCommands && !SplitBatch(recording, error))
        return false;
    recording.batchCommands += commands;
    recording.batchDirty = true;
    return true;
}

bool NativePlumeExecutor::OpenBatch(Recording& recording, std::string& error)
{
    const auto completed = timeline_->Completed();
    if (completed == kNativeGpuTimelineLost)
    {
        Lose(kLostText);
        error = kLostText;
        return false;
    }
    recording.completed = completed;
    try
    {
        // Retiring a batch returns its list to this vector, which must not throw.
        freeRecorders_.reserve(inFlight_.size() + freeRecorders_.size() + 2);
        resources_->BeginBatch(completed);
        recording.recorder = AcquireRecorder();
        if (!recording.recorder)
        {
            error = "native plume command list creation failed";
            return false;
        }
        recording.recorder->ResetLayoutCache();
        recording.recorder->Begin();
        recording.open = true;
    }
    catch (const std::exception&)
    {
        error = "native plume executor out of memory";
        return false;
    }
    ++recording.batchSerial;
    if (residency_)
        residency_->BeginBatch(0);
    if (indexResidency_)
        indexResidency_->BeginBatch(0);
    recording.constants     = {};
    recording.batchCommands = 0;
    recording.batchDirty    = false;
    recording.tables.clear();
    recording.samplerTables.clear();
    recording.lastBinds.valid = false;
    recording.singleTargets.clear();
    return true;
}

NativePlumeExecutor::Submission NativePlumeExecutor::SubmitBatch(Recording& recording, bool final, NativePlumeFrameCompletion completion, std::string& error)
{
    const StageScope submitScope(*this, NativePlumeStage::Submit);
    // Everything that can throw happens before the submission: after it the GPU
    // may use the list and the textures, so nothing may unwind past that point.
    bool staged = false;
    try
    {
        recording.recorder->End();
        recording.open = false;
        if (!resources_->FlushUploads())
            error = "native plume upload flush failed";
        else
        {
            inFlight_.emplace_back();
            staged = true;
            inFlight_.back().held.reserve(recording.textures.size() + recording.staged.size() + recording.released.size() + recording.frameTextures.size() + recording.spent.size());
            inFlight_.back().buffers.reserve(recording.snapshots.size());
            inFlight_.back().readbacks.reserve(recording.readbacks.size());
            if (final)
            {
                if (!recording.prefix)
                    PrepareRetention(recording);
                PrepareSurfaceCommit(recording);
            }
        }
    }
    catch (const std::exception&)
    {
        error = "native plume executor out of memory";
    }
    if (!error.empty())
    {
        if (staged)
            inFlight_.pop_back();
        AbortSurfaceCommit(recording);
        return Submission::Failed;
    }

    // Past here nothing throws except the timeline, which is treated as a
    // submission of unknown outcome.
    Pending&                          pending = inFlight_.back();
    const RenderCommandList*          list    = recording.recorder->List();
    NativePlumeTimeline::SubmitResult submit;
    bool                              unknown = false;
    try
    {
        submit = timeline_->Submit(&list, 1);
    }
    catch (...)
    {
        unknown = true;
    }
    if (unknown || submit.status != RenderSubmitStatus::SUBMITTED || !submit.value)
    {
        if (unknown || submit.status == RenderSubmitStatus::DEVICE_LOST || timeline_->Completed() == kNativeGpuTimelineLost)
        {
            pending.recorder = std::move(recording.recorder);
            PublishStore(recording, kNativeGpuTimelineLost);
            if (residency_)
                residency_->QuarantineBatch(0);
            if (indexResidency_)
                indexResidency_->QuarantineBatch(0);
            // The retained set's references would free a texture a queued list may use.
            recording.retain.clear();
            HandOver(recording, pending);
            recording.handedOff = true;
            // The list may still write the output texture; it is leaked rather than freed.
            if (recording.output && recording.outputTouched)
                recording.output->texture.release();
            AbortSurfaceCommit(recording);
            Lose(kLostText);
            error = kLostText;
            return Submission::Lost;
        }
        inFlight_.pop_back();
        AbortSurfaceCommit(recording);
        error = "native plume submission failed";
        return Submission::Failed;
    }

    pending.value    = submit.value;
    pending.frame    = final;
    pending.recorder = std::move(recording.recorder);
    resources_->EndBatch(submit.value);
    recording.lastValue = submit.value;
    PublishStore(recording, submit.value);
    if (residency_)
        residency_->SubmitBatch(0, submit.value);
    if (indexResidency_)
        indexResidency_->SubmitBatch(0, submit.value);
    ++stats_.batchesSubmitted;
    if (final)
    {
        pending.completion = std::move(completion);
        for (auto& [id, handle] : recording.readbacks)
        {
            handle->SetValue(submit.value);
            pending.readbacks.push_back(std::move(handle));
        }
        recording.readbacks.clear();
        pending.rawOutput   = std::move(recording.rawOutput);
        recording.rawOutput = {};
        if (recording.output && recording.outputTouched)
        {
            pending.output            = recording.output;
            recording.output->pending = true;
            ++stats_.outputsRecorded;
        }
        pending.prefix = recording.prefix;
        CommitSurfaces(recording, pending, submit.value);
        for (auto& owner : recording.spent)
            if (auto refused = ReleaseShared(owner, submit.value))
                pending.held.push_back(std::move(*refused));
        recording.spent.clear();
        for (auto& snapshot : recording.snapshots)
            if (snapshot.buffer)
                pending.buffers.push_back(std::move(snapshot.buffer));
        recording.snapshots.clear();
        if (!recording.prefix)
        {
            pending.retain = std::move(recording.retain);
            for (auto& texture : recording.textures)
                if (texture.texture && !resources_->ReturnTexture(texture.desc, texture.texture, submit.value, texture.bytes))
                    pending.held.push_back(std::move(texture));
            recording.textures.clear();
            for (auto& [id, texture] : recording.frameTextures)
                if (auto refused = ReleaseShared(texture.owner, submit.value))
                    pending.held.push_back(std::move(*refused));
            recording.frameTextures.clear();
            recording.parked.clear();
        }
        ++stats_.framesSubmitted;
    }
    return Submission::Ok;
}

bool NativePlumeExecutor::SplitBatch(Recording& recording, std::string& error)
{
    ++stats_.batchSplits;
    switch (SubmitBatch(recording, false, {}, error))
    {
        case Submission::Ok:
            break;
        case Submission::Failed:
            return false;
        case Submission::Lost:
            return false;
    }
    const std::size_t cap = options_.maxInFlight;
    while (inFlight_.size() >= cap)
    {
        const auto retired = Retire(true, std::chrono::steady_clock::now() + options_.waitTimeout);
        if (retired.lost)
        {
            error = kLostText;
            return false;
        }
        if (retired.timedOut || !retired.retired)
        {
            error = "native plume frame did not complete";
            return false;
        }
    }
    return OpenBatch(recording, error);
}

bool NativePlumeExecutor::MakeRoom(Recording& recording, std::string& error)
{
    const auto reclaimed = Retire(false, {});
    if (reclaimed.lost)
    {
        error = kLostText;
        return false;
    }
    if (reclaimed.retired)
        return true;
    if (recording.batchDirty)
        return SplitBatch(recording, error);
    if (inFlight_.empty())
    {
        error = Cannot("an upload the ring cannot hold");
        return false;
    }
    ++stats_.roomWaits;
    const auto retired = Retire(true, std::chrono::steady_clock::now() + options_.waitTimeout);
    if (retired.lost)
    {
        error = kLostText;
        return false;
    }
    if (retired.timedOut || !retired.retired)
    {
        error = "native plume frame did not complete";
        return false;
    }
    return true;
}

bool NativePlumeExecutor::AllocateUploads(Recording& recording, const std::uint64_t* sizes, const std::uint32_t* alignments, NativeUploadRef* out, std::size_t count, std::string& error)
{
    for (;;)
    {
        std::size_t taken = 0;
        while (taken < count)
        {
            const auto range = resources_->Allocate(sizes[taken], alignments[taken]);
            if (!range)
                break;
            out[taken++] = *range;
        }
        if (taken == count)
        {
            recording.batchDirty = true;
            return true;
        }
        if (taken)
            recording.batchDirty = true;
        if (!MakeRoom(recording, error))
            return false;
    }
}

bool NativePlumeExecutor::AcquireOutputSlot(OutputSlot*& out, std::string& error)
{
    auto&                 slot          = outputs_[nextOutput_];
    const auto            deadline      = std::chrono::steady_clock::now() + options_.waitTimeout;
    constexpr const char* kUnprovenText = "native GPU output slot has an unproven offer";
    if (slot.unproven)
    {
        error = kUnprovenText;
        return false;
    }
    while (slot.pending)
    {
        const auto retired = Retire(true, deadline);
        if (retired.lost)
        {
            error = kLostText;
            return false;
        }
        if (slot.pending && (retired.timedOut || !retired.retired))
        {
            error = "native output producer did not complete before reuse";
            return false;
        }
    }
    if (slot.unproven)
    {
        error = kUnprovenText;
        return false;
    }
    while (slot.lease && !slot.lease->AwaitReuse(std::chrono::milliseconds(0)))
    {
        if (Retire(false, {}).lost)
        {
            error = kLostText;
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline || slot.lease->DeadlineExpired() || slot.lease->State() == OutputLeaseState::Failed)
        {
            error = "native GPU output consumer copy did not retire";
            return false;
        }
        {
            const StageScope waiting(*this, NativePlumeStage::Wait);
            slot.lease->AwaitRetirement(std::chrono::milliseconds(10));
        }
    }
    slot.lease.reset();
    out = &slot;
    return true;
}

NativePlumeSubmission NativePlumeExecutor::Execute(const NativeRenderFrame& frame, NativePlumeFrameCompletion completion, NativePlumeCancelHook cancelled)
{
    return Run(frame, std::move(completion), false, std::move(cancelled));
}

NativePlumeSubmission NativePlumeExecutor::ExecutePrefix(const NativeRenderFrame& prefix, NativePlumeFrameCompletion completion, NativePlumeCancelHook cancelled)
{
    return Run(prefix, std::move(completion), true, std::move(cancelled));
}

NativePlumeSubmission NativePlumeExecutor::Run(const NativeRenderFrame& frame, NativePlumeFrameCompletion completion, bool prefix, NativePlumeCancelHook cancelled)
{
    NativePlumeSubmission out;
    const auto            fail = [&](std::string error)
    {
        out.error = std::move(error);
        return out;
    };
    if (inCallback_)
        return fail(kReenteredText);
    if (shutDown_)
        return fail("native plume executor shut down");
    if (Observe())
        return fail(kLostText);
    if (precache_)
        precache_->Drain([this](std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& pipeline)
                         {
                             return resources_->AdoptPipeline(key, pipeline);
                         });
    const auto refuse = [&](std::string error)
    {
        AbandonChain();
        return fail(std::move(error));
    };
    const bool tail = !prefix && frame.continuedPrefixPasses != 0;
    if (prefix)
    {
        const bool aliased = std::any_of(frame.passes.begin(), frame.passes.end(), [](const auto& pass)
                                         {
                                             return pass.colorSourcePass != 0;
                                         });
        if (frame.continuedPrefixPasses)
            return refuse("native prefix packet cannot continue a chain");
        if (frame.passes.empty() || aliased || frame.retainOnly || frame.returnResolvedOutput || frame.returnRawOutput || frame.returnGpuOutput || !frame.outputPath.empty() || frame.outputTextureId)
            return refuse("native prefix requires passes without output or color aliasing");
        if (chain_ && chain_->identity != frame.identityAttachments)
            return refuse("native prefix changed its attachment identity");
    }
    else if (chain_)
    {
        if (!tail)
            return refuse("terminal native graph must continue the recorded prefix as a tail");
        if (frame.continuedPrefixPasses != chain_->passCount)
            return refuse("native terminal does not continue this prefix chain");
        if (frame.identityAttachments != chain_->identity)
            return refuse("terminal native graph changed its attachment identity");
    }
    else if (tail)
        return fail("native terminal continues a prefix the renderer does not hold");
    if (!prefix)
        for (const auto& pass : frame.passes)
            for (const auto& resolve : pass.resolves)
                if (resolve.readback)
                {
                    ++stats_.framesRefused;
                    return refuse("terminal native frame cannot return resolve readbacks");
                }
    if (const char* refusal = ChainSurfaceRefusal(frame))
    {
        ++stats_.framesRefused;
        return refuse(Cannot(refusal));
    }

    // The hook is asked once nothing of the frame is recorded: after the waits, and
    // also when a wait ran out, so that a stop that came during it is a stop and
    // not a failure of the frame. Returns true when the call ends here.
    const auto stopRequested = [&]() -> bool
    {
        if (!cancelled)
            return false;
        try
        {
            const CallbackScope scope(inCallback_);
            return cancelled();
        }
        catch (...)
        {
            out.error = "native plume cancel hook threw";
            return true;
        }
    };
    const auto stopped = [&]() -> NativePlumeSubmission
    {
        if (out.error.empty())
        {
            out.cancelled = true;
            return refuse(kNativePlumeCancelledText);
        }
        return refuse(std::move(out.error));
    };

    const std::size_t cap = options_.maxInFlight;
    if (inFlight_.size() >= cap)
    {
        const auto retired = Retire(true, std::chrono::steady_clock::now() + options_.waitTimeout);
        if (retired.lost)
            return refuse(kLostText);
        if (retired.timedOut || inFlight_.size() >= cap)
        {
            if (stopRequested())
                return stopped();
            return refuse("native plume frame did not complete");
        }
    }
    if (Retire(false, {}).lost)
        return refuse(kLostText);

    SweepStore();
    Recording   recording;
    std::string error;
    recording.prefix = prefix;
    recording.serial = ++recordingSerial_;
    if (frame.returnGpuOutput && !AcquireOutputSlot(recording.output, error))
    {
        if (stopRequested())
            return stopped();
        return refuse(std::move(error));
    }
    if (stopRequested())
        return stopped();
    if (recording.output)
        nextOutput_ = (nextOutput_ + 1) % outputs_.size();
    // What a packet that recorded leaves resident stays, and a failed one leaves nothing addressable.
    if (residency_)
        residency_->BeginPacket(timeline_->Completed());
    if (indexResidency_)
        indexResidency_->BeginPacket(timeline_->Completed());

    struct PacketScope
    {
        NativePlumeExecutor& self;
        bool                 success = false, swap = false;

        ~PacketScope()
        {
            self.EndResidencyPacket(success, swap);
        }
    } packet{ *this, false, frame.returnGpuOutput };

    bool                    recorded = false;
    NativePlumeRawReadbacks returned;
    try
    {
        if (prefix && !chain_)
        {
            chain_           = std::make_unique<Chain>();
            chain_->identity = frame.identityAttachments;
        }
        if (chain_)
            RestoreChain(recording);
        {
            const StageScope setup(*this, NativePlumeStage::FrameSetup);
            PrepareAttachmentCache(frame, recording);
            recorded = OpenBatch(recording, error);
        }
        if (recorded)
        {
            const StageScope record(*this, NativePlumeStage::Record);
            recorded = RecordFrame(frame, recording, error);
        }
        if (recorded && prefix)
            PrepareChain(recording);
        if (recorded)
        {
            returned.reserve(recording.readbacks.size());
            for (const auto& [id, handle] : recording.readbacks)
                returned.emplace_back(id, handle);
        }
    }
    catch (const std::exception&)
    {
        error    = "native plume executor out of memory";
        recorded = false;
    }
    if (recorded)
    {
        switch (SubmitBatch(recording, true, std::move(completion), error))
        {
            case Submission::Ok:
                packet.success = true;
                if (!prefix && !frame.retainOnly)
                    EndPoolFrame();
                if (prefix)
                    KeepChain(recording);
                else if (chain_)
                    chain_.reset();
                out.submitted    = true;
                out.value        = recording.lastValue;
                out.rawReadbacks = std::move(returned);
                return out;
            case Submission::Lost:
                AbandonChain();
                return fail(kLostText);
            case Submission::Failed:
                break;
        }
    }
    if (recording.handedOff)
    {
        AbandonChain();
        return fail(error.empty() ? kLostText : std::move(error));
    }
    Discard(recording);
    AbandonChain();
    Observe();
    return fail(std::move(error));
}

bool NativePlumeReadbackHub::Completed(std::uint64_t& value) noexcept
{
    std::lock_guard lock(mutex);
    if (!timeline)
        return false;
    value = timeline->Completed();
    return true;
}

void NativePlumeReadbackHub::Track(const std::shared_ptr<NativePlumeRawReadback>& handle)
{
    std::lock_guard lock(mutex);
    std::erase_if(live, [](const auto& entry)
                  {
                      return entry.expired();
                  });
    live.push_back(handle);
}

bool NativePlumeReadbackHub::Preserve() noexcept
{
    std::lock_guard lock(mutex);
    bool            kept = true;
    for (const auto& weak : live)
        if (const auto handle = weak.lock())
            kept = handle->Preserve() && kept;
    return kept;
}

void NativePlumeReadbackHub::Close(bool idle) noexcept
{
    std::lock_guard lock(mutex);
    timeline = nullptr;
    // A handle takes its own lock under the hub's, never the other way round.
    for (const auto& weak : live)
        if (const auto handle = weak.lock())
            handle->Close(idle);
    live.clear();
    if (idle)
    {
        returns.Close();
        pool.ReleaseAll();
    }
    else
    {
        // The GPU may still write them: forgotten without being released.
        returns.DetachAll([](ReadbackBufferPtr& buffer) noexcept
                          {
                              (void)buffer.release();
                          });
        pool.DetachAll([](ReadbackBufferPtr& buffer) noexcept
                       {
                           (void)buffer.release();
                       });
    }
}

NativePlumeRawReadback::NativePlumeRawReadback(std::shared_ptr<NativePlumeReadbackHub> hub, ReadbackBufferPtr buffer, std::uint64_t bytes, std::uint64_t offset, std::uint32_t rowPitch, std::uint32_t width, std::uint32_t height) noexcept
: hub_(std::move(hub))
, buffer_(std::move(buffer))
, bytes_(bytes)
, offset_(offset)
, rowPitch_(rowPitch)
, width_(width)
, height_(height)
{
}

NativePlumeRawReadback::~NativePlumeRawReadback()
{
    // The last holder, on any thread, posts the buffer back to the stream's pool. A
    // buffer a closed hub refuses is released here.
    if (!buffer_ || !hub_)
        return;
    (void)hub_->returns.Post(bytes_, buffer_, ReadbackPoolCharge(bytes_));
}

bool NativePlumeRawReadback::Preserve() noexcept
{
    std::lock_guard lock(mutex_);
    if (hostValid_ || !buffer_ || !value_.load(std::memory_order_acquire))
        return true;
    try
    {
        const auto* mapped = static_cast<const std::uint8_t*>(buffer_->map());
        if (!mapped)
            return false;

        struct Unmap
        {
            RenderBuffer& buffer;

            ~Unmap()
            {
                buffer.unmap();
            }
        } unmap{ *buffer_ };

        (void)buffer_->invalidateMappedRange(0, bytes_);
        const auto pitch = std::size_t(width_) * 4;
        host_.resize(pitch * height_);
        for (std::uint32_t y = 0; y < height_; ++y)
            std::memcpy(host_.data() + std::size_t(y) * pitch, mapped + offset_ + std::size_t(y) * rowPitch_, pitch);
        hostValid_ = true;
        return true;
    }
    catch (...)
    {
        host_.clear();
        return false;
    }
}

void NativePlumeRawReadback::Close(bool idle) noexcept
{
    std::lock_guard lock(mutex_);
    if (!idle)
        (void)buffer_.release();
    else
        buffer_.reset();
}

bool NativePlumeRawReadback::ReadHost(std::vector<std::uint8_t>& texels, std::uint32_t& rowPitch, std::string& error) const
{
    if (!hostValid_)
    {
        error = "raw_readback_released";
        return false;
    }
    try
    {
        texels = host_;
    }
    catch (const std::exception&)
    {
        error = "native plume executor out of memory";
        return false;
    }
    rowPitch = width_ * 4;
    return true;
}

bool NativePlumeRawReadback::Read(std::vector<std::uint8_t>& texels, std::uint32_t& rowPitch, std::string& error) const
{
    std::uint64_t completed = 0;
    if (!hub_->Completed(completed))
    {
        std::lock_guard lock(mutex_);
        return ReadHost(texels, rowPitch, error);
    }
    if (completed == kNativeGpuTimelineLost)
    {
        error = "raw_readback_device_lost";
        return false;
    }
    const auto value = value_.load(std::memory_order_acquire);
    if (!value || completed < value)
    {
        error = "raw_readback_incomplete";
        return false;
    }
    std::lock_guard lock(mutex_);
    if (!buffer_)
        return ReadHost(texels, rowPitch, error);
    const auto* mapped = static_cast<const std::uint8_t*>(buffer_->map());
    if (!mapped)
    {
        error = "raw_readback_map_failed";
        return false;
    }

    struct Unmap
    {
        RenderBuffer& buffer;

        ~Unmap()
        {
            buffer.unmap();
        }
    } unmap{ *buffer_ };

    (void)buffer_->invalidateMappedRange(0, bytes_);
    const auto pitch = width_ * 4;
    try
    {
        texels.resize(std::size_t(pitch) * height_);
    }
    catch (const std::exception&)
    {
        error = "native plume executor out of memory";
        return false;
    }
    for (std::uint32_t y = 0; y < height_; ++y)
        std::memcpy(texels.data() + std::size_t(y) * pitch, mapped + offset_ + std::size_t(y) * rowPitch_, pitch);
    rowPitch = pitch;
    return true;
}

void NativePlumeExecutor::ReclaimReadbacks() noexcept
{
    auto& hub = *readbacks_;
    hub.returns.Drain(hub.pool, timeline_->Submitted() + 1, [](ReadbackBufferPtr&) noexcept
                      {
                          return true;
                      });
    auto completed = timeline_->Completed();
    if (completed == kNativeGpuTimelineLost)
        completed = 0;
    hub.pool.Reclaim(completed);
}

void NativePlumeExecutor::EndPoolFrame() noexcept
{
    ReclaimReadbacks();
    resources_->EndFrame(timeline_->Completed());
    readbacks_->pool.NextFrame();
}

ReadbackBufferPtr NativePlumeExecutor::TakeReadbackBuffer(std::uint64_t bytes, std::string& error)
{
    auto& hub = *readbacks_;
    ReclaimReadbacks();
    auto completed = timeline_->Completed();
    if (completed == kNativeGpuTimelineLost)
        completed = 0;
    auto taken = hub.pool.Take(bytes, completed);
    if (taken.resource)
    {
        ++stats_.readbackPoolHits;
        return std::move(taken.resource);
    }
    auto created = CreateNativePlumeBuffer(device_, NativeBufferDesc{ bytes, kNativeBufferCopyDest, NativeBufferMemory::Readback });
    if (!created.object || !BufferUsable(*created.object))
    {
        error = "raw_readback_allocation_failed";
        return nullptr;
    }
    ++stats_.readbackBuffersCreated;
    return std::move(created.object);
}

bool NativePlumeExecutor::RecordTextureCopyOut(std::uint64_t textureId, Recording& recording, RawOutputBuffer& out, std::string& error)
{
    const auto found = recording.frameTextures.find(textureId);
    if (found == recording.frameTextures.end() || !found->second.texture)
    {
        error = "native resolve readback has no destination";
        return false;
    }
    const auto&                         source = found->second;
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       bytes = 0;
    if (const char* refusal = NativeTextureFootprints(source.desc, 0, 1, 0, footprints, bytes))
    {
        error = Cannot(refusal);
        return false;
    }
    const auto& footprint = footprints[0];
    if (footprint.rowBytes != std::uint64_t(source.desc.width) * 4)
    {
        error = Cannot("a readback of a texture that is not four bytes a texel");
        return false;
    }
    if (!ReserveCommands(recording, 1, error))
        return false;
    auto buffer = TakeReadbackBuffer(bytes, error);
    if (!buffer)
        return false;
    NativePlumeCopyRecorder copies(recording.recorder->CommandList());
    const NativeTextureRef  texture{ source.texture };
    copies.TransitionTexture(texture, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    NativeBufferTextureCopy copy;
    copy.texture     = texture;
    copy.buffer      = { buffer.get() };
    copy.layout      = footprint.layout;
    copy.imageWidth  = footprint.mipWidth;
    copy.imageHeight = footprint.mipHeight;
    copies.CopyTextureToBuffer(copy);
    copies.TransitionTexture(texture, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    out.buffer   = std::move(buffer);
    out.bytes    = bytes;
    out.offset   = footprint.layout.offset;
    out.rowPitch = footprint.layout.rowPitch;
    out.width    = source.desc.width;
    out.height   = source.desc.height;
    return true;
}

bool NativePlumeExecutor::RecordResolveReadback(const NativeRenderFrameResolve& resolve, Recording& recording, std::string& error)
{
    RawOutputBuffer copied;
    if (!RecordTextureCopyOut(resolve.textureId, recording, copied, error))
        return false;
    auto handle = std::make_shared<NativePlumeRawReadback>(readbacks_, std::move(copied.buffer), copied.bytes, copied.offset, copied.rowPitch, copied.width, copied.height);
    readbacks_->Track(handle);
    recording.readbacks.emplace_back(resolve.textureId, std::move(handle));
    return true;
}

bool NativePlumeExecutor::RecordRawOutput(const NativeRenderFrame& frame, Recording& recording, std::string& error)
{
    if (!recording.Declared(frame.outputTextureId))
    {
        error = Cannot("a raw output readback without a declared texture");
        return false;
    }
    return RecordTextureCopyOut(frame.outputTextureId, recording, recording.rawOutput, error);
}

bool NativePlumeExecutor::ReadRawOutput(Pending& entry, NativePlumeFrameOutcome& outcome, std::string& error)
{
    auto&       raw    = entry.rawOutput;
    const auto  pitch  = raw.width * 4;
    const auto* bytes  = static_cast<const std::uint8_t*>(raw.buffer->map());
    bool        mapped = false;
    if (bytes)
    {
        (void)raw.buffer->invalidateMappedRange(0, raw.bytes);
        try
        {
            auto& texels = raw.resolved ? outcome.resolvedOutput : outcome.rawOutput;
            plume_exec::AppendReadbackRows(texels, bytes + raw.offset, raw.rowPitch, pitch, raw.height);
            if (!raw.resolved)
                outcome.rawRowPitch = pitch;
            mapped = true;
        }
        catch (const std::exception&)
        {
            outcome.rawOutput.clear();
            outcome.resolvedOutput.clear();
            error = "native plume executor out of memory";
        }
        raw.buffer->unmap();
    }
    else
        error = "raw_readback_map_failed";
    const auto size = raw.bytes;
    (void)readbacks_->pool.Return(size, std::move(raw.buffer), ReadbackPoolCharge(size), 0);
    return mapped;
}

} // namespace rerevved::gpu
