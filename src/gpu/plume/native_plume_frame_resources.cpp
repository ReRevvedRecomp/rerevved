#include "gpu/plume/native_plume_frame_resources.h"

#include "gpu/plume/native_plume_formats.h"
#include "gpu/plume/native_plume_timeline.h"

#if defined(_WIN32)
#include <plume_d3d12.h>
#endif
#include <plume_vulkan.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <type_traits>

namespace rerevved::gpu
{

using namespace plume;

namespace
{

constexpr const char* kEntryPoint = "main";

constexpr std::array<std::uint8_t, 4> kIdentitySwizzle{ 0, 1, 2, 3 };

// Plume wraps a native object even when its creation failed. Where the
// interface has no query, the backend's own fields prove the creation.
bool LayoutUsable(const RenderPipelineLayout& layout)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12PipelineLayout*>(&layout))
        return native->rootSignature != nullptr;
#endif
    if (const auto* native = dynamic_cast<const VulkanPipelineLayout*>(&layout))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool SetUsable(const RenderDescriptorSet& set, RenderDescriptorRangeType type, std::uint32_t count)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12DescriptorSet*>(&set))
        return (type == RenderDescriptorRangeType::SAMPLER ? native->samplerAllocation.count : native->viewAllocation.count) == count;
#endif
    (void)type;
    (void)count;
    if (const auto* native = dynamic_cast<const VulkanDescriptorSet*>(&set))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool FramebufferUsable(const RenderFramebuffer& framebuffer, std::uint32_t colorCount, bool depth)
{
    if (!framebuffer.isValid())
        return false;
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12Framebuffer*>(&framebuffer))
        return native->colorHandles.size() == colorCount && (!depth || native->depthTargetAllocatorOffset != D3D12DescriptorHeapAllocator::INVALID_OFFSET);
#endif
    (void)colorCount;
    (void)depth;
    return true;
}

bool SamplerUsable(const RenderSampler& sampler)
{
    if (const auto* native = dynamic_cast<const VulkanSampler*>(&sampler))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool BufferUsable(const RenderBuffer& buffer)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12Buffer*>(&buffer))
        return native->d3d != nullptr;
#endif
    if (const auto* native = dynamic_cast<const VulkanBuffer*>(&buffer))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool TextureUsable(const RenderTexture& texture)
{
    if (!NativePlumeTextureUsable(texture))
        return false;
    if (const auto* native = dynamic_cast<const VulkanTexture*>(&texture))
        return native->imageView != VK_NULL_HANDLE;
    return true;
}

template <class T>
void Leak(T& pointer) noexcept
{
    (void)pointer.release();
}

constexpr std::uint64_t kConstantRange = 65536;

constexpr std::uint32_t kAddressBorder     = static_cast<std::uint32_t>(RenderTextureAddressMode::BORDER);
constexpr std::uint32_t kAddressMirrorOnce = static_cast<std::uint32_t>(RenderTextureAddressMode::MIRROR_ONCE);

bool UsesAddress(const NativeDrawReplaySampler& sampler, std::uint32_t mode)
{
    return sampler.address[0] == mode || sampler.address[1] == mode || sampler.address[2] == mode;
}

template <class T>
void Append(std::vector<std::uint8_t>& key, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    key.insert(key.end(), bytes, bytes + sizeof(T));
}

void AppendBlend(std::vector<std::uint8_t>& key, const NativeDrawReplayBlendState& blend)
{
    Append<std::uint8_t>(key, blend.enabled);
    Append<std::uint8_t>(key, blend.alphaToCoverage);
    Append<std::uint8_t>(key, blend.logicOpEnabled);
    Append(key, static_cast<std::uint32_t>(blend.sourceColor));
    Append(key, static_cast<std::uint32_t>(blend.destinationColor));
    Append(key, static_cast<std::uint32_t>(blend.colorOp));
    Append(key, static_cast<std::uint32_t>(blend.sourceAlpha));
    Append(key, static_cast<std::uint32_t>(blend.destinationAlpha));
    Append(key, static_cast<std::uint32_t>(blend.alphaOp));
    Append(key, blend.writeMask);
}

void AppendBytes(std::vector<std::uint8_t>& key, std::span<const std::uint8_t> bytes)
{
    Append<std::uint64_t>(key, bytes.size());
    key.insert(key.end(), bytes.begin(), bytes.end());
}

std::string KeyString(std::span<const std::uint8_t> bytes)
{
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

std::string SamplerKey(const NativeDrawReplaySampler& sampler)
{
    return std::format("{}{}{}:{}:{},{},{}:{},{},{},{}:{}:{}:{}", sampler.minLinear, sampler.magLinear, sampler.mipLinear, sampler.anisotropy, sampler.address[0], sampler.address[1], sampler.address[2], sampler.border[0], sampler.border[1], sampler.border[2], sampler.border[3], sampler.minLod, sampler.maxLod, sampler.mipBias);
}

constexpr bool IsGuestWordCast(NativeTextureFormat format)
{
    return format == NativeTextureFormat::R32Uint || format == NativeTextureFormat::Rgba8 || format == NativeTextureFormat::Rgb10a2 || format == NativeTextureFormat::Rg16Float;
}

} // namespace

bool NativePlumePipelineUsable(const RenderPipeline& pipeline)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12Pipeline*>(&pipeline))
        return native->isValid();
#endif
    if (const auto* native = dynamic_cast<const VulkanGraphicsPipeline*>(&pipeline))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

bool NativePlumeShaderUsable(const RenderShader& shader)
{
#if defined(_WIN32)
    if (const auto* native = dynamic_cast<const D3D12Shader*>(&shader))
        return !native->d3d.empty();
#endif
    if (const auto* native = dynamic_cast<const VulkanShader*>(&shader))
        return native->vk != VK_NULL_HANDLE;
    return true;
}

