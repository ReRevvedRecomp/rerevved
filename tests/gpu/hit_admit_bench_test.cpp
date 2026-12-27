// An offline screening measurement of the draw worker's hit admission: AdmitHit against AdmitHitLean over the same
// repeat hits, with each admission destroyed after the call.
//
// What a call includes: the chain-free hit (full constants), the copy of the plan's recipe, the constant files and
// literal registers, the clip plane, the frame texture ids, the validation or the prepared parts, the allocations, and
// the admission's destruction. It leaves out the capture of the hit, the draft, the settle, the verify sample, the
// counters of the caller and the hand-off of the admission to the frame.
//
// The two paths run in alternating blocks (the order flips every pair), so a change in the machine's load reaches both;
// the minimum and the median of the per-block means are the figures that survive a busy machine.
#include "allocation_harness.hpp"
#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "logging_scope.hpp"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

constexpr std::size_t kShadowSize = 0x3500;

std::string hitBenchEnvironment(const char* name)
{
    char       buffer[512]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

std::size_t hitBenchCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = hitBenchEnvironment(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

struct Stats
{
    double min = 0, median = 0, p90 = 0;
};

Stats hitBenchStats(std::vector<double> values)
{
    std::ranges::sort(values);
    const auto at = [&](double q)
    {
        const double position = q * double(values.size() - 1);
        const auto   from     = std::size_t(position);
        const auto   to       = std::min(from + 1, values.size() - 1);
        return values[from] + (values[to] - values[from]) * (position - double(from));
    };
    return { values.front(), at(0.5), at(0.9) };
}

// One plan the shape of a scene draw's: four bound frame textures with samplers, constants of 7,680 bytes in the
// files, a clip plane, literal registers, and shared geometry and shader payloads that every hit's copy shares. Each
// plan owns its payloads, so a view of many plans touches as many control blocks as it has plans.
struct Rig
{
    std::shared_ptr<HitPlan>                             plan;
    std::array<std::optional<NativeResolvedTexture>, 32> answers;
};

Rig makeRig(std::uint32_t variant)
{
    constexpr std::size_t kPlane = kNativeGameplayUserClipPlaneOffset;
    Rig                   rig;
    auto                  native = std::make_shared<NativeDrawReplayRecipe>();
    native->schemaVersion        = 2;
    native->width                = 1280;
    native->height               = 720;
    native->sampleCount          = 4;
    native->sampleMask           = 9;
    native->vertexShaderHash     = 1 + variant;
    native->pixelShaderHash      = 2 + variant * 3;
    native->vertexAttributeCount = 2;
    native->vertexStrideBytes    = 32;
    native->viewport             = { 0, 0, 1280, 720, 0, 1 };
    native->scissor              = { 0, 0, 1280, 720 };
    native->rasterizer.cull      = static_cast<decltype(native->rasterizer.cull)>(variant % 3);
    native->textureMask          = 15;
    for (std::size_t slot = 0; slot < 4; ++slot)
        native->textures[slot].width = native->textures[slot].height = 64;
    native->samplers.resize(4);
    native->samplers[1].minLinear  = true;
    native->samplers[2].anisotropy = 4;
    native->userClipPlane          = true;
    native->sharedConstants.assign(kPlane + 64, 0xAB);
    // 64 vertices of 32 bytes, 192 indices, two shaders of 2,048 bytes.
    native->sharedVertexData = std::make_shared<const std::vector<std::uint8_t>>(64 * 32, std::uint8_t(variant));
    std::vector<std::uint32_t> indices(192);
    for (std::size_t i = 0; i < indices.size(); ++i)
        indices[i] = std::uint32_t((i * 7) % 64);
    native->sharedIndices          = std::make_shared<const NativeDrawReplayIndices>(std::move(indices));
    native->indexCount             = 192;
    native->sharedVertexShaderDxil = std::make_shared<const std::vector<std::uint8_t>>(2048, std::uint8_t(1));
    native->sharedPixelShaderDxil  = std::make_shared<const std::vector<std::uint8_t>>(2048, std::uint8_t(2));

    rig.plan                                 = std::make_shared<HitPlan>();
    rig.plan->native                         = native;
    rig.plan->resolved                       = { { 4, 1 }, { 9, 0 }, { 11, 2 }, { 13, 3 } };
    rig.plan->detail                         = "synthetic scene hit with a detail text longer than the small string";
    rig.plan->vertexRegisters                = { { 0x4000, 0x11223344 }, { 0x4010, 0x01020304 }, { 0x43FF, 0x55667788 } };
    rig.plan->pixelRegisters                 = { { 0x4400, 0x99AABBCC }, { 0x4405, 1 }, { 0x4410, 5 }, { 0x47FF, 7 } };
    rig.answers[4].emplace().frameTextureId  = 100 + variant;
    rig.answers[9].emplace().frameTextureId  = 200 + variant;
    rig.answers[11].emplace().frameTextureId = 300 + variant;
    rig.answers[13].emplace().frameTextureId = 400 + variant;
    return rig;
}

struct Scene
{
    std::vector<Rig>      rigs;
    std::vector<HitBlock> blocks;
};

Scene makeScene(std::size_t plans, std::vector<std::uint8_t>& shadow)
{
    Scene scene;
    scene.rigs.reserve(plans);
    scene.blocks.reserve(plans);
    for (std::size_t i = 0; i < plans; ++i)
    {
        scene.rigs.push_back(makeRig(std::uint32_t(i)));
        auto& rig = scene.rigs.back();
        scene.blocks.push_back(CaptureHit(rig.plan, shadow, rig.answers));
    }
    return scene;
}

// What the worker keeps between hits: the draft's detail and error strings; the admission is dropped after each hit.
struct Worker
{
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::shared_ptr<const NativeDrawReplayRecipe>    refused;
    std::string                                      detail, error;
    std::uint64_t                                    failures = 0;
    std::size_t                                      cursor   = 0;

    template <bool Lean>
    void Call(const std::vector<HitBlock>& blocks)
    {
        const auto& block = blocks[cursor];
        cursor            = cursor + 1 == blocks.size() ? 0 : cursor + 1;
        Admit<Lean>(block);
    }

    template <bool Lean>
    void Admit(const HitBlock& block)
    {
        bool       leaned = false;
        const bool ok     = Lean ? AdmitHitLean(block, detail, nullptr, admission, refused, error, leaned) : AdmitHit(block, detail, nullptr, admission, refused, error);
        failures += (!ok || !admission || (Lean && !leaned)) ? 1 : 0;
        admission.reset();
        refused.reset();
    }

    template <bool Lean>
    double Block(const std::vector<HitBlock>& blocks, std::size_t calls)
    {
        const auto begin = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            Call<Lean>(blocks);
        const auto end = std::chrono::steady_clock::now();
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()) / double(calls);
    }
};

struct Busy
{
    std::uint64_t idle = 0, total = 0;
};

Busy readBusy()
{
    FILETIME idle{}, kernel{}, user{};
    GetSystemTimes(&idle, &kernel, &user);
    const auto join = [](const FILETIME& t)
    {
        return (std::uint64_t{ t.dwHighDateTime } << 32) | t.dwLowDateTime;
    };
    return { join(idle), join(kernel) + join(user) };
}

} // namespace

