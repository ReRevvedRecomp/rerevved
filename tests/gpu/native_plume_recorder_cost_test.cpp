// The recorder-cost options of the Plume stream: the release queue that destroys what the stream
// thread is done with (alone, and through a producer on a device), and the validation memo of the
// prefix chain.

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_render_frame.h"
#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_plume_executor_internal.h"
#include "gpu/plume/native_plume_producer.h"
#include "gpu/plume/native_plume_release_queue.h"
#include "gpu/present/native_presentation.h"

#include "allocation_harness.hpp"
#include "native_plume_debug_layer.h"
#include "native_plume_fixture_frames.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <d3dcompiler.h>
#include <rex/crypto/sha256.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace rerevved::tests::mrt_frames;
using namespace std::chrono_literals;

// Counts its own destructions and records the thread of each. A moved-from object is inert.
struct Probe
{
    struct Ledger
    {
        std::atomic<int>             destroyed{ 0 };
        std::mutex                   mutex;
        std::vector<std::thread::id> threads;
    };

    explicit Probe(Ledger& owner)
    : ledger(&owner)
    {
    }

    Probe(Probe&& other) noexcept
    : ledger(std::exchange(other.ledger, nullptr))
    {
    }

    Probe& operator=(Probe&& other) noexcept
    {
        std::swap(ledger, other.ledger);
        return *this;
    }

    ~Probe()
    {
        if (!ledger)
            return;
        ledger->destroyed.fetch_add(1);
        std::lock_guard lock(ledger->mutex);
        ledger->threads.push_back(std::this_thread::get_id());
    }

    Ledger* ledger = nullptr;
};

using Payload = std::shared_ptr<const std::vector<std::uint8_t>>;

Payload makePayload(std::size_t bytes, std::uint8_t fill)
{
    return std::make_shared<const std::vector<std::uint8_t>>(bytes, fill);
}

struct Pools
{
    std::vector<Payload>                                        vertexShaders, pixelShaders, vertexData, textures;
    std::vector<std::shared_ptr<const NativeDrawReplayIndices>> indices;
    std::vector<NativeDrawReplayTexture>                        versioned;
    // Shader pairs from exact validation, the only source of a shader version.
    std::vector<std::shared_ptr<NativeGameplayShaderValidationCache>> pairs;

    Pools()
    {
        // Sizes differ per owner, so the bytes a chain charges tell its owners apart.
        for (std::size_t index = 0; index < 5; ++index)
        {
            vertexShaders.push_back(makePayload(8 + 4 * index, 1));
            pixelShaders.push_back(makePayload(8 + 4 * index, 2));
            vertexData.push_back(makePayload(48 + 16 * index, 3));
            textures.push_back(makePayload(64, static_cast<std::uint8_t>(index)));
        }
        for (std::size_t index = 0; index < 3; ++index)
        {
            std::vector<std::uint32_t> values;
            for (std::size_t value = 0; value < 3 * (index + 1); ++value)
                values.push_back(static_cast<std::uint32_t>(value % 3));
            indices.push_back(std::make_shared<const NativeDrawReplayIndices>(std::move(values)));
        }
        const auto digest = [](const std::vector<std::uint8_t>& bytes)
        {
            return rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        };
        for (std::size_t index = 0; index < 3; ++index)
        {
            NativeGameplayShaderInterface shader;
            shader.vertexShaderHash      = 1 + index;
            shader.pixelShaderHash       = 100 + index;
            shader.vertexShaderDxil      = std::vector<std::uint8_t>(12 + 4 * index, static_cast<std::uint8_t>(0x10 + index));
            shader.pixelShaderDxil       = std::vector<std::uint8_t>(16 + 4 * index, static_cast<std::uint8_t>(0x20 + index));
            shader.vertexGuestWordDigest = shader.pixelGuestWordDigest = digest({ 0, 0, 0, 0 });
            shader.vertexDxilDigest                                    = digest(shader.vertexShaderDxil);
            shader.pixelDxilDigest                                     = digest(shader.pixelShaderDxil);
            const std::vector<std::uint32_t> words{ 0 };
            NativeGameplayDrawView           view;
            view.vertexMicrocode = view.pixelMicrocode = words;
            auto        cache                          = std::make_shared<NativeGameplayShaderValidationCache>();
            std::string error;
            INFO(error);
            REQUIRE(cache->Validate(view, shader, error));
            REQUIRE(cache->Version());
            pairs.push_back(std::move(cache));
        }
        for (std::size_t index = 0; index < 4; ++index)
        {
            NativeDrawReplayTexture texture;
            texture.width = texture.height = 4;
            texture.bytes.assign(64, static_cast<std::uint8_t>(0x40 + index));
            std::string error;
            REQUIRE(CopyNativeDrawReplayTextureVersion(texture, error));
            versioned.push_back(std::move(texture));
        }
    }
};

// What one draw is made of. Texture kinds: 0 a plain shared payload, 1..4 a version of the pool.
struct Choice
{
    std::size_t                vertexShader = 0, pixelShader = 0, vertexData = 0, texture = 0;
    std::size_t                indices      = 0; // 0: the recipe's own, else the pool's
    std::size_t                pair         = 0; // 0: unversioned shared shaders, else a validated pair of the pool
    std::size_t                textureCount = 1;
    std::array<std::size_t, 3> kinds{};
    bool                       wrongWidth = false, chargeEach = false;
};

Choice randomChoice(std::mt19937& random)
{
    Choice choice;
    choice.vertexShader = random() % 5;
    choice.pixelShader  = random() % 5;
    choice.vertexData   = random() % 5;
    choice.texture      = random() % 5;
    choice.indices      = random() % 4;
    choice.pair         = random() % 4;
    choice.textureCount = random() % 4;
    for (auto& kind : choice.kinds)
        kind = random() % 5;
    choice.chargeEach = random() % 6 == 0;
    return choice;
}

// One field of the previous draw's choice changes, now and then.
void mutate(Choice& choice, std::mt19937& random)
{
    if (random() % 10 < 3)
        choice.vertexShader = random() % 5;
    if (random() % 10 < 3)
        choice.pixelShader = random() % 5;
    if (random() % 10 < 3)
        choice.vertexData = random() % 5;
    if (random() % 10 < 3)
        choice.texture = random() % 5;
    if (random() % 10 < 3)
        choice.indices = random() % 4;
    if (random() % 10 < 3)
        choice.pair = random() % 4;
    if (random() % 10 < 3)
        choice.textureCount = random() % 4;
    for (auto& kind : choice.kinds)
        if (random() % 10 < 3)
            kind = random() % 5;
    if (random() % 20 == 0)
        choice.chargeEach = !choice.chargeEach;
}

std::shared_ptr<const NativeDrawReplayAdmission> admit(const Pools& pools, const Choice& choice)
{
    auto draw                   = mrtDraw(choice.wrongWidth ? kWidth - 1 : kWidth);
    draw.sharedVertexShaderDxil = pools.vertexShaders[choice.vertexShader];
    draw.vertexShaderDxil.clear();
    draw.sharedPixelShaderDxil = pools.pixelShaders[choice.pixelShader];
    draw.pixelShaderDxil.clear();
    if (choice.pair)
    {
        const auto& cache           = *pools.pairs[choice.pair - 1];
        draw.sharedVertexShaderDxil = cache.VertexBytecode();
        draw.sharedPixelShaderDxil  = cache.PixelBytecode();
        draw.shaderVersion          = cache.Version();
    }
    draw.sharedVertexData = pools.vertexData[choice.vertexData];
    draw.vertexData.clear();
    if (choice.indices)
    {
        draw.sharedIndices = pools.indices[choice.indices - 1];
        draw.indices.clear();
        draw.indexCount = static_cast<std::uint32_t>(draw.sharedIndices->Values().size());
    }
    draw.textureMask = (1U << choice.textureCount) - 1U;
    for (std::size_t slot = 0; slot < choice.textureCount; ++slot)
    {
        if (choice.kinds[slot] == 0)
        {
            draw.textures[slot].width = draw.textures[slot].height = 4;
            draw.textures[slot].sharedBytes                        = pools.textures[(choice.texture + slot) % pools.textures.size()];
        }
        else
            draw.textures[slot] = pools.versioned[choice.kinds[slot] - 1];
    }
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::string                                      error;
    REQUIRE(TryAdmitNativeDrawReplayRecipe(draw, admission, error, choice.chargeEach));
    return admission;
}