NativePlumeTextureKey NativePlumeTextureKey::Of(const NativeTextureDesc& desc)
{
    NativePlumeTextureKey key;
    key.width       = desc.width;
    key.height      = desc.height;
    key.sampleCount = desc.sampleCount;
    key.arraySize   = desc.arraySize;
    key.mipLevels   = desc.mipLevels;
    key.format      = desc.format;
    key.usage       = desc.usage;
    key.castable    = desc.castable;
    key.hasClear    = desc.hasClearColor;
    key.alignment   = desc.alignment;
    if (desc.hasClearColor)
        for (std::size_t index = 0; index < 4; ++index)
            key.clearColor[index] = std::bit_cast<std::uint32_t>(desc.clearColor[index]);
    return key;
}

std::uint64_t NativePlumeTextureBytes(const NativeTextureDesc& desc)
{
    const RenderFormat  format = NativePlumeResourceFormat(desc.format);
    const std::uint32_t block  = std::max<std::uint32_t>(RenderFormatBlockWidth(format), 1);
    const std::uint32_t size   = std::max<std::uint32_t>(RenderFormatSize(format), 1);
    std::uint64_t       total  = 0;
    std::uint32_t       width = desc.width, height = desc.height;
    for (std::uint32_t mip = 0; mip < std::max<std::uint32_t>(desc.mipLevels, 1); ++mip)
    {
        total += std::uint64_t((width + block - 1) / block) * ((height + block - 1) / block) * size;
        width  = std::max<std::uint32_t>(width >> 1, 1);
        height = std::max<std::uint32_t>(height >> 1, 1);
    }
    return total * std::max<std::uint32_t>(desc.arraySize, 1) * std::max<std::uint32_t>(desc.sampleCount, 1);
}

std::uint64_t NativePlumeStoreBytes(const NativeTextureDesc& desc)
{
    constexpr std::uint64_t kGranule = 64ULL * 1024;
    return (NativePlumeTextureBytes(desc) + kGranule - 1) / kGranule * kGranule;
}

void NativePlumeTextureDeleter::operator()(RenderTexture* texture) const noexcept
{
    if (!texture)
        return;
    if (tally)
    {
        if (tally->views)
            tally->views->Forget(texture);
        tally->destroyed.fetch_add(1, std::memory_order_relaxed);
    }
    delete texture;
}

const RenderTextureView* NativePlumeViewCache::Find(const RenderTexture* texture, const Key& key, std::uint64_t serial)
{
    std::lock_guard lock(mutex_);
    const auto      found = entries_.find(texture);
    if (found == entries_.end())
        return nullptr;
    for (auto& entry : found->second)
        if (entry.key == key)
        {
            entry.lastUse = serial;
            return entry.view.get();
        }
    return nullptr;
}

const RenderTextureView* NativePlumeViewCache::Insert(const RenderTexture* texture, const Key& key, std::unique_ptr<RenderTextureView>& view, std::uint64_t serial)
{
    std::lock_guard lock(mutex_);
    try
    {
        // Reserved first, so a failure leaves the view with the caller.
        auto& list = entries_[texture];
        list.reserve(list.size() + 1);
        list.push_back({ key, std::move(view), serial });
        ++size_;
        return list.back().view.get();
    }
    catch (...)
    {
        return nullptr;
    }
}

void NativePlumeViewCache::Forget(const RenderTexture* texture) noexcept
{
    std::vector<Entry> dropped;
    std::lock_guard    lock(mutex_);
    const auto         found = entries_.find(texture);
    if (found == entries_.end())
        return;
    dropped = std::move(found->second);
    size_ -= dropped.size();
    entries_.erase(found);
}

void NativePlumeViewCache::Trim(std::size_t limit, std::uint64_t oldestLive) noexcept
{
    std::lock_guard lock(mutex_);
    if (size_ <= limit)
        return;
    for (auto found = entries_.begin(); found != entries_.end();)
    {
        auto&             list   = found->second;
        const std::size_t before = list.size();
        std::erase_if(list, [&](const Entry& entry)
                      {
                          return entry.lastUse < oldestLive;
                      });
        size_ -= before - list.size();
        found = list.empty() ? entries_.erase(found) : std::next(found);
    }
}

void NativePlumeViewCache::Leak() noexcept
{
    std::lock_guard lock(mutex_);
    for (auto& [texture, list] : entries_)
        for (auto& entry : list)
            (void)entry.view.release();
}

std::size_t NativePlumeViewCache::Size() const
{
    std::lock_guard lock(mutex_);
    return size_;
}

std::vector<std::uint8_t> NativePlumePipelineKey(const NativeGraphicsPipelineDesc& desc)
{
    std::vector<std::uint8_t> key;
    AppendBytes(key, desc.vertexShader);
    Append<std::uint8_t>(key, desc.noPixelStage);
    AppendBytes(key, desc.noPixelStage ? std::span<const std::uint8_t>{} : desc.pixelShader);
    Append(key, desc.vertexAttributeCount);
    Append(key, desc.textureCount);
    Append(key, static_cast<std::uint32_t>(desc.topology));
    Append(key, desc.sampleCount);
    Append(key, desc.rasterSampleMask);
    Append(key, desc.cull);
    Append<std::uint8_t>(key, desc.frontCounterClockwise);
    Append<std::uint8_t>(key, desc.depthClip);
    Append<std::uint8_t>(key, desc.multisampleRaster);
    Append<std::uint8_t>(key, desc.depthEnabled);
    Append<std::uint8_t>(key, desc.depthWriteEnabled);
    Append(key, desc.depthCompare);
    Append<std::uint8_t>(key, desc.stencilEnabled);
    Append(key, desc.stencilReadMask);
    Append(key, desc.stencilWriteMask);
    for (const auto& face : { desc.stencilFront, desc.stencilBack })
    {
        Append(key, face.compare);
        Append(key, face.fail);
        Append(key, face.depthFail);
        Append(key, face.pass);
    }
    Append<std::uint8_t>(key, desc.depthFormat.has_value());
    if (desc.depthFormat)
        Append(key, static_cast<std::uint32_t>(*desc.depthFormat));
    AppendBlend(key, desc.blend);
    Append(key, desc.extraTargetCount);
    for (const auto& extra : desc.extraTargets)
    {
        Append(key, static_cast<std::uint32_t>(extra.format));
        AppendBlend(key, extra.blend);
    }
    Append<std::uint8_t>(key, desc.maskUnboundTargets);
    Append(key, desc.renderTargetCount);
    for (const auto& format : desc.targetFormats)
    {
        Append<std::uint8_t>(key, format.has_value());
        if (format)
            Append(key, static_cast<std::uint32_t>(*format));
    }
    return key;
}