TEST_CASE("hit_admit_bench", "[.][renderer-research][hit-admit-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     blocks = hitBenchCount("REREVVED_HIT_BENCH_BLOCKS", 40, 30, 400);
    const auto                     calls  = hitBenchCount("REREVVED_HIT_BENCH_CALLS", 20000, 1000, 1000000);
    const auto                     out    = hitBenchEnvironment("REREVVED_BENCH_OUT");

    std::vector<std::uint8_t> shadow(kShadowSize);
    std::uint32_t             seed = 0x41D17B1E;
    for (auto& value : shadow)
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        value = static_cast<std::uint8_t>(seed);
    }
    std::fill_n(shadow.begin(), 16, std::uint8_t{ 0 });

    std::ostringstream report;
    report << std::format("hit admit bench: {} blocks of {} calls per path and scenario, alternating, steady_clock per block\n", blocks, calls);
    report << "plan: 4 bound frame textures with samplers, constant files 7680 bytes, clip plane, 3+4 literal registers, shared geometry (2 KB vertices, 768 B indices) and shaders (2 x 2 KB), distinct per plan; unchained (full constants) hits\n";

    struct Case
    {
        const char* name;
        std::size_t plans;
    };

    for (const auto& scenario : { Case{ "a: one plan repeated", 1 }, Case{ "b: 64 plans round-robin", 64 }, Case{ "c: 2000 plans round-robin", 2000 } })
    {
        auto   scene = makeScene(scenario.plans, shadow);
        Worker plain, lean;

        // The first lean hit of a plan publishes its parts; every plan is warmed through both paths first.
        for (std::size_t i = 0; i < scenario.plans * 2 + 200; ++i)
        {
            plain.Call<false>(scene.blocks);
            lean.Call<true>(scene.blocks);
        }
        // Each plan's first lean hit is the long way and publishes the parts; it counts as a failure here only.
        REQUIRE(plain.failures == 0);
        REQUIRE(lean.failures == scenario.plans);
        lean.failures = 0;

        // Allocations per call, in a pass of its own: Catch2 allocates, so nothing is asserted inside.
        const auto    counted          = std::min<std::size_t>(calls, scenario.plans * 4 + 400);
        std::uint64_t plainAllocations = 0, leanAllocations = 0;
        {
            rerevved::tests::allocation::ScopedAllocationCount count;
            for (std::size_t i = 0; i < counted; ++i)
                plain.Call<false>(scene.blocks);
            plainAllocations = count.Count();
        }
        {
            rerevved::tests::allocation::ScopedAllocationCount count;
            for (std::size_t i = 0; i < counted; ++i)
                lean.Call<true>(scene.blocks);
            leanAllocations = count.Count();
        }

        std::vector<double> plainMeans, leanMeans;
        const auto          busy0  = readBusy();
        const auto          clock0 = std::chrono::steady_clock::now();
        for (std::size_t block = 0; block < blocks; ++block)
        {
            // ABBA: the order flips every block so a drift is not charged to one path.
            if (block % 2 == 0)
            {
                plainMeans.push_back(plain.Block<false>(scene.blocks, calls));
                leanMeans.push_back(lean.Block<true>(scene.blocks, calls));
            }
            else
            {
                leanMeans.push_back(lean.Block<true>(scene.blocks, calls));
                plainMeans.push_back(plain.Block<false>(scene.blocks, calls));
            }
        }
        const auto clock1 = std::chrono::steady_clock::now();
        const auto busy1  = readBusy();
        REQUIRE(plain.failures == 0);
        REQUIRE(lean.failures == 0);

        const auto p     = hitBenchStats(plainMeans);
        const auto l     = hitBenchStats(leanMeans);
        const auto idle  = double(busy1.idle - busy0.idle);
        const auto total = double(busy1.total - busy0.total);
        report << std::format("\n{} ({:.1f} s, machine busy {:.0f}% over the scenario)\n", scenario.name, std::chrono::duration<double>(clock1 - clock0).count(), total > 0 ? 100.0 * (1.0 - idle / total) : 0.0);
        report << std::format("  plain AdmitHit      min {:8.1f}  median {:8.1f}  p90 {:8.1f} ns per call; allocations per call {:.2f}\n", p.min, p.median, p.p90, double(plainAllocations) / double(counted));
        report << std::format("  lean  AdmitHitLean  min {:8.1f}  median {:8.1f}  p90 {:8.1f} ns per call; allocations per call {:.2f}\n", l.min, l.median, l.p90, double(leanAllocations) / double(counted));
        report << std::format("  saving (plain - lean)  min {:8.1f}  median {:8.1f}  p90 {:8.1f} ns per call\n", p.min - l.min, p.median - l.median, p.p90 - l.p90);
    }

    report << "\nallocations are counted by the test allocation harness (count only, no bytes) in a separate pass of single-threaded calls\n";
    std::cout << report.str();
    if (!out.empty())
        std::ofstream(std::filesystem::path(out) / "hit-admit-bench.txt", std::ios::binary) << report.str();
}

