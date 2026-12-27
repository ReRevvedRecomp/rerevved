// The producer the title session runs under native_executor=plume: the named
// refusals and the forwarding timeline without a device, and on a real Plume
// D3D12 device the frames it queues, executes, retires and publishes in order,
// the refusal that leaves the stream running, the failure that ends it, and the
// shutdown that either proves the GPU idle or leaks.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/d3d12/native_resource_pool.h"
#include "gpu/native_executor.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_executor_internal.h"
#include "gpu/plume/native_plume_producer.h"
#include "gpu/present/native_presentation.h"

#include "native_plume_debug_layer.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <rex/cvar.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

REXCVAR_DECLARE(bool, native_vertex_residency);
REXCVAR_DECLARE(bool, native_vertex_residency_exact);

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace std::chrono_literals;

constexpr std::uint32_t kWidth = 1280, kHeight = 720;

// A frame the executor runs: one clear of the whole target, a resolve into the
// 1280x720 output texture and a GPU output through a gamma ramp.
NativeRenderFrame GpuFrame(float shade, bool resolvedReadback = false)
{
    NativeRenderFrame frame;
    frame.textures        = { { 1, kWidth, kHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    frame.outputTextureId = 1;
    frame.returnGpuOutput = true;
    for (std::uint32_t index = 0; index < 256; ++index)
        frame.gammaTable[index] = PackGammaEntry(index * 4, index * 4, index * 4);
    frame.returnResolvedOutput = resolvedReadback;
    NativeRenderFramePass pass;
    pass.target = { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    NativeRenderFramePass::Clear clear;
    clear.rectangle  = { 0, 0, std::int32_t(kWidth), std::int32_t(kHeight) };
    clear.color      = true;
    clear.colorValue = { shade, shade, shade, 1.0F };
    pass.clears.push_back(clear);
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kWidth;
    resolve.height    = kHeight;
    resolve.samples   = { 0, 0 };
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    std::string error;
    const bool  valid = ValidateNativeRenderFrame(frame, error);
    INFO("frame validation: " << error);
    REQUIRE(valid);
    return frame;
}

NativeTitleOutputPublisher RefusingPublisher()
{
    return [](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
    {
        return nullptr;
    };
}

// A timeline whose value the test sets; Wait honours its deadline.
class FakeTimeline final : public NativeGpuTimeline
{
public:
    std::uint64_t Completed() const override
    {
        calls.fetch_add(1);
        std::lock_guard lock(mutex);
        return value;
    }

    std::uint64_t Wait(std::uint64_t target, std::chrono::steady_clock::time_point deadline) const override
    {
        calls.fetch_add(1);
        std::unique_lock lock(mutex);
        changed.wait_until(lock, deadline, [&]
                           {
                               return value >= target;
                           });
        return value;
    }

    void Set(std::uint64_t next)
    {
        {
            std::lock_guard lock(mutex);
            value = next;
        }
        changed.notify_all();
    }

    mutable std::atomic<int>        calls{ 0 };
    mutable std::mutex              mutex;
    mutable std::condition_variable changed;
    std::uint64_t                   value = 0;
};

template <typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds limit = 10s)
{
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() >= end)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

struct Offer
{
    bool             hasHandle        = false;
    NativeOutputKind kind             = NativeOutputKind::D3D12Resource;
    std::uint64_t    value            = 0;
    std::uint64_t    completedAtOffer = 0;
    std::uint64_t    token            = 0;
};

// A publisher that records each offer and hands out a lease with the next token.
struct Offers
{
    std::mutex                                      mutex;
    std::vector<Offer>                              list;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;

    NativeTitleOutputPublisher Publisher()
    {
        return [this](NativeOutputHandle handle, NativeOutputCompletion completion) -> std::shared_ptr<NativeOutputLease>
        {
            std::lock_guard lock(mutex);
            Offer           offer;
            offer.hasHandle        = handle != nullptr;
            offer.kind             = completion.kind;
            offer.value            = completion.value;
            offer.completedAtOffer = completion.timeline ? completion.timeline->Completed() : 0;
            offer.token            = list.size() + 1;
            list.push_back(offer);
            leases.push_back(std::make_shared<NativeOutputLease>(offer.token));
            return leases.back();
        };
    }
};

struct Rig
{
    std::unique_ptr<plume::RenderInterface> iface;
    std::unique_ptr<plume::RenderDevice>    device;

    bool Open()
    {
        if (!rerevved::tests::plume_probe::D3D12Present())
            return false;
        iface = plume::CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        rerevved::tests::plume_debug::Attach(*device);
        return true;
    }
};

} // namespace

TEST_CASE("native_plume_producer_refusals", "[ctest][native-plume-producer]")
{
    NativePlumeProducer producer;
    std::string         error;

    UNSCOPED_INFO("a start without a device is refused by name");
    REQUIRE(!producer.Start(error, nullptr, RefusingPublisher()));
    REQUIRE(error.find("Plume device") != std::string::npos);

    UNSCOPED_INFO("nothing is started: no timeline, no counts, not castable");
    REQUIRE(!producer.AcquireStreamTimeline());
    REQUIRE(!producer.CastableGuestWordTextures());
    REQUIRE(!producer.Failed());

    const NativeRenderFrame                    frame = GpuFrame(0.5F);
    std::shared_future<NativeDrawReplayResult> future;

    UNSCOPED_INFO("a valid frame before the start finds the stream unavailable");
    REQUIRE(!producer.QueueFrame(frame, future, error));
    REQUIRE(error == kNativePlumeProducerUnavailable);
    REQUIRE(!future.valid());

    UNSCOPED_INFO("a terminal that continues prefix passes and a prefix packet are admitted like any request");
    auto tail                  = frame;
    tail.continuedPrefixPasses = 2;
    REQUIRE(!producer.QueueFrame(tail, future, error));
    REQUIRE(error == kNativePlumeProducerUnavailable);
    REQUIRE(!producer.QueuePasses(frame, future, error));
    REQUIRE(error == kNativePlumeProducerUnavailable);
    REQUIRE(!future.valid());

    UNSCOPED_INFO("a frame whose own bytes pass the input-size check is refused by name, whatever the stream state");
    auto huge = frame;
    huge.releasedSurfaces.reserve(kNativePlumeRequestBytes / sizeof(std::uint64_t) + 1);
    REQUIRE(!producer.QueueFrame(std::move(huge), future, error));
    REQUIRE(error == kNativePlumeProducerTooLarge);
    REQUIRE(!future.valid());

    UNSCOPED_INFO("an invalid frame is refused by validation, not as unavailable");
    NativeRenderFrame invalid;
    REQUIRE(!producer.QueueFrame(invalid, future, error));
    REQUIRE(!error.empty());
    REQUIRE(error != kNativePlumeProducerUnavailable);

    UNSCOPED_INFO("a fixture submit before the start reports the refusal in its result");
    const auto result = producer.SubmitFrame(frame);
    REQUIRE(!result.success);
    REQUIRE(result.error == kNativePlumeProducerUnavailable);

    UNSCOPED_INFO("shutdown of a stream that never started is clean and repeatable");
    producer.RequestStop();
    REQUIRE(producer.Shutdown());
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_forwarding_timeline", "[ctest][native-plume-producer]")
{
    FakeTimeline fake;
    auto         forward = std::make_shared<NativePlumeForwardingTimeline>(&fake);

    UNSCOPED_INFO("completed and a satisfied wait forward the inner value");
    REQUIRE(forward->Completed() == 0);
    fake.Set(7);
    REQUIRE(forward->Completed() == 7);
    REQUIRE(forward->Wait(5, std::chrono::steady_clock::now() + 5s) == 7);

    UNSCOPED_INFO("a wait for a later value ends when the inner timeline reaches it");
    std::promise<std::uint64_t> reached;
    auto                        reachedFuture = reached.get_future();
    std::thread                 waiter([&]
                                       {
                           reached.set_value(forward->Wait(9, std::chrono::steady_clock::now() + 20s));
                                       });
    std::this_thread::sleep_for(30ms);
    fake.Set(9);
    REQUIRE(reachedFuture.wait_for(5s) == std::future_status::ready);
    REQUIRE(reachedFuture.get() == 9);
    waiter.join();

    UNSCOPED_INFO("a wait past its deadline returns the current value without blocking");
    const auto before = std::chrono::steady_clock::now();
    REQUIRE(forward->Wait(1000, before - 1s) == 9);
    REQUIRE(std::chrono::steady_clock::now() - before < 2s);

    UNSCOPED_INFO("detaching ends a waiter inside the inner timeline within a slice and later calls never reach it");
    std::promise<std::uint64_t> detached;
    auto                        detachedFuture = detached.get_future();
    std::thread                 blocked([&]
                                        {
                            detached.set_value(forward->Wait(1000, std::chrono::steady_clock::now() + 30s));
                                        });
    std::this_thread::sleep_for(50ms);
    const auto started = std::chrono::steady_clock::now();
    forward->Detach(55);
    REQUIRE(std::chrono::steady_clock::now() - started < 2s);
    REQUIRE(detachedFuture.wait_for(5s) == std::future_status::ready);
    REQUIRE(detachedFuture.get() == 55);
    blocked.join();
    const int callsAfterDetach = fake.calls.load();
    REQUIRE(forward->Completed() == 55);
    REQUIRE(forward->Wait(1000, std::chrono::steady_clock::now() + 30s) == 55);
    REQUIRE(fake.calls.load() == callsAfterDetach);

    UNSCOPED_INFO("work that could not be proven complete reads as lost, and a wait for it ends at once");
    forward->MarkLost();
    REQUIRE(forward->Completed() == kNativeGpuTimelineLost);
    const auto lostAt = std::chrono::steady_clock::now();
    REQUIRE(forward->Wait(1000, lostAt + 30s) == kNativeGpuTimelineLost);
    REQUIRE(std::chrono::steady_clock::now() - lostAt < 2s);
}

TEST_CASE("native_plume_completion_wake", "[ctest][native-plume-producer]")
{
    FakeTimeline            fake;
    std::mutex              mutex;
    std::condition_variable changed;
    int                     notifies = 0;
    // The value the timeline held at each notify, read inside the hook.
    std::vector<std::uint64_t> observed;
    const auto                 notified = [&](int count)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 10s, [&]
                                {
                                    return notifies >= count;
                                });
    };

    {
        NativePlumeCompletionWake wake(fake, [&]
                                       {
                                           const auto      value = fake.Completed();
                                           std::lock_guard lock(mutex);
                                           observed.push_back(value);
                                           ++notifies;
                                           changed.notify_all();
                                       });
        UNSCOPED_INFO("a value the timeline reaches is announced with no other call into the timeline");
        fake.Set(3);
        REQUIRE(notified(1));
        fake.Set(4);
        REQUIRE(notified(2));
        {
            std::lock_guard lock(mutex);
            REQUIRE(observed.size() >= 2);
            REQUIRE(observed[0] >= 3);
            REQUIRE(observed.back() >= 4);
        }

        UNSCOPED_INFO("nothing is announced while the timeline stands still, and the thread ends within a slice of Stop");
        std::this_thread::sleep_for(50ms);
        {
            std::lock_guard lock(mutex);
            REQUIRE(notifies == 2);
        }
        const auto stopping = std::chrono::steady_clock::now();
        wake.Stop();
        REQUIRE(std::chrono::steady_clock::now() - stopping < 2s);
        fake.Set(9);
        std::this_thread::sleep_for(50ms);
        {
            std::lock_guard lock(mutex);
            REQUIRE(notifies == 2);
        }
        wake.Stop();
    }

    UNSCOPED_INFO("a timeline that reports lost is announced once and the thread ends");
    FakeTimeline     lost;
    std::atomic<int> lostNotifies{ 0 };
    {
        NativePlumeCompletionWake wake(lost, [&]
                                       {
                                           lostNotifies.fetch_add(1);
                                       });
        lost.Set(kNativeGpuTimelineLost);
        REQUIRE(WaitUntil([&]
                          {
                              return lostNotifies.load() == 1;
                          }));
        std::this_thread::sleep_for(50ms);
        REQUIRE(lostNotifies.load() == 1);
    }
}

TEST_CASE("native_plume_producer_frames_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Offers              offers;
    NativePlumeProducer producer;
    std::atomic<int>    notifies{ 0 };
    producer.SetCompletionNotify([&]
                                 {
                                     notifies.fetch_add(1);
                                 });
    std::string error;
    REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
    INFO(error);
    REQUIRE(producer.AcquireStreamTimeline());
    UNSCOPED_INFO("the castable answer is the device's");
    REQUIRE(producer.CastableGuestWordTextures() == rig.device->getCapabilities().castableFormats);

    // More frames than the two output slots, so slot reuse waits for the lease.
    constexpr std::size_t                                   kFrames = 6;
    std::vector<std::shared_future<NativeDrawReplayResult>> futures;
    for (std::size_t index = 0; index < kFrames; ++index)
    {
        std::shared_future<NativeDrawReplayResult> future;
        REQUIRE(producer.QueueFrame(GpuFrame(float(index) / 8.0F), future, error));
        INFO(error);
        futures.push_back(future);
    }
    std::uint64_t last = 0;
    for (std::size_t index = 0; index < kFrames; ++index)
    {
        REQUIRE(futures[index].wait_for(60s) == std::future_status::ready);
        const auto& result = futures[index].get();
        INFO("frame " << index << ": " << result.error);
        REQUIRE(result.success);
        UNSCOPED_INFO("fence values rise in submission order");
        REQUIRE(result.completionFenceValue > last);
        last = result.completionFenceValue;
        UNSCOPED_INFO("the result carries the token of the lease the publisher returned");
        REQUIRE(result.presenterToken == index + 1);
        REQUIRE(result.submittedFenceValue == 0);
    }
    {
        std::lock_guard lock(offers.mutex);
        REQUIRE(offers.list.size() == kFrames);
        for (std::size_t index = 0; index < kFrames; ++index)
        {
            UNSCOPED_INFO("each offer is a Plume texture on the timeline, complete when it was offered");
            REQUIRE(offers.list[index].hasHandle);
            REQUIRE(offers.list[index].kind == NativeOutputKind::PlumeTexture);
            REQUIRE(offers.list[index].completedAtOffer >= offers.list[index].value);
        }
    }
    const auto timeline = producer.AcquireStreamTimeline();
    REQUIRE(timeline->Completed() >= last);
    UNSCOPED_INFO("the stream thread publishes its counts after the completions ran");
    REQUIRE(WaitUntil([&]
                      {
                          const auto counts = producer.Counts();
                          return counts.framesRetired == kFrames;
                      }));
    UNSCOPED_INFO("every settled request called the notify hook");
    REQUIRE(notifies.load() >= int(kFrames));

    UNSCOPED_INFO("a fixture submit queues one frame and waits for its result");
    const auto fixture = producer.SubmitFrame(GpuFrame(0.5F));
    INFO(fixture.error);
    REQUIRE(fixture.success);
    REQUIRE(fixture.completionFenceValue > last);
    last = fixture.completionFenceValue;

    UNSCOPED_INFO("shutdown proves the GPU idle; the timeline outlives the executor at its final value");
    REQUIRE(producer.Shutdown());
    REQUIRE(timeline->Completed() >= last);
    REQUIRE(timeline->Wait(last, std::chrono::steady_clock::now()) >= last);
    UNSCOPED_INFO("later calls are refused by name");
    std::shared_future<NativeDrawReplayResult> late;
    REQUIRE(!producer.QueueFrame(GpuFrame(0.25F), late, error));
    REQUIRE(error == kNativePlumeProducerUnavailable);
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_precache_attach_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    NativePipelineKeyFileIdentity identity;
    REQUIRE(NativePipelineKeyFileIdentityOf(std::string(64, 'a'), identity));
    NativePipelinePrecacheOptions precacheOptions;
    precacheOptions.build = true;
    const auto make       = [&]
    {
        return std::make_shared<NativePipelinePrecache>(precacheOptions, NativePipelineShaderIndex{}, identity, std::vector<NativePipelineKeyEntry>{}, std::vector<NativePipelineKeyEntry>{});
    };
    std::string error;

    UNSCOPED_INFO("a producer made without the option refuses a precache, and its stream never looks for one");
    {
        Offers              offers;
        NativePlumeProducer producer;
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        const auto precache = make();
        CHECK(!producer.AttachPipelinePrecache(precache));
        CHECK(!precache->WaitFinished(std::chrono::steady_clock::now() + 100ms));
        REQUIRE(producer.Shutdown());
    }

    UNSCOPED_INFO("the session's producer logs early builds only for a recording");
    for (const auto [precache, record] : { std::pair{ true, false }, std::pair{ false, true }, std::pair{ true, true } })
    {
        NativePlumeProducer::SetDefaultPipelinePrecache(precache, record);
        const auto options = NativePlumeProducer::DefaultOptions();
        CHECK(options.pipelinePrecache);
        CHECK(options.executor.pipelineLog == record);
    }
    NativePlumeProducer::SetDefaultPipelinePrecache(false, false);
    CHECK(!NativePlumeProducer::DefaultOptions().pipelinePrecache);
    CHECK(!NativePlumeProducer::DefaultOptions().executor.pipelineLog);

    UNSCOPED_INFO("an idle stream wakes for an attached precache and starts it with no frame queued");
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        Offers                       offers;
        NativePlumeProducer::Options options;
        options.pipelinePrecache = true;
        NativePlumeProducer producer(options);
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        const auto precache = make();
        const auto attached = std::chrono::steady_clock::now();
        REQUIRE(producer.AttachPipelinePrecache(precache));
        CHECK(precache->WaitFinished(attached + 10s));
        UNSCOPED_INFO("the waiter is woken when the precache ends, not by its deadline");
        CHECK(std::chrono::steady_clock::now() - attached < 5s);
        REQUIRE(producer.Shutdown());
        UNSCOPED_INFO("a stopped producer refuses one");
        CHECK(!producer.AttachPipelinePrecache(make()));
    }
}