NativePlumeFrameResources::NativePlumeFrameResources(RenderDevice& device, const Options& options)
: device_(device)
, options_(options)
, fillerViews_(false)
, pool_(options.textureIdleFrames)
, attachmentPool_(options.textureIdleFrames)
{
}

NativePlumeFrameResources::~NativePlumeFrameResources()
{
    if (lost_)
    {
        // The GPU may still read what was queued and nothing proves otherwise, so none is freed.
        std::fprintf(stderr, "native plume resources: the GPU timeline was lost; leaking the objects it may still read\n");
        if (viewCache_)
            viewCache_->Leak();
        const auto leakBatch = [](Batch& batch) noexcept
        {
            for (auto& framebuffer : batch.framebuffers)
                Leak(framebuffer);
            for (auto& view : batch.views)
                Leak(view);
            for (auto& entry : batch.sets)
                Leak(entry.set);
        };
        leakBatch(open_);
        for (auto& retired : inFlight_)
            leakBatch(retired.batch);
        for (auto& entry : freeSets_)
            Leak(entry.set);
        const auto leakTexture = [](NativePlumeTexturePtr& texture) noexcept
        {
            Leak(texture);
        };
        pool_.DetachAll(leakTexture);
        attachmentPool_.DetachAll(leakTexture);
        for (auto& entry : pipelines_)
            Leak(entry.pipeline);
        for (auto& entry : layouts_)
            Leak(entry.second);
        for (auto& entry : shaders_)
            Leak(entry.second);
        for (auto& entry : samplers_)
            Leak(entry.second);
        for (auto& filler : fillers_)
        {
            Leak(filler.view);
            Leak(filler.texture);
        }
        Leak(arena_);
        return;
    }
    if (mapped_)
        arena_->unmap();
}

NativePlumeCreated<NativePlumeFrameResources> NativePlumeFrameResources::Create(RenderDevice& device, RenderCommandQueue& queue, const Options& options)
{
    std::uint64_t atom = options.flushAtomBytes ? options.flushAtomBytes : 256;
    if (!options.flushAtomBytes)
        if (const auto* vulkan = dynamic_cast<const VulkanDevice*>(&device))
            atom = std::max<std::uint64_t>(vulkan->physicalDeviceProperties.limits.nonCoherentAtomSize, 1);
    if (atom & (atom - 1))
        return { nullptr, "flush atom size" };
    const std::uint64_t capacity = options.uploadBytes / atom * atom;
    if (capacity == 0)
        return { nullptr, "upload arena size" };
    std::unique_ptr<NativePlumeFrameResources> resources(new NativePlumeFrameResources(device, options));
    NativeBufferDesc                           desc;
    // Reserve 64 KiB past the ring so Vulkan's fixed constant buffer root descriptor range stays inside the buffer.
    desc.size   = capacity + kConstantRange;
    desc.usage  = kNativeUploadBufferUsage;
    desc.memory = NativeBufferMemory::Upload;
    auto arena  = CreateNativePlumeBuffer(device, desc);
    if (!arena.object)
        return { nullptr, arena.refusal ? arena.refusal : "upload arena creation" };
    if (!BufferUsable(*arena.object))
        return { nullptr, "upload arena creation" };
    resources->mapped_ = static_cast<std::uint8_t*>(arena.object->map());
    if (!resources->mapped_)
        return { nullptr, "upload arena map" };
    resources->arena_      = std::move(arena.object);
    resources->capacity_   = capacity;
    resources->atom_       = atom;
    resources->arenaBytes_ = desc.size;
    if (options.fillerViews || options.shaderFormat == RenderShaderFormat::SPIRV)
    {
        if (!resources->CreateFillers(queue))
            return { nullptr, "filler texture creation" };
        resources->fillerViews_ = true;
    }
    if (options.viewCache)
    {
        resources->viewCache_   = std::make_unique<NativePlumeViewCache>();
        resources->tally_.views = resources->viewCache_.get();
    }
    return { std::move(resources), nullptr };
}

bool NativePlumeFrameResources::CreateFillers(RenderCommandQueue& queue)
{
    auto list  = queue.createCommandList();
    auto fence = device_.createCommandFence();
    if (!list || !NativePlumeListUsable(*list) || !fence || !NativePlumeFenceUsable(*fence))
        return false;
    for (std::size_t index = 0; index < fillers_.size(); ++index)
    {
        const bool        integer = index == 1;
        NativeTextureDesc desc;
        desc.width     = 1;
        desc.height    = 1;
        desc.arraySize = 6;
        desc.format    = integer ? NativeTextureFormat::R32Uint : NativeTextureFormat::Rgba8;
        desc.usage     = kNativeTextureSampled | kNativeTextureCopyDest;
        auto created   = CreateNativePlumeTexture(device_, desc);
        if (!created.object || !TextureUsable(*created.object))
            return false;
        auto view = created.object->createTextureView(RenderTextureViewDesc::TextureCube(NativePlumeResourceFormat(desc.format)));
        if (!view || !NativePlumeViewUsable(*view))
            return false;
        fillers_[index].texture = std::move(created.object);
        fillers_[index].view    = std::move(view);
    }
    list->begin();
    for (const auto& filler : fillers_)
        list->barriers(RenderBarrierStage::ALL, RenderTextureBarrier(filler.texture.get(), RenderTextureLayout::SHADER_READ));
    list->end();
    // Past a submission that may have queued work, only a signaled fence proves
    // the GPU done with the list, the fence and the textures.
    const auto leak = [&]
    {
        std::fprintf(stderr, "native plume resources: the filler submission is unproven; leaking its objects\n");
        Leak(list);
        Leak(fence);
        for (auto& filler : fillers_)
        {
            Leak(filler.view);
            Leak(filler.texture);
        }
    };
    const RenderCommandList* lists[] = { list.get() };
    const auto               submit  = queue.executeCommandListsChecked(lists, 1, nullptr, 0, nullptr, 0, fence.get());
    if (submit.status != RenderSubmitStatus::SUBMITTED)
    {
        if (!submit.nothingQueued)
            leak();
        return false;
    }
    if (queue.waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status != RenderWaitStatus::SIGNALED)
    {
        leak();
        return false;
    }
    return true;
}

