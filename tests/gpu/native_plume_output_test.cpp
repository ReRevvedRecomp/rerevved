// The Plume executor's GPU output: a frame the executor recorded is published as a
// PlumeTexture, the presenter shows it, and its capture matches the raw
// executor's. Slot reuse waits for the consumer, and the publisher's refusals
// reach the frame's outcome.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_executor.h"
#include "gpu/present/native_presentation.h"

#include "native_plume_debug_layer.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace std::chrono_literals;

constexpr std::uint32_t kWidth = 1280, kHeight = 720;

struct Gamma
{
    std::array<std::uint32_t, 256> entries{};
    std::array<std::uint32_t, 256> red{}, green{}, blue{};
};

// Distinct non-identity ramps per channel, so a missing, doubled or swapped ramp
// changes every pixel it touches.
Gamma MakeGamma(std::uint32_t generation)
{
    Gamma gamma;
    for (std::uint32_t index = 0; index < 256; ++index)
    {
        gamma.red[index]     = generation == 0 ? index * 4 : 1023 - index * 4;
        gamma.green[index]   = generation == 0 ? 1023 - index * 4 : (index * index * 1023 + 32512) / 65025;
        gamma.blue[index]    = generation == 0 ? (index * index * 1023 + 32512) / 65025 : (index * 37 + 5) % 1024;
        gamma.entries[index] = PackGammaEntry(gamma.red[index], gamma.green[index], gamma.blue[index]);
    }
    return gamma;
}

struct Box
{
    std::int32_t                left, top, right, bottom;
    std::array<std::uint8_t, 3> rgb;
};

std::vector<Box> Boxes()
{
    std::vector<Box> boxes;
    boxes.push_back({ 0, 0, kWidth, kHeight, { 0, 0, 0 } });
    for (std::int32_t stripe = 0; stripe < 32; ++stripe)
        boxes.push_back({ stripe * 40, 0, (stripe + 1) * 40, kHeight, { std::uint8_t(stripe * 8 + 3), std::uint8_t(255 - stripe * 8), std::uint8_t((stripe * 37 + 11) % 256) } });
    // Asymmetric markers expose a flip or a channel swap.
    boxes.push_back({ 0, 0, 100, 50, { 250, 240, 230 } });
    boxes.push_back({ 1180, 670, 1280, 720, { 5, 15, 25 } });
    boxes.push_back({ 600, 300, 700, 420, { 128, 64, 32 } });
    return boxes;
}