using Draws = std::vector<std::shared_ptr<const NativeDrawReplayAdmission>>;

NativeRenderFrame packetOf(Draws draws)
{
    NativeRenderFrame     packet;
    NativeRenderFramePass pass;
    pass.target        = mrtTarget();
    pass.admittedDraws = std::move(draws);
    packet.passes.push_back(std::move(pass));
    return packet;
}

// A terminal that continues `prefixPasses` passes: the accepted MRT producer frame with admitted draws.
NativeRenderFrame tailOf(Draws draws, std::size_t prefixPasses)
{
    NativeRenderFrame frame;
    for (std::uint64_t id = 1; id <= 3; ++id)
        frame.textures.push_back({ id, kWidth, kHeight, NativeDrawReplayTextureFormat::R32Uint, id });
    NativeRenderFramePass pass;
    pass.target = mrtTarget();
    auto first  = colorClear({ 0, 0, 448, 720 }, 1, { 0, 0, 0, 1 });
    first.depth = first.stencil = true;
    pass.clears.push_back(first);
    pass.clears.push_back(colorClear({ 0, 0, 448, 720 }, 2, { 0, 0, 0, 1 }));
    pass.admittedDraws = std::move(draws);
    pass.resolves.push_back(guestResolve(1, false, 0, NativeGuestWordPacking::Color8888, { 0, 3 }));
    pass.resolves.push_back(guestResolve(2, false, 1, NativeGuestWordPacking::Color2101010, { 0, 3 }));
    pass.resolves.push_back(guestResolve(3, true, 0, NativeGuestWordPacking::Depth24Stencil8, { 0, 0 }));
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    frame.continuedPrefixPasses              = prefixPasses;
    return frame;
}

struct Step
{
    bool        accepted;
    std::string error;
    std::size_t charged;
    friend bool operator==(const Step&, const Step&) = default;
};

// What a chain answers to each packet in turn and to the terminal, with the memo as given. The
// terminal is also asked of ValidateTerminal first, which has no memo.
std::vector<Step> transcript(const std::vector<NativeRenderFrame>& packets, const NativeRenderFrame& tail, bool memo)
{
    NativeRenderFramePrefixState chain;
    std::vector<Step>            steps;
    for (const auto& packet : packets)
    {
        std::string error;
        const bool  accepted = chain.Append(packet, error, memo);
        steps.push_back({ accepted, error, chain.ChargedInputBytes() });
    }
    std::string error;
    bool        accepted = chain.ValidateTerminal(tail, error);
    steps.push_back({ accepted, error, chain.ChargedInputBytes() });
    accepted = chain.FinishTerminal(tail, error, memo);
    steps.push_back({ accepted, error, chain.ChargedInputBytes() });
    return steps;
}

void requireAgree(const std::vector<NativeRenderFrame>& packets, const NativeRenderFrame& tail)
{
    const auto off = transcript(packets, tail, false);
    const auto on  = transcript(packets, tail, true);
    REQUIRE(off.size() == on.size());
    for (std::size_t step = 0; step < off.size(); ++step)
    {
        INFO(std::format("step {}: baseline '{}' ({} bytes), memo '{}' ({} bytes)", step, off[step].error, off[step].charged, on[step].error, on[step].charged));
        REQUIRE(off[step] == on[step]);
    }
}

} // namespace

TEST_CASE("native_plume_release_queue_destroys_each_object_once", "[ctest][native-plume-recorder-cost]")
{
    Probe::Ledger    ledger;
    std::thread::id  queueThread;
    constexpr int    count = 1000;
    std::atomic<int> afterRuns{ 0 };
    {
        NativePlumeReleaseQueue queue;
        REQUIRE(queue.Start([&]
                            {
                                queueThread = std::this_thread::get_id();
                            },
                            count));
        for (int index = 0; index < count; ++index)
        {
            Probe probe(ledger);
            UNSCOPED_INFO(std::format("object {} is accepted", index));
            REQUIRE(queue.Release(probe, [&]
                                  {
                                      afterRuns.fetch_add(1);
                                  }));
            CHECK(probe.ledger == nullptr);
        }
        queue.Stop();
        UNSCOPED_INFO("Stop returns only after every object was destroyed, once, and its after-action ran");
        CHECK(ledger.destroyed.load() == count);
        CHECK(afterRuns.load() == count);
        const auto settled = ledger.destroyed.load();
        UNSCOPED_INFO("after Stop nothing is accepted and nothing more is destroyed");
        Probe late(ledger);
        CHECK_FALSE(queue.Release(late, [&]
                                  {
                                      afterRuns.fetch_add(1);
                                  }));
        CHECK(late.ledger == &ledger);
        CHECK(ledger.destroyed.load() == settled);
        CHECK(afterRuns.load() == count);
    }
    UNSCOPED_INFO("the late object was the caller's and was destroyed by the caller");
    CHECK(ledger.destroyed.load() == count + 1);
    std::lock_guard lock(ledger.mutex);
    REQUIRE(ledger.threads.size() == static_cast<std::size_t>(count + 1));
    int onQueue = 0, onCaller = 0;
    for (const auto thread : ledger.threads)
        (thread == queueThread ? onQueue : onCaller) += 1;
    CHECK(queueThread != std::this_thread::get_id());
    CHECK(onQueue == count);
    CHECK(onCaller == 1);
}

TEST_CASE("native_plume_release_queue_refuses_when_not_running_or_behind", "[ctest][native-plume-recorder-cost]")
{
    Probe::Ledger ledger;
    {
        NativePlumeReleaseQueue queue;
        Probe                   early(ledger);
        UNSCOPED_INFO("a queue that was never started leaves the object with the caller");
        CHECK_FALSE(queue.Release(early));
        CHECK(early.ledger == &ledger);
    }
    CHECK(ledger.destroyed.load() == 1);
    {
        UNSCOPED_INFO("a limit of zero refuses every object, so the caller destroys its own and the after-action never runs");
        NativePlumeReleaseQueue queue;
        REQUIRE(queue.Start({}, 0));
        std::atomic<int> afterRuns{ 0 };
        Probe            refused(ledger);
        CHECK_FALSE(queue.Release(refused, [&]
                                  {
                                      afterRuns.fetch_add(1);
                                  }));
        CHECK(refused.ledger == &ledger);
        queue.Stop();
        CHECK(afterRuns.load() == 0);
    }
    CHECK(ledger.destroyed.load() == 2);
}

namespace
{

// Waits in its destructor while the gate is closed, so a test holds the queue's thread inside a batch.
struct Gate
{
    std::mutex              mutex;
    std::condition_variable wake;
    bool                    open = false;
    std::atomic<int>        entered{ 0 };

    void Open()
    {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        wake.notify_all();
    }
};

struct Blocker
{
    explicit Blocker(Gate& owner)
    : gate(&owner)
    {
    }

    Blocker(Blocker&& other) noexcept
    : gate(std::exchange(other.gate, nullptr))
    {
    }

    Blocker& operator=(Blocker&& other) noexcept
    {
        std::swap(gate, other.gate);
        return *this;
    }

    ~Blocker()
    {
        if (!gate)
            return;
        gate->entered.fetch_add(1);
        std::unique_lock lock(gate->mutex);
        gate->wake.wait(lock, [this]
                        {
                            return gate->open;
                        });
    }

    Gate* gate = nullptr;
};

} // namespace

