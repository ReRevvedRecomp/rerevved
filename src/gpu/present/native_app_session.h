#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "gpu/d3d12/native_completion_source.h"
#include "gpu/d3d12/native_gpu_timeline.h"
#include "gpu/d3d12/native_renderer_d3d12.h"
#include "native_app_drain.h"
#include "native_presentation.h"

namespace rerevved::gpu
{

class NativePlumeProducer;
class NativePipelinePrecache;

class NativeAppEventSink
{
public:
    virtual ~NativeAppEventSink()                                                  = default;
    virtual void Event(const char* name, std::uint64_t frame, std::uint64_t value) = 0;

    virtual void Flush()
    {
    }
};

#if REREVVED_DEVELOPER
std::shared_ptr<NativeAppEventSink> OpenNativeAppTraceFile(const std::filesystem::path& path, std::string& error);
#endif

// Worker callbacks post to the UI thread; they never access the window directly.
class NativeAppSession : public std::enable_shared_from_this<NativeAppSession>, public INativeFrameProducer
{
public:
    using Tick = std::function<void(PresentResult)>;
    static std::shared_ptr<NativeAppSession> Create(void* window, std::optional<NativeRenderFrame> frame, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error);
    static std::shared_ptr<NativeAppSession> CreateGuest(void* window, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error);
    ~NativeAppSession() override;

    bool                       QueueFrame(NativeRenderFrame frame, std::shared_future<NativeDrawReplayResult>& completion, std::string& error) override;
    bool                       QueuePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error) override;
    std::uint64_t              CompletedFence() const override;
    std::uint64_t              WaitFence(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const override;
    void                       Start(Tick tick);
    void                       SetOverlayMailbox(std::shared_ptr<NativeOverlayMailbox> mailbox);
    void                       Advance();
    void                       RequestExtent(SurfaceExtent extent);
    void                       SetMinimized(bool minimized);
    void                       RequestRepaint();
    NativeAppDrain::Completion Close(std::function<void(bool)> completed = {}, std::optional<OperationDeadline> shared = std::nullopt);
    void                       Event(const char* name, std::uint64_t frame = 0, std::uint64_t value = 0);
    void                       FlushTrace();

    // Called from the guest producer's threads when a request's result settles.
    void SetCompletionNotify(std::function<void()> notify);
    // With recording enabled and a cache path, an idle shutdown attempts one save.
    bool                                          StartPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache, const std::filesystem::path& recordedFile, std::string& error);
    std::shared_ptr<const NativePipelinePrecache> PipelinePrecache() const;
#if REREVVED_DEVELOPER
    NativeDrawReplayTimingStats ProducerTiming() const noexcept;
    NativeDrawReplayCacheStats  ProducerCache() const noexcept;
    void                        EnableProducerTiming(bool enabled) noexcept;
#endif
    bool ProducerCastableGuestWords() const noexcept;

private:
    static std::shared_ptr<NativeAppSession> create(void* window, std::optional<NativeRenderFrame> frame, bool guest, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error);
    void                                     run(Tick tick);
    // False means the GPU was not proven idle, and the presentation host must then be leaked. saveBy
    // limits only the key-file lock wait.
    bool                                    ShutdownPlume(std::chrono::steady_clock::time_point saveBy);
    std::atomic<bool>                       hostLeaked_{ false };
    std::unique_ptr<NativePresentation>     session_;
    NativeRendererD3D12                     producer_;
    std::unique_ptr<NativePlumeProducer>    plume_;
    std::shared_ptr<NativePipelinePrecache> precache_;
    std::filesystem::path                   precacheFile_;
    std::atomic<bool>                       precacheSaved_{ false };
    NativeGraphicsDevice                    graphics_;
    // The producer's queue timeline, held so completion polls outlive the stream.
    std::shared_ptr<NativeGpuTimeline>  timeline_;
    std::optional<NativeRenderFrame>    frame_;
    bool                                guest_ = false;
    std::mutex                          mutex_;
    std::condition_variable             wake_;
    bool                                advance_    = true;
    bool                                minimized_  = false;
    bool                                zeroExtent_ = false;
    bool                                repaint_    = false;
    bool                                stopping_   = false;
    bool                                finished_   = false;
    bool                                drained_    = false;
    NativeAppDrain                      drain_;
    std::optional<SurfaceExtent>        requestedExtent_;
    std::shared_ptr<NativeAppEventSink> events_;
};

} // namespace rerevved::gpu
