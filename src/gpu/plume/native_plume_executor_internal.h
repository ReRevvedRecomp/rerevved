#pragma once

#include "gpu/d3d12/native_resource_pool.h"
#include "gpu/plume/native_plume_executor.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rerevved::gpu::plume_exec
{

// The raw executor binds four host color slots on every pass, and a resolve may
// read any of them, so a pass owns four whatever its extra target count.
inline constexpr std::uint32_t kColorSlots = 4;

inline constexpr const char* kLostText = "native plume device lost";

inline constexpr const char* kReenteredText = "native plume executor re-entered from a callback";

class CallbackScope
{
public:
    explicit CallbackScope(bool& flag) noexcept
    : flag_(flag)
    {
        flag_ = true;
    }

    ~CallbackScope()
    {
        flag_ = false;
    }

    CallbackScope(const CallbackScope&)            = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

private:
    bool& flag_;
};

// Frame validation requires an output texture at this extent.
inline constexpr std::uint32_t kOutputWidth = 1280, kOutputHeight = 720;

inline std::string Cannot(const char* what)
{
    return std::string("native plume executor cannot record ") + what;
}

inline std::string CannotCreate(const char* what)
{
    return std::string("native plume executor cannot create ") + what;
}

constexpr std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) noexcept
{
    return (value + alignment - 1) / alignment * alignment;
}

// An empty ring restarts at a physical zero; a part that would pass the end wraps and then cannot
// fit beside the ones before it.
inline bool FitsEmptyRing(const std::uint64_t* sizes, const std::uint32_t* alignments, std::size_t count, std::uint64_t capacity)
{
    std::uint64_t at = 0;
    for (std::size_t part = 0; part < count; ++part)
    {
        if (sizes[part] > capacity)
            return false;
        at = AlignUp(at, alignments[part]) + sizes[part];
        if (at > capacity)
            return false;
    }
    return true;
}

inline const NativeRenderFrameTexture* FindDeclared(const NativeRenderFrame& frame, std::uint64_t id)
{
    for (const auto& texture : frame.textures)
        if (texture.id == id)
            return &texture;
    return nullptr;
}

// A cross-frame hit is entered in the frame's table, which takes the key (it is not used afterwards).
// False when neither holds it: the caller builds the pipeline.
template <class FrameTable, class KeptTable, class Key>
bool FindPipeline(FrameTable& frame, KeptTable& kept, bool shared, Key& key, std::uint32_t& id)
{
    if (const auto found = frame.find(key); found != frame.end())
    {
        id = found->second;
        return true;
    }
    if (shared)
        if (const auto found = kept.find(key); found != kept.end())
        {
            id = found->second.id;
            frame.emplace(std::move(key), id);
            return true;
        }
    return false;
}

inline void AppendReadbackRows(std::vector<std::uint8_t>& out, const std::uint8_t* base, std::size_t rowPitch, std::size_t rowBytes, std::size_t rows)
{
    out.reserve(out.size() + rowBytes * rows);
    if (rowPitch == rowBytes)
    {
        out.insert(out.end(), base, base + rowBytes * rows);
        return;
    }
    for (std::size_t y = 0; y < rows; ++y)
    {
        const auto* row = base + y * rowPitch;
        out.insert(out.end(), row, row + rowBytes);
    }
}

} // namespace rerevved::gpu::plume_exec

namespace rerevved::gpu
{

struct NativePlumeExecutor::Recording
{
    struct DepthImage
    {
        plume::RenderTexture* texture = nullptr;
        std::uint32_t         width = 0, height = 0, sampleCount = 0;
        bool                  presented = false;
        bool                  init      = false;
    };

    struct Attachments
    {
        bool                                 valid     = false;
        bool                                 presented = false;
        NativeRenderFramePass::Target        key;
        std::uint32_t                        id         = kNativeRecordNone;
        std::uint32_t                        colorCount = 0;
        std::array<plume::RenderTexture*, 4> color{};
        plume::RenderTexture*                depth       = nullptr;
        DepthImage*                          depthImage  = nullptr;
        std::uint64_t                        targetBatch = 0;
    };

