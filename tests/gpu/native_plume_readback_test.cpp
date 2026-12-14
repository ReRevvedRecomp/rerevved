// The Plume executor's readbacks against the raw executor's: a prefix packet's
// resolve readback, a retained frame's raw output (alone and at the end of a
// prefix chain), pool reuse, the refusals and the cancel hook. The frames are
// built by hand in the shape the frame assembler produces; each runs on both
// executors and the bytes are compared exactly.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_plume_executor.h"

#include "native_plume_debug_layer.h"
#include "native_plume_fixture_frames.h"

#include <Windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;
namespace pf  = rerevved::tests::plume_frames;
namespace mrt = rerevved::tests::mrt_frames;

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kSide = 32;

const NativeRenderFramePass::Target kPresentedTarget{ pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0 };
const NativeRenderFramePass::Target kOffscreenTarget{ kSide, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0x100 };

std::uint64_t NextKey()
{
    static std::uint64_t key = 31000;
    return ++key;
}

bool Enabled()
{
    char enabled[8]{};
    return GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) == 1 && enabled[0] == '1';
}

NativeRenderFrameResolve WholeResolve(std::uint64_t texture, std::uint32_t width, bool readback)
{
    NativeRenderFrameResolve resolve;
    resolve.textureId = texture;
    resolve.width     = width;
    resolve.height    = pf::kH;
    resolve.readback  = readback;
    return resolve;
}

// A pass that clears two patches over a background, so the image is not uniform.
NativeRenderFramePass PatchPass(const NativeRenderFramePass::Target& target, std::array<float, 4> color)
{
    NativeRenderFramePass pass;
    pass.target = target;
    pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(target.width), 16 }, 1, color));
    pass.clears.push_back(mrt::colorClear({ 5, 3, std::int32_t(target.width) - 6, 12 }, 1, { 0.9F, 0.1F, 0.5F, 0.3F }));
    return pass;
}

// One frame of one pass resolving texture 1 whole, retained under key and
// returned raw, as the assembler's resolve frames are.
NativeRenderFrame Retained(std::uint64_t key)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key });
    auto pass = PatchPass(kPresentedTarget, { 0.2F, 0.4F, 0.6F, 0.8F });
    pass.resolves.push_back(WholeResolve(1, pf::kW, false));
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

// Two packets, the second with an off-screen pass that resolves texture 7 with
// a readback, and a tail that resumes the presented pass and returns texture 1.
struct Chain
{
    std::vector<NativeRenderFrame> packets;
    NativeRenderFrame              tail;
};

// seed varies the pixels, so a reused buffer that kept an earlier cycle's bytes is caught.
Chain MakeChain(std::uint64_t key, std::uint32_t seed = 0)
{
    const float shade = 0.1F + 0.13F * float(seed % 6);
    Chain       chain;
    chain.packets.resize(2);
    chain.packets[0].identityAttachments = chain.packets[1].identityAttachments = true;
    chain.packets[1].textures.push_back({ 7, kSide, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
    auto presented      = PatchPass(kPresentedTarget, { shade, 0.4F, 0.6F, 0.8F });
    presented.presented = true;
    auto side           = PatchPass(kOffscreenTarget, { 0.7F, shade, 1.0F - shade, 1.0F });
    side.resolves.push_back(WholeResolve(7, kSide, true));
    chain.packets[0].passes = { std::move(presented) };
    chain.packets[1].passes = { std::move(side) };

    chain.tail.identityAttachments   = true;
    chain.tail.continuedPrefixPasses = 2;
    chain.tail.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key });
    NativeRenderFramePass resumed;
    resumed.target            = kPresentedTarget;
    resumed.presented         = true;
    resumed.resumeAttachments = true;
    resumed.clears.push_back(mrt::colorClear({ 30, 6, 60, 14 }, 1, { 0.3F, 0.9F - shade, 0.7F, 1.0F }));
    resumed.resolves.push_back(WholeResolve(1, pf::kW, false));
    chain.tail.passes.push_back(std::move(resumed));
    chain.tail.outputTextureId = 1;
    chain.tail.retainOnly = chain.tail.returnRawOutput = true;
    return chain;
}

void RequireNonUniform(const std::string& name, const Bytes& bytes)
{
    UNSCOPED_INFO(name << ": the raw image must not be uniform");
    REQUIRE(!bytes.empty());
    CHECK(std::any_of(bytes.begin(), bytes.end(), [&](std::uint8_t value)
                      {
                          return value != bytes.front();
                      }));
}

