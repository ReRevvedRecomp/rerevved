#pragma once

#include "gpu/d3d12/native_resource_pool.h"
#include "gpu/plume/native_plume_objects.h"
#include "gpu/plume/native_plume_recorder.h"

#include <plume_render_interface.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rerevved::gpu
{

// Constant ranges are bound as root descriptors, whose offsets Plume needs at
// the strictest alignment of D3D12 and Vulkan.
inline constexpr std::uint32_t kNativePlumeConstantAlignment = 256;

struct NativePlumeAdded
{
    std::uint32_t id      = kNativeRecordNone;
    const char*   refusal = nullptr;
};

// Every description field but the initial use, which the executor declares on a list.
struct NativePlumeTextureKey
{
    std::uint32_t                width = 0, height = 0, sampleCount = 1;
    std::uint16_t                arraySize = 1, mipLevels = 1;
    NativeTextureFormat          format    = NativeTextureFormat::Unknown;
    std::uint8_t                 usage     = 0;
    bool                         castable  = false;
    bool                         hasClear  = false;
    std::uint64_t                alignment = 0;
    std::array<std::uint32_t, 4> clearColor{};

    static NativePlumeTextureKey Of(const NativeTextureDesc& desc);
    friend bool                  operator==(const NativePlumeTextureKey&, const NativePlumeTextureKey&)  = default;
    friend auto                  operator<=>(const NativePlumeTextureKey&, const NativePlumeTextureKey&) = default;
};

std::uint64_t NativePlumeTextureBytes(const NativeTextureDesc& desc);
// Texel bytes rounded up to the 64 KiB D3D12 placement granule; raw charges the device's allocation size.
std::uint64_t NativePlumeStoreBytes(const NativeTextureDesc& desc);

// Views must be destroyed before their texture, and a texture's deleter may run on another
// thread, so the cache is locked.
class NativePlumeViewCache
{
public:
    struct Key
    {
        NativeTextureFormat         format = NativeTextureFormat::Unknown;
        bool                        cube   = false;
        std::array<std::uint8_t, 4> swizzle{};
        friend bool                 operator==(const Key&, const Key&) = default;
    };

    const plume::RenderTextureView* Find(const plume::RenderTexture* texture, const Key& key, std::uint64_t serial);
    const plume::RenderTextureView* Insert(const plume::RenderTexture* texture, const Key& key, std::unique_ptr<plume::RenderTextureView>& view, std::uint64_t serial);
    void                            Forget(const plume::RenderTexture* texture) noexcept;
    void                            Trim(std::size_t limit, std::uint64_t oldestLive) noexcept;
    void                            Leak() noexcept;
    std::size_t                     Size() const;

private:
    struct Entry
    {
        Key                                       key;
        std::unique_ptr<plume::RenderTextureView> view;
        std::uint64_t                             lastUse = 0;
    };

    mutable std::mutex                                                  mutex_;
    std::unordered_map<const plume::RenderTexture*, std::vector<Entry>> entries_;
    std::size_t                                                         size_ = 0;
};

struct NativePlumeTextureTally
{
    std::atomic<std::uint64_t> destroyed{ 0 };
    NativePlumeViewCache*      views = nullptr;
};

struct NativePlumeTextureDeleter
{
    NativePlumeTextureTally* tally = nullptr;

    void operator()(plume::RenderTexture* texture) const noexcept;
};

using NativePlumeTexturePtr  = std::unique_ptr<plume::RenderTexture, NativePlumeTextureDeleter>;
using NativePlumeTexturePool = FencedResourcePool<NativePlumeTextureKey, NativePlumeTexturePtr>;

// Fresh textures have unknown layout, so the caller declares their initial use.
struct NativePlumeTakenTexture
{
    NativePlumeTexturePtr texture;
    bool                  fresh   = false;
    const char*           refusal = nullptr;
    // The pool's byte count while it held the texture; pass it back to ReturnTexture.
    std::uint64_t bytes = 0;
};

struct NativePlumeTableSlot
{
    plume::RenderTexture* texture = nullptr;
    NativeTextureDesc     desc;
    NativeTextureFormat   format = NativeTextureFormat::Unknown;
    bool                  cube   = false;
    // Replay swizzle values: 0 to 3 channels, 4 zero, 5 one.
    std::array<std::uint8_t, 4> swizzle{ 0, 1, 2, 3 };
};

inline bool NativePlumeSlotIsInteger(const NativePlumeTableSlot& slot)
{
    return (slot.format == NativeTextureFormat::Unknown ? slot.desc.format : slot.format) == NativeTextureFormat::R32Uint;
}

struct NativePlumeHelperSlot
{
    plume::RenderTexture* texture = nullptr;
    bool                  stencil = false;
    // A non-identity swizzle needs format named, since the view is made for it; stencil takes none.
    std::array<std::uint8_t, 4> swizzle{ 0, 1, 2, 3 };
    NativeTextureFormat         format = NativeTextureFormat::Unknown;
};

struct NativePlumeTargetDesc
{
    std::uint32_t                        colorCount = 0;
    std::array<plume::RenderTexture*, 4> color{};
    plume::RenderTexture*                depth = nullptr;
};

struct NativePlumeFrameResourcesOptions
{
    plume::RenderShaderFormat shaderFormat = plume::RenderShaderFormat::DXIL;
    // Fills unused cube set elements with filler views, which Vulkan requires; always on for SPIR-V.
    bool fillerViews = false;
    // Without SPIR-V, tables with no cube slot share one cube set per batch by slot count and integer slots.
    bool sharedCubeSet = false;
    // A texture's views die with it only when its deleter came from TakeTexture; any other texture
    // a table names must outlive the resources.
    bool        viewCache      = false;
    std::size_t viewCacheLimit = 4096;
    // The ring capacity is rounded down to a whole number of flush atoms.
    std::uint64_t uploadBytes = 16ULL * 1024ULL * 1024ULL;
    // The size, a power of two, that batches of the upload arena are aligned and
    // flushed to, so that no two batches share a flush atom. Zero takes the
    // device's nonCoherentAtomSize on Vulkan and 256 elsewhere: Vulkan requires
    // that limit to be at most 256 bytes, so 256 is safe for any device.
    std::uint32_t flushAtomBytes    = 0;
    std::uint64_t textureIdleFrames = kPoolIdleFrames;
};

struct NativePlumeFrameResourcesStats
{
    std::uint64_t views = 0, viewDescriptors = 0, samplerDescriptors = 0;
    std::uint64_t descriptorSetsCreated = 0, descriptorSetsReused = 0;
    std::uint64_t pipelinesCreated = 0, pipelineHits = 0, shadersCreated = 0;
    std::uint64_t viewCacheHits    = 0;
    std::uint64_t pipelinesAdopted = 0, adoptedMismatches = 0;
};

struct NativePlumePrecachedPipeline
{
    std::unique_ptr<plume::RenderPipeline> pipeline;
    const char*                            refusal = nullptr;
    std::vector<std::uint8_t>              check;
};

// Called only from the resources' thread.
class NativePlumePipelineSource
{
public:
    virtual ~NativePlumePipelineSource() = default;
    // May block for a build in progress.
    virtual bool Take(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& out)                         = 0;
    virtual void Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t ns) = 0;
    virtual void Mismatched(std::span<const std::uint8_t> key)                                                      = 0;
};

