// native_readback_pool: resolve readback buffers recycle once every holder and
// the GPU are done with them. Needs a D3D12 device and
// REREVVED_TEST_NATIVE_D3D12=1; synthetic clears only.

#include "cvar_scope.hpp"
#include "gpu/d3d12/native_render_frame.h"
#include "gpu/d3d12/native_renderer_d3d12.h"

#include <Windows.h>
#include <d3d12.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

REXCVAR_DECLARE(bool, native_readback_pool);

using namespace rerevved::gpu;

namespace
{

constexpr std::uint32_t kW = 1280, kH = 720;
constexpr std::uint64_t kPacketTexture = 9, kTerminalTexture = 10;
constexpr std::size_t   kCycles = 10;

std::array<std::uint8_t, 4> clearTexel(std::size_t cycle)
{
    return { static_cast<std::uint8_t>(40 + 17 * cycle), static_cast<std::uint8_t>(250 - 13 * cycle), static_cast<std::uint8_t>(7 + 29 * cycle), 255 };
}

NativeRenderFramePass clearPass(std::size_t cycle)
{
    const auto            texel = clearTexel(cycle);
    NativeRenderFramePass pass;
    pass.target = { kW, kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
    NativeRenderFramePass::Clear clear;
    clear.rectangle    = { 0, 0, std::int32_t(kW), std::int32_t(kH) };
    clear.color        = true;
    clear.colorTargets = 1;
    clear.colorValue   = { texel[0] / 255.0F, texel[1] / 255.0F, texel[2] / 255.0F, texel[3] / 255.0F };
    pass.clears.push_back(clear);
    return pass;
}

NativeRenderFrame packet(std::size_t cycle)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ kPacketTexture, kW, kH, NativeDrawReplayTextureFormat::Rgba8 });
    auto                     pass = clearPass(cycle);
    NativeRenderFrameResolve resolve;
    resolve.textureId = kPacketTexture;
    resolve.width     = kW;
    resolve.height    = kH;
    resolve.readback  = true;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    return frame;
}