struct RawRenderer
{
    NativeRendererD3D12 renderer;

    RawRenderer()
    {
        std::string error;
        const bool  started = renderer.StartDrawStream(error);
        INFO("native stream: " + error);
        REQUIRE(started);
    }

    ~RawRenderer()
    {
        renderer.Shutdown();
    }

    NativeDrawReplayResult Terminal(NativeRenderFrame frame)
    {
        std::string error;
        const bool  valid = ValidateNativeRenderFrame(frame, error);
        INFO("frame validation: " + error);
        REQUIRE(valid);
        return renderer.SubmitRenderFrame(std::move(frame));
    }

    // Records the packets, then the tail; a handle reads once the tail retired.
    NativeDrawReplayResult ChainRun(Chain chain, Bytes& readback, std::uint32_t& pitch)
    {
        std::shared_ptr<const NativeRawReadback> handle;
        for (auto& packet : chain.packets)
        {
            std::shared_future<NativeDrawReplayResult> recording;
            std::string                                error;
            const bool                                 queued = renderer.QueueRenderFramePasses(std::move(packet), recording, error);
            INFO("raw prefix: " + error);
            REQUIRE(queued);
            const auto& result = recording.get();
            INFO("raw prefix: " + result.error);
            REQUIRE(result.success);
            for (const auto& [id, value] : result.rawReadbacks)
                handle = value;
        }
        auto tail = renderer.SubmitRenderFrame(std::move(chain.tail));
        REQUIRE(handle);
        std::string readError;
        REQUIRE(handle->Read(readback, pitch, readError));
        return tail;
    }
};

struct Rig
{
    std::unique_ptr<RenderInterface>     iface;
    std::unique_ptr<RenderDevice>        device;
    std::unique_ptr<NativePlumeExecutor> executor;

    bool Open(const NativePlumeExecutorOptions& options = {})
    {
        if (!rerevved::tests::plume_probe::D3D12Present())
            return false;
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        rerevved::tests::plume_debug::Attach(*device);
        auto created = NativePlumeExecutor::Create(*device, options);
        REQUIRE(created.object);
        executor = std::move(created.object);
        return true;
    }

    void Drain()
    {
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    struct PacketRun
    {
        std::shared_ptr<const NativeRawReadback> handle;
        std::vector<std::uint64_t>               values;
    };

    // Submits the packets and returns the handle of the resolve readback with the value of
    // each packet's list.
    PacketRun Packets(const Chain& chain)
    {
        PacketRun run;
        for (const auto& packet : chain.packets)
        {
            auto submit = executor->ExecutePrefix(packet, {});
            INFO("plume prefix: " + submit.error);
            REQUIRE(submit.submitted);
            run.values.push_back(submit.value);
            for (auto& [id, value] : submit.rawReadbacks)
                run.handle = value;
        }
        return run;
    }

    // The handle never reads before its value completed, and when it does not read it says so.
    // The bytes of an early read that succeeded, to be compared with the later read's.
    bool EarlyRead(const PacketRun& run, Bytes& bytes, std::uint32_t& pitch)
    {
        std::string error;
        const bool  early = run.handle->Read(bytes, pitch, error);
        if (early)
            CHECK(executor->Timeline().Completed() >= run.values.back());
        else
            CHECK(error == "raw_readback_incomplete");
        return early;
    }

    // Runs the chain; returns the readback bytes and the tail's outcome. The readback is
    // read after only the last packet's value completed, before the tail is submitted.
    NativePlumeFrameOutcome ChainRun(const Chain& chain, Bytes& readback, std::uint32_t& pitch)
    {
        NativePlumeFrameOutcome outcome;
        bool                    done = false;
        auto                    run  = Packets(chain);
        REQUIRE(run.handle);
        REQUIRE(!run.values.empty());
        REQUIRE(run.values.front() > 0);
        REQUIRE(std::is_sorted(run.values.begin(), run.values.end()));
        Bytes         earlyBytes;
        std::uint32_t earlyPitch = 0;
        const bool    early      = EarlyRead(run, earlyBytes, earlyPitch);
        REQUIRE(executor->Timeline().Wait(run.values.back(), std::chrono::steady_clock::now() + std::chrono::seconds(30)) >= run.values.back());
        std::string error;
        const bool  read = run.handle->Read(readback, pitch, error);
        INFO("plume readback: " + error);
        REQUIRE(read);
        if (early)
        {
            CHECK(earlyPitch == pitch);
            CHECK(earlyBytes == readback);
        }
        const auto tail = executor->Execute(chain.tail, [&](const NativePlumeFrameOutcome& value)
                                            {
                                                outcome = value;
                                                done    = true;
                                            });
        INFO("plume tail: " + tail.error);
        REQUIRE(tail.submitted);
        REQUIRE(tail.value > run.values.back());
        Drain();
        REQUIRE(done);
        return outcome;
    }
};

} // namespace