// Single stream thread. The queue must be idle, every batch reclaimed or abandoned and every texture
// returned or released before destruction. A timeline value of kNativeGpuTimelineLost passed to any call
// that takes one marks the resources lost: nothing is reused and what the GPU may read is leaked.
class NativePlumeFrameResources final : public NativePlumeResources
{
public:
    using Options = NativePlumeFrameResourcesOptions;

    static NativePlumeCreated<NativePlumeFrameResources> Create(plume::RenderDevice& device, plume::RenderCommandQueue& queue, const Options& options = {});

    ~NativePlumeFrameResources() override;

    NativePlumeTakenTexture TakeTexture(const NativeTextureDesc& desc, std::uint64_t completed);
    // On false the texture stays with the caller, who keeps it alive until the fence completes.
    // bytes zero counts the texture's texel bytes.
    bool ReturnTexture(const NativeTextureDesc& desc, NativePlumeTexturePtr& texture, std::uint64_t fence, std::uint64_t bytes = 0);

    void ReleaseIdleTextures() noexcept
    {
        pool_.ReleaseIdle();
        attachmentPool_.ReleaseIdle();
    }

    void EndFrame(std::uint64_t completed) noexcept
    {
        Reclaim(completed);
        pool_.NextFrame();
        attachmentPool_.NextFrame();
    }

    static bool IsAttachment(const NativeTextureDesc& desc) noexcept
    {
        return (desc.usage & (kNativeTextureColorTarget | kNativeTextureDepthTarget)) && !(desc.usage & kNativeTextureSampled);
    }

    std::uint64_t TexturesDestroyed() const noexcept
    {
        return tally_.destroyed.load(std::memory_order_relaxed);
    }

    const NativePlumeTexturePool& TexturePool() const noexcept
    {
        return pool_;
    }

    const NativePlumeTexturePool& AttachmentPool() const noexcept
    {
        return attachmentPool_;
    }