// ---------------------------------------------------------------------------------------------
// Cold cost and prefetch: where a hit admission over many plans misses the cache, and what a prefetch of the
// next hits' memory recovers. Phase A pre-touches one region at a time, untimed, before a timed call; phase B
// issues _mm_prefetch for the hits k places ahead inside the timed loop.
// ---------------------------------------------------------------------------------------------

namespace
{

volatile std::uint64_t coldSink = 0;

enum Region : unsigned
{
    kBlock        = 1,
    kPlanHeader   = 2,
    kPlanVectors  = 4,
    kRecipeObj    = 8,
    kShared       = 16,
    kPreparedObj  = 32,
    kRecipeData   = 64,
    kPreparedData = 128,
    kRecipe       = kRecipeObj | kRecipeData,
    kPrepared     = kPreparedObj | kPreparedData,
};

struct Span
{
    const void* at;
    std::size_t bytes;
    unsigned    region;
};

struct Spans
{
    std::array<Span, 24> list;
    std::size_t          count = 0;

    void Add(const void* at, std::size_t bytes, unsigned region)
    {
        if (at && bytes)
            list[count++] = { at, bytes, region };
    }
};

// The shared_ptr control block of a make_shared object sits just before it.
constexpr std::size_t kControl = 16;

// What the admission of `block` reads, by region, in the order a prefetch should take it. Reading the plan's
// pointers is part of the cost, as it would be for the worker.
void collect(const HitBlock& block, unsigned mask, Spans& out)
{
    const auto* plan = block.plan.get();
    if (mask & kPlanHeader)
        out.Add(reinterpret_cast<const char*>(plan) - kControl, sizeof(HitPlan) + kControl, kPlanHeader);
    if (mask & kPlanVectors)
    {
        out.Add(plan->detail.data(), plan->detail.size() + 1, kPlanVectors);
        out.Add(plan->resolved.data(), plan->resolved.size() * sizeof(plan->resolved[0]), kPlanVectors);
        out.Add(plan->vertexRegisters.data(), plan->vertexRegisters.size() * sizeof(plan->vertexRegisters[0]), kPlanVectors);
        out.Add(plan->pixelRegisters.data(), plan->pixelRegisters.size() * sizeof(plan->pixelRegisters[0]), kPlanVectors);
    }
    const auto* recipe = plan->native.get();
    if (mask & kRecipeObj)
        out.Add(reinterpret_cast<const char*>(recipe) - kControl, sizeof(NativeDrawReplayRecipe) + kControl, kRecipeObj);
    if (mask & kRecipeData)
    {
        out.Add(recipe->samplers.data(), recipe->samplers.size() * sizeof(recipe->samplers[0]), kRecipeData);
        out.Add(recipe->sharedConstants.data(), recipe->sharedConstants.size(), kRecipeData);
    }
    if (mask & kShared)
    {
        const auto add = [&](const void* at, std::size_t bytes)
        {
            out.Add(reinterpret_cast<const char*>(at) - kControl, bytes + kControl, kShared);
        };
        add(recipe->sharedVertexData.get(), sizeof(std::vector<std::uint8_t>));
        add(recipe->sharedIndices.get(), sizeof(NativeDrawReplayIndices));
        add(recipe->sharedVertexShaderDxil.get(), sizeof(std::vector<std::uint8_t>));
        add(recipe->sharedPixelShaderDxil.get(), sizeof(std::vector<std::uint8_t>));
    }
    if (mask & kPrepared)
        if (const auto* prepared = plan->prepared.Get())
        {
            if (mask & kPreparedObj)
                out.Add(prepared, sizeof(*prepared), kPreparedObj);
            if (mask & kPreparedData)
                out.Add(prepared->bindings.data(), prepared->bindings.size() * sizeof(prepared->bindings[0]), kPreparedData);
        }
    if (mask & kBlock)
        out.Add(&block, sizeof(HitBlock), kBlock);
}

std::size_t spanLines(const Span& span)
{
    const auto first = reinterpret_cast<std::uintptr_t>(span.at) & ~std::uintptr_t{ 63 };
    const auto last  = (reinterpret_cast<std::uintptr_t>(span.at) + span.bytes - 1) & ~std::uintptr_t{ 63 };
    return std::size_t((last - first) / 64 + 1);
}

// Untimed: reads one byte of every line of the spans.
void touchSpans(const Spans& spans)
{
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < spans.count; ++i)
    {
        const auto first = reinterpret_cast<std::uintptr_t>(spans.list[i].at) & ~std::uintptr_t{ 63 };
        const auto end   = reinterpret_cast<std::uintptr_t>(spans.list[i].at) + spans.list[i].bytes;
        for (auto a = first; a < end; a += 64)
            sum += *reinterpret_cast<const volatile std::uint8_t*>(a);
    }
    coldSink = coldSink + sum;
}

