// Offline measurement of the particle commit build (IndexedUpLowerer draws of kParticleDrawCaller) over a
// frame capture's replay: what each costs the game thread's build call and admission with native_particle_plan
// off and on. Nothing here is a frame time.

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

std::string particleEnv(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

std::size_t particleCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = particleEnv(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

double median(std::vector<double> values)
{
    if (values.empty())
        return 0;
    std::ranges::sort(values);
    const auto n = values.size();
    return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
}

double mean(const std::vector<double>& values)
{
    double sum = 0;
    for (const auto v : values)
        sum += v;
    return values.empty() ? 0 : sum / double(values.size());
}

struct ParticleLoaded
{
    std::shared_ptr<NativeCorpusPack> pack = std::make_shared<NativeCorpusPack>();
    CaptureFiles                      files;

    NativeFrameDrawBuilder compose(const ReadMemory& read, std::string& error) const
    {
        std::vector<NativeDrawFamily> families;
        const auto                    ui = MakeUiDrawFastTable(read);
        for (const auto& registration : NativeDrawFamilyRegistry())
        {
            NativeDrawFamily family;
            std::string      summary;
            const bool       uiFamily = IsUiDrawFamilyDirectory(registration.directory);
            if (!registration.admitPack || !registration.admitPack(pack, uiFamily ? ui->Read() : read, family, summary, error))
            {
                error = std::string(registration.name) + ": " + error;
                return {};
            }
            if (uiFamily)
                family = MakeUiDrawFastFamily(ui, std::move(family), registration.name);
            if (const auto* scene = family.target<SceneCorpusFamily>())
                scene->Vouch(families.size());
            families.push_back(std::move(family));
        }
        return ComposeNativeDrawFamilies(families);
    }
};

bool isParticle(const NativeDrawSubmission& submission)
{
    return submission.hook == NativeDrawHook::IndexedUpLowerer && submission.caller == kParticleDrawCaller;
}

// One replay: per draw whether it is a particle draw, its build nanoseconds and whether it equalled the capture.
// Each replay makes two passes over the capture's set: every frame from empty tables (the cold bound), then its
// frames from the second on with the tables kept (the steady bound; the frames repeat exactly).
struct ParticleRun
{
    std::vector<ReplayDrawSample> samples;
    std::vector<std::uint8_t>     particle;
    // Per particle draw, in order: the admission of its recipe as the assembler's Recorded makes it, timed apart.
    std::vector<double> admission;
    // Per particle draw, in order: the composed build alone (the replay's own timing includes the admission here).
    std::vector<double> build;
    // Per particle draw, in order: whether the fast table served it, the draw memo served it, it was a first
    // sighting, how many times it was judged, and its pass (0 cold, 1 steady).
    std::vector<std::uint8_t> hit, memoHit, first, judged, pass;
    // The particle plan's counters after the replay's last particle draw.
    SceneParticlePlanCounters counters;
    std::string               unclean;
    // The steady pass's Primes the replay skipped and applied (ReplayOptions::skipRepeatPrimes).
    std::uint64_t primesSkipped = 0, primesApplied = 0;
};

enum class PlanMode
{
    Off,
    On,
    Compare,
};

ParticleRun replayParticles(const ParticleLoaded& loaded, PlanMode mode, bool keepFirstMiss, bool skipRepeatPrimes)
{
    // Read when the replay composes its families.
    SetSceneCorpusParticlePlan(mode != PlanMode::Off, mode == PlanMode::Compare);
    ParticleRun   run;
    ReplayOptions options;
    options.name    = "particle bench";
    options.compose = [&loaded](const ReadMemory& read, std::string& error)
    {
        return loaded.compose(read, error);
    };
    options.memo          = true;
    options.fast          = true;
    options.keepFirstMiss = keepFirstMiss;
    options.warmShadow    = true;
    options.againFrom     = 1;
    // The steady pass repeats frames the game played once: the capture's Primes are not registry calls there.
    options.skipRepeatPrimes = skipRepeatPrimes;
    options.sample           = [&run](const ReplayDrawSample& sample)
    {
        run.samples.push_back(sample);
    };
    options.wrapBuild = [&run, mode](NativeFrameDrawBuilder inner) -> NativeFrameDrawBuilder
    {
        return [&run, mode, inner = std::move(inner)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& recipe, std::string& detail)
        {
            const bool particle = isParticle(submission);
            run.particle.push_back(particle);
            const auto begun = std::chrono::steady_clock::now();
            const bool built = inner(submission, recipe, detail);
            if (particle)
            {
                run.build.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begun).count()));
                NativeDrawReplayRecipe                           copy = recipe;
                std::shared_ptr<const NativeDrawReplayAdmission> admitted;
                std::string                                      error;
                const auto                                       started = std::chrono::steady_clock::now();
                if (built)
                    (void)TryAdmitNativeDrawReplayRecipe(copy, admitted, error);
                run.admission.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
                const auto was = run.counters;
                if (mode != PlanMode::Off)
                    run.counters = SceneCorpusParticlePlanCounters();
                run.hit.push_back(run.counters.hits != was.hits);
                run.memoHit.push_back(run.counters.memoHits != was.memoHits);
                run.first.push_back(run.counters.firstSightings != was.firstSightings);
                run.judged.push_back(static_cast<std::uint8_t>(run.counters.compared - was.compared));
            }
            return built;
        };
    };
    const auto result = ReplayFrameCapture(loaded.files, options);
    SetSceneCorpusParticlePlan(false, false);
    run.unclean = CheckReplayClean(result);
    for (const auto& set : result.sets)
    {
        run.primesSkipped += set.repeatPrimesSkipped;
        run.primesApplied += set.repeatPrimesApplied;
    }
    // Each particle draw's pass, from its sample's frame position against its set's frame count.
    std::map<std::uint32_t, std::size_t> framesOf;
    for (const auto& set : loaded.files.sets)
        framesOf[set.index] = set.frames.size();
    for (std::size_t d = 0; d < run.samples.size() && d < run.particle.size(); ++d)
        if (run.particle[d])
            run.pass.push_back(run.samples[d].frame >= framesOf[run.samples[d].set] ? 1 : 0);
    return run;
}