    // Reserves the bookkeeping EndBatch needs, so it is the only call that can throw (std::bad_alloc).
    void BeginBatch(std::uint64_t completed);
    // A zero fence means the work never reached the GPU, so the objects are released at once.
    void EndBatch(std::uint64_t fence) noexcept;
    // Abandoning leaves the layouts Plume tracks changed: destroy textures the batch's lists touched
    // instead of pooling them, and call the frame recorder's ResetLayoutCache.
    void AbandonBatch() noexcept;
    void Reclaim(std::uint64_t completed) noexcept;

    std::size_t BatchesInFlight() const noexcept
    {
        return inFlight_.size() - (isOpen_ ? 1 : 0);
    }

    bool Lost() const noexcept
    {
        return lost_;
    }

    NativePlumeAdded AddTarget(const NativePlumeTargetDesc& desc);
    NativePlumeAdded AddTable(std::span<const NativePlumeTableSlot> slots);
    // Lives with the open batch, like a table.
    plume::RenderDescriptorSet* AddHelperSet(std::span<const NativePlumeHelperSlot> slots, const char*& refusal);
    // On SPIR-V, border addressing on a slot set in integerSlots is refused: Plume's SPIR-V sampler path
    // has no integer border colors.
    NativePlumeAdded AddSamplerTable(std::span<const NativeDrawReplaySampler> samplers, std::uint32_t integerSlots = 0);

    // Keys come from NativePlumePipelineKey or a caller that keys the same state more cheaply.
    // The shader bytes of the description must stay valid for the call.
    NativePlumeAdded AddPipeline(std::span<const std::uint8_t> key, const std::function<NativeGraphicsPipelineDesc()>& describe);
    NativePlumeAdded AddPipeline(const NativeGraphicsPipelineDesc& desc);
    // False when key is already held or the object has no native object; the caller then destroys it.
    // The first sourced hit describes the draw and compares its key with precached.check; on mismatch
    // the resources build their own pipeline.
    bool AdoptPipeline(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& precached);

    // The source must outlive the resources or be cleared before they are destroyed.
    void SetPipelineSource(NativePlumePipelineSource* source) noexcept
    {
        source_ = source;
    }

    std::optional<NativeUploadRef> Allocate(std::uint64_t size, std::uint32_t alignment);
    // Changes nothing but the restart of an empty ring that Allocate makes too.
    bool          CanAllocate(const std::uint64_t* sizes, const std::uint32_t* alignments, std::size_t count);
    std::uint8_t* Data(const NativeUploadRef& range) const noexcept;
    // Call after the last write of a batch and before its submission: Plume's unmap does not flush and
    // Vulkan upload memory may be noncoherent. A flush stays inside the batch's own atoms.
    bool FlushUploads();

    void SetFlushObserver(std::function<void(std::uint64_t offset, std::uint64_t size)> observer)
    {
        flushObserver_ = std::move(observer);
    }

    std::uint64_t FlushAtomBytes() const noexcept
    {
        return atom_;
    }

    // The ring capacity plus 64 KiB, so Vulkan's fixed constant buffer root descriptor range stays inside
    // the buffer at every offset.
    std::uint64_t ArenaBytes() const noexcept
    {
        return arenaBytes_;
    }

    std::uint64_t UploadCapacity() const noexcept
    {
        return capacity_;
    }

    // Wasted alignment and wrap gaps count as taken.
    std::uint64_t UploadInUse() const noexcept
    {
        return head_ - tail_;
    }

    // The buffer stays the caller's and must outlive its use; id is not zero; null removes it.
    void RegisterUpload(std::uint32_t id, const plume::RenderBuffer* buffer);

    const NativePlumeTarget&           Target(std::uint32_t target) const override;
    const plume::RenderPipelineLayout* Layout(std::uint32_t textureCount) override;
    const plume::RenderPipeline*       Pipeline(const NativeDrawPlan& draw) const override;
    const plume::RenderBuffer*         Upload(std::uint32_t buffer) const override;
    NativePlumeTables                  Tables(const NativeDrawPlan& draw, std::uint32_t recording) override;

    NativePlumeFrameResourcesStats Stats() const noexcept
    {
        return stats_;
    }

    bool HasFillers() const noexcept
    {
        return fillerViews_;
    }

    std::size_t CachedViews() const
    {
        return viewCache_ ? viewCache_->Size() : 0;
    }

private:
    struct SetKey
    {
        plume::RenderDescriptorRangeType type  = plume::RenderDescriptorRangeType::TEXTURE;
        std::uint32_t                    count = 0;
        // Vulkan helper sets of unlike textures take one binding per descriptor.
        bool split = false;
    };

    struct PooledSet
    {
        SetKey                                      key;
        std::unique_ptr<plume::RenderDescriptorSet> set;
    };

    struct TableSets
    {
        plume::RenderDescriptorSet *views = nullptr, *cubes = nullptr;
    };