// Issues up to `budget` prefetches over the spans and returns how many.
std::size_t prefetchSpans(const Spans& spans, std::size_t budget)
{
    std::size_t issued = 0;
    for (std::size_t i = 0; i < spans.count && issued < budget; ++i)
    {
        const auto first = reinterpret_cast<std::uintptr_t>(spans.list[i].at) & ~std::uintptr_t{ 63 };
        const auto end   = reinterpret_cast<std::uintptr_t>(spans.list[i].at) + spans.list[i].bytes;
        for (auto a = first; a < end && issued < budget; a += 64, ++issued)
            _mm_prefetch(reinterpret_cast<const char*>(a), _MM_HINT_T0);
    }
    return issued;
}

struct Layout
{
    std::vector<Rig>                             rigs;
    std::vector<HitBlock>                        blocks;
    std::vector<std::uint32_t>                   order;
    std::vector<std::unique_ptr<std::uint8_t[]>> filler;
};

std::uint32_t xorshift(std::uint32_t& state)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// `scattered`: plans are made in a shuffled order with live filler between them, and visited in another shuffled
// order, so neither the plans' addresses nor their visit order is sequential.
Layout makeLayout(std::size_t plans, bool scattered, std::vector<std::uint8_t>& shadow)
{
    Layout        out;
    std::uint32_t state = 0x5EED1234;
    out.rigs.resize(plans);
    out.blocks.resize(plans);
    std::vector<std::uint32_t> creation(plans), visit(plans);
    std::iota(creation.begin(), creation.end(), 0U);
    std::iota(visit.begin(), visit.end(), 0U);
    if (scattered)
        for (auto* v : { &creation, &visit })
            for (std::size_t i = plans; i > 1; --i)
                std::swap((*v)[i - 1], (*v)[xorshift(state) % i]);
    for (const auto id : creation)
    {
        out.rigs[id]   = makeRig(id);
        out.blocks[id] = CaptureHit(out.rigs[id].plan, shadow, out.rigs[id].answers);
        if (scattered)
            out.filler.push_back(std::make_unique<std::uint8_t[]>(64 + xorshift(state) % 1900));
    }
    out.order = visit;
    return out;
}