    struct CachedTexture
    {
        plume::RenderTexture* texture = nullptr;
        NativeTextureDesc     desc;
    };

    // The owner keeps it alive for as long as the frame or its chain does.
    struct FrameTexture
    {
        Shared                owner;
        plume::RenderTexture* texture = nullptr;
        NativeTextureDesc     desc;
        bool                  imported = false;
    };

    struct StagedSurface
    {
        std::uint64_t key = 0;
        Shared        owner;
    };

    struct Snapshot
    {
        std::uint32_t                        sourcePass = 0;
        std::unique_ptr<plume::RenderBuffer> buffer;
        std::uint64_t                        bytes = 0;
    };

    const NativeRenderFrame*                  frame = nullptr;
    std::unique_ptr<NativePlumeFrameRecorder> recorder;
    std::uint64_t                             completed = 0;
    bool                                      open      = false;
    bool                                      handedOff = false;
    bool                                      prefix    = false;
    // Its state came from an open chain, so lists already queued may use it.
    bool                                         fromChain     = false;
    const std::vector<NativeRenderFrameTexture>* chainDeclared = nullptr;
    std::vector<HeldTexture>                     textures;
    Attachments                                  current;
    std::vector<Attachments>                     parked;
    std::vector<std::unique_ptr<DepthImage>>     depths;
    DepthImage*                                  depthTaken = nullptr;
    bool                                         caching    = true;

    struct LastBinds
    {
        bool           valid = false;
        NativeDrawPlan plan;
        bool           depth = false;
    } lastBinds;

    std::uint64_t batchSerial   = 0;
    std::size_t   batchCommands = 0;
    bool          batchDirty    = false;
    std::uint64_t lastValue     = 0;

    // The entries no eviction may take: those the open list uploaded or samples, and those the draw being
    // recorded names.
    std::uint64_t                                      serial = 0;
    std::vector<const NativeDrawReplayTextureVersion*> storeOpen, storePins;

    struct ConstantBlock
    {
        const std::vector<std::uint8_t>* source = nullptr;
        NativeUploadRef                  range;
    };

    std::array<ConstantBlock, 3> constants;

    std::unordered_map<std::string, CachedTexture>                 sampled;
    std::unordered_map<std::string, std::uint32_t>                 pipelines;
    std::unordered_map<std::string, std::uint32_t>                 tables, samplerTables;
    std::string                                                    tableKeyScratch, samplerKeyScratch, pipelineKeyScratch;
    std::vector<std::uint8_t>                                      pipelineStateScratch;
    std::unordered_map<const plume::RenderTexture*, std::uint32_t> singleTargets;

    std::unordered_map<std::uint64_t, FrameTexture> frameTextures;
    std::vector<StagedSurface>                      staged;
    std::vector<Shared>                             spent;
    std::vector<std::uint64_t>                      released;
    std::vector<std::uint64_t>                      placeholders;
    std::unordered_map<std::uint64_t, Shared>       retain;
    std::vector<Snapshot>                           snapshots;
    std::vector<std::uint32_t>                      snapshotSources;

    std::vector<std::pair<std::uint64_t, std::shared_ptr<NativePlumeRawReadback>>> readbacks;
    RawOutputBuffer                                                                rawOutput;

    // outputTouched: commands in the unsubmitted list changed the texture's tracked layout.
    OutputSlot* output        = nullptr;
    bool        outputTouched = false;

    const NativeRenderFrameTexture* Declared(std::uint64_t id) const
    {
        if (const auto* texture = plume_exec::FindDeclared(*frame, id))
            return texture;
        if (chainDeclared)
            for (const auto& texture : *chainDeclared)
                if (texture.id == id)
                    return &texture;
        return nullptr;
    }