TEST_CASE("native_plume_release_queue_counts_the_batch_being_destroyed", "[ctest][native-plume-recorder-cost]")
{
    Gate gate;
    {
        NativePlumeReleaseQueue queue;
        REQUIRE(queue.Start({}, 4));

        // Opens the gate however the scope ends, before the queue joins its thread.
        struct Opener
        {
            Gate& gate;

            ~Opener()
            {
                gate.Open();
            }
        } opener{ gate };

        Blocker first(gate);
        REQUIRE(queue.Release(first));
        for (int tries = 0; tries < 60000 && gate.entered.load() == 0; ++tries)
            std::this_thread::sleep_for(1ms);
        REQUIRE(gate.entered.load() == 1);
        UNSCOPED_INFO("the thread holds one object, taken out of the queue, and the limit is four in all");
        for (int index = 0; index < 3; ++index)
        {
            Blocker next(gate);
            REQUIRE(queue.Release(next));
        }
        Blocker over(gate);
        CHECK_FALSE(queue.Release(over));
        CHECK(over.gate == &gate);
        gate.Open();
        queue.Stop();
        UNSCOPED_INFO("with the thread free the queue takes objects again");
    }
    NativePlumeReleaseQueue again;
    REQUIRE(again.Start({}, 1));
    Blocker one(gate);
    CHECK(again.Release(one));
    again.Stop();
}

TEST_CASE("native_plume_release_queue_hands_over_frames_and_chains", "[ctest][native-plume-recorder-cost]")
{
    Pools pools;
    // Every shared owner of the pools is held by the pools and by what the queue destroys.
    const auto baseline = [&]
    {
        std::vector<long> counts;
        for (const auto* list : { &pools.vertexShaders, &pools.pixelShaders, &pools.vertexData, &pools.textures })
            for (const auto& payload : *list)
                counts.push_back(payload.use_count());
        for (const auto& indices : pools.indices)
            counts.push_back(indices.use_count());
        for (const auto& texture : pools.versioned)
            counts.push_back(texture.textureVersion.use_count());
        return counts;
    };
    const auto before = baseline();
    {
        NativePlumeReleaseQueue queue;
        REQUIRE(queue.Start({}, 100000));
        std::mt19937 random(7);
        for (int chain = 0; chain < 1000; ++chain)
        {
            NativeRenderFramePrefixState state;
            std::string                  error;
            for (int packet = 0; packet < 3; ++packet)
            {
                const auto choice = randomChoice(random);
                auto       frame  = packetOf({ admit(pools, choice), admit(pools, choice) });
                REQUIRE(state.Append(frame, error));
                REQUIRE(queue.Release(frame));
            }
            REQUIRE(queue.Release(state));
        }
        queue.Stop();
    }
    UNSCOPED_INFO("after the queue stopped, every owner is back to what the pools hold");
    CHECK(baseline() == before);
}

TEST_CASE("native_prefix_validate_memo_matches_baseline", "[ctest][native-plume-recorder-cost]")
{
    const Pools pools;

    SECTION("the memo is off unless asked for: Append without it is the baseline")
    {
        Choice                       choice;
        const auto                   owner  = admit(pools, choice);
        const auto                   packet = packetOf({ owner, owner });
        NativeRenderFramePrefixState plain, asked;
        std::string                  error;
        REQUIRE(plain.Append(packet, error));
        REQUIRE(asked.Append(packet, error, true));
        CHECK(plain.ChargedInputBytes() == asked.ChargedInputBytes());
    }

    SECTION("a differing owner after a repeat")
    {
        Choice a, b;
        b.vertexShader = b.pixelShader = b.vertexData = b.texture = 3;
        b.indices                                                 = 2;
        b.textureCount                                            = 2;
        b.kinds                                                   = { 2, 3, 0 };
        const auto                           first                = admit(pools, a);
        const auto                           second               = admit(pools, b);
        const std::vector<NativeRenderFrame> packets              = { packetOf({ first, first, second, first, second, second }), packetOf({ second, first, first }) };
        requireAgree(packets, tailOf({ first, second, second }, packets.size()));
        const auto off = transcript(packets, tailOf({ first, second, second }, packets.size()), false);
        CHECK(off[0].accepted);
        CHECK(off[0].charged > 0);
    }

    SECTION("randomized chains agree in verdict, error text and charged bytes, terminal included")
    {
        for (unsigned seed = 1; seed <= 200; ++seed)
        {
            INFO(std::format("seed {}", seed));
            std::mt19937                                     random(seed);
            auto                                             current = randomChoice(random);
            std::shared_ptr<const NativeDrawReplayAdmission> last;
            std::vector<NativeRenderFrame>                   packets;
            const auto                                       packetCount = 1 + random() % 5;
            const auto                                       drawsIn     = [&]
            {
                Draws      draws;
                const auto drawCount = 1 + random() % 8;
                for (std::size_t index = 0; index < drawCount; ++index)
                {
                    if (last && random() % 10 < 4)
                    {
                        draws.push_back(last);
                        continue;
                    }
                    // Most draws keep most of the previous draw's owners and change one.
                    mutate(current, random);
                    // A draw the pass refuses, now and then, ends the chain at a random point.
                    current.wrongWidth = random() % 30 == 0;
                    last               = admit(pools, current);
                    draws.push_back(last);
                }
                return draws;
            };
            for (std::size_t packet = 0; packet < packetCount; ++packet)
                packets.push_back(packetOf(drawsIn()));
            requireAgree(packets, tailOf(drawsIn(), packets.size()));
        }
    }

    SECTION("a chain that runs into the byte limit fails at the same packet with the same text")
    {
        // Admissions that charge each occurrence take 8 KiB or more per draw, so a few thousand
        // draws a packet reach the 512 MiB bound after some tens of packets.
        std::mt19937 random(11);
        Draws        owners;
        for (int index = 0; index < 4; ++index)
        {
            auto choice       = randomChoice(random);
            choice.chargeEach = true;
            owners.push_back(admit(pools, choice));
        }
        std::vector<NativeRenderFrame> packets;
        for (int packet = 0; packet < 24; ++packet)
        {
            Draws draws;
            for (int index = 0; index < 4096; ++index)
                draws.push_back(owners[(random() % 8 < 6) ? (index / 64) % 2 : random() % 4]);
            packets.push_back(packetOf(std::move(draws)));
        }
        requireAgree(packets, tailOf({ owners[0] }, packets.size()));
        const auto off = transcript(packets, tailOf({ owners[0] }, packets.size()), false);
        bool       hit = false;
        for (const auto& step : off)
            hit |= step.error == "render frame draw inputs exceed the owned byte bound" || step.error == "render frame command metadata exceeds the owned byte bound";
        UNSCOPED_INFO("the scenario reaches a byte bound");
        CHECK(hit);
    }
}

namespace
{

// Counts payload destructions and where they ran. The deleter runs when the last owner lets go.
struct Tracer
{
    std::atomic<int>           created{ 0 }, destroyed{ 0 }, late{ 0 }, onStream{ 0 };
    std::atomic<bool>          shutdownReturned{ false };
    std::atomic<std::uint32_t> streamThread{ 0 };

    // A payload marked held waits in its deleter, on whichever thread destroys it, while the gate is closed.
    std::mutex              gateMutex;
    std::condition_variable gateWake;
    bool                    gateOpen = true;
    std::atomic<int>        waiting{ 0 };
    // A held payload never waits on this thread: the test thread may be the one destroying it on a refusal.
    std::atomic<std::uint32_t> exempt{ 0 };

    void CloseGate()
    {
        std::lock_guard lock(gateMutex);
        gateOpen = false;
    }

    void OpenGate()
    {
        {
            std::lock_guard lock(gateMutex);
            gateOpen = true;
        }
        gateWake.notify_all();
    }

    Payload Make(std::size_t bytes, bool held = false)
    {
        return Wrap(std::vector<std::uint8_t>(bytes, 5), held);
    }