double calibrateTick()
{
    unsigned   aux;
    const auto c0 = std::chrono::steady_clock::now();
    const auto t0 = __rdtscp(&aux);
    while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(250))
    {
    }
    const auto c1 = std::chrono::steady_clock::now();
    const auto t1 = __rdtscp(&aux);
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count()) / double(t1 - t0);
}

struct Flusher
{
    std::vector<std::uint8_t> buffer = std::vector<std::uint8_t>(std::size_t(48) << 20);
    std::uint8_t              value  = 0;

    // The rest of a frame between two passes: evicts what the passes left in L2 and L3.
    void Run()
    {
        std::memset(buffer.data(), ++value, buffer.size());
        coldSink = coldSink + buffer[buffer.size() / 3];
    }
};

// One block of `laps` passes over the order. With a mask, every call is timed alone after an untimed touch of those
// regions (mask 0 is the reference with the same timing overhead); `hot` visits plan 0 only.
template <bool Lean>
double attributionBlock(Worker& worker, const Layout& layout, unsigned mask, bool hot, bool flush, Flusher& flusher, std::size_t laps, double nsPerTick)
{
    std::uint64_t ticks = 0, calls = 0;
    const auto    n = layout.order.size();
    for (std::size_t lap = 0; lap < laps; ++lap)
    {
        if (flush)
            flusher.Run();
        for (std::size_t p = 0; p < n; ++p)
        {
            const auto& block = layout.blocks[hot ? 0 : layout.order[p]];
            if (mask)
            {
                Spans spans;
                collect(block, mask, spans);
                touchSpans(spans);
            }
            unsigned aux;
            _mm_lfence();
            const auto t0 = __rdtsc();
            _mm_lfence();
            worker.Admit<Lean>(block);
            const auto t1 = __rdtscp(&aux);
            _mm_lfence();
            ticks += t1 - t0;
            ++calls;
        }
    }
    return double(ticks) * nsPerTick / double(calls);
}

enum class Kind
{
    None,
    Shipped, // the worker's staged prefetch (native_draw_hit.h), k places ahead for its last stage
    X,
    Y,
    YB,
    B, // the earlier exact-span staging (reference)
};

// Passes over the order with the worker's own prefetch calls inside the timed pass; a pass is timed as a whole.
// Reference: the earlier exact-span staging, kept for a same-run comparison.
constexpr std::size_t kXLines = 4, kYStageB = 70, kYStageC = 40, kBlockLines = 130;