TEST_CASE("native_plume_readback_terminal_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    const auto expected = raw.Terminal(Retained(NextKey()));
    INFO("raw frame: " + expected.error);
    REQUIRE(expected.success);
    RequireNonUniform("raw output", expected.rawOutput);

    // The raw output of a retained frame arrives with the completion, with the
    // same texels and pitch.
    NativePlumeFrameOutcome outcome;
    bool                    done   = false;
    const auto              submit = rig.executor->Execute(Retained(NextKey()), [&](const NativePlumeFrameOutcome& value)
                                                           {
                                                  outcome = value;
                                                  done    = true;
                                                           });
    INFO(submit.error);
    REQUIRE(submit.submitted);
    rig.Drain();
    REQUIRE(done);
    CHECK(outcome.success);
    CHECK(outcome.rawRowPitch == expected.rawRowPitch);
    CHECK(outcome.rawOutput == expected.rawOutput);
}

TEST_CASE("native_plume_readback_chain_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    Bytes         rawReadback, plumeReadback;
    std::uint32_t rawPitch = 0, plumePitch = 0;
    const auto    expected = raw.ChainRun(MakeChain(NextKey()), rawReadback, rawPitch);
    INFO("raw tail: " + expected.error);
    REQUIRE(expected.success);
    RequireNonUniform("raw resolve readback", rawReadback);
    RequireNonUniform("raw chain end output", expected.rawOutput);

    const auto outcome = rig.ChainRun(MakeChain(NextKey()), plumeReadback, plumePitch);
    CHECK(outcome.success);
    CHECK(plumePitch == rawPitch);
    CHECK(plumeReadback == rawReadback);
    CHECK(outcome.rawRowPitch == expected.rawRowPitch);
    CHECK(outcome.rawOutput == expected.rawOutput);
}

TEST_CASE("native_plume_readback_pool_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // A released buffer returns at the next submission, as in the raw executor, so a later
    // run reuses it; each run has its own pixels, so a buffer that kept the earlier bytes
    // differs from the raw executor's image of the same frame.
    std::uint64_t created = 0;
    for (std::uint32_t run = 0; run < 4; ++run)
    {
        Bytes         rawRead, plumeRead;
        std::uint32_t rawPitch = 0, plumePitch = 0;
        const auto    expected = raw.ChainRun(MakeChain(NextKey(), run), rawRead, rawPitch);
        REQUIRE(expected.success);
        const auto outcome = rig.ChainRun(MakeChain(NextKey(), run), plumeRead, plumePitch);
        INFO("run " << run);
        CHECK(outcome.success);
        CHECK(plumeRead == rawRead);
        CHECK(outcome.rawOutput == expected.rawOutput);
        if (run == 1)
            created = rig.executor->Stats().readbackBuffersCreated;
    }
    const auto stats = rig.executor->Stats();
    CHECK(created >= 2);
    CHECK(stats.readbackBuffersCreated == created);
    CHECK(stats.readbackPoolHits >= 4);
}