std::string formatCounters(const SceneParticlePlanCounters& c)
{
    auto text = std::format("lookups={} hits={} misses={} busy={} memo_hits={} refresh_failed={} first_sightings={} compared={} mismatches={} inputs_moved={} fallbacks={}", c.lookups, c.hits, c.misses, c.busy, c.memoHits, c.refreshFailed, c.firstSightings, c.compared, c.mismatches, c.inputsMoved, c.fallbacks);
    for (const auto& cause : c.causes)
        text += "\n    cause: " + cause;
    return text;
}

// Every timed replay's raw build + admission of the particle draws of `pass` whose flag in `select` is `value`
// (value < 0: all of them), pooled.
std::vector<double> pooled(const std::vector<ParticleRun>& runs, int pass, const std::vector<std::uint8_t>* select = nullptr, int value = -1)
{
    std::vector<double> values;
    for (const auto& run : runs)
        for (std::size_t p = 0; p < run.build.size(); ++p)
            if (run.pass[p] == pass && (value < 0 || !select || (*select)[p] == value))
                values.push_back(run.build[p] + run.admission[p]);
    return values;
}

} // namespace

// The gate of the particle plan: the game thread's build + admission per particle commit draw with
// native_particle_plan off and on, replays alternating, then one compare replay over the whole capture. Each replay
// has a cold pass over every frame and a steady pass over the frames from the second on with the tables kept.
TEST_CASE("particle_commit_bench", "[.][renderer-research][particle-commit-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capturePath = particleEnv("REREVVED_FRAME_CAPTURE"), packPath = particleEnv("REREVVED_BLACK_PACK"), out = particleEnv("REREVVED_BENCH_OUT");
    if (capturePath.empty() || packPath.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names the report folder; REREVVED_BENCH_REPS (15) sets the timed replays of each mode");
    const auto reps = particleCount("REREVVED_BENCH_REPS", 15, 3, 200);
    // REREVVED_BENCH_KEEP_FIRST=1 keeps a template at its key's first miss in both modes (the replay's keepFirstMiss).
    const bool keepFirst = particleEnv("REREVVED_BENCH_KEEP_FIRST") == "1";
    // REREVVED_BENCH_REAPPLY_PRIMES=1 applies the capture's Primes again in the steady pass, as replays do by default.
    const bool skipPrimes = particleEnv("REREVVED_BENCH_REAPPLY_PRIMES") != "1";
    // REREVVED_BENCH_PROVEN_SWEEPS=n is native_draw_memo_proven_idle_sweeps for every replay (0, the default, off).
    const auto proven = static_cast<unsigned>(particleCount("REREVVED_BENCH_PROVEN_SWEEPS", 0, 0, 1u << 20));

    struct ProvenScope
    {
        explicit ProvenScope(unsigned sweeps)
        {
            SetSceneCorpusDrawMemoProvenIdleSweeps(sweeps);
        }

        ~ProvenScope()
        {
            SetSceneCorpusDrawMemoProvenIdleSweeps(0);
        }
    } provenScope(proven);

    ParticleLoaded loaded;
    {
        std::string             error;
        NativeCorpusPackOptions options;
        options.prepareVertex = &PrepareCorpusVertexStage;
        REQUIRE(LoadNativeCorpusPack(packPath, *loaded.pack, error, options));
        REQUIRE(CaptureFiles::Load(capturePath, loaded.files, error));
    }
    std::ostringstream report;
    report << std::format("particle commit bench: pack {}, {} timed replays per mode, alternating off and on; each replay a cold pass over every frame and a steady pass over frames 1 on, tables kept{}{}, proven idle sweeps {}\n",
                          loaded.pack->identity().packDigest,
                          reps,
                          keepFirst ? ", templates kept at the first miss" : "",
                          skipPrimes ? ", the steady pass's repeated Primes skipped" : ", the steady pass's Primes applied again",
                          proven);
    (void)replayParticles(loaded, PlanMode::Off, keepFirst, skipPrimes);
    (void)replayParticles(loaded, PlanMode::On, keepFirst, skipPrimes);
    std::vector<ParticleRun> off, on;
    for (std::size_t i = 0; i < reps; ++i)
        for (const auto mode : { PlanMode::Off, PlanMode::On })
        {
            auto run = replayParticles(loaded, mode, keepFirst, skipPrimes);
            INFO(run.unclean);
            // Both modes, both passes: every draw's recipe equals the capture's.
            REQUIRE(run.unclean.empty());
            REQUIRE(run.particle.size() == run.samples.size());
            REQUIRE(run.pass.size() == run.build.size());
            (mode == PlanMode::Off ? off : on).push_back(std::move(run));
        }
    const auto compared = replayParticles(loaded, PlanMode::Compare, keepFirst, skipPrimes);
    INFO(compared.unclean);
    REQUIRE(compared.unclean.empty());

    const auto& shape = on.front();
    REQUIRE(off.front().build.size() == shape.build.size());
    report << std::format("draws per replay {}, particle draws per replay {}; steady pass Primes skipped {}, applied {}\n", shape.samples.size(), shape.build.size(), shape.primesSkipped, shape.primesApplied);
    for (const int pass : { 0, 1 })
    {
        const char* name  = pass ? "steady (frames 1-5 again, tables kept)" : "cold (frames 0-5 from empty tables)";
        std::size_t draws = 0, hits = 0, memoHits = 0, first = 0;
        for (std::size_t p = 0; p < shape.build.size(); ++p)
            if (shape.pass[p] == pass)
            {
                ++draws;
                hits += shape.hit[p];
                memoHits += shape.memoHit[p];
                first += shape.first[p];
            }
        const auto offAll = pooled(off, pass), onAll = pooled(on, pass);
        const auto saving = mean(offAll) - mean(onAll);
        report << std::format("{}: {} particle draws; fast hits {} ({:.1f}%), memo hits {}, first sightings {}\n", name, draws, hits, draws ? 100.0 * double(hits) / double(draws) : 0.0, memoHits, first);
        report << std::format("  raw mean build + admission ({} runs): off {:.0f} ns, on {:.0f} ns, saving {:.0f} ns per batch ({:.1f}%); medians off {:.0f} on {:.0f}\n", off.size(), mean(offAll), mean(onAll), saving, mean(offAll) > 0 ? 100.0 * saving / mean(offAll) : 0.0, median(offAll), median(onAll));
        // The plan-on run's own flags select its draws; the off run's same positions are the same batches.
        const auto servedOn = pooled(on, pass, &shape.hit, 1), servedOff = pooled(off, pass, &shape.hit, 1);
        const auto restOn = pooled(on, pass, &shape.hit, 0), restOff = pooled(off, pass, &shape.hit, 0);
        report << std::format("  served by the fast table: on median {:.0f} mean {:.0f} ns, off median {:.0f} mean {:.0f} ns; not served: on median {:.0f} mean {:.0f}, off median {:.0f} mean {:.0f}\n",
                              median(servedOn),
                              mean(servedOn),
                              median(servedOff),
                              mean(servedOff),
                              median(restOn),
                              mean(restOn),
                              median(restOff),
                              mean(restOff));
        report << std::format("  estimate per heavy frame from the raw mean: x13 {:.3f} ms, x32.5 {:.3f} ms\n", saving * 13 / 1e6, saving * 32.5 / 1e6);
    }
    {
        // Per frame position: the sum of the per-draw medians over the runs.
        std::map<std::size_t, std::pair<std::size_t, std::pair<double, double>>> frames;
        std::size_t                                                              p = 0;
        for (std::size_t d = 0; d < shape.samples.size(); ++d)
        {
            if (!shape.particle[d])
                continue;
            std::vector<double> a, b;
            for (std::size_t r = 0; r < off.size(); ++r)
            {
                a.push_back(off[r].build[p] + off[r].admission[p]);
                b.push_back(on[r].build[p] + on[r].admission[p]);
            }
            auto& frame = frames[shape.samples[d].frame];
            ++frame.first;
            frame.second.first += median(a);
            frame.second.second += median(b);
            ++p;
        }
        for (const auto& [position, value] : frames)
            report << std::format("  frame position {}: particle draws {} off us {:.1f} on us {:.1f} saved ms {:.3f}\n", position, value.first, value.second.first / 1000, value.second.second / 1000, (value.second.first - value.second.second) / 1e6);
    }
    {
        // One judgement per batch: count the batches judged, not the judgements.
        std::size_t judged = 0, twice = 0;
        for (const auto times : compared.judged)
        {
            judged += times != 0;
            twice += times > 1;
        }
        report << std::format("compare replay: {} particle draws, {} judged once, {} judged more than once\n", compared.build.size(), judged, twice);
        report << "compare replay counters: " << formatCounters(compared.counters) << "\n";
        CHECK(twice == 0);
        CHECK(compared.counters.mismatches == 0);
        CHECK(compared.counters.inputsMoved == 0);
    }
    // The fast table serves steady-pass batches; with the repeated Primes skipped, nothing changes between the
    // passes, so it serves every one.
    for (const auto& run : on)
    {
        std::size_t steady = 0, served = 0;
        for (std::size_t p = 0; p < run.build.size(); ++p)
            if (run.pass[p] == 1)
            {
                ++steady;
                served += run.hit[p];
            }
        INFO(std::format("steady pass: {} of {} particle draws served by the fast table", served, steady));
        CHECK((steady > 0 && served > 0 && (!skipPrimes || served == steady)));
    }
    report << "on, last timed replay: " << formatCounters(on.back().counters) << "\n";
    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "particle-commit-bench.txt") << report.str();
        std::ofstream raw(std::filesystem::path(out) / "particle-commit-raw.csv");
        raw << "mode,run,draw,pass,served,memo,first,build_ns,admission_ns\n";
        for (const auto& [name, runs] : { std::pair<const char*, const std::vector<ParticleRun>*>{ "off", &off }, { "on", &on } })
            for (std::size_t r = 0; r < runs->size(); ++r)
                for (std::size_t p = 0; p < (*runs)[r].build.size(); ++p)
                    raw << std::format("{},{},{},{},{},{},{},{:.0f},{:.0f}\n", name, r, p, int(shape.pass[p]), int(shape.hit[p]), int(shape.memoHit[p]), int(shape.first[p]), (*runs)[r].build[p], (*runs)[r].admission[p]);
    }
}

#endif