// Passes over the order with the prefetch inside the timed pass; a pass is timed as a whole. Each stage reads only
// what an earlier stage prefetched, so the pointer chase does not wait on a miss it could have hidden.
template <bool Lean>
double prefetchRef(Worker& worker, const Layout& layout, Kind kind, std::size_t k, bool flush, Flusher& flusher, std::size_t laps)
{
    const auto n           = layout.order.size();
    double     nanoseconds = 0;
    const bool deep        = kind == Kind::Y || kind == Kind::YB;
    const auto at          = [&](std::size_t q) -> const HitBlock&
    {
        return layout.blocks[layout.order[q]];
    };
    // Z: the block's first line (it holds the plan pointer), or all its lines for the kinds that prefetch the block.
    const auto stageZ = [&](std::size_t q)
    {
        Spans       spans;
        const auto& block = at(q);
        if (kind == Kind::YB || kind == Kind::B)
            spans.Add(&block, sizeof(HitBlock), kBlock);
        else
            spans.Add(&block, 64, kBlock);
        coldSink = coldSink + prefetchSpans(spans, kBlockLines);
    };
    const auto stageA = [&](std::size_t q)
    {
        Spans spans;
        collect(at(q), kPlanHeader, spans);
        coldSink = coldSink + prefetchSpans(spans, 3);
    };
    const auto stageB = [&](std::size_t q)
    {
        Spans spans;
        if (kind == Kind::X)
            collect(at(q), kRecipeObj, spans);
        else
            collect(at(q), kPlanVectors | kRecipeObj | (Lean ? kPreparedObj : 0), spans);
        coldSink = coldSink + prefetchSpans(spans, kind == Kind::X ? kXLines : kYStageB);
    };
    const auto stageC = [&](std::size_t q)
    {
        Spans spans;
        collect(at(q), kRecipeData | kShared | (Lean ? kPreparedData : 0), spans);
        coldSink = coldSink + prefetchSpans(spans, kYStageC);
    };
    // Stage distances in places ahead: Z 4k, A 3k, B 2k, C k for the deep kinds; Z 3k, A 2k, B k for X; Z k for B.
    const std::size_t distanceZ = deep ? 4 * k : kind == Kind::X ? 3 * k
                                                                 : k;
    const std::size_t distanceA = deep ? 3 * k : 2 * k;
    const std::size_t distanceB = deep ? 2 * k : k;
    const bool        chase     = kind != Kind::B;
    for (std::size_t lap = 0; lap < laps; ++lap)
    {
        if (flush)
            flusher.Run();
        const auto begin = std::chrono::steady_clock::now();
        if (kind != Kind::None)
        {
            // The first hits' stages, as the worker would issue them when it takes the batch.
            for (std::size_t q = 0; q < std::min(n, distanceZ); ++q)
                stageZ(q);
            if (chase)
            {
                for (std::size_t q = 0; q < std::min(n, distanceA); ++q)
                    stageA(q);
                for (std::size_t q = 0; q < std::min(n, distanceB); ++q)
                    stageB(q);
            }
            if (deep)
                for (std::size_t q = 0; q < std::min(n, k); ++q)
                    stageC(q);
        }
        for (std::size_t p = 0; p < n; ++p)
        {
            if (kind != Kind::None)
            {
                if (p + distanceZ < n)
                    stageZ(p + distanceZ);
                if (chase && p + distanceA < n)
                    stageA(p + distanceA);
                if (chase && p + distanceB < n)
                    stageB(p + distanceB);
                if (deep && p + k < n)
                    stageC(p + k);
            }
            worker.Admit<Lean>(at(p));
        }
        const auto end = std::chrono::steady_clock::now();
        nanoseconds += double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
    }
    return nanoseconds / double(laps * n);
}