// The tail that retires the packet's frame and returns its own raw output.
NativeRenderFrame terminal(std::size_t cycle, std::uint64_t persistentKey)
{
    NativeRenderFrame frame;
    frame.continuedPrefixPasses = 1;
    frame.textures.push_back({ kTerminalTexture, kW, kH, NativeDrawReplayTextureFormat::R32Uint, persistentKey });
    auto                     pass = clearPass(cycle);
    NativeRenderFrameResolve resolve;
    resolve.textureId  = kTerminalTexture;
    resolve.width      = kW;
    resolve.height     = kH;
    resolve.guestWords = NativeGuestWordPacking::Color8888;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = kTerminalTexture;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

bool isUniform(const std::vector<std::uint8_t>& bytes, const std::array<std::uint8_t, 4>& texel)
{
    if (bytes.size() != std::size_t(kW) * kH * 4)
        return false;
    for (std::size_t offset = 0; offset < bytes.size(); offset += 4)
        if (std::memcmp(bytes.data() + offset, texel.data(), 4) != 0)
            return false;
    return true;
}

bool readsAs(const NativeRawReadback& handle, const std::array<std::uint8_t, 4>& texel)
{
    std::vector<std::uint8_t> bytes;
    std::uint32_t             pitch = 0;
    std::string               error;
    return handle.Read(bytes, pitch, error) && pitch == kW * 4 && isUniform(bytes, texel);
}

struct Counts
{
    std::uint64_t created = 0, hits = 0;
};

// Runs kCycles frames: a prefix packet whose readback is read, then a tail
// that retires it. The first cycle's readback stays held to the end.
Counts runCycles(bool pooled, Counts& atMidpoint)
{
    REXCVAR_SET(native_readback_pool, pooled);
    NativeRendererD3D12 renderer;
    std::string         error;
    UNSCOPED_INFO("native stream: " + error);
    REQUIRE(renderer.StartDrawStream(error));
    std::shared_ptr<const NativeRawReadback> held;
    std::array<std::uint8_t, 4>              previousWord{};
    std::uint64_t                            key = 1000;
    for (std::size_t cycle = 0; cycle < kCycles; ++cycle)
    {
        std::shared_ptr<const NativeRawReadback> handle;
        {
            std::shared_future<NativeDrawReplayResult> recording;
            const bool                                 queued = renderer.QueueRenderFramePasses(packet(cycle), recording, error);
            UNSCOPED_INFO("packet: " + error);
            REQUIRE(queued);
            const auto& recorded = recording.get();
            UNSCOPED_INFO("packet records: " + recorded.error);
            REQUIRE((recorded.success && recorded.rawReadbacks.size() == 1 && recorded.rawReadbacks[0].first == kPacketTexture));
            handle      = recorded.rawReadbacks[0].second;
            auto* fence = renderer.AcquireStreamFence();
            REQUIRE(fence != nullptr);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (fence->GetCompletedValue() < recorded.completionFenceValue && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const bool reached = fence->GetCompletedValue() >= recorded.completionFenceValue;
            fence->Release();
            UNSCOPED_INFO("the packet completes");
            REQUIRE(reached);
        }
        std::shared_ptr<NativeRenderFrameTicket> ticket;
        const bool                               queued = renderer.QueueRenderFrame(terminal(cycle, ++key), ticket, error);
        UNSCOPED_INFO("tail: " + error);
        REQUIRE(queued);
        const auto done = ticket->Completion().get();
        UNSCOPED_INFO("tail completes: " + done.error);
        REQUIRE((done.success && done.rawOutput.size() == std::size_t(kW) * kH * 4));
        // A recycled buffer would still hold the previous cycle's pixels here.
        std::array<std::uint8_t, 4> word{};
        std::memcpy(word.data(), done.rawOutput.data(), 4);
        UNSCOPED_INFO("the tail output is this cycle's clear");
        REQUIRE((word != previousWord && isUniform(done.rawOutput, word)));
        previousWord = word;
        UNSCOPED_INFO("the packet readback holds this cycle's clear");
        REQUIRE(readsAs(*handle, clearTexel(cycle)));
        if (cycle == 0)
            held = std::move(handle);
        if (cycle == kCycles / 2)
        {
            const auto stats = renderer.ReplayCacheStats();
            atMidpoint       = { stats.readbackCreations, stats.readbackPoolHits };
        }
    }
    UNSCOPED_INFO("a held readback keeps its bytes while later frames recycle buffers");
    REQUIRE(readsAs(*held, clearTexel(0)));
    const auto stats = renderer.ReplayCacheStats();
    held.reset();
    renderer.Shutdown();
    const auto closed = renderer.ReplayCacheStats();
    UNSCOPED_INFO("shutdown empties the readback pool");
    REQUIRE((closed.readbackPoolIdleBytes == 0 && closed.readbackPoolPendingBytes == 0));
    return { stats.readbackCreations, stats.readbackPoolHits };
}

} // namespace

TEST_CASE("native_readback_pool_d3d12", "[ctest][native-readback-pool][native_gpu][timeout-120]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to run the readback pool checks");
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
        SKIP("No D3D12 device; the readback pool was not exercised");
    REREVVED_RESTORE_CVAR(native_readback_pool);

    Counts     midpoint, ignored;
    const auto off = runCycles(false, ignored);
    UNSCOPED_INFO("without the pool every readback creates a buffer: packet and tail per cycle");
    REQUIRE((off.hits == 0 && off.created == 2 * kCycles));

    const auto on = runCycles(true, midpoint);
    UNSCOPED_INFO("every pooled take either hits or creates");
    REQUIRE(on.hits + on.created == 2 * kCycles);
    UNSCOPED_INFO("later frames reuse buffers");
    REQUIRE(on.hits > 0);
    UNSCOPED_INFO("after the first cycles the pool creates no further buffers");
    REQUIRE(on.created == midpoint.created);
}