TEST_CASE("native_plume_readback_refusals_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // A terminal frame cannot return a resolve readback, on either executor.
    auto terminal = Retained(NextKey());
    terminal.textures.push_back({ 2, kSide, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
    terminal.passes[0].resolves.push_back(WholeResolve(2, kSide, true));
    const auto plumeTerminal = rig.executor->Execute(terminal, {});
    const auto rawTerminal   = raw.renderer.SubmitRenderFrame(terminal);
    CHECK(!plumeTerminal.submitted);
    CHECK(plumeTerminal.error == rawTerminal.error);
    CHECK(rawTerminal.error.find("terminal native frame cannot return resolve readbacks") != std::string::npos);

    // A handle a consumer still holds after a Shutdown that proved the GPU idle keeps its
    // bytes, as a raw handle does.
    auto chain = MakeChain(NextKey());
    auto run   = rig.Packets(chain);
    REQUIRE(run.handle);
    const auto tail = rig.executor->Execute(chain.tail, {});
    REQUIRE(tail.submitted);
    rig.Drain();
    Bytes         before, after;
    std::uint32_t pitch = 0, afterPitch = 0;
    std::string   error;
    REQUIRE(run.handle->Read(before, pitch, error));
    RequireNonUniform("the readback", before);
    CHECK(rig.executor->Shutdown());
    CHECK(run.handle->Read(after, afterPitch, error));
    CHECK(afterPitch == pitch);
    CHECK(after == before);
}

TEST_CASE("native_plume_readback_cancel_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    // A cancelled frame takes no timeline value, submits nothing and does not
    // run its completion; the next frame runs.
    const auto before    = rig.executor->PlumeTimeline().Submitted();
    bool       completed = false;
    const auto cancelled = rig.executor->Execute(
        Retained(NextKey()), [&](const NativePlumeFrameOutcome&)
        {
            completed = true;
        },
        []()
        {
            return true;
        });
    CHECK(!cancelled.submitted);
    CHECK(cancelled.cancelled);
    CHECK(cancelled.value == 0);
    CHECK(cancelled.error == kNativePlumeCancelledText);
    CHECK(rig.executor->PlumeTimeline().Submitted() == before);
    rig.Drain();
    CHECK(!completed);

    const auto prefix = rig.executor->ExecutePrefix(
        MakeChain(NextKey()).packets[0], {}, []()
        {
            return true;
        });
    CHECK(prefix.cancelled);
    CHECK(!rig.executor->PrefixOpen());
    CHECK(rig.executor->PlumeTimeline().Submitted() == before);

    int        asked = 0;
    const auto kept  = rig.executor->Execute(
        Retained(NextKey()), {}, [&]()
        {
            ++asked;
            return false;
        });
    CHECK(kept.submitted);
    CHECK(!kept.cancelled);
    CHECK(asked == 1);
    rig.Drain();
}

namespace
{

constexpr std::uint32_t kOutWidth = 1280, kOutHeight = 720;

// A 1280x720 frame whose output is read through a gamma ramp that is not the identity. The raw
// executor's resolved output is the same gamma pass whether or not the frame also publishes.
NativeRenderFrame OutputFrame(std::uint32_t seed, bool gpuOutput, bool resolved)
{
    NativeRenderFrame frame;
    frame.textures        = { { 1, kOutWidth, kOutHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    frame.outputTextureId = 1;
    frame.returnGpuOutput = gpuOutput;
    for (std::uint32_t index = 0; index < 256; ++index)
        frame.gammaTable[index] = (index * 4) | (((index * 3 + seed) & 0x3FF) << 10) | (((255 - index) * 4) << 20);
    frame.returnResolvedOutput = resolved;
    NativeRenderFramePass pass;
    pass.target       = { kOutWidth, kOutHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    const float shade = 0.2F + 0.1F * float(seed % 5);
    pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(kOutWidth), std::int32_t(kOutHeight) }, 1, { shade, 0.3F, 0.5F, 1.0F }));
    pass.clears.push_back(mrt::colorClear({ 100, 50, 900, 400 }, 1, { 0.9F, shade, 0.1F, 1.0F }));
    pass.clears.push_back(mrt::colorClear({ 640, 300, 1200, 700 }, 1, { 0.1F, 0.8F, shade, 0.5F }));
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kOutWidth;
    resolve.height    = kOutHeight;
    resolve.samples   = { 0, 0 };
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    return frame;
}

NativeTitleOutputPublisher AcceptingPublisher(std::vector<NativeOutputHandle>& handles)
{
    return [&handles](NativeOutputHandle handle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
    {
        handles.push_back(handle);
        return std::make_shared<NativeOutputLease>(handles.size());
    };
}

} // namespace

TEST_CASE("native_plume_readback_pool_ages_on_presented_frames_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    NativePlumeExecutorOptions options;
    options.readbackPoolFrames = 2;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    {
        Bytes         readback;
        std::uint32_t pitch   = 0;
        const auto    outcome = rig.ChainRun(MakeChain(NextKey()), readback, pitch);
        REQUIRE(outcome.success);
    }
    UNSCOPED_INFO("prefix packets and the retained tail are not presented frames: nothing aged");
    CHECK(rig.executor->SeamReadbackPoolStats().evictions == 0);
    UNSCOPED_INFO("the released buffers wait in the return queue until a tick moves them");
    CHECK(rig.executor->SeamReadbackReturnedBytes() > 0);
    // Presented frames that publish a GPU output take no readback buffer: the pool is reclaimed and
    // swept by the tick alone.
    std::vector<NativeOutputHandle> handles;
    rig.executor->SetOutputPublisher(AcceptingPublisher(handles));
    for (std::uint32_t seed = 0; seed < 5; ++seed)
    {
        const auto step = rig.executor->Execute(OutputFrame(seed, true, false), {});
        INFO(step.error);
        REQUIRE(step.submitted);
        rig.Drain();
    }
    const auto stats = rig.executor->SeamReadbackPoolStats();
    UNSCOPED_INFO("a released readback buffer left by age after the limit, with no take");
    CHECK((stats.ageEvictions >= 1 && stats.idleBytes == 0 && stats.pendingBytes == 0 && rig.executor->SeamReadbackReturnedBytes() == 0));
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_readback_resolved_output_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer                     raw;
    std::vector<NativeOutputHandle> handles;
    rig.executor->SetOutputPublisher(AcceptingPublisher(handles));

    // The frame the completion source sends: a GPU output that also returns its bytes. The raw
    // executor returns them for the same frame without the publication.
    for (std::uint32_t seed = 0; seed < 3; ++seed)
    {
        const auto expected = raw.Terminal(OutputFrame(seed, false, true));
        INFO("seed " << seed << ": " << expected.error);
        REQUIRE(expected.success);
        REQUIRE(expected.resolvedOutput.size() == std::size_t(kOutWidth) * kOutHeight * 4);
        RequireNonUniform("raw resolved output", expected.resolvedOutput);

        NativePlumeFrameOutcome outcome;
        bool                    done   = false;
        const auto              submit = rig.executor->Execute(OutputFrame(seed, true, true), [&](const NativePlumeFrameOutcome& value)
                                                               {
                                                      outcome = value;
                                                      done    = true;
                                                               });
        INFO(submit.error);
        REQUIRE(submit.submitted);
        rig.Drain();
        REQUIRE(done);
        CHECK(outcome.success);
        CHECK(outcome.presenterToken != 0);
        CHECK(outcome.rawOutput.empty());
        CHECK(outcome.resolvedOutput.size() == expected.resolvedOutput.size());
        CHECK(outcome.resolvedOutput == expected.resolvedOutput);
    }
    CHECK(rig.executor->Stats().resolvedOutputReadbacks == 3);

    // Without the flag nothing is read back, and the output is published as before.
    NativePlumeFrameOutcome plain;
    const auto              submit = rig.executor->Execute(OutputFrame(0, true, false), [&](const NativePlumeFrameOutcome& value)
                                                           {
                                                  plain = value;
                                                           });
    REQUIRE(submit.submitted);
    rig.Drain();
    CHECK(plain.success);
    CHECK(plain.resolvedOutput.empty());
    CHECK(rig.executor->Stats().resolvedOutputReadbacks == 3);
}

TEST_CASE("native_plume_readback_output_slots_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    std::vector<NativeOutputHandle> handles;
    rig.executor->SetOutputPublisher(AcceptingPublisher(handles));

    // A cancelled GPU-output frame leaves its slot for the next frame: the frame after it
    // takes the other texture, not the one the first frame used.
    REQUIRE(rig.executor->Execute(OutputFrame(0, true, false), {}).submitted);
    rig.Drain();
    const auto cancelled = rig.executor->Execute(
        OutputFrame(1, true, false), {}, []()
        {
            return true;
        });
    CHECK(cancelled.cancelled);
    REQUIRE(rig.executor->Execute(OutputFrame(2, true, false), {}).submitted);
    rig.Drain();
    REQUIRE(handles.size() == 2);
    CHECK(handles[0] != handles[1]);
}

TEST_CASE("native_plume_readback_stop_on_failed_wait_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    // A publisher that throws leaves its slot unproven, so the call that comes back to it
    // fails in the wait for a slot. A stop that arrived by then is reported as a stop.
    bool throwFirst = true;
    rig.executor->SetOutputPublisher([&](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
                                     {
                                         if (std::exchange(throwFirst, false))
                                             throw std::runtime_error("publisher");
                                         return std::make_shared<NativeOutputLease>(2);
                                     });
    bool failedFirst = false;
    REQUIRE(rig.executor->Execute(OutputFrame(0, true, false), [&](const NativePlumeFrameOutcome& outcome)
                                  {
                                      failedFirst = !outcome.success;
                                  })
                .submitted);
    rig.Drain();
    CHECK(failedFirst);
    REQUIRE(rig.executor->Execute(OutputFrame(1, true, false), {}).submitted);
    rig.Drain();

    const auto failed = rig.executor->Execute(
        OutputFrame(2, true, false), {}, []()
        {
            return false;
        });
    CHECK(!failed.submitted);
    CHECK(!failed.cancelled);
    CHECK(failed.error.find("unproven") != std::string::npos);

    const auto stopped = rig.executor->Execute(
        OutputFrame(2, true, false), {}, []()
        {
            return true;
        });
    CHECK(!stopped.submitted);
    CHECK(stopped.cancelled);
    CHECK(stopped.error == kNativePlumeCancelledText);
}

namespace
{

std::vector<std::uint8_t> CompileShader(const std::string& source, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "readback", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return { bytes, bytes + code->GetBufferSize() };
}

constexpr std::uint32_t kBigWidth = 2048, kBigHeight = 4096;

// A draw of a 64x16 target that reads one texel of a 2048x4096 texture for each of its
// pixels, spread across the whole texture, so the end of the upload is read too.
NativeDrawReplayRecipe SpreadDraw(std::vector<std::uint8_t> payload)
{
    static const auto      vertex = CompileShader("float4 main(float4 p:TEXCOORD0):SV_Position { return p; }", "vs_5_1");
    static const auto      pixel  = CompileShader("Texture2D<float4> t : register(t0, space0);\n"
                                                  "float4 main(float4 p : SV_Position) : SV_Target0 { return t.Load(int3(int2(p.xy) * int2(32, 256), 0)); }",
                                                  "ps_5_1");
    NativeDrawReplayRecipe draw;
    draw.schemaVersion          = 2;
    draw.width                  = pf::kW;
    draw.height                 = pf::kH;
    draw.sampleCount            = 1;
    draw.sampleMask             = 1;
    draw.vertexShaderHash       = 1;
    draw.pixelShaderHash        = 2;
    draw.vertexShaderDxil       = vertex;
    draw.pixelShaderDxil        = pixel;
    draw.vertexAttributeCount   = 1;
    draw.vertexStrideBytes      = 16;
    draw.maskUnboundTargets     = true;
    const float positions[3][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } };
    draw.vertexData.resize(sizeof(positions));
    std::memcpy(draw.vertexData.data(), positions, sizeof(positions));
    draw.indices    = { 0, 1, 2 };
    draw.indexCount = 3;
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    draw.viewport    = { 0, 0, float(pf::kW), float(pf::kH), 0, 1 };
    draw.scissor     = { 0, 0, std::int32_t(pf::kW), std::int32_t(pf::kH) };
    auto& slot       = draw.textures[0];
    slot.width       = kBigWidth;
    slot.height      = kBigHeight;
    slot.format      = NativeDrawReplayTextureFormat::Rgba8;
    slot.mipLevels   = 1;
    slot.bytes       = std::move(payload);
    draw.textureMask = 1;
    return draw;
}

NativeRenderFrame SpreadFrame(std::vector<std::uint8_t> payload, std::uint64_t key)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key });
    NativeRenderFramePass pass;
    pass.target = kPresentedTarget;
    pass.draws.push_back(SpreadDraw(std::move(payload)));
    pass.resolves.push_back(WholeResolve(1, pf::kW, false));
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

} // namespace

TEST_CASE("native_plume_readback_large_texture_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // 32 MiB of texels with a different value at each, against the executor's 16 MiB upload
    // ring: the texture is uploaded through a buffer of its own.
    std::vector<std::uint8_t> payload(std::size_t(kBigWidth) * kBigHeight * 4);
    for (std::size_t at = 0; at < payload.size(); ++at)
        payload[at] = static_cast<std::uint8_t>((at * 2654435761ULL) >> 13);
    REQUIRE(payload.size() > rig.executor->Resources().UploadCapacity());

    const auto expected = raw.Terminal(SpreadFrame(payload, NextKey()));
    INFO("raw frame: " + expected.error);
    REQUIRE(expected.success);
    RequireNonUniform("raw output", expected.rawOutput);

    NativePlumeFrameOutcome outcome;
    bool                    done   = false;
    const auto              submit = rig.executor->Execute(SpreadFrame(payload, NextKey()), [&](const NativePlumeFrameOutcome& value)
                                                           {
                                                  outcome = value;
                                                  done    = true;
                                                           });
    INFO(submit.error);
    REQUIRE(submit.submitted);
    rig.Drain();
    REQUIRE(done);
    CHECK(outcome.success);
    CHECK(outcome.rawRowPitch == expected.rawRowPitch);
    CHECK(outcome.rawOutput == expected.rawOutput);
    CHECK(rig.executor->Stats().textureUploads == 1);
}