    Payload Wrap(std::vector<std::uint8_t> bytes, bool held = false)
    {
        created.fetch_add(1);
        return Payload(new std::vector<std::uint8_t>(std::move(bytes)), [this, held](const std::vector<std::uint8_t>* payload)
                       {
                           if (held && GetCurrentThreadId() != exempt.load())
                           {
                               waiting.fetch_add(1);
                               std::unique_lock lock(gateMutex);
                               gateWake.wait(lock, [this]
                                             {
                                                 return gateOpen;
                                             });
                           }
                           destroyed.fetch_add(1);
                           if (shutdownReturned.load())
                               late.fetch_add(1);
                           if (streamThread.load() && GetCurrentThreadId() == streamThread.load())
                               onStream.fetch_add(1);
                           delete payload;
                       });
    }
};

constexpr std::uint32_t kTargetWidth = 1280, kTargetHeight = 720;

// A frame the stream refuses by name before the executor (it names an output file), so it runs on a
// device and holds traced payloads that nothing else owns.
NativeRenderFrame tracedFrame(Tracer& tracer, bool held = false)
{
    NativeRenderFrame frame;
    frame.textures        = { { 1, kTargetWidth, kTargetHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    frame.outputTextureId = 1;
    frame.returnGpuOutput = true;
    frame.outputPath      = "capture.bin";
    NativeRenderFramePass pass;
    pass.target          = { kTargetWidth, kTargetHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    auto draw            = rerevved::tests::depth_only_frames::quad(-1, 1, 0.5F);
    draw.width           = kTargetWidth;
    draw.height          = kTargetHeight;
    draw.viewport        = { 0, 0, float(kTargetWidth), float(kTargetHeight), 0, 1 };
    draw.scissor         = { 0, 0, std::int32_t(kTargetWidth), std::int32_t(kTargetHeight) };
    draw.pixelShaderHash = 2;
    draw.pixelShaderDxil.assign(4, 0);
    draw.sharedVertexShaderDxil = tracer.Make(4);
    draw.vertexShaderDxil.clear();
    draw.sharedPixelShaderDxil = tracer.Make(4);
    draw.pixelShaderDxil.clear();
    draw.sharedVertexData = tracer.Make(64, held);
    draw.vertexData.clear();
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::string                                      error;
    REQUIRE(AdmitNativeDrawReplayRecipe(std::move(draw), admission, error));
    pass.admittedDraws.push_back(std::move(admission));
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kTargetWidth;
    resolve.height    = kTargetHeight;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    return frame;
}

NativeRenderFrame plainFrame()
{
    NativeRenderFrame frame;
    frame.textures        = { { 1, kTargetWidth, kTargetHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    frame.outputTextureId = 1;
    frame.returnGpuOutput = true;
    for (std::uint32_t index = 0; index < 256; ++index)
        frame.gammaTable[index] = PackGammaEntry(index * 4, index * 4, index * 4);
    NativeRenderFramePass pass;
    pass.target = { kTargetWidth, kTargetHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    NativeRenderFramePass::Clear clear;
    clear.rectangle  = { 0, 0, std::int32_t(kTargetWidth), std::int32_t(kTargetHeight) };
    clear.color      = true;
    clear.colorValue = { 0.5F, 0.5F, 0.5F, 1.0F };
    pass.clears.push_back(clear);
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kTargetWidth;
    resolve.height    = kTargetHeight;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    return frame;
}

std::vector<std::uint8_t> Compile(const std::string& source, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "cost", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return { bytes, bytes + code->GetBufferSize() };
}

// A color draw of the whole target with payloads the tracer owns, so the executor records a real draw.
std::shared_ptr<const NativeDrawReplayAdmission> drawnAdmission(Tracer& tracer, bool held)
{
    static const auto vertex = Compile("float4 main(float4 p:TEXCOORD0):SV_Position { return p; }", "vs_5_1");
    static const auto pixel  = Compile("float4 main(float4 p:SV_Position):SV_Target0 { return float4(0.2, 0.4, 0.6, 1.0); }", "ps_5_1");
    auto              draw   = rerevved::tests::depth_only_frames::colorDraw();
    draw.width               = kTargetWidth;
    draw.height              = kTargetHeight;
    draw.viewport            = { 0, 0, float(kTargetWidth), float(kTargetHeight), 0, 1 };
    draw.scissor             = { 0, 0, std::int32_t(kTargetWidth), std::int32_t(kTargetHeight) };
    draw.depth.enabled = draw.depth.writeEnabled = false;
    draw.sharedVertexShaderDxil                  = tracer.Wrap(vertex);
    draw.vertexShaderDxil.clear();
    draw.sharedPixelShaderDxil = tracer.Wrap(pixel);
    draw.pixelShaderDxil.clear();
    draw.sharedVertexData = tracer.Wrap(draw.vertexData, held);
    draw.vertexData.clear();
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::string                                      error;
    INFO(error);
    REQUIRE(AdmitNativeDrawReplayRecipe(std::move(draw), admission, error));
    return admission;
}

// A frame the executor records and presents, with two draws.
NativeRenderFrame drawnFrame(Tracer& tracer, bool held = false)
{
    auto  frame = plainFrame();
    auto& pass  = frame.passes.front();
    pass.admittedDraws.push_back(drawnAdmission(tracer, held));
    pass.admittedDraws.push_back(drawnAdmission(tracer, false));
    return frame;
}

// A prefix packet with a draw, as the assembler builds one: presented, on identity attachments.
NativeRenderFrame drawnPacket(Tracer& tracer)
{
    NativeRenderFrame packet;
    packet.identityAttachments = true;
    NativeRenderFramePass pass;
    pass.target    = { kTargetWidth, kTargetHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.presented = true;
    pass.admittedDraws.push_back(drawnAdmission(tracer, false));
    packet.passes.push_back(std::move(pass));
    return packet;
}

NativeRenderFrame chainTail()
{
    NativeRenderFrame tail;
    tail.identityAttachments   = true;
    tail.continuedPrefixPasses = 1;
    tail.textures              = { { 1, kTargetWidth, kTargetHeight, NativeDrawReplayTextureFormat::Rgba8 } };
    tail.outputTextureId       = 1;
    tail.returnGpuOutput       = true;
    for (std::uint32_t index = 0; index < 256; ++index)
        tail.gammaTable[index] = PackGammaEntry(index * 4, index * 4, index * 4);
    NativeRenderFramePass pass;
    pass.target                      = { kTargetWidth, kTargetHeight, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.presented                   = true;
    pass.preservePreviousAttachments = true;
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kTargetWidth;
    resolve.height    = kTargetHeight;
    pass.resolves.push_back(resolve);
    tail.passes.push_back(std::move(pass));
    return tail;
}

NativeTitleOutputPublisher AcceptingPublisher(std::vector<std::shared_ptr<NativeOutputLease>>& leases, std::mutex& mutex)
{
    return [&](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
    {
        std::lock_guard lock(mutex);
        leases.push_back(std::make_shared<NativeOutputLease>(leases.size() + 1));
        return leases.back();
    };
}

NativeTitleOutputPublisher RefusingPublisher()
{
    return [](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
    {
        return nullptr;
    };
}

NativePlumeProducer::Options CostOptions(bool on, bool handoff = false)
{
    auto options                             = NativePlumeProducer::DefaultOptions();
    options.handoffSlotRelease               = handoff;
    options.offthreadRelease                 = on;
    options.validateMemo                     = on;
    options.executor.resources.sharedCubeSet = on;
    return options;
}

} // namespace

namespace
{

template <class Predicate>
bool WaitUntil(Predicate&& done, std::chrono::milliseconds limit = 60s)
{
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!done())
    {
        if (std::chrono::steady_clock::now() > end)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// After shutdown every admission charge, slot and bytes, has been released exactly once.
void CheckNothingCharged(const NativePlumeProducer& producer)
{
    const auto held = producer.AdmissionSnapshot();
    CHECK(held.requests == 0);
    CHECK(held.terminals == 0);
    CHECK(held.bytes == 0);
}

void WaitForStreamThread(const NativePlumeProducer& producer)
{
    for (int tries = 0; tries < 5000 && !producer.StreamThreadId(); ++tries)
        std::this_thread::sleep_for(1ms);
}

// Frames handed over run to completion, hold their bytes until destroyed, and nothing outlives shutdown.
void RunFrames(plume::RenderDevice& device, bool on, bool handoff = false)
{
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    NativePlumeProducer                             producer(CostOptions(on, handoff));
    std::string                                     error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    INFO(error);
    // Far more frames than the admission bound lets in at once, one after the other and some
    // together: a frame whose bytes were never released would block the queue forever.
    for (int index = 0; index < 150; ++index)
    {
        const auto result = producer.SubmitFrame(tracedFrame(tracer));
        REQUIRE_FALSE(result.success);
        REQUIRE(result.error.find("a frame output file") != std::string::npos);
    }
    std::vector<std::shared_future<NativeDrawReplayResult>> futures;
    for (int index = 0; index < 20; ++index)
    {
        std::shared_future<NativeDrawReplayResult> future;
        REQUIRE(producer.QueueFrame(tracedFrame(tracer), future, error));
        futures.push_back(future);
    }
    for (auto& future : futures)
        REQUIRE(future.wait_for(60s) == std::future_status::ready);
    REQUIRE_FALSE(producer.Failed());
    UNSCOPED_INFO("a frame that draws and presents still works with the options on");
    std::shared_future<NativeDrawReplayResult> plain;
    REQUIRE(producer.QueueFrame(plainFrame(), plain, error));
    REQUIRE(plain.wait_for(60s) == std::future_status::ready);
    REQUIRE(plain.get().success);
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    tracer.shutdownReturned.store(true);
    futures.clear();
    UNSCOPED_INFO("every payload was destroyed once, by the time shutdown returned");
    CHECK(tracer.created.load() == 3 * 170);
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

// Recorded frames with draws and chains with draws: every payload dies once. The final prefix keeps its
// owners until the producer is destroyed, with the option on as with it off, so the count is taken then.
void RunRecorded(plume::RenderDevice& device, bool on, bool handoff = false)
{
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    {
        NativePlumeProducer producer(CostOptions(on, handoff));
        std::string         error;
        REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
        INFO(error);
        for (int round = 0; round < 6; ++round)
        {
            std::shared_future<NativeDrawReplayResult> drawn;
            REQUIRE(producer.QueueFrame(drawnFrame(tracer), drawn, error));
            REQUIRE(drawn.wait_for(60s) == std::future_status::ready);
            INFO(drawn.get().error);
            REQUIRE(drawn.get().success);
            std::shared_future<NativeDrawReplayResult> packet, tail;
            REQUIRE(producer.QueuePasses(drawnPacket(tracer), packet, error));
            REQUIRE(producer.QueueFrame(chainTail(), tail, error));
            REQUIRE(tail.wait_for(60s) == std::future_status::ready);
            INFO(tail.get().error);
            REQUIRE(tail.get().success);
        }
        REQUIRE_FALSE(producer.Failed());
        REQUIRE(producer.Shutdown());
        CheckNothingCharged(producer);
    }
    UNSCOPED_INFO("every payload was destroyed once, by the time the producer was destroyed");
    CHECK(tracer.created.load() > 0);
    CHECK(tracer.destroyed.load() == tracer.created.load());
}

// Opens the gate however the scope ends, so a destructor held on it can finish.
struct GateGuard
{
    explicit GateGuard(Tracer& owner)
    : tracer(owner)
    {
    }

    ~GateGuard()
    {
        tracer.OpenGate();
    }

    Tracer& tracer;
};

// With the release thread held inside a destructor, the frame stays charged to the admission budget, so
// the next request waits; it is admitted once the destructor returns.
void RunHeldDestructor(plume::RenderDevice& device)
{
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    auto                                            options = CostOptions(true);
    options.queueDepth                                      = 1;
    options.heldTerminals                                   = 0;
    NativePlumeProducer producer(options);
    // Destroyed before the producer, whose shutdown joins the thread that may be held.
    GateGuard   guard(tracer);
    std::string error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    INFO(error);
    WaitForStreamThread(producer);
    tracer.streamThread.store(producer.StreamThreadId());
    tracer.exempt.store(GetCurrentThreadId());
    tracer.CloseGate();
    auto first = drawnFrame(tracer, true);
    // The bytes the request is charged, as admission counts them.
    const auto charged = NativePlumeFrameBytes(first);
    REQUIRE(charged > 0);
    {
        std::shared_future<NativeDrawReplayResult> done;
        REQUIRE(producer.QueueFrame(std::move(first), done, error));
        REQUIRE(done.wait_for(60s) == std::future_status::ready);
        REQUIRE(done.get().success);
    }
    UNSCOPED_INFO("the recorded frame reached the release thread, which is held in its destructor");
    REQUIRE(WaitUntil([&]
                      {
                          return tracer.waiting.load() == 1;
                      }));
    CHECK(tracer.onStream.load() == 0);
    CHECK(producer.AdmittedBytes() == charged);
    auto second = std::async(std::launch::async, [&]
                             {
                                 std::shared_future<NativeDrawReplayResult> future;
                                 std::string                                why;
                                 const bool                                 queued = producer.QueueFrame(plainFrame(), future, why);
                                 if (queued)
                                     future.wait();
                                 return queued;
                             });
    // The async call is destroyed before this, which waits for it, so the gate must open first.
    GateGuard behind(tracer);
    UNSCOPED_INFO("the request behind the held frame entered admission and sleeps there");
    REQUIRE(WaitUntil([&]
                      {
                          return producer.AdmissionWaiters() == 1;
                      }));
    UNSCOPED_INFO("the held frame's bytes are still charged while it is not destroyed");
    CHECK(producer.AdmittedBytes() == charged);
    CHECK(second.wait_for(0s) == std::future_status::timeout);
    tracer.OpenGate();
    REQUIRE(second.wait_for(60s) == std::future_status::ready);
    CHECK(second.get());
    UNSCOPED_INFO("the request waited for the slot, which the stats count; the bytes return once everything is destroyed");
    CHECK(producer.AdmissionStats().causeWaits[NativePlumeAdmissionStats::Slot] >= 1);
    CHECK(WaitUntil([&]
                    {
                        return producer.AdmittedBytes() == 0;
                    }));
    REQUIRE(producer.Shutdown());
    tracer.shutdownReturned.store(true);
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

// Stop with frames queued: queued frames are cancelled, handed-over frames are destroyed before shutdown returns.
void RunStop(plume::RenderDevice& device, bool on, bool handoff = false)
{
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    NativePlumeProducer                             producer(CostOptions(on, handoff));
    std::string                                     error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    std::vector<std::shared_future<NativeDrawReplayResult>> futures;
    for (int index = 0; index < 40; ++index)
    {
        std::shared_future<NativeDrawReplayResult> future;
        if (!producer.QueueFrame(tracedFrame(tracer), future, error))
            break;
        futures.push_back(future);
    }
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    tracer.shutdownReturned.store(true);
    for (auto& future : futures)
        REQUIRE(future.wait_for(60s) == std::future_status::ready);
    futures.clear();
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

// A stream that fails ends with nothing destroyed after shutdown.
void RunFailure(plume::RenderDevice& device, bool on, bool handoff = false)
{
    Tracer              tracer;
    NativePlumeProducer producer(CostOptions(on, handoff));
    std::string         error;
    REQUIRE(producer.Start(error, &device, RefusingPublisher()));
    std::vector<std::shared_future<NativeDrawReplayResult>> futures;
    // The first frame retires into a presenter that rejects it, which ends the stream; the frames
    // behind it are refused by name, cancelled or destroyed on the way out.
    std::shared_future<NativeDrawReplayResult> first;
    REQUIRE(producer.QueueFrame(plainFrame(), first, error));
    futures.push_back(first);
    for (int index = 0; index < 30; ++index)
    {
        std::shared_future<NativeDrawReplayResult> future;
        if (!producer.QueueFrame(tracedFrame(tracer), future, error))
            break;
        futures.push_back(future);
    }
    for (auto& future : futures)
        REQUIRE(future.wait_for(60s) == std::future_status::ready);
    UNSCOPED_INFO("a future is ready before the failure flag of the stream is set, so wait on the flag");
    CHECK(WaitUntil([&]
                    {
                        return producer.Failed();
                    }));
    producer.Shutdown();
    CheckNothingCharged(producer);
    tracer.shutdownReturned.store(true);
    futures.clear();
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

} // namespace

TEST_CASE("native_plume_producer_release_thread_gpu", "[ctest][native-plume-recorder-cost][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    for (const bool on : { false, true })
    {
        INFO(std::format("options {}", on ? "on" : "off"));
        RunFrames(*device, on);
        RunRecorded(*device, on);
        RunStop(*device, on);
        RunFailure(*device, on);
    }
    RunHeldDestructor(*device);
}

TEST_CASE("native_plume_admission_diagnostics_text", "[ctest][native-plume-recorder-cost]")
{
    UNSCOPED_INFO("the timing fields are the window's differences, with each release in its latency band");
    NativePlumeSlotReleaseStats last, now;
    now.Add(500'000);
    last = now;
    now.Add(1'000'000);
    now.Add(99'999'999);
    now.Add(250'000'000);
    now.waitEvents = 3;
    CHECK(FormatNativePlumeSlotReleaseFields(now, last) ==
          " slot_release_count=3 slot_release_ms=351.0 slot_release_under_1ms=0 slot_release_1_to_10ms=1 slot_release_10_to_100ms=1 slot_release_over_100ms=1 admission_wait_events=3");
    CHECK(FormatNativePlumeSlotReleaseFields(now, now) ==
          " slot_release_count=0 slot_release_ms=0.0 slot_release_under_1ms=0 slot_release_1_to_10ms=0 slot_release_10_to_100ms=0 slot_release_over_100ms=0 admission_wait_events=0");

    UNSCOPED_INFO("the event line names the wait, then every field at its start and its end");
    NativePlumeAdmissionSnapshot start;
    start.stream                = NativePlumeStreamState::Idle;
    start.releaseThread         = true;
    start.releaseDestroying     = 3;
    start.releaseDestroyed      = 40;
    start.releaseCpuNanoseconds = 12'340'000;
    start.releaseCpuKnown       = true;
    start.requests              = 3;
    start.terminals             = 3;
    start.bytes                 = 4096;
    start.handedTerminals       = 3;
    auto end                    = start;
    end.stream                  = NativePlumeStreamState::IdleGpu;
    end.releaseDestroying       = 0;
    end.releaseDestroyed        = 43;
    end.requests                = 2;
    end.terminals               = 2;
    end.handedTerminals         = 2;
    end.queuedPackets           = 1;
    end.streamTerminals         = 1;
    CHECK(FormatNativePlumeAdmissionWait(1'007'400'000, NativePlumeAdmissionStats::Slot, false, start, end) ==
          "ms=1007.4 cause=slot request=terminal"
          " start_stream=idle start_release_thread=on start_release_queued=0 start_release_destroying=3 start_release_destroyed=40 start_release_cpu_ms=12.3"
          " start_requests=3 start_terminals=3 start_bytes=4096 start_queued_terminals=0 start_queued_packets=0"
          " start_stream_terminals=0 start_stream_packets=0 start_handed_terminals=3 start_handed_packets=0"
          " end_stream=idle_gpu end_release_thread=on end_release_queued=0 end_release_destroying=0 end_release_destroyed=43 end_release_cpu_ms=12.3"
          " end_requests=2 end_terminals=2 end_bytes=4096 end_queued_terminals=0 end_queued_packets=1"
          " end_stream_terminals=1 end_stream_packets=0 end_handed_terminals=2 end_handed_packets=0");

    UNSCOPED_INFO("a CPU time that could not be read prints as na, never as a zero");
    end.releaseCpuKnown       = false;
    end.releaseCpuNanoseconds = 0;
    const auto unknown        = FormatNativePlumeAdmissionWait(1'007'400'000, NativePlumeAdmissionStats::Slot, false, start, end);
    CHECK(unknown.find(" start_release_cpu_ms=12.3 ") != std::string::npos);
    CHECK(unknown.find(" end_release_cpu_ms=na ") != std::string::npos);
    CHECK(unknown.find("end_release_cpu_ms=0") == std::string::npos);
    CHECK(FormatNativePlumeAdmissionWait(1'000'000, NativePlumeAdmissionStats::Slot, false, {}, {}).find(" start_release_cpu_ms=na ") != std::string::npos);
}

namespace
{

// The release thread is held inside the first frame's destructor, the stand-in for a release thread
// that is not scheduled, while the stream thread is idle. Queue depth 1, so the next request needs
// the held frame's slot.
void RunHeldAdmission(plume::RenderDevice& device, bool handoff, bool diagnostics)
{
    INFO(std::format("native_plume_handoff_slot_release {}, native_plume_admission_diagnostics {}", handoff, diagnostics));
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    auto                                            options = CostOptions(true);
    options.queueDepth                                      = 1;
    options.heldTerminals                                   = 0;
    options.handoffSlotRelease                              = handoff;
    options.admissionDiagnostics                            = diagnostics;
    // Every wait that blocks is an event, so no case depends on how long it lasted.
    options.admissionEventThreshold = std::chrono::nanoseconds(0);
    NativePlumeProducer producer(options);
    GateGuard           guard(tracer);
    std::string         error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    INFO(error);
    tracer.exempt.store(GetCurrentThreadId());
    tracer.CloseGate();
    auto       first   = drawnFrame(tracer, true);
    const auto charged = NativePlumeFrameBytes(first);
    REQUIRE(charged > 0);
    {
        std::shared_future<NativeDrawReplayResult> done;
        REQUIRE(producer.QueueFrame(std::move(first), done, error));
        REQUIRE(done.wait_for(60s) == std::future_status::ready);
        REQUIRE(done.get().success);
    }
    REQUIRE(WaitUntil([&]
                      {
                          return tracer.waiting.load() == 1;
                      }));
    if (diagnostics)
        REQUIRE(WaitUntil([&]
                          {
                              return producer.StreamState() == NativePlumeStreamState::Idle;
                          }));
    auto      second = std::async(std::launch::async, [&]
                                  {
                                 std::shared_future<NativeDrawReplayResult> future;
                                 std::string                                why;
                                 if (!producer.QueueFrame(plainFrame(), future, why))
                                     return false;
                                 return future.wait_for(60s) == std::future_status::ready && future.get().success;
                                  });
    GateGuard behind(tracer);
    if (handoff)
    {
        UNSCOPED_INFO("the slot left with the hand-over: the next frame is admitted and completes while the release thread is held");
        REQUIRE(second.wait_for(60s) == std::future_status::ready);
        CHECK(second.get());
        CHECK(tracer.waiting.load() == 1);
        CHECK(producer.AdmissionStats().waits == 0);
        UNSCOPED_INFO("the held frame's bytes stay charged until it is destroyed");
        CHECK(producer.AdmittedBytes() >= charged);
        CHECK(producer.LastAdmissionWaitEvent().empty());
    }
    else
    {
        UNSCOPED_INFO("the next frame waits for the slot the held frame keeps, with the stream thread idle");
        REQUIRE(WaitUntil([&]
                          {
                              return producer.AdmissionWaiters() == 1;
                          }));
        CHECK(second.wait_for(0s) == std::future_status::timeout);
        tracer.OpenGate();
        REQUIRE(second.wait_for(60s) == std::future_status::ready);
        CHECK(second.get());
        CHECK(producer.AdmissionStats().causeWaits[NativePlumeAdmissionStats::Slot] == 1);
        const auto event = producer.LastAdmissionWaitEvent();
        INFO(event);
        if (diagnostics)
        {
            UNSCOPED_INFO("the event's start shows the stream idle, the release thread inside one destruction, and the slot as handed over");
            CHECK(event.starts_with("ms="));
            CHECK(event.find(" cause=slot request=terminal ") != std::string::npos);
            // A late completion wake may send the idle stream through one empty retire.
            CHECK((event.find(" start_stream=idle ") != std::string::npos || event.find(" start_stream=retire ") != std::string::npos));
            CHECK(event.find(" start_release_thread=on start_release_queued=0 start_release_destroying=1 ") != std::string::npos);
            CHECK(event.find(" start_requests=1 start_terminals=1 ") != std::string::npos);
            CHECK(event.find(" start_queued_terminals=0 start_queued_packets=0 start_stream_terminals=0 start_stream_packets=0 start_handed_terminals=1 start_handed_packets=0 ") != std::string::npos);
            CHECK(event.find(" end_stream=") != std::string::npos);
        }
        else
            CHECK(event.empty());
    }
    tracer.OpenGate();
    CHECK(WaitUntil([&]
                    {
                        return producer.AdmittedBytes() == 0;
                    }));
    const auto releases = producer.SlotReleaseStats();
    if (diagnostics)
    {
        UNSCOPED_INFO("each recorded frame's slot release was timed, and only the blocked wait was an event");
        CHECK(releases.releases == 2);
        CHECK(releases.waitEvents == (handoff ? 0 : 1));
    }
    else
    {
        CHECK(releases.releases == 0);
        CHECK(releases.waitEvents == 0);
    }
    REQUIRE(producer.Shutdown());
    tracer.shutdownReturned.store(true);
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

// Holds the stream thread in beforeHandoff on its first call, after it recorded the request, until Open.
struct HandoffLatch
{
    std::mutex              mutex;
    std::condition_variable wake;
    bool                    open = false, used = false;
    std::atomic<int>        entered{ 0 };

    std::function<void()> Probe()
    {
        return [this]
        {
            std::unique_lock lock(mutex);
            if (used)
                return;
            used = true;
            entered.fetch_add(1);
            wake.wait(lock, [this]
                      {
                          return open;
                      });
        };
    }

    void Open()
    {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        wake.notify_all();
    }
};

// Opens the latch however the scope ends, so the stream thread can finish.
struct LatchGuard
{
    HandoffLatch& latch;

    ~LatchGuard()
    {
        latch.Open();
    }
};

std::future<bool> QueuePlainAsync(NativePlumeProducer& producer)
{
    return std::async(std::launch::async, [&producer]
                      {
                          std::shared_future<NativeDrawReplayResult> future;
                          std::string                                why;
                          if (!producer.QueueFrame(plainFrame(), future, why))
                              return false;
                          return future.wait_for(60s) == std::future_status::ready && future.get().success;
                      });
}

// The next request is queued while the first is recorded but not yet handed over: its slot must not
// be free before the hand-over, and with the hand-off it is free from then on.
void RunHeldRecording(plume::RenderDevice& device, bool handoff, bool diagnostics)
{
    INFO(std::format("native_plume_handoff_slot_release {}, native_plume_admission_diagnostics {}", handoff, diagnostics));
    Tracer                                          tracer;
    HandoffLatch                                    latch;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    auto                                            options = CostOptions(true, handoff);
    options.queueDepth                                      = 1;
    options.heldTerminals                                   = 0;
    options.admissionDiagnostics                            = diagnostics;
    options.admissionEventThreshold                         = std::chrono::nanoseconds(0);
    options.beforeHandoff                                   = latch.Probe();
    NativePlumeProducer producer(options);
    GateGuard           guard(tracer);
    LatchGuard          opened{ latch };
    std::string         error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    INFO(error);
    tracer.exempt.store(GetCurrentThreadId());
    tracer.CloseGate();
    auto                                       first   = drawnFrame(tracer, true);
    const auto                                 charged = NativePlumeFrameBytes(first);
    std::shared_future<NativeDrawReplayResult> done;
    REQUIRE(producer.QueueFrame(std::move(first), done, error));
    UNSCOPED_INFO("the stream thread recorded the first frame and stopped before the hand-over");
    REQUIRE(WaitUntil([&]
                      {
                          return latch.entered.load() == 1;
                      }));
    auto       second = QueuePlainAsync(producer);
    GateGuard  behind(tracer);
    LatchGuard behindLatch{ latch };
    UNSCOPED_INFO("until the hand-over the recorded frame keeps its slot, so the next request waits");
    REQUIRE(WaitUntil([&]
                      {
                          return producer.AdmissionWaiters() == 1;
                      }));
    CHECK(second.wait_for(0s) == std::future_status::timeout);
    if (diagnostics)
    {
        const auto held = producer.AdmissionSnapshot();
        CHECK(held.stream == NativePlumeStreamState::Release);
        CHECK(held.terminals == 1);
        CHECK(held.queuedTerminals == 0);
        CHECK(held.streamTerminals == 1);
        CHECK(held.handedTerminals == 0);
    }
    latch.Open();
    REQUIRE(done.wait_for(60s) == std::future_status::ready);
    REQUIRE(done.get().success);
    REQUIRE(WaitUntil([&]
                      {
                          return tracer.waiting.load() == 1;
                      }));
    if (handoff)
    {
        UNSCOPED_INFO("the slot left at the hand-over: the next frame completes while the release thread is held");
        REQUIRE(second.wait_for(60s) == std::future_status::ready);
        CHECK(second.get());
        CHECK(tracer.waiting.load() == 1);
        CHECK(producer.AdmittedBytes() >= charged);
    }
    else
    {
        UNSCOPED_INFO("without the hand-off the slot stays until the release thread destroyed the frame");
        REQUIRE(WaitUntil([&]
                          {
                              return producer.AdmissionSnapshot().handedTerminals == 1;
                          }));
        CHECK(producer.AdmissionSnapshot().streamTerminals == 0);
        CHECK(producer.AdmissionWaiters() == 1);
        CHECK(second.wait_for(0s) == std::future_status::timeout);
        tracer.OpenGate();
        REQUIRE(second.wait_for(60s) == std::future_status::ready);
        CHECK(second.get());
        const auto event = producer.LastAdmissionWaitEvent();
        INFO(event);
        UNSCOPED_INFO("the wait began with the stream thread holding the slot between recording and the hand-over");
        CHECK(event.find(" start_stream=release ") != std::string::npos);
        CHECK(event.find(" start_stream_terminals=1 start_stream_packets=0 start_handed_terminals=0 ") != std::string::npos);
    }
    tracer.OpenGate();
    CHECK(WaitUntil([&]
                    {
                        return producer.AdmittedBytes() == 0;
                    }));
    if (diagnostics)
        CHECK(producer.SlotReleaseStats().releases == 2);
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    const auto after = producer.AdmissionSnapshot();
    CHECK(after.streamTerminals + after.streamPackets + after.handedTerminals + after.handedPackets == 0);
    tracer.shutdownReturned.store(true);
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

// Queue depth 1 with the hand-off on, after the first frame's destruction was held on the release thread.
struct HeldRig
{
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    std::uint64_t                                   charged = 0;

    static NativePlumeProducer::Options Options()
    {
        auto options                 = CostOptions(true, true);
        options.queueDepth           = 1;
        options.heldTerminals        = 0;
        options.admissionDiagnostics = true;
        return options;
    }

    void Hold(plume::RenderDevice& device, NativePlumeProducer& producer)
    {
        std::string error;
        REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
        INFO(error);
        tracer.exempt.store(GetCurrentThreadId());
        tracer.CloseGate();
        auto first = drawnFrame(tracer, true);
        charged    = NativePlumeFrameBytes(first);
        std::shared_future<NativeDrawReplayResult> done;
        REQUIRE(producer.QueueFrame(std::move(first), done, error));
        REQUIRE(done.wait_for(60s) == std::future_status::ready);
        REQUIRE(done.get().success);
        REQUIRE(WaitUntil([&]
                          {
                              return tracer.waiting.load() == 1;
                          }));
    }
};

void RunHandoffPrefix(plume::RenderDevice& device)
{
    HeldRig rig;
    {
        NativePlumeProducer producer(HeldRig::Options());
        GateGuard           guard(rig.tracer);
        rig.Hold(device, producer);
        UNSCOPED_INFO("a prefix packet and its tail each take the slot the request before left at its hand-over");
        auto      chain = std::async(std::launch::async, [&]
                                     {
                                    std::shared_future<NativeDrawReplayResult> packet, tail;
                                    std::string                                why;
                                    if (!producer.QueuePasses(drawnPacket(rig.tracer), packet, why) || !producer.QueueFrame(chainTail(), tail, why))
                                        return false;
                                    return packet.wait_for(60s) == std::future_status::ready && tail.wait_for(60s) == std::future_status::ready &&
                                           packet.get().success && tail.get().success;
                                     });
        GateGuard behind(rig.tracer);
        REQUIRE(chain.wait_for(60s) == std::future_status::ready);
        CHECK(chain.get());
        CHECK(rig.tracer.waiting.load() == 1);
        const auto held = producer.AdmissionSnapshot();
        CHECK(held.requests == 0);
        CHECK(held.bytes >= rig.charged);
        CHECK(held.handedTerminals + held.handedPackets == 0);
        rig.tracer.OpenGate();
        CHECK(WaitUntil([&]
                        {
                            return producer.AdmittedBytes() == 0;
                        }));
        REQUIRE(producer.Shutdown());
        CheckNothingCharged(producer);
    }
    UNSCOPED_INFO("the chain keeps its owners until the producer is destroyed");
    CHECK(rig.tracer.destroyed.load() == rig.tracer.created.load());
}

void RunHandoffStop(plume::RenderDevice& device)
{
    HeldRig             rig;
    NativePlumeProducer producer(HeldRig::Options());
    GateGuard           guard(rig.tracer);
    rig.Hold(device, producer);
    auto                                       second = drawnFrame(rig.tracer);
    const auto                                 bytes  = NativePlumeFrameBytes(second);
    std::string                                error;
    std::shared_future<NativeDrawReplayResult> done;
    REQUIRE(producer.QueueFrame(std::move(second), done, error));
    REQUIRE(done.wait_for(60s) == std::future_status::ready);
    REQUIRE(done.get().success);
    UNSCOPED_INFO("both frames are with the release thread, one in destruction and one queued, with only their bytes charged");
    auto held = producer.AdmissionSnapshot();
    CHECK(held.releaseDestroying == 1);
    CHECK(held.releaseQueued == 1);
    CHECK(held.requests == 0);
    CHECK(held.bytes == rig.charged + bytes);
    UNSCOPED_INFO("a stop leaves their bytes charged until they are destroyed, and shutdown releases each charge once");
    producer.RequestStop();
    CHECK(producer.AdmissionSnapshot().bytes == rig.charged + bytes);
    rig.tracer.OpenGate();
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    rig.tracer.shutdownReturned.store(true);
    CHECK(rig.tracer.destroyed.load() == rig.tracer.created.load());
    CHECK(rig.tracer.late.load() == 0);
}

void RunHandoffRefused(plume::RenderDevice& device)
{
    HeldRig             rig;
    NativePlumeProducer producer(HeldRig::Options());
    GateGuard           guard(rig.tracer);
    rig.Hold(device, producer);
    UNSCOPED_INFO("the release queue holds 64 objects: 63 more frames are handed over and the next is refused, so the stream thread destroys it and releases its charge");
    std::uint64_t                                           handedBytes = rig.charged;
    std::vector<std::shared_future<NativeDrawReplayResult>> futures;
    std::string                                             error;
    for (int index = 0; index < 64; ++index)
    {
        auto frame = drawnFrame(rig.tracer);
        if (index < 63)
            handedBytes += NativePlumeFrameBytes(frame);
        std::shared_future<NativeDrawReplayResult> future;
        REQUIRE(producer.QueueFrame(std::move(frame), future, error));
        futures.push_back(future);
    }
    for (auto& future : futures)
    {
        REQUIRE(future.wait_for(60s) == std::future_status::ready);
        REQUIRE(future.get().success);
    }
    const auto held = producer.AdmissionSnapshot();
    CHECK(held.releaseDestroying == 1);
    CHECK(held.releaseQueued == 63);
    CHECK(held.requests == 0);
    CHECK(held.bytes == handedBytes);
    CHECK(held.streamTerminals + held.handedTerminals == 0);
    CHECK(rig.tracer.waiting.load() == 1);
    CHECK(producer.SlotReleaseStats().releases == 65);
    rig.tracer.OpenGate();
    CHECK(WaitUntil([&]
                    {
                        return producer.AdmittedBytes() == 0;
                    }));
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    rig.tracer.shutdownReturned.store(true);
    futures.clear();
    CHECK(rig.tracer.destroyed.load() == rig.tracer.created.load());
    CHECK(rig.tracer.late.load() == 0);
}

// The first hand-over cannot be prepared: its first allocation fails on the stream thread. The frame must
// stay with the stream thread, which releases its whole charge once, and the stream goes on.
void RunHandoffAllocationFailure(plume::RenderDevice& device, bool handoff, bool diagnostics)
{
    using rerevved::tests::allocation::ScopedCountdown;
    INFO(std::format("native_plume_handoff_slot_release {}, native_plume_admission_diagnostics {}", handoff, diagnostics));
    Tracer                                          tracer;
    std::mutex                                      mutex;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;

    // Stream thread only: armed after the first request's recording, disarmed at the second.
    struct FailOnce
    {
        std::unique_ptr<ScopedCountdown> scope;
        int                              calls = 0;
    } fail;

    auto options                 = CostOptions(true, handoff);
    options.queueDepth           = 1;
    options.heldTerminals        = 0;
    options.admissionDiagnostics = diagnostics;
    options.beforeHandoff        = [&fail]
    {
        if (fail.calls++ == 0)
            fail.scope = std::make_unique<ScopedCountdown>(0, ScopedCountdown::Scope::CallingThread, ScopedCountdown::Mode::OneShot);
        else
            fail.scope.reset();
    };
    NativePlumeProducer producer(options);
    std::string         error;
    REQUIRE(producer.Start(error, &device, AcceptingPublisher(leases, mutex)));
    INFO(error);
    for (int index = 0; index < 2; ++index)
    {
        std::shared_future<NativeDrawReplayResult> done;
        REQUIRE(producer.QueueFrame(drawnFrame(tracer), done, error));
        REQUIRE(done.wait_for(60s) == std::future_status::ready);
        REQUIRE(done.get().success);
    }
    REQUIRE(WaitUntil([&]
                      {
                          return producer.AdmittedBytes() == 0 && producer.AdmissionSnapshot().releaseDestroyed >= 1;
                      }));
    UNSCOPED_INFO("only the second frame reached the release thread, and nothing stays charged or counted as held");
    const auto held = producer.AdmissionSnapshot();
    CHECK(held.releaseDestroyed == 1);
    CHECK(held.requests == 0);
    CHECK(held.terminals == 0);
    CHECK(held.streamTerminals + held.handedTerminals == 0);
    CHECK_FALSE(producer.Failed());
    if (diagnostics)
        CHECK(producer.SlotReleaseStats().releases == 2);
    REQUIRE(producer.Shutdown());
    CheckNothingCharged(producer);
    tracer.shutdownReturned.store(true);
    CHECK(tracer.destroyed.load() == tracer.created.load());
    CHECK(tracer.late.load() == 0);
}

} // namespace

TEST_CASE("native_plume_producer_handoff_slot_release_gpu", "[ctest][native-plume-recorder-cost][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    rerevved::tests::plume_debug::Attach(*device);
    for (const bool handoff : { false, true })
        for (const bool diagnostics : { false, true })
            RunHeldAdmission(*device, handoff, diagnostics);
    RunHeldRecording(*device, true, false);
    RunHeldRecording(*device, true, true);
    RunHeldRecording(*device, false, true);
    RunHandoffPrefix(*device);
    RunHandoffStop(*device);
    RunHandoffRefused(*device);
    RunHandoffAllocationFailure(*device, false, true);
    RunHandoffAllocationFailure(*device, true, false);
    RunHandoffAllocationFailure(*device, true, true);
    UNSCOPED_INFO("the release thread's own cases, with the hand-off on");
    RunFrames(*device, true, true);
    RunRecorded(*device, true, true);
    RunStop(*device, true, true);
    RunFailure(*device, true, true);
}