    template <class Visitor>
    void ForEachDeclared(Visitor&& visit) const
    {
        for (const auto& texture : frame->textures)
            visit(texture);
        if (chainDeclared)
            for (const auto& texture : *chainDeclared)
                if (!plume_exec::FindDeclared(*frame, texture.id))
                    visit(texture);
    }
};

struct NativePlumeExecutor::Chain
{
    std::size_t                                                passCount = 0;
    bool                                                       identity  = false;
    std::vector<NativeRenderFrameTexture>                      declared;
    Recording::Attachments                                     current;
    std::vector<Recording::Attachments>                        parked;
    std::vector<std::unique_ptr<Recording::DepthImage>>        depths;
    std::unordered_map<std::uint64_t, Recording::FrameTexture> frameTextures;
    std::vector<HeldTexture>                                   textures;
    std::unordered_map<std::uint64_t, std::uint64_t>           surfaceKeys;
};

} // namespace rerevved::gpu

namespace rerevved::gpu
{

using ReadbackBufferPtr = std::unique_ptr<plume::RenderBuffer>;
using ReadbackPool      = FencedResourcePool<std::uint64_t, ReadbackBufferPtr>;
using ReadbackReturns   = ResourceReturnQueue<std::uint64_t, ReadbackBufferPtr>;

// Matches the raw readback pool's charge, which has a 64 KiB minimum.
constexpr std::uint64_t ReadbackPoolCharge(std::uint64_t bytes) noexcept
{
    return bytes < 65536 ? 65536 : bytes;
}

// The handles outlive frames and may be released on any thread, so their buffers come back through a
// queue that only the stream thread drains into the pool. Close ends the sharing at Shutdown, before
// the timeline and the device go.
struct NativePlumeReadbackHub
{
    explicit NativePlumeReadbackHub(std::uint64_t poolFrames, const NativeGpuTimeline* timeline)
    : pool(poolFrames)
    , timeline(timeline)
    {
    }

    // Stream thread only.
    ReadbackPool    pool;
    ReadbackReturns returns;

    std::mutex                                         mutex;
    const NativeGpuTimeline*                           timeline = nullptr;
    std::vector<std::weak_ptr<NativePlumeRawReadback>> live;

    bool Completed(std::uint64_t& value) noexcept;
    void Track(const std::shared_ptr<NativePlumeRawReadback>& handle);
    bool Preserve() noexcept;
    void Close(bool idle) noexcept;
};

class NativePlumeRawReadback final : public NativeRawReadback
{
public:
    NativePlumeRawReadback(std::shared_ptr<NativePlumeReadbackHub> hub, ReadbackBufferPtr buffer, std::uint64_t bytes, std::uint64_t offset, std::uint32_t rowPitch, std::uint32_t width, std::uint32_t height) noexcept;
    ~NativePlumeRawReadback() override;

    NativePlumeRawReadback(const NativePlumeRawReadback&)            = delete;
    NativePlumeRawReadback& operator=(const NativePlumeRawReadback&) = delete;

    void SetValue(std::uint64_t value) noexcept
    {
        value_.store(value, std::memory_order_release);
    }

    std::uint64_t Bytes() const noexcept override
    {
        return bytes_;
    }

    bool Read(std::vector<std::uint8_t>& texels, std::uint32_t& rowPitch, std::string& error) const override;

    bool Preserve() noexcept;

    void Close(bool idle) noexcept;

private:
    bool ReadHost(std::vector<std::uint8_t>& texels, std::uint32_t& rowPitch, std::string& error) const;

    std::shared_ptr<NativePlumeReadbackHub> hub_;
    mutable std::mutex                      mutex_;
    ReadbackBufferPtr                       buffer_;
    std::uint64_t                           bytes_, offset_;
    std::uint32_t                           rowPitch_, width_, height_;
    std::atomic<std::uint64_t>              value_{ 0 };
    std::vector<std::uint8_t>               host_;
    bool                                    hostValid_ = false;
};

} // namespace rerevved::gpu