const RenderTextureView* NativePlumeFrameResources::FillerView(bool integer) const
{
    return fillers_[integer ? 1 : 0].view.get();
}

NativePlumeTakenTexture NativePlumeFrameResources::TakeTexture(const NativeTextureDesc& desc, std::uint64_t completed)
{
    if (completed == kNativeGpuTimelineLost)
        lost_ = true;
    // The pool would count a lost timeline as every fence completed.
    if (lost_)
        return { {}, false, "device lost" };
    auto taken = (IsAttachment(desc) ? attachmentPool_ : pool_).Take(NativePlumeTextureKey::Of(desc), completed);
    if (taken)
        return { std::move(taken.resource), false, nullptr, taken.bytes };
    auto created = CreateNativePlumeTexture(device_, desc);
    if (!created.object)
        return { {}, false, created.refusal };
    if (!TextureUsable(*created.object))
        return { {}, false, "texture creation" };
    return { NativePlumeTexturePtr(created.object.release(), NativePlumeTextureDeleter{ &tally_ }), true, nullptr };
}

bool NativePlumeFrameResources::ReturnTexture(const NativeTextureDesc& desc, NativePlumeTexturePtr& texture, std::uint64_t fence, std::uint64_t bytes)
{
    if (fence == kNativeGpuTimelineLost)
        lost_ = true;
    return (IsAttachment(desc) ? attachmentPool_ : pool_).Return(NativePlumeTextureKey::Of(desc), std::move(texture), bytes ? bytes : NativePlumeTextureBytes(desc), fence);
}

void NativePlumeFrameResources::BeginBatch(std::uint64_t completed)
{
    Reclaim(completed);
    if (isOpen_)
        AbandonBatch();
    if (viewCache_ && !lost_)
        viewCache_->Trim(options_.viewCacheLimit, batchSerial_ + 1 - inFlight_.size());
    inFlight_.emplace_back();
    inFlight_.back().fence = kOpen;
    ++batchSerial_;
    open_ = {};
    RestartEmptyRing();
    head_       = AlignUp(head_, atom_);
    batchStart_ = head_;
    isOpen_     = true;
}

void NativePlumeFrameResources::RestartEmptyRing() noexcept
{
    // An empty ring restarts at a multiple of the capacity, so a large range
    // is not refused for a gap that holds nothing.
    if (head_ == tail_ && head_ % capacity_)
    {
        head_ += capacity_ - head_ % capacity_;
        tail_          = head_;
        submittedHead_ = head_;
        batchStart_    = head_;
    }
}

void NativePlumeFrameResources::ReleaseBatch(Batch& batch) noexcept
{
    // Destroying a set that cannot be kept is safe: the batch's work is complete or never reached the GPU.
    batch.framebuffers.clear();
    batch.views.clear();
    try
    {
        freeSets_.reserve(freeSets_.size() + batch.sets.size());
        for (auto& entry : batch.sets)
            freeSets_.push_back(std::move(entry));
    }
    catch (...)
    {
    }
    batch = {};
}

void NativePlumeFrameResources::EndBatch(std::uint64_t fence) noexcept
{
    if (!isOpen_)
        return;
    isOpen_ = false;
    if (fence == kNativeGpuTimelineLost)
        lost_ = true;
    if (lost_)
    {
        inFlight_.back().batch = std::move(open_);
        open_                  = {};
        return;
    }
    if (fence == 0)
    {
        ReleaseBatch(open_);
        head_        = submittedHead_;
        flushedHead_ = std::min(flushedHead_, head_);
        inFlight_.pop_back();
        --batchSerial_;
        return;
    }
    inFlight_.back().fence = fence;
    inFlight_.back().head  = head_;
    inFlight_.back().batch = std::move(open_);
    open_                  = {};
    submittedHead_         = head_;
}

void NativePlumeFrameResources::AbandonBatch() noexcept
{
    EndBatch(0);
}

void NativePlumeFrameResources::Reclaim(std::uint64_t completed) noexcept
{
    if (completed == kNativeGpuTimelineLost)
        lost_ = true;
    if (lost_)
        return;
    pool_.Reclaim(completed);
    attachmentPool_.Reclaim(completed);
    while (!inFlight_.empty() && inFlight_.front().fence <= completed)
    {
        tail_ = inFlight_.front().head;
        ReleaseBatch(inFlight_.front().batch);
        inFlight_.pop_front();
    }
}

RenderDescriptorSet* NativePlumeFrameResources::TakeSet(SetKey key, const char*& refusal)
{
    if (!lost_)
        for (std::size_t index = freeSets_.size(); index-- > 0;)
            if (freeSets_[index].key.type == key.type && freeSets_[index].key.count == key.count && freeSets_[index].key.split == key.split)
            {
                open_.sets.push_back(std::move(freeSets_[index]));
                freeSets_.erase(freeSets_.begin() + static_cast<std::ptrdiff_t>(index));
                ++stats_.descriptorSetsReused;
                return open_.sets.back().set.get();
            }
    std::vector<RenderDescriptorRange> ranges;
    if (key.split)
    {
        for (std::uint32_t binding = 0; binding < key.count; ++binding)
            ranges.emplace_back(key.type, binding, 1);
    }
    else
    {
        ranges.emplace_back(key.type, 0, key.count);
    }
    auto set = device_.createDescriptorSet(RenderDescriptorSetDesc(ranges.data(), static_cast<std::uint32_t>(ranges.size())));
    if (!set)
        return nullptr;
    if (!SetUsable(*set, key.type, key.count))
    {
        refusal = "descriptor set creation";
        return nullptr;
    }
    ++stats_.descriptorSetsCreated;
    open_.sets.push_back({ key, std::move(set) });
    return open_.sets.back().set.get();
}