template <bool Lean>
double prefetchBlock(Worker& worker, const Layout& layout, Kind kind, std::size_t k, bool flush, Flusher& flusher, std::size_t laps)
{
    const auto n           = layout.order.size();
    double     nanoseconds = 0;
    const auto hitAt       = [&](std::size_t q) noexcept -> const HitBlock*
    {
        return &layout.blocks[layout.order[q]];
    };
    for (std::size_t lap = 0; lap < laps; ++lap)
    {
        if (flush)
            flusher.Run();
        const auto begin = std::chrono::steady_clock::now();
        if (kind == Kind::Shipped)
            coldSink = coldSink + PrefetchHitsPrime(n, hitAt, k);
        for (std::size_t p = 0; p < n; ++p)
        {
            if (kind == Kind::Shipped)
                coldSink = coldSink + PrefetchHitsAhead(p, n, hitAt, k);
            worker.Admit<Lean>(layout.blocks[layout.order[p]]);
        }
        const auto end = std::chrono::steady_clock::now();
        nanoseconds += double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
    }
    return nanoseconds / double(laps * n);
}

struct Combo
{
    std::string name;
    bool        lean = false;
    // attribution
    unsigned mask = 0;
    bool     hot  = false;
    // prefetch
    Kind                kind = Kind::None;
    std::size_t         k    = 0;
    std::vector<double> means;
};

} // namespace