    struct Batch
    {
        std::vector<NativePlumeTarget>                         targets;
        std::vector<TableSets>                                 tables;
        std::vector<plume::RenderDescriptorSet*>               samplerTables;
        std::vector<std::unique_ptr<plume::RenderFramebuffer>> framebuffers;
        std::vector<std::unique_ptr<plume::RenderTextureView>> views;
        std::vector<PooledSet>                                 sets;

        struct SharedCube
        {
            std::uint32_t               count = 0, integerSlots = 0;
            plume::RenderDescriptorSet* set = nullptr;
        };

        std::vector<SharedCube> sharedCubes;
    };

    static constexpr std::uint64_t kOpen = ~std::uint64_t(0);

    struct Filler
    {
        std::unique_ptr<plume::RenderTexture>     texture;
        std::unique_ptr<plume::RenderTextureView> view;
    };

    struct Retired
    {
        std::uint64_t fence = 0;
        std::uint64_t head  = 0;
        Batch         batch;
    };

    struct PipelineEntry
    {
        std::unique_ptr<plume::RenderPipeline> pipeline;
        const char*                            refusal = nullptr;
        std::vector<std::uint8_t>              check;
    };

    explicit NativePlumeFrameResources(plume::RenderDevice& device, const Options& options);

    bool                            CreateFillers(plume::RenderCommandQueue& queue);
    bool                            FlushRange(std::uint64_t offset, std::uint64_t size);
    void                            RestartEmptyRing() noexcept;
    plume::RenderDescriptorSet*     TakeSet(SetKey key, const char*& refusal);
    void                            ReleaseBatch(Batch& batch) noexcept;
    const plume::RenderShader*      Shader(std::span<const std::uint8_t> bytes);
    NativePlumeAdded                BuildPipeline(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc);
    NativePlumeAdded                AddSourcedPipeline(std::span<const std::uint8_t> key, const std::function<NativeGraphicsPipelineDesc()>& describe);
    NativePlumeAdded                CheckAdopted(std::span<const std::uint8_t> key, std::uint32_t id, const std::function<NativeGraphicsPipelineDesc()>& describe);
    const plume::RenderTextureView* FillerView(bool integer) const;

    plume::RenderDevice& device_;
    Options              options_;
    bool                 fillerViews_   = false;
    const char*          layoutRefusal_ = nullptr;
    // Declared before the pools: their textures report destruction here and drop views from the cache.
    std::unique_ptr<NativePlumeViewCache> viewCache_;
    NativePlumeTextureTally               tally_;
    // Serial of the newest batch in flight or open; a batch dropped from the back returns its serial.
    std::uint64_t          batchSerial_ = 0;
    NativePlumeTexturePool pool_;
    NativePlumeTexturePool attachmentPool_;

    Batch                  open_;
    bool                   isOpen_ = false;
    std::deque<Retired>    inFlight_;
    std::vector<PooledSet> freeSets_;

    // Cube fillers, float then integer.
    std::array<Filler, 2> fillers_;

    std::map<std::uint32_t, std::unique_ptr<plume::RenderPipelineLayout>> layouts_;
    std::unordered_map<std::string, std::unique_ptr<plume::RenderShader>> shaders_;
    std::unordered_map<std::string, std::uint32_t>                        pipelineIds_;
    std::vector<PipelineEntry>                                            pipelines_;
    std::map<std::string, std::unique_ptr<plume::RenderSampler>>          samplers_;

    std::unique_ptr<plume::RenderBuffer> arena_;
    std::uint8_t*                        mapped_   = nullptr;
    std::uint64_t                        capacity_ = 0, atom_ = 256;
    bool                                 PlaceUpload(std::uint64_t head, std::uint64_t size, std::uint32_t alignment, std::uint64_t& start, std::uint64_t& advance) const noexcept;
    // Positions count bytes taken since creation, wrap gaps included; the offset is the position modulo
    // the capacity. submittedHead_ is the rollback position.
    std::uint64_t                                       head_ = 0, tail_ = 0, submittedHead_ = 0, flushedHead_ = 0, batchStart_ = 0;
    std::uint64_t                                       arenaBytes_ = 0;
    bool                                                lost_       = false;
    std::map<std::uint32_t, const plume::RenderBuffer*> uploads_;

    NativePlumeFrameResourcesStats                    stats_;
    std::function<void(std::uint64_t, std::uint64_t)> flushObserver_;
    NativePlumePipelineSource*                        source_ = nullptr;
};

// Keys the active shader bytes and pipeline state; pixelShader is ignored when noPixelStage is set.
std::vector<std::uint8_t> NativePlumePipelineKey(const NativeGraphicsPipelineDesc& desc);

// Whether Plume's wrapper holds its native object; a failed creation still returns one.
bool NativePlumePipelineUsable(const plume::RenderPipeline& pipeline);
bool NativePlumeShaderUsable(const plume::RenderShader& shader);

} // namespace rerevved::gpu
