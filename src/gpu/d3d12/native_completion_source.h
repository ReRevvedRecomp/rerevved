#pragma once

#include "gpu/guest_d3d/native_frame_assembler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rerevved::gpu
{

class INativeFrameProducer
{
public:
    virtual ~INativeFrameProducer() = default;
    // A terminal frame. Its completion settles after native completion and,
    // for a GPU output, after the lease was published.
    virtual bool QueueFrame(NativeRenderFrame frame, std::shared_future<NativeDrawReplayResult>& completion, std::string& error) = 0;
    // The producer records requests in call order, so prefix passes queued
    // after a terminal frame start a new chain once that frame was recorded,
    // whether or not it completed.
    virtual bool          QueuePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error) = 0;
    virtual std::uint64_t CompletedFence() const                                                                                           = 0;

    virtual std::uint64_t WaitFence(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const
    {
        for (;;)
        {
            const auto fence = CompletedFence();
            if (fence >= value || std::chrono::steady_clock::now() >= deadline)
                return fence;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

struct D3D12CompletionSourceConfig
{
    std::shared_ptr<INativeFrameProducer> producer;
    // Called once for a device or runtime failure, from whichever thread
    // observed it. It may log or post UI work, but must not enter the ledger.
    std::function<void(const std::string&)>            failed;
    std::function<void(const NativeDrawReplayResult&)> observeOutput;
    // Census skips only no-submit failures outside a prefix chain, queuing
    // TakeSkippedFailure without an image. Other host-work failure or device
    // loss fails the source and stops renderer stream.
    bool census      = false;
    bool timeEncodes = false;
};

// Submit values strictly increase: prefix segments then sole-publishing
// terminal; frameless spans complete with predecessor. Completed never waits
// for GPU. Close serializes polling, freezes value, prevents polls.
class D3D12CompletionSource final : public guest_d3d::INativeCompletionSource
{
public:
    explicit D3D12CompletionSource(D3D12CompletionSourceConfig config);
    ~D3D12CompletionSource() override;

    D3D12CompletionSource(const D3D12CompletionSource&)            = delete;
    D3D12CompletionSource& operator=(const D3D12CompletionSource&) = delete;

    std::uint64_t Submit(guest_d3d::NativeCompletionSpan span, std::string& error) override;
    std::uint64_t Completed() const override;
    // Encodes the image the resolve at opMark read back. After Close the take
    // reports closing, not a failure. It also discards every older image: the
    // ledger applies Resolve records in op-mark order, so none is taken later.
    completion::GuestImageTake TakeGuestImage(std::uint64_t opMark) override;
    completion::GuestImageTake HoldGuestImage(std::uint64_t opMark, std::shared_ptr<const guest_d3d::IHeldGuestImage>& held) override;
    // Encodes a kept or in-flight image without taking it, so the ledger's
    // later take, and those of older images, still succeed. The take reuses
    // the peeked encoding: both encode the same completed readback.
    completion::GuestImageTake PeekGuestImage(std::uint64_t opMark, std::chrono::milliseconds timeout) override;
    void                       DiscardGuestImagesThrough(std::uint64_t opMark) override;
    bool                       WaitFor(std::uint64_t value, std::chrono::milliseconds timeout) override;
#if REREVVED_DEVELOPER
    bool HostStampsFor(std::uint64_t value, completion::HostStamps& out) const override;
#endif

    // Swap queues resolves ahead of the ledger, which may hold their spans on
    // a guest wait, so untaken images are kept until taken or discarded. Beyond
    // this many (about 4 MiB each at 1024x1024) one warning reports the memory.
    static constexpr std::size_t kGuestImageAlarm = 16;

    void ObserveCompletedOutputs();

    // Refuses later Submit calls with kNativeCompletionClosing. Completed()
    // stops advancing, so spans still held never release.
    void                       Close();
    std::optional<std::string> Failure() const;
    std::optional<std::string> TakeSkippedFailure();

    std::pair<std::uint64_t, std::uint64_t> GuestImageEncodes() const noexcept
    {
        return { encodeCounts->encodes.load(std::memory_order_relaxed), encodeCounts->nanoseconds.load(std::memory_order_relaxed) };
    }

    std::pair<std::uint64_t, std::uint64_t> GraphPeekWaits() const noexcept
    {
        return { graphPeeks.load(std::memory_order_relaxed), graphPeekNanoseconds.load(std::memory_order_relaxed) };
    }

    std::uint64_t GraphPeekRecordingNanoseconds() const noexcept
    {
        return graphPeekRecordingNanoseconds.load(std::memory_order_relaxed);
    }

private:
    enum class Kind : std::uint8_t
    {
        Inherit,
        Prefix,
        Terminal,
    };

    struct Pending
    {
        std::uint64_t                              value    = 0;
        Kind                                       kind     = Kind::Inherit;
        bool                                       diagnose = false;
        bool                                       chained  = false;
        std::shared_future<NativeDrawReplayResult> work;
        std::uint64_t                              resolveMark = 0;
        std::optional<guest_d3d::GuestResolveCopy> guestResolve;
        std::vector<guest_d3d::NativeSpanResolve>  resolves;
    };

    struct GuestImage
    {
        guest_d3d::GuestResolveCopy                copy;
        std::shared_future<NativeDrawReplayResult> work;
        std::shared_ptr<const NativeRawReadback>   readback;
    };

    // Shared with held images, which may encode after the source is gone.
    struct EncodeCounts
    {
        std::atomic<std::uint64_t> encodes{ 0 }, nanoseconds{ 0 };
    };

    class HeldImage;

    const guest_d3d::GuestResolveCopy* pendingResolve(std::uint64_t mark, const Pending** owner = nullptr, std::uint64_t* textureId = nullptr) const;

    std::optional<std::string> advance() const;
    void                       fail(std::string detail) const;
    void                       encode(const GuestImage& image, completion::GuestImageTake& take);
    bool                       takeImage(std::uint64_t mark, completion::GuestImageTake& take, GuestImage& entry);

    D3D12CompletionSourceConfig                  config;
    mutable std::mutex                           submitMutex;
    std::shared_ptr<EncodeCounts>                encodeCounts = std::make_shared<EncodeCounts>();
    std::atomic<std::uint64_t>                   graphPeeks{ 0 }, graphPeekNanoseconds{ 0 }, graphPeekRecordingNanoseconds{ 0 };
    std::uint64_t                                lastValue         = 0;
    unsigned                                     diagnosticOutputs = 0;
    std::uint64_t                                epoch             = 0;
    std::size_t                                  epochPassCount    = 0;
    std::optional<NativeRenderFramePass::Target> epochLastTarget;

    mutable std::mutex                                              pendingMutex;
    mutable std::deque<Pending>                                     pending;
    mutable std::map<std::uint64_t, GuestImage>                     images;
    std::map<std::uint64_t, guest_d3d::GuestResolveImage>           peeked;
    mutable std::uint64_t                                           discardedThrough = 0;
    mutable bool                                                    alarmLogged      = false;
    mutable std::vector<std::shared_future<NativeDrawReplayResult>> outputObservations;
    mutable std::atomic<std::uint64_t>                              completed{ 0 };
    std::atomic<bool>                                               closed{ false };
    mutable std::atomic<bool>                                       failed{ false };
    mutable std::mutex                                              failureMutex;
    mutable std::optional<std::string>                              failure;
    mutable std::deque<std::string>                                 skippedFailures;
#if REREVVED_DEVELOPER
    static constexpr std::size_t                                                    kStampLog = 256;
    mutable std::array<std::pair<std::uint64_t, completion::HostStamps>, kStampLog> stamped{};
    mutable std::size_t                                                             stampNext = 0, stampCount = 0;
#endif
};

} // namespace rerevved::gpu