TEST_CASE("hit_admit_cold_bench", "[.][renderer-research][hit-admit-cold-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     blocks   = hitBenchCount("REREVVED_HIT_BENCH_BLOCKS", 40, 30, 400);
    const auto                     perBlock = hitBenchCount("REREVVED_HIT_BENCH_COLD_CALLS", 6000, 1000, 100000);
    const auto                     out      = hitBenchEnvironment("REREVVED_BENCH_OUT");
    const auto                     tag      = hitBenchEnvironment("REREVVED_BENCH_TAG");

    std::vector<std::uint8_t> shadow(kShadowSize);
    std::uint32_t             seed = 0x41D17B1E;
    for (auto& value : shadow)
        value = static_cast<std::uint8_t>(xorshift(seed));
    std::fill_n(shadow.begin(), 16, std::uint8_t{ 0 });

    const double       nsPerTick = calibrateTick();
    Flusher            flusher;
    std::ostringstream report;
    report << std::format("hit admit cold bench: {} alternating rounds, about {} calls per block, {:.4f} ns per tick; sizeof HitPlan {}, recipe {}, HitBlock {}, prepared {}\n", blocks, perBlock, nsPerTick, sizeof(HitPlan), sizeof(NativeDrawReplayRecipe), sizeof(HitBlock), sizeof(NativeDrawReplayPrepared));

    struct Scenario
    {
        const char* name;
        std::size_t plans;
        bool        scattered, flush, attribution;
    };

    const Scenario scenarios[] = {
        { "c: 2000 plans, allocation order, no flush", 2000, false, false, true },
        { "d: 2000 plans, scattered, fixed shuffled frame order, caches flushed between passes", 2000, true, true, true },
        { "e: 1200 plans, scattered, fixed shuffled frame order, caches flushed between passes", 1200, true, true, false },
    };
    for (const auto& scenario : scenarios)
    {
        auto       layout = makeLayout(scenario.plans, scenario.scattered, shadow);
        const auto laps   = (perBlock + scenario.plans - 1) / scenario.plans;
        Worker     workers[2];
        for (std::size_t i = 0; i < scenario.plans * 2 + 100; ++i)
        {
            workers[0].Admit<false>(layout.blocks[i % scenario.plans]);
            workers[1].Admit<true>(layout.blocks[i % scenario.plans]);
        }
        // Each plan's first lean hit is the long way and publishes the parts.
        REQUIRE(workers[0].failures == 0);
        workers[1].failures = 0;
        {
            Spans all;
            collect(layout.blocks[0], kBlock | kPlanHeader | kPlanVectors | kRecipe | kShared | kPrepared, all);
            std::array<std::size_t, 256> lines{};
            for (std::size_t i = 0; i < all.count; ++i)
                lines[all.list[i].region] += spanLines(all.list[i]);
            report << std::format("\n{}\n  cache lines read per hit: block {}, plan header {}, plan vectors {}, recipe {} (object {}), shared payload headers {}, prepared parts {}\n", scenario.name, lines[kBlock], lines[kPlanHeader], lines[kPlanVectors], lines[kRecipeObj] + lines[kRecipeData], lines[kRecipeObj], lines[kShared], lines[kPreparedObj] + lines[kPreparedData]);
        }

        const auto run = [&](std::vector<Combo>& combos, std::size_t rounds, bool attribution)
        {
            for (std::size_t round = 0; round < rounds; ++round)
                for (std::size_t j = 0; j < combos.size(); ++j)
                {
                    auto&  combo  = combos[(j + round) % combos.size()];
                    auto&  worker = workers[combo.lean ? 1 : 0];
                    double mean;
                    if (attribution)
                        mean = combo.lean ? attributionBlock<true>(worker, layout, combo.mask, combo.hot, scenario.flush, flusher, laps, nsPerTick) : attributionBlock<false>(worker, layout, combo.mask, combo.hot, scenario.flush, flusher, laps, nsPerTick);
                    else if (combo.kind == Kind::YB)
                        mean = combo.lean ? prefetchRef<true>(worker, layout, combo.kind, combo.k, scenario.flush, flusher, laps) : prefetchRef<false>(worker, layout, combo.kind, combo.k, scenario.flush, flusher, laps);
                    else
                        mean = combo.lean ? prefetchBlock<true>(worker, layout, combo.kind, combo.k, scenario.flush, flusher, laps) : prefetchBlock<false>(worker, layout, combo.kind, combo.k, scenario.flush, flusher, laps);
                    combo.means.push_back(mean);
                }
        };

        // Combos come in plain, lean pairs; the first pair is the reference.
        const auto printTable = [&](std::vector<Combo>& combos, const std::string& title)
        {
            report << "  " << title << "\n";
            const auto plainBase = hitBenchStats(combos[0].means).median;
            const auto leanBase  = hitBenchStats(combos[1].means).median;
            for (std::size_t i = 0; i + 1 < combos.size(); i += 2)
            {
                const auto p = hitBenchStats(combos[i].means);
                const auto l = hitBenchStats(combos[i + 1].means);
                report << std::format("    {:<13} plain {:6.0f} {:6.0f} {:6.0f} rec {:+5.0f} | lean {:6.0f} {:6.0f} {:6.0f} rec {:+5.0f}\n", combos[i].name, p.min, p.median, p.p90, plainBase - p.median, l.min, l.median, l.p90, leanBase - l.median);
            }
        };

        if (scenario.attribution)
        {
            std::vector<Combo>                     combos;
            const std::pair<const char*, unsigned> variants[] = { { "none", 0 }, { "block", kBlock }, { "plan", kPlanHeader | kPlanVectors }, { "recipe", kRecipe }, { "shared", kShared }, { "prepared", kPrepared }, { "all", kBlock | kPlanHeader | kPlanVectors | kRecipe | kShared | kPrepared } };
            for (const auto& [name, mask] : variants)
                for (const bool lean : { false, true })
                {
                    Combo combo;
                    combo.name = name;
                    combo.lean = lean;
                    combo.mask = mask;
                    combos.push_back(std::move(combo));
                }
            for (const bool lean : { false, true })
            {
                Combo combo;
                combo.name = "hot (plan 0)";
                combo.lean = lean;
                combo.hot  = true;
                combos.push_back(std::move(combo));
            }
            run(combos, std::max<std::size_t>(30, blocks * 3 / 4), true);
            REQUIRE(workers[0].failures == 0);
            REQUIRE(workers[1].failures == 0);
            printTable(combos, "attribution, ns per call: min median p90; rec = none median - median (regions touched untimed before each timed call)");
        }
        {
            std::vector<Combo> combos;
            const auto         add = [&](std::string name, Kind kind, std::size_t k)
            {
                for (const bool lean : { false, true })
                {
                    Combo combo;
                    combo.name = name;
                    combo.lean = lean;
                    combo.kind = kind;
                    combo.k    = k;
                    combos.push_back(std::move(combo));
                }
            };
            add("none", Kind::None, 0);
            for (const std::size_t k : { 1, 2, 4, 8 })
                add(std::format("shipped k={}", k), Kind::Shipped, k);
            for (const std::size_t k : { 1, 2 })
                add(std::format("yb{}", k), Kind::YB, k);
            run(combos, blocks, false);
            REQUIRE(workers[0].failures == 0);
            REQUIRE(workers[1].failures == 0);
            printTable(combos, "prefetch (the shipped staging; the last stage k places ahead), ns per call: min median p90; rec = none median - median");
        }
    }
    std::cout << report.str();
    if (!out.empty())
        std::ofstream(std::filesystem::path(out) / ("hit-admit-cold-bench" + tag + ".txt"), std::ios::binary) << report.str();
}

#endif