NativeRenderFrame OutputFrame(const Gamma& gamma, std::array<std::uint8_t, 4> swizzle = { 0, 1, 2, 3 })
{
    NativeRenderFrame frame;
    frame.textures        = { { 1, kWidth, kHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    frame.outputTextureId = 1;
    frame.returnGpuOutput = true;
    frame.gammaTable      = gamma.entries;
    frame.outputSwizzle   = swizzle;
    NativeRenderFramePass pass;
    pass.target = { kWidth, kHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    for (const auto& box : Boxes())
    {
        NativeRenderFramePass::Clear clear;
        clear.rectangle  = { box.left, box.top, box.right, box.bottom };
        clear.color      = true;
        clear.colorValue = { box.rgb[0] / 255.0F, box.rgb[1] / 255.0F, box.rgb[2] / 255.0F, 1.0F };
        pass.clears.push_back(clear);
    }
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

// What the gamma pass makes of the clear boxes, with the channels the swizzle picks.
std::vector<std::uint32_t> Model(const Gamma& gamma, std::array<std::uint8_t, 4> swizzle = { 0, 1, 2, 3 })
{
    std::vector<std::uint8_t> canvas(std::size_t(kWidth) * kHeight * 4, 0);
    for (const auto& box : Boxes())
        for (std::int32_t y = box.top; y < box.bottom; ++y)
            for (std::int32_t x = box.left; x < box.right; ++x)
            {
                auto* pixel = canvas.data() + (std::size_t(y) * kWidth + x) * 4;
                pixel[0]    = box.rgb[0];
                pixel[1]    = box.rgb[1];
                pixel[2]    = box.rgb[2];
                pixel[3]    = 255;
            }
    std::vector<std::uint32_t> packed(canvas.size() / 4);
    for (std::size_t pixel = 0; pixel < packed.size(); ++pixel)
    {
        const auto* texel = canvas.data() + pixel * 4;
        packed[pixel]     = PackRgb10A2(gamma.red[texel[swizzle[0]]], gamma.green[texel[swizzle[1]]], gamma.blue[texel[swizzle[2]]]);
    }
    return packed;
}

void RequireSame(const std::vector<std::uint32_t>& actual, const std::vector<std::uint32_t>& expected, const char* label)
{
    INFO(label << ": size differs");
    REQUIRE(actual.size() == expected.size());
    const auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
    if (mismatch.first != actual.end())
    {
        const auto index = std::size_t(mismatch.first - actual.begin());
        INFO(label << ": pixel " << index % kWidth << "," << index / kWidth << " is " << std::hex << *mismatch.first << ", expected " << *mismatch.second);
        REQUIRE(false);
    }
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(window, message, wParam, lParam);
}

class HiddenWindow
{
public:
    HiddenWindow()
    {
        const wchar_t* className = L"RerevvedNativePlumeOutputTest";
        WNDCLASSEXW    windowClass{};
        windowClass.cbSize        = sizeof(windowClass);
        windowClass.lpfnWndProc   = WindowProc;
        windowClass.hInstance     = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = className;
        REQUIRE((RegisterClassExW(&windowClass) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS));
        RECT rect{ 0, 0, LONG(kWidth), LONG(kHeight) };
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        window_ = CreateWindowExW(0, className, L"ReRevved plume output test", WS_OVERLAPPEDWINDOW, 0, 0, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, nullptr);
        REQUIRE(window_);
    }

    ~HiddenWindow()
    {
        if (window_)
            DestroyWindow(window_);
    }

    HiddenWindow(const HiddenWindow&)            = delete;
    HiddenWindow& operator=(const HiddenWindow&) = delete;

    HWND Handle() const
    {
        return window_;
    }

private:
    HWND window_ = nullptr;
};

// A presentation session whose publisher keeps every lease it hands out.
struct Presenter
{
    HiddenWindow                                    window;
    std::unique_ptr<NativePresentation>             session;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;

    Presenter()
    {
        NativePresentationConfig config;
        config.nativeWindow = window.Handle();
        std::string error;
        session = NativePresentation::Create(config, error);
        INFO("presentation session creation: " << error);
        REQUIRE(session);
    }

    NativeTitleOutputPublisher Publisher()
    {
        return [this, publisher = session->Publisher()](NativeOutputHandle output, NativeOutputCompletion completion)
        {
            auto            lease = publisher(output, completion);
            std::lock_guard lock(mutex);
            if (lease)
                leases.push_back(lease);
            return lease;
        };
    }

    std::shared_ptr<NativeOutputLease> LastLease()
    {
        std::lock_guard lock(mutex);
        return leases.empty() ? nullptr : leases.back();
    }

    PresentResult Pump()
    {
        auto deadline = OperationDeadline::After(30s);
        return session->PumpOnce(deadline);
    }

    std::vector<std::uint32_t> Display()
    {
        std::vector<std::uint32_t> packed;
        SurfaceExtent              extent;
        std::string                error;
        auto                       deadline = OperationDeadline::After(30s);
        const bool                 captured = session->CaptureDisplay(packed, extent, deadline, error);
        INFO("display capture: " << error);
        REQUIRE(captured);
        REQUIRE((extent.width == kWidth && extent.height == kHeight));
        return packed;
    }

    void Finish()
    {
        auto deadline = OperationDeadline::After(30s);
        session->CloseAdmission(deadline);
        session->Shutdown(deadline);
    }
};

void RequireShown(const PresentResult& shown, const std::shared_ptr<NativeOutputLease>& lease)
{
    REQUIRE((shown.outcome == PresentOutcome::Presented || shown.outcome == PresentOutcome::Occluded));
    REQUIRE((lease && shown.newFrame && !shown.repeat && shown.frameId == lease->Token()));
    REQUIRE((lease->State() == OutputLeaseState::Retired && lease->CopySubmissionId() != 0));
}

struct Executed
{
    NativePlumeSubmission                submission;
    std::future<NativePlumeFrameOutcome> outcome;
};

// Executes a frame and returns what the completion will say once it runs.
Executed Run(NativePlumeExecutor& executor, const NativeRenderFrame& frame)
{
    auto     promise = std::make_shared<std::promise<NativePlumeFrameOutcome>>();
    Executed run;
    run.outcome    = promise->get_future();
    run.submission = executor.Execute(frame, [promise](const NativePlumeFrameOutcome& outcome)
                                      {
                                          promise->set_value(outcome);
                                      });
    return run;
}

bool Finished(Executed& run)
{
    return run.outcome.wait_for(0ms) == std::future_status::ready;
}

} // namespace

TEST_CASE("native_plume_output_present_gpu", "[ctest][native-plume-output][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        return;
    Presenter  presenter;
    const auto gamma0 = MakeGamma(0);

    // The raw executor's frame is the reference.
    std::vector<std::uint32_t> raw;
    {
        NativeRendererD3D12 renderer;
        std::string         error;
        const bool          started = renderer.StartTitleDrawStream(error, presenter.session->GraphicsDevice(), presenter.Publisher());
        INFO(error);
        REQUIRE(started);
        std::shared_ptr<NativeRenderFrameTicket> ticket;
        REQUIRE(renderer.QueueRenderFrame(OutputFrame(gamma0), ticket, error));
        REQUIRE(ticket->Completion().wait_for(60s) == std::future_status::ready);
        REQUIRE(ticket->Completion().get().success);
        const auto lease = presenter.LastLease();
        RequireShown(presenter.Pump(), lease);
        raw = presenter.Display();
        renderer.Shutdown();
    }
    RequireSame(raw, Model(gamma0), "raw capture against the model");

    auto& device  = *presenter.session->GraphicsDevice().plumeDevice;
    auto  created = NativePlumeExecutor::Create(device);
    REQUIRE(created.object);
    auto& executor = *created.object;
    executor.SetOutputPublisher(presenter.Publisher());
    const auto drain = [&]
    {
        REQUIRE(executor.Drain(std::chrono::steady_clock::now() + 30s));
    };

    SECTION("a published frame is presented and matches the raw capture")
    {
        auto run = Run(executor, OutputFrame(gamma0));
        INFO(run.submission.error);
        REQUIRE(run.submission.submitted);
        drain();
        REQUIRE(Finished(run));
        const auto outcome = run.outcome.get();
        INFO(outcome.error);
        REQUIRE(outcome.success);
        const auto lease = presenter.LastLease();
        REQUIRE((lease && outcome.presenterToken == lease->Token()));
        REQUIRE(lease->State() == OutputLeaseState::Published);
        const auto offered = presenter.session->Counters();
        REQUIRE((offered.offered == 2 && offered.rejected == 0));
        RequireShown(presenter.Pump(), lease);
        RequireSame(presenter.Display(), raw, "plume capture against the raw capture");
        const auto stats = executor.Stats();
        REQUIRE((stats.outputsRecorded == 1 && stats.outputsPublished == 1 && stats.outputsRejected == 0));
    }

    SECTION("reused slots drop unclaimed offers and the newest frame is shown")
    {
        const std::array<Gamma, 3> gammas{ MakeGamma(0), MakeGamma(1), MakeGamma(1) };
        std::vector<Executed>      runs;
        for (std::size_t index = 0; index < gammas.size(); ++index)
        {
            const std::array<std::uint8_t, 4> swizzle = index == 2 ? std::array<std::uint8_t, 4>{ 2, 1, 0, 3 } : std::array<std::uint8_t, 4>{ 0, 1, 2, 3 };
            runs.push_back(Run(executor, OutputFrame(gammas[index], swizzle)));
            INFO(runs.back().submission.error);
            REQUIRE(runs.back().submission.submitted);
        }
        drain();
        for (auto& run : runs)
        {
            REQUIRE(Finished(run));
            const auto outcome = run.outcome.get();
            INFO(outcome.error);
            REQUIRE(outcome.success);
        }
        REQUIRE(executor.Stats().outputsPublished == 3);
        std::vector<std::shared_ptr<NativeOutputLease>> leases;
        {
            std::lock_guard lock(presenter.mutex);
            leases.assign(presenter.leases.end() - 3, presenter.leases.end());
        }
        REQUIRE(leases[0]->State() == OutputLeaseState::Cancelled);
        const auto newest = leases[2];
        RequireShown(presenter.Pump(), newest);
        RequireSame(presenter.Display(), Model(gammas[2], { 2, 1, 0, 3 }), "the newest frame through its swizzle");
    }

    // The executor's queue goes before the host's device.
    REQUIRE(executor.Shutdown());
    created.object.reset();
    presenter.Finish();
}

TEST_CASE("native_plume_output_reuse_gpu", "[ctest][native-plume-output][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        return;
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    NativePlumeExecutorOptions options;
    options.waitTimeout = 300ms;
    auto created        = NativePlumeExecutor::Create(*device, options);
    REQUIRE(created.object);
    auto&      executor = *created.object;
    const auto gamma    = MakeGamma(0);
    const auto drain    = [&]
    {
        REQUIRE(executor.Drain(std::chrono::steady_clock::now() + 30s));
    };

    std::vector<plume::RenderTexture*>              handles;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    bool                                            claimFirst = true, refuse = false;
    executor.SetOutputPublisher(
        [&](NativeOutputHandle output, NativeOutputCompletion completion) -> std::shared_ptr<NativeOutputLease>
        {
            CHECK(completion.kind == NativeOutputKind::PlumeTexture);
            CHECK((completion.timeline && completion.timeline->Completed() >= completion.value));
            if (refuse)
                return nullptr;
            handles.push_back(static_cast<plume::RenderTexture*>(output));
            auto lease = std::make_shared<NativeOutputLease>(handles.size());
            if (claimFirst && handles.size() == 1)
                CHECK(lease->Claim());
            leases.push_back(lease);
            return lease;
        });

    const auto read = [&](plume::RenderTexture* texture)
    {
        auto readback = device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(std::uint64_t(kWidth) * kHeight * 4));
        REQUIRE(readback);
        auto list = executor.Queue().createCommandList();
        REQUIRE(list);
        NativePlumeCopyRecorder copies(*list);
        list->begin();
        copies.CopyTextureToBuffer({ { texture }, { readback.get() }, { 0, kWidth, kHeight, 1, kWidth * 4, NativeTextureFormat::Rgb10a2 }, 0, 0, 0 });
        list->end();
        auto fence = device->createCommandFence();
        REQUIRE(fence);
        const plume::RenderCommandList* raw = list.get();
        REQUIRE(executor.Queue().executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == plume::RenderSubmitStatus::SUBMITTED);
        REQUIRE(executor.Queue().waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == plume::RenderWaitStatus::SIGNALED);
        std::vector<std::uint32_t> words(std::size_t(kWidth) * kHeight);
        const auto*                bytes = static_cast<const std::uint8_t*>(readback->map());
        REQUIRE(bytes);
        std::memcpy(words.data(), bytes, words.size() * 4);
        readback->unmap();
        return words;
    };
    const auto settle = [&](Executed& run)
    {
        drain();
        REQUIRE(Finished(run));
        return run.outcome.get();
    };

    auto first = Run(executor, OutputFrame(gamma));
    INFO(first.submission.error);
    REQUIRE(first.submission.submitted);
    REQUIRE(settle(first).success);
    RequireSame(read(handles[0]), Model(gamma), "first output");

    const auto swizzle = std::array<std::uint8_t, 4>{ 2, 1, 0, 3 };
    auto       second  = Run(executor, OutputFrame(gamma, swizzle));
    REQUIRE(second.submission.submitted);
    REQUIRE(settle(second).success);
    REQUIRE(handles[1] != handles[0]);
    RequireSame(read(handles[1]), Model(gamma, swizzle), "swizzled output");
    RequireSame(read(handles[0]), Model(gamma), "the first output is untouched by the second frame");

    UNSCOPED_INFO("the first slot's consumer still owns its texture, so the third frame waits and is refused");
    auto third = Run(executor, OutputFrame(gamma));
    REQUIRE(!third.submission.submitted);
    REQUIRE(third.submission.error.find("did not retire") != std::string::npos);
    REQUIRE(handles.size() == 2);
    RequireSame(read(handles[0]), Model(gamma), "the owned output is unchanged");

    UNSCOPED_INFO("once the consumer retires, the slot is reused for the same texture");
    REQUIRE(leases[0]->MarkCopySubmitted(1));
    REQUIRE(leases[0]->Retire());
    auto retried = Run(executor, OutputFrame(gamma, swizzle));
    INFO(retried.submission.error);
    REQUIRE(retried.submission.submitted);
    REQUIRE(settle(retried).success);
    REQUIRE((handles.size() == 3 && handles[2] == handles[0]));
    RequireSame(read(handles[2]), Model(gamma, swizzle), "reused output");

    UNSCOPED_INFO("a refused offer fails the frame and the slot still works");
    refuse    = true;
    auto lost = Run(executor, OutputFrame(gamma));
    REQUIRE(lost.submission.submitted);
    const auto rejected = settle(lost);
    REQUIRE(!rejected.success);
    REQUIRE(rejected.error.find("rejected") != std::string::npos);
    REQUIRE(executor.Stats().outputsRejected == 1);
    refuse     = false;
    auto after = Run(executor, OutputFrame(gamma));
    INFO(after.submission.error);
    REQUIRE(after.submission.submitted);
    REQUIRE(settle(after).success);
    REQUIRE(handles.size() == 4);
    RequireSame(read(handles[3]), Model(gamma), "output after a refused offer");

    REQUIRE(executor.Shutdown());
}

TEST_CASE("native_plume_output_callbacks_gpu", "[ctest][native-plume-output][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        return;
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    NativePlumeExecutorOptions options;
    options.waitTimeout = 300ms;
    auto created        = NativePlumeExecutor::Create(*device, options);
    REQUIRE(created.object);
    auto&      executor = *created.object;
    const auto gamma    = MakeGamma(0);
    const auto drain    = [&]
    {
        REQUIRE(executor.Drain(std::chrono::steady_clock::now() + 30s));
    };

    bool                                            throwAfterForward = false;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    NativePlumeSubmission                           reentered;
    NativePlumeRetired                              retiredInside;
    bool                                            drainedInside = true, shutInside = true;
    executor.SetOutputPublisher(
        [&](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
        {
            auto lease = std::make_shared<NativeOutputLease>(leases.size() + 1);
            leases.push_back(lease);
            if (leases.size() == 1)
            {
                // A frame recorded here could take the slot the presenter was just offered.
                reentered     = executor.Execute(OutputFrame(gamma), nullptr);
                retiredInside = executor.Retire(false, {});
                drainedInside = executor.Drain(std::chrono::steady_clock::now());
                shutInside    = executor.Shutdown();
            }
            if (throwAfterForward)
                throw std::runtime_error("publisher failed after forwarding");
            return lease;
        });

    auto first = Run(executor, OutputFrame(gamma));
    REQUIRE(first.submission.submitted);
    drain();
    REQUIRE(Finished(first));
    REQUIRE(first.outcome.get().success);
    UNSCOPED_INFO("a call from inside a publisher is refused by name");
    REQUIRE(!reentered.submitted);
    REQUIRE(reentered.error.find("re-entered from a callback") != std::string::npos);
    REQUIRE((retiredInside.retired == 0 && !drainedInside && !shutInside));
    UNSCOPED_INFO("the refused calls left the executor working");
    REQUIRE(executor.Stats().framesRetired == 1);

    // A completion is a callback too.
    NativePlumeSubmission fromCompletion;
    auto                  second = executor.Execute(OutputFrame(gamma), [&](const NativePlumeFrameOutcome&)
                                                    {
                                       fromCompletion = executor.Execute(OutputFrame(gamma), nullptr);
                                                    });
    REQUIRE(second.submitted);
    drain();
    REQUIRE(!fromCompletion.submitted);
    REQUIRE(fromCompletion.error.find("re-entered from a callback") != std::string::npos);

    UNSCOPED_INFO("a publisher that forwards the offer and then throws leaves the slot unproven");
    throwAfterForward = true;
    auto thrown       = Run(executor, OutputFrame(gamma));
    INFO(thrown.submission.error);
    REQUIRE(thrown.submission.submitted);
    drain();
    REQUIRE(Finished(thrown));
    const auto outcome = thrown.outcome.get();
    REQUIRE(!outcome.success);
    REQUIRE(outcome.error.find("threw") != std::string::npos);
    throwAfterForward = false;
    // The slot after the thrown one is free; the slot after that is the thrown one again.
    const auto before = leases.size();
    auto       other  = Run(executor, OutputFrame(gamma));
    INFO(other.submission.error);
    REQUIRE(other.submission.submitted);
    drain();
    REQUIRE(leases.size() == before + 1);
    auto again = Run(executor, OutputFrame(gamma));
    REQUIRE(!again.submission.submitted);
    REQUIRE(again.submission.error.find("unproven") != std::string::npos);

    UNSCOPED_INFO("the unproven texture is leaked, with the device, rather than destroyed");
    REQUIRE(!executor.Shutdown());
    REQUIRE(executor.Leaked());
    device.release();
    iface.release();
}