NativePlumeAdded NativePlumeFrameResources::AddTarget(const NativePlumeTargetDesc& desc)
{
    if (!isOpen_)
        return {};
    if (desc.colorCount > desc.color.size())
        return { kNativeRecordNone, "target color count" };
    if (!desc.colorCount && !desc.depth)
        return { kNativeRecordNone, "target without attachments" };
    const RenderTexture* colors[4]{};
    NativePlumeTarget    target;
    target.colorCount = desc.colorCount;
    for (std::uint32_t slot = 0; slot < desc.colorCount; ++slot)
    {
        if (!desc.color[slot])
            return { kNativeRecordNone, "target color texture" };
        colors[slot]       = desc.color[slot];
        target.color[slot] = desc.color[slot];
    }
    target.depth = desc.depth;
    enum class Made
    {
        Ok,
        Failed,
        Refused
    };
    const auto make = [&](const RenderFramebufferDesc& framebufferDesc, bool depth, RenderFramebuffer*& out) -> Made
    {
        auto framebuffer = device_.createFramebuffer(framebufferDesc);
        if (!framebuffer)
            return Made::Failed;
        if (!FramebufferUsable(*framebuffer, desc.colorCount, depth))
            return Made::Refused;
        open_.framebuffers.push_back(std::move(framebuffer));
        out = open_.framebuffers.back().get();
        return Made::Ok;
    };
    const auto outcome = [](Made made) -> NativePlumeAdded
    {
        return { kNativeRecordNone, made == Made::Refused ? "framebuffer creation" : nullptr };
    };
    if (desc.colorCount)
        if (const auto made = make(RenderFramebufferDesc(colors, desc.colorCount), false, target.framebufferColor); made != Made::Ok)
            return outcome(made);
    if (desc.depth)
        if (const auto made = make(RenderFramebufferDesc(colors, desc.colorCount, desc.depth), true, target.framebufferDepth); made != Made::Ok)
            return outcome(made);
    open_.targets.push_back(target);
    return { static_cast<std::uint32_t>(open_.targets.size() - 1), nullptr };
}

NativePlumeAdded NativePlumeFrameResources::AddTable(std::span<const NativePlumeTableSlot> slots)
{
    if (!isOpen_)
        return {};
    if (slots.empty())
        return { kNativeRecordNone, "texture table size" };
    const auto& capabilities = device_.getCapabilities();
    const bool  spirv        = options_.shaderFormat == RenderShaderFormat::SPIRV;

    struct Views
    {
        const RenderTextureView *array = nullptr, *cube = nullptr;
        bool                     integer = false;
    };

    if (slots.size() > kNativeDrawReplayTextureSlots)
        return { kNativeRecordNone, "texture table size" };
    std::array<Views, kNativeDrawReplayTextureSlots> views{};
    for (std::size_t index = 0; index < slots.size(); ++index)
    {
        const auto& slot = slots[index];
        if (!slot.texture)
            return { kNativeRecordNone, "table texture" };
        const NativeTextureFormat sampled = slot.format == NativeTextureFormat::Unknown ? slot.desc.format : slot.format;
        if (sampled != slot.desc.format)
        {
            if (!slot.desc.castable || !IsGuestWordCast(sampled))
                return { kNativeRecordNone, "castable view format" };
            if (!capabilities.castableFormats)
                return { kNativeRecordNone, RenderFeatureName(RenderFeature::CASTABLE_FORMATS) };
        }
        if (slot.cube && !NativePlumeIsCube(slot.desc))
            return { kNativeRecordNone, "cube view of a non-cube texture" };
        views[index].integer = sampled == NativeTextureFormat::R32Uint;
    }

    // A view is made only where the texture's own default view would sample it wrongly: another format, a swizzle or cube.
    for (std::size_t index = 0; index < slots.size(); ++index)
    {
        const auto&               slot     = slots[index];
        const NativeTextureFormat sampled  = slot.format == NativeTextureFormat::Unknown ? slot.desc.format : slot.format;
        const bool                identity = slot.swizzle == kIdentitySwizzle;
        const auto                create   = [&](bool cube) -> std::unique_ptr<RenderTextureView>
        {
            RenderTextureViewDesc desc = cube ? RenderTextureViewDesc::TextureCube(NativePlumeResourceFormat(sampled)) : RenderTextureViewDesc::Texture2D(NativePlumeResourceFormat(sampled));
            if (!identity)
                desc.componentMapping = RenderComponentMapping(NativePlumeSwizzle(slot.swizzle[0]), NativePlumeSwizzle(slot.swizzle[1]), NativePlumeSwizzle(slot.swizzle[2]), NativePlumeSwizzle(slot.swizzle[3]));
            auto created = slot.texture->createTextureView(desc);
            if (!created || !NativePlumeViewUsable(*created))
                return nullptr;
            return created;
        };
        const auto make = [&](bool cube) -> const RenderTextureView*
        {
            const NativePlumeViewCache::Key cacheKey{ sampled, cube, slot.swizzle };
            if (viewCache_)
                if (const auto* kept = viewCache_->Find(slot.texture, cacheKey, batchSerial_))
                {
                    ++stats_.viewCacheHits;
                    return kept;
                }
            auto created = create(cube);
            if (!created)
                return nullptr;
            ++stats_.views;
            if (viewCache_)
                if (const auto* kept = viewCache_->Insert(slot.texture, cacheKey, created, batchSerial_))
                    return kept;
            open_.views.push_back(std::move(created));
            return open_.views.back().get();
        };
        const bool needsView = !identity || sampled != slot.desc.format;
        if (needsView)
        {
            views[index].array = make(false);
            if (!views[index].array)
                return { kNativeRecordNone, "texture view creation" };
        }
        if (slot.cube)
        {
            views[index].cube = make(true);
            if (!views[index].cube)
                return { kNativeRecordNone, "texture view creation" };
        }
    }

    // Without a cube slot, only the slot count and the integer filler mask distinguish cube sets.
    const bool    anyCube      = std::any_of(slots.begin(), slots.end(), [](const NativePlumeTableSlot& slot)
                                             {
                                         return slot.cube;
                                             });
    std::uint32_t integerSlots = 0;
    if (fillerViews_)
        for (std::size_t index = 0; index < slots.size(); ++index)
            integerSlots |= views[index].integer ? 1U << index : 0U;
    const bool shareCube = options_.sharedCubeSet && !spirv && !anyCube;

    const char*          setRefusal = nullptr;
    const SetKey         key{ RenderDescriptorRangeType::TEXTURE, static_cast<std::uint32_t>(slots.size()) };
    auto* const          viewSet     = TakeSet(key, setRefusal);
    RenderDescriptorSet* cubeSet     = nullptr;
    bool                 cubeWritten = false;
    if (viewSet && shareCube)
    {
        const auto shared = std::find_if(open_.sharedCubes.begin(), open_.sharedCubes.end(), [&](const Batch::SharedCube& entry)
                                         {
                                             return entry.count == key.count && entry.integerSlots == integerSlots;
                                         });
        if (shared != open_.sharedCubes.end())
        {
            cubeSet     = shared->set;
            cubeWritten = true;
        }
    }
    if (viewSet && !cubeSet)
        cubeSet = TakeSet(key, setRefusal);
    if (!viewSet || !cubeSet)
        return { kNativeRecordNone, setRefusal };
    for (std::uint32_t index = 0; index < slots.size(); ++index)
    {
        const auto& slot = slots[index];
        const auto& made = views[index];
        // The 2D set always holds the slot's own texture: a cube texture is
        // sampled there as a 2D array. Vulkan statically uses both sets of a
        // draw, so the cube set gets a cube filler wherever the slot is not a cube.
        viewSet->setTexture(index, slot.texture, RenderTextureLayout::SHADER_READ, made.array);
        if (cubeWritten)
            continue;
        if (fillerViews_)
            cubeSet->setTexture(index, slot.cube ? slot.texture : fillers_[made.integer ? 1 : 0].texture.get(), RenderTextureLayout::SHADER_READ, slot.cube ? made.cube : FillerView(made.integer));
        else
            cubeSet->setTexture(index, slot.cube ? slot.texture : nullptr, RenderTextureLayout::SHADER_READ, made.cube);
    }
    stats_.viewDescriptors += (cubeWritten ? 1 : 2) * slots.size();
    if (shareCube && !cubeWritten)
    {
        // The set is written; remembering it can fail, and then the next table writes its own.
        try
        {
            open_.sharedCubes.push_back({ key.count, integerSlots, cubeSet });
        }
        catch (...)
        {
        }
    }
    open_.tables.push_back({ viewSet, cubeSet });
    return { static_cast<std::uint32_t>(open_.tables.size() - 1), nullptr };
}

