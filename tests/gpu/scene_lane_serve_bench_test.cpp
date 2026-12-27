// Offline measurement of the scene lane's serve: what SceneCorpusFamily::ServeLane costs per served draw over the
// scene draws of a capture's replay, with the lane options the game runs by default, and a digest of everything each
// serve produced so that two builds can be compared draw by draw.
//
// Each IndexedBuffer scene draw goes to ServeLane first; a hit is finished from its block as the draw's recipe, any
// other answer goes to the families. Only the ServeLane call is timed. There is no open root, so a hit is a
// full-constant keyframe, and the dispatcher's root, the assembler's lane begin and tail and the ledger are not
// in the figure. REREVVED_LANE_BENCH_EVICT_KIB writes that many KiB of other memory before each timed call, as
// guest code between draws would. REREVVED_LANE_BENCH_JOINED=1 makes each served hit's recipe and admission on a
// second thread, as the split hit path makes them (JoinHit, AdmitJoinedHitLean, RebuildJoinedHit), instead of inline
// (FinishHit, AdmitHitLean); the per-draw digests must come out the same.
#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>
#include <intrin.h>

#include <rex/hash.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

std::string laneBenchEnv(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

std::size_t laneBenchCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = laneBenchEnv(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

struct LaneBenchLoaded
{
    std::shared_ptr<NativeCorpusPack> pack = std::make_shared<NativeCorpusPack>();
    CaptureFiles                      files;
};

// The families as the game composes them, and the scene family among them.
NativeFrameDrawBuilder composeLaneFamilies(const LaneBenchLoaded& loaded, const ReadMemory& read, std::string& error, std::optional<SceneCorpusFamily>& scene)
{
    std::vector<NativeDrawFamily> families;
    const auto                    ui = MakeUiDrawFastTable(read);
    for (const auto& registration : NativeDrawFamilyRegistry())
    {
        NativeDrawFamily family;
        std::string      summary;
        const bool       uiFamily = IsUiDrawFamilyDirectory(registration.directory);
        if (!registration.admitPack || !registration.admitPack(loaded.pack, uiFamily ? ui->Read() : read, family, summary, error))
        {
            error = std::string(registration.name) + ": " + error;
            return {};
        }
        if (uiFamily)
            family = MakeUiDrawFastFamily(ui, std::move(family), registration.name);
        if (const auto* found = family.target<SceneCorpusFamily>())
        {
            found->Vouch(families.size());
            scene = *found;
        }
        families.push_back(std::move(family));
    }
    return ComposeNativeDrawFamilies(families);
}

bool laneSceneDraw(const NativeDrawSubmission& submission)
{
    return submission.hook == NativeDrawHook::IndexedBuffer && std::ranges::find(kSceneDrawCallers, submission.caller) != kSceneDrawCallers.end();
}

// Exact bytes of what one serve produced, hashed.
class LaneDigest
{
public:
    template <typename T>
    void Raw(const T& value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        held.insert(held.end(), bytes, bytes + sizeof(value));
    }

    void Text(const std::string& text)
    {
        Raw(std::uint64_t(text.size()));
        held.insert(held.end(), text.begin(), text.end());
    }

    std::uint64_t Hash() const
    {
        return XXH3_64bits(held.data(), held.size());
    }

private:
    std::vector<std::uint8_t> held;
};

void digestCounters(LaneDigest& out, const SceneDrawFastCounters& before, const SceneDrawFastCounters& after)
{
    for (const auto value : { after.lookups - before.lookups, after.hits - before.hits, after.noEntry - before.noEntry, after.keyBytes - before.keyBytes, after.stamp - before.stamp, after.shaderEpoch - before.shaderEpoch, after.slotPattern - before.slotPattern, after.facts - before.facts, after.ineligible - before.ineligible, after.frameChange - before.frameChange, after.framesSeen - before.framesSeen, after.revalidated - before.revalidated, after.verified - before.verified, after.mismatches - before.mismatches, after.entries, after.bucketOverflows - before.bucketOverflows })
        out.Raw(std::uint64_t(value));
}

void digestEpoch(LaneDigest& out, SceneLaneServe served, const SceneLaneEpochIo& epoch)
{
    out.Raw(std::uint32_t(served));
    out.Raw(std::uint32_t(epoch.fate));
    out.Raw(epoch.newFrame);
    out.Raw(std::uint32_t(epoch.movedBy));
    out.Raw(epoch.renewed);
    out.Raw(std::uint32_t(epoch.prefetch));
    out.Raw(epoch.counts);
}

void digestBlock(LaneDigest& out, const HitBlock& block)
{
    out.Raw(block.constants);
    out.Raw(std::uint32_t(block.kind));
    out.Raw(block.masks);
    out.Raw(block.seq);
    out.Raw(block.clip);
    out.Raw(block.frameIds);
    out.Raw(block.guestWords);
    out.Raw(bool(block.plan));
    if (!block.plan)
        return;
    out.Text(block.plan->detail);
    out.Raw(std::uint64_t(block.plan->resolved.size()));
    for (const auto& pair : block.plan->resolved)
        out.Raw(pair);
    out.Raw(bool(block.plan->native));
    if (block.plan->native)
        out.Raw(NativeRecipeDigest(*block.plan->native));
}

// Digest of one hit's admission, with the detail the admission made.
std::uint64_t laneAdmissionDigest(bool admitted, const std::string& detail, const std::shared_ptr<const NativeDrawReplayAdmission>& admission)
{
    LaneDigest out;
    out.Raw(admitted);
    out.Text(detail);
    if (admitted && admission)
        out.Raw(NativeRecipeDigest(admission->Recipe()));
    return out.Hash();
}

// The draw's recipe and admission as the draft makes them, inline.
std::uint64_t laneFinishInline(const HitBlock& block, NativeDrawReplayRecipe& draw, std::string& detail)
{
    FinishHit(block, draw, detail);
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::shared_ptr<const NativeDrawReplayRecipe>    refused;
    std::string                                      admissionDetail, error;
    bool                                             leaned   = false;
    const bool                                       admitted = AdmitHitLean(block, admissionDetail, nullptr, admission, refused, error, leaned);
    return laneAdmissionDigest(admitted, admissionDetail, admission);
}

// The same as the split hit path makes them: joined, admitted and rebuilt on a second thread while the serving
// thread waits.
class LaneJoiner
{
public:
    LaneJoiner()
    : thread([this]
             {
                 Loop();
             })
    {
    }

    ~LaneJoiner()
    {
        stop.store(true, std::memory_order_relaxed);
        state.store(1, std::memory_order_release);
        state.notify_one();
        thread.join();
    }

    LaneJoiner(const LaneJoiner&)            = delete;
    LaneJoiner& operator=(const LaneJoiner&) = delete;

    std::uint64_t Finish(const HitBlock& block, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        held       = &block;
        recipe     = &draw;
        recipeText = &detail;
        state.store(1, std::memory_order_release);
        state.notify_one();
        for (auto seen = state.load(std::memory_order_acquire); seen != 2; seen = state.load(std::memory_order_acquire))
            state.wait(seen, std::memory_order_acquire);
        state.store(0, std::memory_order_relaxed);
        return digest;
    }

private:
    void Loop()
    {
        for (;;)
        {
            for (auto seen = state.load(std::memory_order_acquire); seen != 1; seen = state.load(std::memory_order_acquire))
                state.wait(seen, std::memory_order_acquire);
            if (stop.load(std::memory_order_relaxed))
                return;
            std::array<std::uint8_t, kHitDeltaImageBytes>    image{};
            std::shared_ptr<const NativeDrawReplayAdmission> admission;
            std::shared_ptr<const NativeDrawReplayRecipe>    refused;
            std::string                                      admissionDetail, error;
            bool                                             leaned        = false;
            bool                                             sequenceError = false;
            const bool                                       imaged        = JoinHit(*held, nullptr, image, sequenceError);
            const auto*                                      joined        = imaged ? image.data() : nullptr;
            const bool                                       admitted      = AdmitJoinedHitLean(*held, joined, admissionDetail, admission, refused, error, leaned);
            RebuildJoinedHit(*held, joined, *recipe, *recipeText);
            digest = laneAdmissionDigest(admitted, admissionDetail, admission);
            state.store(2, std::memory_order_release);
            state.notify_one();
        }
    }

    // 0 idle, 1 a hit to serve, 2 served.
    std::atomic<std::uint32_t> state{ 0 };
    std::atomic<bool>          stop{ false };
    const HitBlock*            held       = nullptr;
    NativeDrawReplayRecipe*    recipe     = nullptr;
    std::string*               recipeText = nullptr;
    std::uint64_t              digest     = 0;
    std::thread                thread;
};

struct LaneBusy
{
    std::uint64_t idle = 0, total = 0;
};

LaneBusy readLaneBusy()
{
    FILETIME idle{}, kernel{}, user{};
    GetSystemTimes(&idle, &kernel, &user);
    const auto join = [](const FILETIME& t)
    {
        return (std::uint64_t{ t.dwHighDateTime } << 32) | t.dwLowDateTime;
    };
    return { join(idle), join(kernel) + join(user) };
}

double ticksPerNanosecond()
{
    const auto clock0 = std::chrono::steady_clock::now();
    const auto tick0  = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto tick1  = __rdtsc();
    const auto clock1 = std::chrono::steady_clock::now();
    return double(tick1 - tick0) / double(std::chrono::duration_cast<std::chrono::nanoseconds>(clock1 - clock0).count());
}

// One pass's figures.
struct LanePass
{
    std::vector<double> hitTicks;
    // Timed hits by kind: 0 replayed queries (epoch fast), 1 ran its queries, 2 renewed its record; ticks and count.
    std::array<std::pair<double, std::uint64_t>, 3> kinds{};
    // With REREVVED_LANE_BENCH_STAGES=1: nanoseconds per stage over the timed hits (the clock's own reads included).
    std::array<std::uint64_t, kSceneLaneStageCount> stages{};
    std::uint64_t                                   scene = 0, hits = 0, rejected = 0, refused = 0, digest = 0;
    std::array<std::uint64_t, kSceneLaneServeCount> served{};
    std::string                                     unclean;
    double                                          busy = 0, seconds = 0;
};

LanePass runLanePass(const LaneBenchLoaded& loaded, std::size_t warmFrames, std::vector<std::uint8_t>& evict, std::ofstream* digests, std::size_t pass, bool joined)
{
    LanePass                         out;
    const bool                       stagesOn = laneBenchEnv("REREVVED_LANE_BENCH_STAGES") == "1";
    std::optional<SceneCorpusFamily> scene;
    ReplayOptions                    options;
    options.name          = "scene lane serve bench";
    options.memo          = true;
    options.fast          = true;
    options.keepFirstMiss = true;
    options.warmShadow    = laneBenchEnv("REREVVED_LANE_BENCH_COLD_SHADOW") != "1";
    // The first frame of the set being replayed: each set composes its families afresh.
    std::optional<std::uint64_t> setFirst;
    options.compose = [&](const ReadMemory& read, std::string& error)
    {
        scene.reset();
        setFirst.reset();
        return composeLaneFamilies(loaded, read, error, scene);
    };
    std::uint64_t             combined = 0, sceneSeen = 0;
    std::optional<LaneJoiner> joiner;
    if (joined)
        joiner.emplace();
    options.wrapBuild = [&](NativeFrameDrawBuilder build) -> NativeFrameDrawBuilder
    {
        return [&, build = std::move(build)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            if (!scene || !laneSceneDraw(submission))
                return build(submission, draw, detail);
            ++sceneSeen;
            if (!setFirst)
                setFirst = submission.frame;
            const auto before = scene->Counters();
            // Other memory written between draws, as the guest's own code would leave the caches.
            for (std::size_t at = 0; at < evict.size(); at += 64)
                evict[at] = static_cast<std::uint8_t>(evict[at] + 1);
            SceneLaneEpochIo epoch;
            epoch.on      = true;
            epoch.decoded = true;
            std::array<std::uint64_t, kSceneLaneStageCount> sums{};
            SceneLaneClock                                  clock(stagesOn ? &sums : nullptr);
            _mm_lfence();
            const auto t0     = __rdtsc();
            const auto served = scene->ServeLane(submission, clock, epoch, true);
            const auto t1     = __rdtsc();
            _mm_lfence();
            LaneDigest digest;
            digest.Raw(submission.sequence);
            digest.Raw(submission.frame);
            digestEpoch(digest, served, epoch);
            ++out.served[static_cast<std::size_t>(served)];
            bool          built     = false;
            std::uint64_t admission = 0;
            if (served == SceneLaneServe::Hit)
            {
                auto hit = TakeNativeDrawHit();
                REQUIRE(hit);
                digestBlock(digest, hit->block);
                admission = joiner ? joiner->Finish(hit->block, draw, detail) : laneFinishInline(hit->block, draw, detail);
                ReleaseNativeDrawHit(std::move(hit));
                built = true;
                ++out.hits;
                if (submission.frame >= *setFirst + warmFrames)
                {
                    out.hitTicks.push_back(double(t1 - t0));
                    auto& kind = out.kinds[epoch.renewed ? 2 : epoch.fate == SceneLaneEpochFate::Fast ? 0
                                                                                                      : 1];
                    kind.first += double(t1 - t0);
                    ++kind.second;
                    for (std::size_t i = 0; i < sums.size(); ++i)
                        out.stages[i] += sums[i];
                }
            }
            else if (served == SceneLaneServe::Rejected)
            {
                ++out.rejected;
                detail = "lane_rejected";
            }
            else
            {
                ++out.refused;
                built = build(submission, draw, detail);
            }
            digestCounters(digest, before, scene->Counters());
            digest.Raw(built);
            digest.Text(detail);
            const std::uint64_t recipeDigest = built ? NativeRecipeDigest(draw) : 0;
            if (built)
                digest.Raw(recipeDigest);
            digest.Raw(admission);
            const auto value = digest.Hash();
            combined         = XXH3_64bits_withSeed(&value, sizeof(value), combined);
            if (digests)
                *digests << std::format("{} {} {} {} {:016x} {:016x} {:016x}\n", pass, submission.frame, submission.sequence, static_cast<int>(served), value, recipeDigest, admission);
            return built;
        };
    };
    const auto busy0  = readLaneBusy();
    const auto clock0 = std::chrono::steady_clock::now();
    const auto result = ReplayFrameCapture(loaded.files, options);
    const auto clock1 = std::chrono::steady_clock::now();
    const auto busy1  = readLaneBusy();
    const auto idle   = double(busy1.idle - busy0.idle);
    const auto total  = double(busy1.total - busy0.total);
    out.busy          = total > 0 ? 100.0 * (1.0 - idle / total) : 0.0;
    out.seconds       = std::chrono::duration<double>(clock1 - clock0).count();
    out.scene         = sceneSeen;
    out.digest        = combined;
    out.unclean       = CheckReplayClean(result);
    return out;
}

struct LaneStats
{
    double mean = 0, median = 0, p90 = 0, p99 = 0;
};

LaneStats laneStats(std::vector<double> values, double perNs)
{
    LaneStats stats;
    if (values.empty())
        return stats;
    std::ranges::sort(values);
    double sum = 0;
    for (const auto value : values)
        sum += value;
    const auto at = [&](double q)
    {
        return values[std::min(values.size() - 1, static_cast<std::size_t>(q * double(values.size())))] / perNs;
    };
    stats.mean   = sum / double(values.size()) / perNs;
    stats.median = at(0.5);
    stats.p90    = at(0.9);
    stats.p99    = at(0.99);
    return stats;
}

} // namespace

TEST_CASE("scene_lane_serve_bench", "[.][renderer-research][scene-lane-serve-bench][timeout-1800]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = laneBenchEnv("REREVVED_FRAME_CAPTURE"), pack = laneBenchEnv("REREVVED_BLACK_PACK"), out = laneBenchEnv("REREVVED_BENCH_OUT");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names a folder for the report and the per-draw digests, REREVVED_LANE_BENCH_PASSES (default 4) the "
             "timed replays after one warm-up, REREVVED_LANE_BENCH_EVICT_KIB (default 0) the memory written before each serve, REREVVED_LANE_BENCH_WARM_FRAMES (default 2) the frames of "
             "each set left out of the timing, REREVVED_LANE_BENCH_JOINED=1 the serve of each hit's recipe and admission on a second thread");
    const auto passes = laneBenchCount("REREVVED_LANE_BENCH_PASSES", 4, 1, 40);
    const auto warm   = laneBenchCount("REREVVED_LANE_BENCH_WARM_FRAMES", 2, 0, 100);
    const auto evictK = laneBenchCount("REREVVED_LANE_BENCH_EVICT_KIB", 0, 0, 1 << 20);
    const bool joined = laneBenchEnv("REREVVED_LANE_BENCH_JOINED") == "1";

    LaneBenchLoaded loaded;
    {
        std::string             error;
        NativeCorpusPackOptions options;
        options.prepareVertex = &PrepareCorpusVertexStage;
        UNSCOPED_INFO("the pack loads: " + error);
        REQUIRE(LoadNativeCorpusPack(pack, *loaded.pack, error, options));
        UNSCOPED_INFO("the capture loads: " + error);
        REQUIRE(CaptureFiles::Load(capture, loaded.files, error));
        REQUIRE(!loaded.files.sets.empty());
    }
    // As the game runs the lane: listed memo and successor prefetch on.
    SetSceneLaneOptions(true, true);
    std::vector<std::uint8_t> evict(evictK * 1024);
    const double              perNs = ticksPerNanosecond();
    std::ofstream             digests;
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        digests.open(std::filesystem::path(out) / "scene-lane-serve-digests.txt");
    }

    std::ostringstream report;
    report << std::format("scene_lane_serve_bench passes={} warm_frames={} evict_kib={} joined={} ticks_per_ns={:.3f}\n", passes, warm, evictK, joined, perNs);
    // The first replay reads the blobs from disk and moves process-wide state; it is not timed.
    const auto          first = runLanePass(loaded, warm, evict, digests.is_open() ? &digests : nullptr, 0, joined);
    std::vector<double> all;
    report << std::format("pass 0 (warm-up) scene={} hits={} digest={:016x} busy={:.0f}%\n", first.scene, first.hits, first.digest, first.busy);
    std::vector<double> means;
    // Each pass serves the same draws in the same order, so a timed hit is compared with itself across passes.
    std::vector<std::vector<double>> perPass;
    for (std::size_t pass = 1; pass <= passes; ++pass)
    {
        const auto run   = runLanePass(loaded, warm, evict, digests.is_open() ? &digests : nullptr, pass, joined);
        const auto stats = laneStats(run.hitTicks, perNs);
        means.push_back(stats.mean);
        all.insert(all.end(), run.hitTicks.begin(), run.hitTicks.end());
        perPass.push_back(run.hitTicks);
        report << std::format("pass {} scene={} hits={} timed={} rejected={} refused={} mean_ns={:.1f} median_ns={:.1f} p90_ns={:.1f} p99_ns={:.1f} busy={:.0f}% seconds={:.1f} digest={:016x}\n", pass, run.scene, run.hits, run.hitTicks.size(), run.rejected, run.refused, stats.mean, stats.median, stats.p90, stats.p99, run.busy, run.seconds, run.digest);
        report << std::format("  kinds: replayed {} mean_ns={:.1f}, queried {} mean_ns={:.1f}, renewed {} mean_ns={:.1f}\n", run.kinds[0].second, run.kinds[0].second ? run.kinds[0].first / double(run.kinds[0].second) / perNs : 0.0, run.kinds[1].second, run.kinds[1].second ? run.kinds[1].first / double(run.kinds[1].second) / perNs : 0.0, run.kinds[2].second, run.kinds[2].second ? run.kinds[2].first / double(run.kinds[2].second) / perNs : 0.0);
        if (run.stages[0] || run.stages[1])
        {
            std::string                                             stageLine = "  stages_ns_per_hit:";
            constexpr std::array<const char*, kSceneLaneStageCount> names{ "views", "key_match", "checks", "queries", "target", "capture", "tail", "ledger" };
            for (std::size_t i = 0; i < run.stages.size(); ++i)
                stageLine += std::format(" {}={:.1f}", names[i], run.hitTicks.empty() ? 0.0 : double(run.stages[i]) / double(run.hitTicks.size()));
            report << stageLine << "\n";
        }
        std::string answers = "  answers:";
        for (std::size_t i = 0; i < run.served.size(); ++i)
            if (run.served[i])
                answers += std::format(" {}={}", i, run.served[i]);
        report << answers << "\n";
        if (!run.unclean.empty())
            report << "  replay not clean: " << run.unclean.substr(0, 2000) << "\n";
    }
    const auto overall = laneStats(all, perNs);
    std::ranges::sort(means);
    report << std::format("all passes: timed={} mean_ns={:.1f} median_ns={:.1f} p90_ns={:.1f} p99_ns={:.1f} pass_mean_min={:.1f} pass_mean_median={:.1f}\n", all.size(), overall.mean, overall.median, overall.p90, overall.p99, means.front(), means[means.size() / 2]);
    // Per hit, its fastest and its median pass: preemption and other processes' bursts fall out of both.
    if (!perPass.empty() && std::ranges::all_of(perPass, [&](const auto& ticks)
                                                {
                                                    return ticks.size() == perPass.front().size();
                                                }))
    {
        double              floor = 0, middle = 0;
        std::vector<double> times(perPass.size());
        for (std::size_t i = 0; i < perPass.front().size(); ++i)
        {
            for (std::size_t p = 0; p < perPass.size(); ++p)
                times[p] = perPass[p][i];
            std::ranges::sort(times);
            floor += times.front();
            middle += times[times.size() / 2];
        }
        const auto n = double(perPass.front().size()) * perNs;
        report << std::format("per hit across passes: floor_mean_ns={:.1f} median_mean_ns={:.1f}\n", floor / n, middle / n);
    }
    std::cout << report.str();
    if (!out.empty())
        std::ofstream(std::filesystem::path(out) / "scene-lane-serve-bench.txt") << report.str();
    REQUIRE(!all.empty());
}

#endif