TEST_CASE("native_plume_producer_refusal_keeps_stream_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Offers              offers;
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
    INFO(error);

    UNSCOPED_INFO("a frame the executor refuses by name settles with its text, queues nothing and leaves the stream running");
    std::shared_future<NativeDrawReplayResult> refused;
    auto                                       file = GpuFrame(0.5F);
    file.outputPath                                 = "capture.bin";
    REQUIRE(producer.QueueFrame(std::move(file), refused, error));
    REQUIRE(refused.wait_for(60s) == std::future_status::ready);
    const auto& refusal = refused.get();
    INFO(refusal.error);
    REQUIRE(!refusal.success);
    REQUIRE(refusal.error.find("a frame output file") != std::string::npos);
    REQUIRE(refusal.submittedFenceValue == 0);
    REQUIRE(refusal.completionFenceValue == 0);
    REQUIRE(!producer.Failed());

    std::shared_future<NativeDrawReplayResult> good;
    REQUIRE(producer.QueueFrame(GpuFrame(0.5F, true), good, error));
    REQUIRE(good.wait_for(60s) == std::future_status::ready);
    INFO(good.get().error);
    REQUIRE(good.get().success);
    REQUIRE(good.get().completionFenceValue > 0);
    UNSCOPED_INFO("a frame with a resolved readback settles with the output's bytes");
    REQUIRE(good.get().resolvedOutput.size() == std::size_t(kWidth) * kHeight * 4);
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_failure_ends_stream_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, rig.device.get(), RefusingPublisher()));
    INFO(error);

    UNSCOPED_INFO("a presenter that rejects the output fails the retired frame with the raw text");
    std::shared_future<NativeDrawReplayResult> first;
    REQUIRE(producer.QueueFrame(GpuFrame(0.5F), first, error));
    REQUIRE(first.wait_for(60s) == std::future_status::ready);
    const auto& failed = first.get();
    INFO(failed.error);
    REQUIRE(!failed.success);
    REQUIRE(failed.error.find("title presentation rejected the completed native GPU output") != std::string::npos);
    REQUIRE(failed.submittedFenceValue != 0);
    UNSCOPED_INFO("the stream ended: later queue calls are refused and the failure is visible");
    REQUIRE(WaitUntil([&]
                      {
                          return producer.Failed();
                      }));
    std::shared_future<NativeDrawReplayResult> later;
    REQUIRE(!producer.QueueFrame(GpuFrame(0.5F), later, error));
    REQUIRE(error == kNativePlumeProducerUnavailable);
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_leak_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    NativePlumeProducer producer;
    std::string         error;
    // A publisher that throws leaves the slot unproven: the presenter may hold the texture.
    REQUIRE(producer.Start(error, rig.device.get(), [](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
                           {
                               throw std::runtime_error("publisher failed");
                           }));
    INFO(error);
    const auto timeline = producer.AcquireStreamTimeline();
    REQUIRE(timeline);

    std::shared_future<NativeDrawReplayResult> thrown;
    REQUIRE(producer.QueueFrame(GpuFrame(0.5F), thrown, error));
    REQUIRE(thrown.wait_for(60s) == std::future_status::ready);
    REQUIRE(!thrown.get().success);
    REQUIRE(thrown.get().error.find("threw") != std::string::npos);

    // A waiter inside the timeline when the stream is shut down is released.
    std::promise<std::uint64_t> released;
    auto                        releasedFuture = released.get_future();
    std::thread                 waiter([&]
                                       {
                           released.set_value(timeline->Wait(1u << 30, std::chrono::steady_clock::now() + 60s));
                                       });
    std::this_thread::sleep_for(50ms);
    UNSCOPED_INFO("work that could not be proven idle leaks, and the owner is told to leak the device");
    REQUIRE(!producer.Shutdown());
    REQUIRE(releasedFuture.wait_for(10s) == std::future_status::ready);
    (void)releasedFuture.get();
    waiter.join();
    UNSCOPED_INFO("the timeline never reports a value past what the drain proved: the failed frame's value or lost");
    const auto done = timeline->Completed();
    REQUIRE((done == kNativeGpuTimelineLost || done >= thrown.get().submittedFenceValue));
    REQUIRE(!producer.Shutdown());
    // The device and its interface are leaked on purpose, as the session leaks its host.
    (void)rig.device.release();
    (void)rig.iface.release();
}