RenderDescriptorSet* NativePlumeFrameResources::AddHelperSet(std::span<const NativePlumeHelperSlot> slots, const char*& refusal)
{
    refusal = nullptr;
    if (!isOpen_ || slots.empty())
        return nullptr;
    std::vector<const RenderTextureView*> views(slots.size(), nullptr);
    for (std::size_t index = 0; index < slots.size(); ++index)
    {
        if (!slots[index].texture)
        {
            refusal = "table texture";
            return nullptr;
        }
        if (!slots[index].stencil)
        {
            if (slots[index].swizzle == kIdentitySwizzle)
                continue;
            RenderTextureViewDesc desc = RenderTextureViewDesc::Texture2D(NativePlumeResourceFormat(slots[index].format));
            desc.componentMapping      = RenderComponentMapping(NativePlumeSwizzle(slots[index].swizzle[0]), NativePlumeSwizzle(slots[index].swizzle[1]), NativePlumeSwizzle(slots[index].swizzle[2]), NativePlumeSwizzle(slots[index].swizzle[3]));
            auto swizzled              = slots[index].texture->createTextureView(desc);
            if (!swizzled || !NativePlumeViewUsable(*swizzled))
            {
                refusal = "texture view creation";
                return nullptr;
            }
            open_.views.push_back(std::move(swizzled));
            ++stats_.views;
            views[index] = open_.views.back().get();
            continue;
        }
        auto created = CreateNativePlumeStencilView(device_, *slots[index].texture, options_.shaderFormat);
        if (!created.object)
        {
            refusal = created.refusal;
            return nullptr;
        }
        open_.views.push_back(std::move(created.object));
        ++stats_.views;
        views[index] = open_.views.back().get();
    }
    // The Vulkan helper layouts bind each texture alone (their types differ), so the set does too.
    const bool  split = options_.shaderFormat == RenderShaderFormat::SPIRV && slots.size() > 1;
    auto* const set   = TakeSet({ RenderDescriptorRangeType::TEXTURE, static_cast<std::uint32_t>(slots.size()), split }, refusal);
    if (!set)
        return nullptr;
    for (std::uint32_t index = 0; index < slots.size(); ++index)
        set->setTexture(index, slots[index].texture, RenderTextureLayout::SHADER_READ, views[index]);
    stats_.viewDescriptors += slots.size();
    return set;
}

NativePlumeAdded NativePlumeFrameResources::AddSamplerTable(std::span<const NativeDrawReplaySampler> samplers, std::uint32_t integerSlots)
{
    if (!isOpen_)
        return {};
    if (samplers.empty())
        return { kNativeRecordNone, "sampler table size" };
    const auto&                         capabilities = device_.getCapabilities();
    const bool                          spirv        = options_.shaderFormat == RenderShaderFormat::SPIRV;
    std::vector<NativePlumeSamplerDesc> descs;
    descs.reserve(samplers.size());
    for (std::size_t index = 0; index < samplers.size(); ++index)
    {
        const auto& sampler = samplers[index];
        const bool  border  = UsesAddress(sampler, kAddressBorder);
        const bool  integer = index < 32 && ((integerSlots >> index) & 1);
        if (UsesAddress(sampler, kAddressMirrorOnce) && !capabilities.samplerMirrorClampToEdge)
            return { kNativeRecordNone, "sampler mirror once address mode" };
        // Plume's SPIR-V sampler path does not support integer border colors.
        if (border && integer && spirv)
            return { kNativeRecordNone, "integer view with border sampler" };
        auto made = MakeNativePlumeSamplerDesc(sampler);
        // A border color no address mode reads cannot change a sample.
        if (made.refusal && !border)
            made.refusal = nullptr;
        if (made.refusal)
            return { kNativeRecordNone, made.refusal };
        descs.push_back(made);
    }
    std::vector<const RenderSampler*> objects;
    objects.reserve(samplers.size());
    for (std::size_t index = 0; index < samplers.size(); ++index)
    {
        auto keyed = samplers[index];
        if (!UsesAddress(keyed, kAddressBorder))
            keyed.border = {};
        const auto key   = SamplerKey(keyed);
        auto       found = samplers_.find(key);
        if (found == samplers_.end())
        {
            auto created = device_.createSampler(descs[index].desc);
            if (!created)
                return {};
            if (!SamplerUsable(*created))
                return { kNativeRecordNone, "sampler creation" };
            found = samplers_.emplace(key, std::move(created)).first;
        }
        objects.push_back(found->second.get());
    }
    const char* setRefusal = nullptr;
    auto* const set        = TakeSet({ RenderDescriptorRangeType::SAMPLER, static_cast<std::uint32_t>(samplers.size()) }, setRefusal);
    if (!set)
        return { kNativeRecordNone, setRefusal };
    for (std::uint32_t index = 0; index < objects.size(); ++index)
        set->setSampler(index, objects[index]);
    stats_.samplerDescriptors += objects.size();
    open_.samplerTables.push_back(set);
    return { static_cast<std::uint32_t>(open_.samplerTables.size() - 1), nullptr };
}

const RenderShader* NativePlumeFrameResources::Shader(std::span<const std::uint8_t> bytes)
{
    const auto key   = KeyString(bytes);
    const auto found = shaders_.find(key);
    if (found != shaders_.end())
        return found->second.get();
    auto created = device_.createShader(bytes.data(), bytes.size(), kEntryPoint, options_.shaderFormat);
    if (!created || !NativePlumeShaderUsable(*created))
        return nullptr;
    ++stats_.shadersCreated;
    return shaders_.emplace(key, std::move(created)).first->second.get();
}

NativePlumeAdded NativePlumeFrameResources::BuildPipeline(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc)
{
    if (desc.vertexShader.empty() || (!desc.noPixelStage && desc.pixelShader.empty()))
        return { kNativeRecordNone, "pipeline shader bytes" };
    const auto* layout = Layout(desc.textureCount);
    if (!layout)
        return { kNativeRecordNone, layoutRefusal_ };
    const auto* vertex = Shader(desc.vertexShader);
    const auto* pixel  = desc.noPixelStage ? nullptr : Shader(desc.pixelShader);
    if (!vertex || (!desc.noPixelStage && !pixel))
        return { kNativeRecordNone, "shader creation" };
    auto created = CreateNativePlumeGraphicsPipeline(device_, layout, vertex, pixel, desc);
    if (!created.object && !created.refusal)
        return {};
    if (created.object && !NativePlumePipelineUsable(*created.object))
        return { kNativeRecordNone, "pipeline creation" };
    const auto id = static_cast<std::uint32_t>(pipelines_.size());
    pipelines_.push_back({ std::move(created.object), created.refusal });
    pipelineIds_.emplace(KeyString(key), id);
    ++stats_.pipelinesCreated;
    return { created.refusal ? kNativeRecordNone : id, created.refusal };
}

NativePlumeAdded NativePlumeFrameResources::AddPipeline(std::span<const std::uint8_t> key, const std::function<NativeGraphicsPipelineDesc()>& describe)
{
    if (source_)
        return AddSourcedPipeline(key, describe);
    const auto found = pipelineIds_.find(KeyString(key));
    if (found != pipelineIds_.end())
    {
        ++stats_.pipelineHits;
        const auto& entry = pipelines_[found->second];
        return { entry.refusal ? kNativeRecordNone : found->second, entry.refusal };
    }
    return BuildPipeline(key, describe());
}