namespace
{

// A prefix packet as the frame assembler builds one: a presented pass on identity
// attachments, no output. Its tail resumes the same target and resolves it.
NativeRenderFrame ChainPacket()
{
    NativeRenderFrame packet;
    packet.identityAttachments = true;
    NativeRenderFramePass pass;
    pass.target    = { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.presented = true;
    NativeRenderFramePass::Clear clear;
    clear.rectangle  = { 0, 0, std::int32_t(kWidth), std::int32_t(kHeight) };
    clear.color      = true;
    clear.colorValue = { 0.25F, 0.5F, 0.75F, 1.0F };
    pass.clears.push_back(clear);
    packet.passes.push_back(std::move(pass));
    return packet;
}

NativeRenderFrame ChainTail()
{
    NativeRenderFrame tail;
    tail.identityAttachments   = true;
    tail.continuedPrefixPasses = 1;
    tail.textures              = { { 1, kWidth, kHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    tail.outputTextureId       = 1;
    tail.returnGpuOutput       = true;
    for (std::uint32_t index = 0; index < 256; ++index)
        tail.gammaTable[index] = PackGammaEntry(index * 4, index * 4, index * 4);
    NativeRenderFramePass pass;
    pass.target                      = { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.presented                   = true;
    pass.preservePreviousAttachments = true;
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kWidth;
    resolve.height    = kHeight;
    resolve.samples   = { 0, 0 };
    pass.resolves.push_back(resolve);
    tail.passes.push_back(std::move(pass));
    return tail;
}

bool Contains(const std::string& text, const char* part)
{
    return text.find(part) != std::string::npos;
}

} // namespace

// Draws that share payload owners across passes, so the walk's dedup matters.
NativeRenderFrame SharedDrawFrame(std::size_t passes, std::size_t drawsPerPass, const std::shared_ptr<const std::vector<std::uint8_t>>& shared)
{
    NativeRenderFrame frame = ChainPacket();
    frame.passes.clear();
    for (std::size_t p = 0; p < passes; ++p)
    {
        NativeRenderFramePass pass;
        pass.target = { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
        for (std::size_t d = 0; d < drawsPerPass; ++d)
        {
            NativeDrawReplayRecipe draw;
            draw.sharedVertexData       = shared;
            draw.sharedVertexShaderDxil = shared;
            draw.vertexConstants.assign(16 + d, 0);
            pass.draws.push_back(std::move(draw));
        }
        frame.passes.push_back(std::move(pass));
    }
    return frame;
}

TEST_CASE("native_plume_frame_bytes_reused_set_matches_fresh_set", "[ctest][local-fast][native-plume-producer]")
{
    const auto shared = std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>(256, 1));
    const auto other  = std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>(64, 2));
    // Large, small, empty, large again: a stale owner from an earlier frame would drop
    // its bytes from a later frame that shares the same pointer.
    std::vector<NativeRenderFrame> frames;
    frames.push_back(SharedDrawFrame(3, 40, shared));
    frames.push_back(SharedDrawFrame(1, 2, shared));
    frames.push_back(NativeRenderFrame{});
    frames.push_back(SharedDrawFrame(2, 5, other));
    frames.push_back(ChainPacket());
    frames.push_back(ChainTail());
    frames.push_back(SharedDrawFrame(3, 40, shared));
    for (int round = 0; round < 2; ++round)
        for (const auto& frame : frames)
        {
            // A new thread starts with an empty owner set.
            const auto fresh = std::async(std::launch::async, [&]
                                          {
                                              return NativePlumeFrameBytes(frame);
                                          })
                                   .get();
            CHECK(fresh > 0);
            CHECK(NativePlumeFrameBytes(frame) == fresh);
        }
    // The shared owner is counted once however many draws name it.
    CHECK(NativePlumeFrameBytes(frames[1]) < NativePlumeFrameBytes(frames[0]));
}

TEST_CASE("native_plume_producer_stream_options", "[ctest][native-plume-producer]")
{
    const auto saved = NativePlumeProducer::DefaultQueueDepth();
    NativePlumeProducer::SetDefaultQueueDepth(1);
    REQUIRE(NativePlumeProducer::DefaultQueueDepth() == 1);
    UNSCOPED_INFO("a depth below one is one");
    NativePlumeProducer::SetDefaultQueueDepth(0);
    REQUIRE(NativePlumeProducer::DefaultQueueDepth() == 1);
    NativePlumeProducer::SetDefaultQueueDepth(saved);

    UNSCOPED_INFO("the statement names the raw stream option the producer does not apply, and the one it honours");
    const auto statement = NativePlumeStreamOptionsStatement();
    REQUIRE(Contains(statement, "native_frame_command_owners"));
    REQUIRE(Contains(statement, "native_stream_queue"));
}

// The startup refusal lists what the title's frames need that the executor refuses; the list is
// empty while it records every shape the frame assembler builds. Each
// probe is a frame shape, with the executor's own refusal for it and whether the frame assembler
// builds it (native_frame_assembler.cpp: appendGraph sets resolve.readback, resolveFrame and
// chainEnd set returnRawOutput; the completion source sets returnResolvedOutput on the first terminal
// GPU-output frames, and only the offline config.readback and outputPath have no GPU output; fitsTarget
// admits no initial samples; the adapters refuse one-dimensional textures; every resolve has its own
// texture and key; no assembler frame sets producerVersion).
TEST_CASE("native_plume_missing_parts_match_refusals", "[ctest][native-plume-producer]")
{
    struct Probe
    {
        const char*       what;
        NativeRenderFrame frame;
        bool              assemblerBuildsIt;
    };

    std::vector<Probe> probes;
    {
        auto frame            = GpuFrame(0.5F);
        frame.returnGpuOutput = false;
        frame.retainOnly      = true;
        frame.returnRawOutput = true;
        probes.push_back({ "a raw output readback", std::move(frame), true });
    }
    {
        // Only a prefix packet carries a resolve readback; the executor refuses a terminal that has one
        // when it runs, which this probe of the frame alone cannot see.
        auto frame     = ChainPacket();
        frame.textures = { { 5, 4, 4, NativeDrawReplayTextureFormat::Rgba8 } };
        NativeRenderFrameResolve resolve;
        resolve.textureId = 5;
        resolve.width     = 4;
        resolve.height    = 4;
        resolve.readback  = true;
        frame.passes[0].resolves.push_back(resolve);
        probes.push_back({ "a resolve readback of a packet", std::move(frame), true });
    }
    // The completion source asks for it on the first terminal GPU-output frames (native_completion_source.cpp:241-244).
    probes.push_back({ "a resolved output readback of a GPU output", GpuFrame(0.5F, true), true });
    {
        auto frame                 = GpuFrame(0.5F);
        frame.returnGpuOutput      = false;
        frame.outputTextureId      = 0;
        frame.returnResolvedOutput = true;
        probes.push_back({ "a resolved output readback without a GPU output", std::move(frame), false });
    }
    {
        auto frame       = GpuFrame(0.5F);
        frame.outputPath = "capture.bin";
        probes.push_back({ "a file output", std::move(frame), false });
    }
    {
        auto                   frame = GpuFrame(0.5F);
        NativeDrawReplayRecipe draw;
        draw.initialSample0 = { 1 };
        frame.passes[0].draws.push_back(std::move(draw));
        probes.push_back({ "initial samples", std::move(frame), false });
    }
    {
        auto                   frame = GpuFrame(0.5F);
        NativeDrawReplayRecipe draw;
        draw.textureMask           = 1;
        draw.textures[0].dimension = NativeDrawReplayTextureDimension::Texture1D;
        frame.passes[0].draws.push_back(std::move(draw));
        probes.push_back({ "a one-dimensional texture", std::move(frame), false });
    }
    {
        auto frame = GpuFrame(0.5F);
        frame.textures.push_back({ 77, 4, 4, NativeDrawReplayTextureFormat::Rgba8 });
        frame.surfaces.push_back({ 77, 10, 0, 0, 0, 0, 0 });
        frame.surfaces.push_back({ 77, 11, 0, 0, 0, 0, 0 });
        probes.push_back({ "one texture under two surface keys", std::move(frame), false });
    }

    for (const auto& probe : probes)
    {
        INFO(probe.what);
        const char* refusal = NativePlumeFrameRefusal(probe.frame);
        if (probe.assemblerBuildsIt)
        {
            UNSCOPED_INFO("the executor records every shape the frame assembler builds");
            REQUIRE(refusal == nullptr);
            continue;
        }
        UNSCOPED_INFO("the executor refuses the shape by name, which the assembler does not build");
        REQUIRE(refusal);
    }

    UNSCOPED_INFO("what the executor records is not refused: a tail, resumed attachments, a colour source pass, a present extent, keyed retained textures");
    REQUIRE(NativePlumeFrameRefusal(ChainTail()) == nullptr);
    auto resumed                        = GpuFrame(0.5F);
    resumed.passes[0].resumeAttachments = true;
    resumed.passes[0].colorSourcePass   = 1;
    resumed.presentExtent               = { 1920, 1080 };
    resumed.textures[0].persistentKey   = 9;
    REQUIRE(NativePlumeFrameRefusal(resumed) == nullptr);
}

TEST_CASE("native_plume_producer_prefix_chain_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Offers              offers;
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
    INFO(error);

    UNSCOPED_INFO("a packet settles at submission with success and the value of its list; its tail publishes the output");
    std::shared_future<NativeDrawReplayResult> recording, done;
    REQUIRE(producer.QueuePasses(ChainPacket(), recording, error));
    INFO(error);
    REQUIRE(producer.QueueFrame(ChainTail(), done, error));
    INFO(error);
    REQUIRE(recording.wait_for(60s) == std::future_status::ready);
    INFO(recording.get().error);
    REQUIRE(recording.get().success);
    REQUIRE(recording.get().completionFenceValue > 0);
    REQUIRE(recording.get().presenterToken == 0);
    REQUIRE(done.wait_for(60s) == std::future_status::ready);
    INFO(done.get().error);
    REQUIRE(done.get().success);
    REQUIRE(done.get().completionFenceValue > recording.get().completionFenceValue);
    REQUIRE(done.get().presenterToken == 1);

    UNSCOPED_INFO("a second chain and a plain frame run after the first ended");
    std::shared_future<NativeDrawReplayResult> second, secondTail;
    REQUIRE(producer.QueuePasses(ChainPacket(), second, error));
    REQUIRE(producer.QueueFrame(ChainTail(), secondTail, error));
    REQUIRE(secondTail.wait_for(60s) == std::future_status::ready);
    INFO(secondTail.get().error);
    REQUIRE(secondTail.get().success);
    const auto fixture = producer.SubmitFrame(GpuFrame(0.5F));
    INFO(fixture.error);
    REQUIRE(fixture.success);
    REQUIRE(!producer.Failed());
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_prefix_readable_without_a_poll_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Offers              offers;
    NativePlumeProducer producer;
    std::string         error;
    REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
    INFO(error);
    const auto timeline = producer.AcquireStreamTimeline();
    REQUIRE(timeline);

    // A packet whose tail never comes: the stream thread has no terminal to settle, and only the
    // packet's own list is left to finish. The hook reads the stream timeline, as a waiter does.
    // Each hook call records the value the stream timeline held when it ran. The first call is the packet's
    // submission settling; the list is long, so the GPU has not finished by then. Only the wake can make a
    // later call, with the packet's value reached and no further producer call.
    struct Call
    {
        std::thread::id thread;
        std::uint64_t   value;
    };

    std::mutex        mutex;
    std::vector<Call> calls;

    // Declared after the captured state, so a failed assertion stops the producer (and the wake that
    // calls the hook) before the state the hook reads is destroyed.
    struct StopOnExit
    {
        NativePlumeProducer& producer;

        ~StopOnExit()
        {
            producer.SetCompletionNotify({});
            producer.RequestStop();
            producer.Shutdown();
        }
    } stopOnExit{ producer };

    producer.SetCompletionNotify([&]
                                 {
                                     const auto      value = timeline->Completed();
                                     std::lock_guard lock(mutex);
                                     calls.push_back({ std::this_thread::get_id(), value });
                                 });
    std::shared_future<NativeDrawReplayResult> recording;
    // Many full-target clears keep the list on the GPU long after the packet is submitted.
    auto packet = ChainPacket();
    REQUIRE(!packet.passes[0].clears.empty());
    packet.passes[0].clears.resize(4000, packet.passes[0].clears.front());
    REQUIRE(producer.QueuePasses(std::move(packet), recording, error));
    INFO(error);
    REQUIRE(recording.wait_for(60s) == std::future_status::ready);
    REQUIRE(recording.get().success);
    const auto value = recording.get().completionFenceValue;
    REQUIRE(value > 0);
    UNSCOPED_INFO("a hook call from another thread than the submission's announces the packet's list as finished");
    // The submission settles on the stream thread, before the list finishes. Only the wake thread can
    // announce the packet's value from a different thread with no further producer call.
    REQUIRE(WaitUntil([&]
                      {
                          std::lock_guard lock(mutex);
                          return !calls.empty() && std::any_of(calls.begin() + 1, calls.end(), [&](const Call& call)
                                                               {
                                                                   return call.thread != calls.front().thread && call.value >= value;
                                                               });
                      },
                      30s));
    REQUIRE(producer.Shutdown());
}

TEST_CASE("native_plume_producer_broken_chain_ends_stream_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    UNSCOPED_INFO("a frame that interrupts an open chain ends the stream, as in the raw stream");
    {
        Offers              offers;
        NativePlumeProducer producer;
        std::string         error;
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        std::shared_future<NativeDrawReplayResult> recording, interrupting;
        REQUIRE(producer.QueuePasses(ChainPacket(), recording, error));
        REQUIRE(producer.QueueFrame(GpuFrame(0.5F), interrupting, error));
        REQUIRE(interrupting.wait_for(60s) == std::future_status::ready);
        REQUIRE(!interrupting.get().success);
        REQUIRE(Contains(interrupting.get().error, "must continue the recorded prefix as a tail"));
        REQUIRE(WaitUntil([&]
                          {
                              return producer.Failed();
                          }));
        std::shared_future<NativeDrawReplayResult> later;
        REQUIRE(!producer.QueuePasses(ChainPacket(), later, error));
        REQUIRE(error == kNativePlumeProducerUnavailable);
        REQUIRE(producer.Shutdown());
    }

    UNSCOPED_INFO("a tail without a chain ends the stream");
    {
        Offers              offers;
        NativePlumeProducer producer;
        std::string         error;
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        std::shared_future<NativeDrawReplayResult> orphan;
        REQUIRE(producer.QueueFrame(ChainTail(), orphan, error));
        REQUIRE(orphan.wait_for(60s) == std::future_status::ready);
        REQUIRE(!orphan.get().success);
        REQUIRE(Contains(orphan.get().error, "continues a prefix the renderer does not hold"));
        REQUIRE(WaitUntil([&]
                          {
                              return producer.Failed();
                          }));
        REQUIRE(producer.Shutdown());
    }

    UNSCOPED_INFO("a packet the executor refuses by name ends the stream, while the same refusal outside a chain does not");
    {
        Offers              offers;
        NativePlumeProducer producer;
        std::string         error;
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        auto packet     = ChainPacket();
        packet.textures = { { 5, 4, 4, NativeDrawReplayTextureFormat::Rgba8 } };
        NativeRenderFrameResolve resolve;
        resolve.textureId = 5;
        resolve.width     = 4;
        resolve.height    = 4;
        packet.passes[0].resolves.push_back(resolve);
        packet.surfaces = { { 5, 1 }, { 5, 2 } };
        std::shared_future<NativeDrawReplayResult> refused;
        REQUIRE(producer.QueuePasses(std::move(packet), refused, error));
        REQUIRE(refused.wait_for(60s) == std::future_status::ready);
        REQUIRE(!refused.get().success);
        REQUIRE(Contains(refused.get().error, "one texture under two surface keys"));
        REQUIRE(refused.get().submittedFenceValue == 0);
        REQUIRE(WaitUntil([&]
                          {
                              return producer.Failed();
                          }));
        REQUIRE(producer.Shutdown());
    }
}

TEST_CASE("native_plume_apply_stream_cvars", "[ctest][native-plume-producer]")
{
    const struct Saved
    {
        bool        residencyCvar = REXCVAR_GET(native_vertex_residency);
        bool        exactCvar     = REXCVAR_GET(native_vertex_residency_exact);
        bool        residency     = NativePlumeProducer::DefaultVertexResidency();
        bool        exact         = NativePlumeProducer::DefaultVertexResidencyExact();
        std::size_t depth         = NativePlumeProducer::DefaultQueueDepth();
        std::size_t held          = NativePlumeProducer::DefaultHeldTerminals();

        ~Saved()
        {
            NativePlumeProducer::SetDefaultHeldTerminals(held);
            REXCVAR_SET(native_vertex_residency, residencyCvar);
            REXCVAR_SET(native_vertex_residency_exact, exactCvar);
            NativePlumeProducer::SetDefaultVertexResidency(residency, exact);
            NativePlumeProducer::SetDefaultQueueDepth(depth);
        }
    } saved;

    // Admission: native_direct_stream with a native_stream_queue picks the held-terminal rule with the
    // raw clamp of 1 to 4; either one false keeps the request-depth rule.
    for (const bool direct : { false, true })
        for (const std::uint32_t count : { 0U, 1U, 3U, 9U })
            for (const bool queue : { false, true })
            {
                INFO("direct " << direct << " count " << count << " queue " << queue);
                NativePlumeApplyStreamCvars(queue, direct, count);
                const std::size_t clamped = std::clamp<std::uint32_t>(count, 1, 4);
                CHECK(NativePlumeProducer::DefaultOptions().heldTerminals == (direct && queue ? clamped : 0));
            }

    // The function the app calls at startup copies each cvar into the options the session builds a producer with.
    for (const bool residency : { false, true })
        for (const bool exact : { false, true })
            for (const bool queue : { false, true })
            {
                INFO("residency " << residency << " exact " << exact << " queue " << queue);
                // The defaults start opposite to what the cvars say, so only the forwarding can set them right.
                NativePlumeProducer::SetDefaultVertexResidency(!residency, !exact);
                NativePlumeProducer::SetDefaultQueueDepth(queue ? 1 : 7);
                REXCVAR_SET(native_vertex_residency, residency);
                REXCVAR_SET(native_vertex_residency_exact, exact);
                NativePlumeApplyStreamCvars(queue, true, 3);
                const auto options = NativePlumeProducer::DefaultOptions();
                CHECK(options.executor.vertexResidency == residency);
                CHECK(options.executor.vertexResidencyExact == exact);
                CHECK(options.queueDepth == (queue ? NativeRendererD3D12::kDrawStreamQueueDepth : 1));
            }
}

TEST_CASE("native_plume_producer_residency_options_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    const struct Saved
    {
        bool residency = NativePlumeProducer::DefaultVertexResidency();
        bool exact     = NativePlumeProducer::DefaultVertexResidencyExact();

        ~Saved()
        {
            NativePlumeProducer::SetDefaultVertexResidency(residency, exact);
        }
    } saved;

    struct Case
    {
        bool          residency, exact;
        std::uint64_t mode;
    };

    for (const Case& option : { Case{ true, false, 1 }, Case{ true, true, 2 }, Case{ false, false, 0 }, Case{ false, true, 0 } })
    {
        NativePlumeProducer::SetDefaultVertexResidency(option.residency, option.exact);
        const auto options = NativePlumeProducer::DefaultOptions();
        INFO("residency " << option.residency << " exact " << option.exact);
        UNSCOPED_INFO("the options the session builds carry both settings");
        CHECK(options.executor.vertexResidency == option.residency);
        CHECK(options.executor.vertexResidencyExact == option.exact);
        Rig rig;
        if (!rig.Open())
            SKIP("no D3D12 device is present");
        Offers              offers;
        NativePlumeProducer producer(options);
        std::string         error;
        REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
        INFO(error);
        UNSCOPED_INFO("the executor the producer made runs the table in that mode");
        // Statistics are published while timing is on.
        producer.SetTiming(true);
        std::shared_future<NativeDrawReplayResult> future;
        REQUIRE(producer.QueueFrame(GpuFrame(0.5F), future, error));
        INFO(error);
        REQUIRE(future.get().success);
        // The stream thread publishes after the request, which can be after the future settles.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (producer.ExecutorStats().framesSubmitted == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(producer.ExecutorStats().framesSubmitted > 0);
        CHECK(producer.ExecutorStats().residentMode == option.mode);
        producer.RequestStop();
        REQUIRE(producer.Shutdown());
    }
}

// The admission bookkeeping the producer queues through, without a device.
namespace
{

NativePlumeAdmissionLimits Terminals(std::size_t held)
{
    return { 2, held };
}

// The gate and what its callers share. Callers hold it by shared_ptr so a thread that outlives a failed
// test still touches live state.
struct GateRig
{
    NativePlumeAdmission    gate;
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    unavailable = false;

    explicit GateRig(const NativePlumeAdmissionLimits& limits)
    : gate(limits)
    {
    }
};

// A caller queuing one request through the gate, as Enqueue does under the producer's mutex. Its
// destructor makes the gate unavailable and wakes everyone; a thread that still has not settled
// after that (the gate ignored it) is detached, so a failed test cannot hang.
struct Caller
{
    std::shared_ptr<GateRig>           rig;
    std::shared_ptr<std::atomic<bool>> doneFlag = std::make_shared<std::atomic<bool>>(false);
    std::thread                        thread;

    Caller(std::shared_ptr<GateRig> shared, bool prefix, std::uint64_t bytes)
    : rig(std::move(shared))
    {
        thread = std::thread([rig = rig, done = doneFlag, prefix, bytes]
                             {
                                 std::unique_lock lock(rig->mutex);
                                 rig->gate.Wait(lock, rig->cv, prefix, [&rig]
                                                {
                                                    return rig->unavailable;
                                                });
                                 if (!rig->unavailable)
                                     rig->gate.Admit(prefix, bytes);
                                 done->store(true);
                             });
    }

    ~Caller()
    {
        {
            std::lock_guard lock(rig->mutex);
            rig->unavailable = true;
        }
        rig->cv.notify_all();
        if (Settled(5s))
            thread.join();
        else
            thread.detach();
    }

    bool Done() const
    {
        return doneFlag->load();
    }

    // False if the thread did not settle within the bound: a hang, not a measurement.
    bool Settled(std::chrono::seconds bound = 30s) const
    {
        const auto deadline = std::chrono::steady_clock::now() + bound;
        while (!doneFlag->load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return doneFlag->load();
    }
};

// True once count callers are asleep inside the gate's wait; the gate's mutex orders it after each one began.
bool BlockedCallers(GateRig& rig, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        {
            std::lock_guard lock(rig.mutex);
            if (rig.gate.Blocked() == count)
                return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

} // namespace

TEST_CASE("native_plume_admission_prefix_passes_at_the_terminal_cap", "[ctest][native-plume-producer]")
{
    NativePlumeAdmission gate(Terminals(3));
    for (int index = 0; index < 3; ++index)
    {
        REQUIRE(gate.HasSlot(false));
        gate.Admit(false, 10);
    }
    UNSCOPED_INFO("at the cap a terminal has no slot and a prefix packet still has one");
    CHECK(!gate.HasSlot(false));
    CHECK(gate.HasSlot(true));
    for (int index = 0; index < 5; ++index)
    {
        REQUIRE(gate.HasSlot(true));
        gate.Admit(true, 10);
    }
    CHECK(gate.Requests() == 8);
    CHECK(gate.Terminals() == 3);
    CHECK(gate.Bytes() == 80);

    UNSCOPED_INFO("held bytes never close the gate, however many are charged");
    NativePlumeAdmission heavy(Terminals(3));
    heavy.Admit(true, std::uint64_t(1) << 40);
    CHECK(heavy.HasSlot(true));
    CHECK(heavy.HasSlot(false));
    CHECK(heavy.Bytes() == (std::uint64_t(1) << 40));

    UNSCOPED_INFO("releasing a terminal frees a terminal slot, releasing a packet does not");
    gate.Release(true, 10);
    CHECK(!gate.HasSlot(false));
    gate.Release(false, 10);
    CHECK(gate.HasSlot(false));
    CHECK(gate.Requests() == 6);
    CHECK(gate.Terminals() == 2);

    UNSCOPED_INFO("the peaks are the most held at once");
    const auto stats = gate.Stats();
    CHECK(stats.peakRequests == 8);
    CHECK(stats.peakTerminals == 3);
    CHECK(stats.waits == 0);
}

TEST_CASE("native_plume_admission_request_depth_rule", "[ctest][native-plume-producer]")
{
    UNSCOPED_INFO("heldTerminals 0 is the old rule: queueDepth requests of either kind, packets included");
    NativePlumeAdmission gate(Terminals(0));
    gate.Admit(true, 1);
    CHECK(gate.HasSlot(true));
    gate.Admit(false, 1);
    CHECK(!gate.HasSlot(true));
    CHECK(!gate.HasSlot(false));
    gate.Release(true, 1);
    CHECK(gate.HasSlot(true));
}

TEST_CASE("native_plume_admission_slot_released_before_bytes", "[ctest][native-plume-producer]")
{
    UNSCOPED_INFO("a terminal whose slot is released keeps its bytes charged, and the next terminal fits by slot whatever they are");
    NativePlumeAdmission gate(Terminals(1));
    gate.Admit(false, 600);
    CHECK(!gate.HasSlot(false));
    gate.ReleaseSlot(false);
    CHECK(gate.Requests() == 0);
    CHECK(gate.Terminals() == 0);
    CHECK(gate.Bytes() == 600);
    CHECK(gate.HasSlot(false));
    gate.ReleaseBytes(600);
    CHECK(gate.Bytes() == 0);
    CHECK(gate.HasSlot(false));
}

TEST_CASE("native_plume_admission_terminal_blocks_and_wakes_on_release", "[ctest][native-plume-producer]")
{
    const auto rig   = std::make_shared<GateRig>(Terminals(2));
    auto&      gate  = rig->gate;
    auto&      mutex = rig->mutex;
    {
        std::lock_guard lock(mutex);
        gate.Admit(false, 10);
        gate.Admit(false, 10);
    }
    UNSCOPED_INFO("a prefix packet passes without waiting while the terminals are at the cap");
    {
        Caller packet(rig, true, 10);
        REQUIRE(packet.Settled());
    }
    CHECK(gate.Stats().waits == 0);
    {
        // The finished caller made the gate unavailable; the terminal below must wait on the cap.
        std::lock_guard lock(mutex);
        rig->unavailable = false;
    }

    Caller terminal(rig, false, 10);
    UNSCOPED_INFO("the terminal is asleep in the gate, so it has not settled, until the stream finishes one it holds");
    REQUIRE(BlockedCallers(*rig, 1));
    CHECK(!terminal.Done());
    {
        std::lock_guard lock(mutex);
        CHECK(gate.Terminals() == 2);
        gate.Release(false, 10);
    }
    rig->cv.notify_all();
    REQUIRE(terminal.Settled());
    {
        std::lock_guard lock(mutex);
        CHECK(gate.Terminals() == 2);
    }

    // Counts are exact; the duration only has to be recorded and split by cause.
    const auto stats = gate.Stats();
    CHECK(stats.waits == 1);
    CHECK(stats.waitNanoseconds > 0);
    CHECK(stats.causeWaits[NativePlumeAdmissionStats::Slot] == 1);
    CHECK(stats.causeNanoseconds[NativePlumeAdmissionStats::Slot] == stats.waitNanoseconds);
    CHECK(stats.causeWaits[NativePlumeAdmissionStats::Bytes] == 0);
    CHECK(stats.peakTerminals == 2);
    CHECK(stats.peakRequests == 3);
}

TEST_CASE("native_plume_admission_held_bytes_never_wait", "[ctest][native-plume-producer]")
{
    const auto rig  = std::make_shared<GateRig>(Terminals(3));
    auto&      gate = rig->gate;
    {
        std::lock_guard lock(rig->mutex);
        gate.Admit(true, std::uint64_t(1) << 40);
    }
    UNSCOPED_INFO("a packet with a free slot is admitted at once, however many bytes are held");
    Caller packet(rig, true, std::uint64_t(1) << 40);
    REQUIRE(packet.Settled());
    std::lock_guard lock(rig->mutex);
    const auto      stats = gate.Stats();
    CHECK(stats.waits == 0);
    CHECK(stats.causeWaits[NativePlumeAdmissionStats::Bytes] == 0);
    CHECK(gate.Bytes() == (std::uint64_t(2) << 40));
}

TEST_CASE("native_plume_admission_stop_releases_a_blocked_waiter", "[ctest][native-plume-producer]")
{
    const auto rig  = std::make_shared<GateRig>(Terminals(1));
    auto&      gate = rig->gate;
    {
        std::lock_guard lock(rig->mutex);
        gate.Admit(false, 10);
    }
    UNSCOPED_INFO("the producer's stop, failure or end sets the unavailable condition and wakes every waiter");
    Caller terminal(rig, false, 10);
    Caller second(rig, false, 10);
    REQUIRE(BlockedCallers(*rig, 2));
    CHECK(!terminal.Done());
    CHECK(!second.Done());
    {
        std::lock_guard lock(rig->mutex);
        rig->unavailable = true;
    }
    rig->cv.notify_all();
    REQUIRE(terminal.Settled());
    REQUIRE(second.Settled());
    UNSCOPED_INFO("neither was admitted, and the wait that ended it is counted");
    std::lock_guard lock(rig->mutex);
    CHECK(gate.Requests() == 1);
    CHECK(gate.Stats().waits == 2);
}

TEST_CASE("native_plume_producer_held_terminals_keep_order_gpu", "[ctest][native-plume-producer][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Offers                       offers;
    NativePlumeProducer::Options options;
    options.heldTerminals = 3;
    NativePlumeProducer producer(options);
    std::string         error;
    REQUIRE(producer.Start(error, rig.device.get(), offers.Publisher()));
    INFO(error);

    UNSCOPED_INFO("more chains than held terminals are queued back to back; their lists submit in call order");
    constexpr int                                           chains = 8;
    std::vector<std::shared_future<NativeDrawReplayResult>> recordings(chains), tails(chains);
    for (int index = 0; index < chains; ++index)
    {
        REQUIRE(producer.QueuePasses(ChainPacket(), recordings[index], error));
        INFO(error);
        REQUIRE(producer.QueueFrame(ChainTail(), tails[index], error));
        INFO(error);
    }
    std::uint64_t previous = 0;
    for (int index = 0; index < chains; ++index)
    {
        REQUIRE(recordings[index].wait_for(60s) == std::future_status::ready);
        REQUIRE(tails[index].wait_for(60s) == std::future_status::ready);
        INFO(tails[index].get().error);
        REQUIRE(recordings[index].get().success);
        REQUIRE(tails[index].get().success);
        CHECK(recordings[index].get().completionFenceValue > previous);
        CHECK(tails[index].get().completionFenceValue > recordings[index].get().completionFenceValue);
        previous = tails[index].get().completionFenceValue;
    }
    const auto stats = producer.AdmissionStats();
    CHECK(stats.peakTerminals <= 3);
    REQUIRE(!producer.Failed());
    producer.RequestStop();
    REQUIRE(producer.Shutdown());
}

namespace
{

// A table that counts its lookups.
template <class Value>
struct CountingTable
{
    std::unordered_map<std::string, Value> map;
    int                                    finds = 0;

    auto find(const std::string& key)
    {
        ++finds;
        return map.find(key);
    }

    auto end()
    {
        return map.end();
    }

    template <class... Args>
    auto emplace(Args&&... args)
    {
        return map.emplace(std::forward<Args>(args)...);
    }
};

struct KeptEntry
{
    std::uint32_t id = 0;
};

} // namespace

TEST_CASE("native_plume_pipeline_memo_second_lookup_only_on_a_miss", "[ctest][local-fast][native-plume-producer]")
{
    using rerevved::gpu::plume_exec::FindPipeline;
    CountingTable<std::uint32_t> frame;
    CountingTable<KeptEntry>     kept;
    frame.map.emplace("local", 7);
    kept.map.emplace("kept", KeptEntry{ 9 });
    kept.map.emplace("local", KeptEntry{ 99 });
    std::uint32_t id = 0;

    // A hit in the frame's table never reaches the cross-frame memo, and its id wins.
    std::string key = "local";
    CHECK(FindPipeline(frame, kept, true, key, id));
    CHECK(id == 7);
    CHECK(frame.finds == 1);
    CHECK(kept.finds == 0);

    // A miss there looks in the memo once, and the hit is entered in the frame's table.
    key = "kept";
    CHECK(FindPipeline(frame, kept, true, key, id));
    CHECK(id == 9);
    CHECK(frame.finds == 2);
    CHECK(kept.finds == 1);
    CHECK(frame.map.at("kept") == 9);
    key = "kept";
    CHECK(FindPipeline(frame, kept, true, key, id));
    CHECK(kept.finds == 1);

    // A full miss leaves both tables unchanged and the id untouched.
    id  = 1234;
    key = "absent";
    CHECK(!FindPipeline(frame, kept, true, key, id));
    CHECK(id == 1234);
    CHECK(key == "absent");
    CHECK(kept.finds == 2);
    CHECK(frame.map.size() == 2);

    // A pair that is not shareable never consults the memo, even for a key it holds.
    key = "kept2";
    kept.map.emplace("kept2", KeptEntry{ 5 });
    const int before = kept.finds;
    CHECK(!FindPipeline(frame, kept, false, key, id));
    CHECK(kept.finds == before);
}

TEST_CASE("native_plume_readback_rows_match_row_by_row_copy", "[ctest][local-fast][native-plume-producer]")
{
    using rerevved::gpu::plume_exec::AppendReadbackRows;
    std::vector<std::uint8_t> source(64 * 5);
    for (std::size_t i = 0; i < source.size(); ++i)
        source[i] = static_cast<std::uint8_t>(i * 7 + 3);
    for (const std::size_t pitch : { std::size_t{ 16 }, std::size_t{ 64 } })
    {
        std::vector<std::uint8_t> expected;
        for (std::size_t y = 0; y < 5; ++y)
            expected.insert(expected.end(), source.begin() + y * pitch, source.begin() + y * pitch + 16);
        std::vector<std::uint8_t> actual;
        AppendReadbackRows(actual, source.data(), pitch, 16, 5);
        CHECK(actual == expected);
        CHECK(actual.size() == 80);
    }
    std::vector<std::uint8_t> none;
    AppendReadbackRows(none, source.data(), 16, 16, 0);
    CHECK(none.empty());
}

TEST_CASE("native_plume_outcome_output_moves_to_the_result_exactly", "[ctest][local-fast][native-plume-producer]")
{
    NativePlumeFrameOutcome outcome;
    outcome.rawOutput.assign({ 1, 2, 3, 4, 5, 6, 7, 8 });
    outcome.resolvedOutput.assign({ 9, 8, 7, 6 });
    outcome.rawRowPitch                    = 8;
    const auto* const      rawStorage      = outcome.rawOutput.data();
    const auto* const      resolvedStorage = outcome.resolvedOutput.data();
    NativeDrawReplayResult result;
    MoveOutcomeOutput(outcome, result);
    CHECK(result.rawOutput == std::vector<std::uint8_t>{ 1, 2, 3, 4, 5, 6, 7, 8 });
    CHECK(result.resolvedOutput == std::vector<std::uint8_t>{ 9, 8, 7, 6 });
    CHECK(result.rawRowPitch == 8);
    // The same allocations, so the bytes were not copied.
    CHECK(result.rawOutput.data() == rawStorage);
    CHECK(result.resolvedOutput.data() == resolvedStorage);

    // A frame with no output hands over empty vectors and a zero pitch.
    NativePlumeFrameOutcome empty;
    NativeDrawReplayResult  emptyResult;
    MoveOutcomeOutput(empty, emptyResult);
    CHECK(emptyResult.rawOutput.empty());
    CHECK(emptyResult.resolvedOutput.empty());
    CHECK(emptyResult.rawRowPitch == 0);
}