NativePlumeAdded NativePlumeFrameResources::AddSourcedPipeline(std::span<const std::uint8_t> key, const std::function<NativeGraphicsPipelineDesc()>& describe)
{
    auto found = pipelineIds_.find(KeyString(key));
    if (found == pipelineIds_.end())
    {
        NativePlumePrecachedPipeline precached;
        if (source_->Take(key, precached) && AdoptPipeline(key, precached))
            found = pipelineIds_.find(KeyString(key));
    }
    if (found != pipelineIds_.end())
    {
        ++stats_.pipelineHits;
        const auto& entry = pipelines_[found->second];
        if (!entry.check.empty())
            return CheckAdopted(key, found->second, describe);
        return { entry.refusal ? kNativeRecordNone : found->second, entry.refusal };
    }
    const auto desc    = describe();
    const auto created = stats_.pipelinesCreated;
    const auto start   = std::chrono::steady_clock::now();
    const auto added   = BuildPipeline(key, desc);
    if (stats_.pipelinesCreated != created)
        source_->Built(key, desc, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    return added;
}

bool NativePlumeFrameResources::AdoptPipeline(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& precached)
{
    if (pipelineIds_.contains(KeyString(key)))
        return false;
    if (precached.pipeline ? !NativePlumePipelineUsable(*precached.pipeline) : !precached.refusal)
        return false;
    const auto id = static_cast<std::uint32_t>(pipelines_.size());
    pipelines_.push_back({ std::move(precached.pipeline), precached.refusal, std::move(precached.check) });
    pipelineIds_.emplace(KeyString(key), id);
    ++stats_.pipelinesAdopted;
    return true;
}

NativePlumeAdded NativePlumeFrameResources::CheckAdopted(std::span<const std::uint8_t> key, std::uint32_t id, const std::function<NativeGraphicsPipelineDesc()>& describe)
{
    const auto expected = std::move(pipelines_[id].check);
    pipelines_[id].check.clear();
    const auto desc = describe();
    if (NativePlumePipelineKey(desc) == expected)
    {
        const auto& entry = pipelines_[id];
        return { entry.refusal ? kNativeRecordNone : id, entry.refusal };
    }
    ++stats_.adoptedMismatches;
    if (source_)
        source_->Mismatched(key);
    pipelines_[id].pipeline.reset();
    pipelineIds_.erase(KeyString(key));
    return BuildPipeline(key, desc);
}

NativePlumeAdded NativePlumeFrameResources::AddPipeline(const NativeGraphicsPipelineDesc& desc)
{
    const auto key = NativePlumePipelineKey(desc);
    return AddPipeline(key,
                       [&]
                       {
                           return desc;
                       });
}

std::optional<NativeUploadRef> NativePlumeFrameResources::Allocate(std::uint64_t size, std::uint32_t alignment)
{
    if (lost_ || size > capacity_ || !alignment || (alignment & (alignment - 1)))
        return std::nullopt;
    RestartEmptyRing();
    std::uint64_t start = 0, advance = 0;
    if (!PlaceUpload(head_, size, alignment, start, advance))
        return std::nullopt;
    head_ += advance;
    return NativeUploadRef{ start, size, 0 };
}

bool NativePlumeFrameResources::CanAllocate(const std::uint64_t* sizes, const std::uint32_t* alignments, std::size_t count)
{
    if (lost_)
        return false;
    RestartEmptyRing();
    std::uint64_t head = head_;
    for (std::size_t index = 0; index < count; ++index)
    {
        std::uint64_t start = 0, advance = 0;
        if (sizes[index] > capacity_ || !alignments[index] || (alignments[index] & (alignments[index] - 1)) || !PlaceUpload(head, sizes[index], alignments[index], start, advance))
            return false;
        head += advance;
    }
    return true;
}

bool NativePlumeFrameResources::PlaceUpload(std::uint64_t head, std::uint64_t size, std::uint32_t alignment, std::uint64_t& start, std::uint64_t& advance) const noexcept
{
    const std::uint64_t physical = head % capacity_;
    start                        = AlignUp(physical, alignment);
    std::uint64_t skip           = start - physical;
    if (start + size > capacity_)
    {
        skip  = capacity_ - physical;
        start = 0;
    }
    // Padding to the batch's atom can leave the ring over full.
    const std::uint64_t used = head - tail_;
    if (used > capacity_ || capacity_ - used < skip + size)
        return false;
    advance = skip + size;
    return true;
}

bool NativePlumeFrameResources::FlushRange(std::uint64_t offset, std::uint64_t size)
{
    if (flushObserver_)
        flushObserver_(offset, size);
    return arena_->flushMappedRange(offset, size);
}

bool NativePlumeFrameResources::FlushUploads()
{
    const std::uint64_t written = std::max(flushedHead_, batchStart_);
    if (head_ <= written)
        return true;
    const std::uint64_t first = written / atom_ * atom_;
    const std::uint64_t span  = AlignUp(head_, atom_) - first;
    bool                ok    = true;
    if (span >= capacity_)
        ok = FlushRange(0, capacity_);
    else
    {
        const std::uint64_t start = first % capacity_;
        if (start + span <= capacity_)
            ok = FlushRange(start, span);
        else
            ok = FlushRange(start, capacity_ - start) && FlushRange(0, span - (capacity_ - start));
    }
    if (ok)
        flushedHead_ = head_;
    return ok;
}

std::uint8_t* NativePlumeFrameResources::Data(const NativeUploadRef& range) const noexcept
{
    return mapped_ + range.offset;
}

void NativePlumeFrameResources::RegisterUpload(std::uint32_t id, const RenderBuffer* buffer)
{
    if (buffer)
        uploads_[id] = buffer;
    else
        uploads_.erase(id);
}

const NativePlumeTarget& NativePlumeFrameResources::Target(std::uint32_t target) const
{
    static const NativePlumeTarget kNone;
    return isOpen_ && target < open_.targets.size() ? open_.targets[target] : kNone;
}

const RenderPipelineLayout* NativePlumeFrameResources::Layout(std::uint32_t textureCount)
{
    const auto found = layouts_.find(textureCount);
    if (found != layouts_.end())
        return found->second.get();
    layoutRefusal_ = nullptr;
    auto created   = CreateNativePlumeDrawLayout(device_, textureCount);
    if (!created)
        return nullptr;
    if (!LayoutUsable(*created))
    {
        layoutRefusal_ = "pipeline layout creation";
        return nullptr;
    }
    return layouts_.emplace(textureCount, std::move(created)).first->second.get();
}

const RenderPipeline* NativePlumeFrameResources::Pipeline(const NativeDrawPlan& draw) const
{
    return draw.plumePipeline < pipelines_.size() ? pipelines_[draw.plumePipeline].pipeline.get() : nullptr;
}

const RenderBuffer* NativePlumeFrameResources::Upload(std::uint32_t buffer) const
{
    if (!buffer)
        return arena_.get();
    const auto found = uploads_.find(buffer);
    return found == uploads_.end() ? nullptr : found->second;
}

NativePlumeTables NativePlumeFrameResources::Tables(const NativeDrawPlan& draw, std::uint32_t)
{
    NativePlumeTables tables;
    if (!isOpen_)
        return tables;
    if (draw.tableId < open_.tables.size())
    {
        tables.views = open_.tables[draw.tableId].views;
        tables.cubes = open_.tables[draw.tableId].cubes;
    }
    if (draw.samplerTableId < open_.samplerTables.size())
        tables.samplers = open_.samplerTables[draw.samplerTableId];
    return tables;
}

} // namespace rerevved::gpu
