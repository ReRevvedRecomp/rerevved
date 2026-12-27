#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

std::string environment(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

std::size_t environmentCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = environment(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

struct Spread
{
    std::size_t n   = 0;
    double      min = 0, low = 0, median = 0, mean = 0, high = 0, max = 0;
};

double quantile(const std::vector<double>& sorted, double q)
{
    if (sorted.empty())
        return 0;
    const double at   = q * double(sorted.size() - 1);
    const auto   from = std::size_t(at);
    const auto   to   = std::min(from + 1, sorted.size() - 1);
    return sorted[from] + (sorted[to] - sorted[from]) * (at - double(from));
}

// Minimum, 10th percentile, median, mean, 90th percentile and maximum of `values`.
Spread summarize(std::vector<double> values)
{
    Spread spread;
    if (values.empty())
        return spread;
    std::ranges::sort(values);
    double sum = 0;
    for (const auto value : values)
        sum += value;
    spread.n      = values.size();
    spread.min    = values.front();
    spread.low    = quantile(values, 0.1);
    spread.median = quantile(values, 0.5);
    spread.mean   = sum / double(values.size());
    spread.high   = quantile(values, 0.9);
    spread.max    = values.back();
    return spread;
}

// The sum over draw positions of the median across runs of the draw's time: a run that a
// preemption or a cold cache slowed at one draw does not move it. times[run][position].
double denoisedTotal(const std::vector<std::vector<std::uint64_t>>& times)
{
    double total = 0;
    for (std::size_t position = 0; !times.empty() && position < times[0].size(); ++position)
    {
        std::vector<double> across;
        for (const auto& run : times)
            across.push_back(double(run[position]));
        total += summarize(std::move(across)).median;
    }
    return total;
}

// The pack and the capture, composed as the game composes its families over a replay's reads.
struct Loaded
{
    std::shared_ptr<NativeCorpusPack> pack = std::make_shared<NativeCorpusPack>();
    CaptureFiles                      files;
    std::string                       identity;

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

void load(const std::string& captureDirectory, const std::string& packDirectory, Loaded& loaded)
{
    std::string             error;
    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    UNSCOPED_INFO("the pack loads: " + error);
    REQUIRE(LoadNativeCorpusPack(packDirectory, *loaded.pack, error, options));
    UNSCOPED_INFO("the capture loads: " + error);
    REQUIRE(CaptureFiles::Load(captureDirectory, loaded.files, error));
    REQUIRE(!loaded.files.sets.empty());
    // A recipe digest depends on the shader bytes, so only the capture's own pack reproduces it.
    if (const auto named = loaded.files.header.find("note.shader_pack_digest"); named != loaded.files.header.end())
    {
        UNSCOPED_INFO("the pack's digest equals the one the capture names");
        REQUIRE(loaded.pack->identity().packDigest == named->second);
    }
    loaded.identity = std::format("pack {}, capture build {}", loaded.pack->identity().packDigest, loaded.files.header.contains("note.build") ? loaded.files.header.at("note.build") : std::string("unnamed"));
}

// One replay of the capture's sets from a cold start, with every draw's sample.
struct Run
{
    std::vector<ReplayDrawSample>    samples;
    std::vector<ReplayFrameWorkload> workload;
};

Run replay(const Loaded& loaded, bool profile, bool warmShadow)
{
    Run           run;
    ReplayOptions options;
    options.name    = profile ? "bench, profiled" : "bench";
    options.compose = [&loaded](const ReadMemory& read, std::string& error)
    {
        return loaded.compose(read, error);
    };
    options.memo       = true;
    options.fast       = true;
    options.warmShadow = warmShadow;
    options.profile    = profile;
    options.sample     = [&run](const ReplayDrawSample& sample)
    {
        run.samples.push_back(sample);
    };
    const auto result = ReplayFrameCapture(loaded.files, options);
    // A number is never reported for a replay that did not reproduce the capture's draws.
    const auto unclean = CheckReplayClean(result);
    UNSCOPED_INFO("the replay equals the capture:\n" + unclean);
    REQUIRE(unclean.empty());
    run.workload = ReplayWorkload(result, run.samples);
    return run;
}

// The draws of one steady frame: its identity, and each run's times by draw position.
struct SteadyFrame
{
    std::uint32_t set          = 0;
    std::size_t   frame        = 0;
    std::uint64_t captureFrame = 0;
    std::size_t   draws        = 0;
    // times[run][position], the class and family each position had most often.
    std::vector<std::vector<std::uint64_t>> times;
    std::vector<DrawProfileClass>           cls;
    std::vector<std::size_t>                family;
};

std::vector<SteadyFrame> gather(const std::vector<Run>& runs, std::size_t warm)
{
    std::vector<SteadyFrame>                                     frames;
    std::map<std::pair<std::uint32_t, std::size_t>, std::size_t> at;
    for (const auto& row : runs[0].workload)
        if (row.frame >= warm)
        {
            at[{ row.set, row.frame }] = frames.size();
            SteadyFrame frame;
            frame.set          = row.set;
            frame.frame        = row.frame;
            frame.captureFrame = row.captureFrame;
            frame.draws        = std::size_t(row.draws);
            frame.times.assign(runs.size(), std::vector<std::uint64_t>(frame.draws, 0));
            frames.push_back(std::move(frame));
        }
    std::vector<std::vector<std::array<std::uint32_t, kDrawProfileClassCount>>> votes(frames.size());
    std::vector<std::vector<std::map<std::size_t, std::uint32_t>>>              familyVotes(frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        votes[i].resize(frames[i].draws);
        familyVotes[i].resize(frames[i].draws);
    }
    for (std::size_t r = 0; r < runs.size(); ++r)
        for (const auto& sample : runs[r].samples)
            if (const auto found = at.find({ sample.set, sample.frame }); found != at.end() && sample.draw < frames[found->second].draws)
            {
                frames[found->second].times[r][sample.draw] = sample.nanoseconds;
                ++votes[found->second][sample.draw][std::size_t(sample.cls)];
                ++familyVotes[found->second][sample.draw][sample.family];
            }
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        frames[i].cls.resize(frames[i].draws);
        frames[i].family.resize(frames[i].draws);
        for (std::size_t p = 0; p < frames[i].draws; ++p)
        {
            const auto& v      = votes[i][p];
            frames[i].cls[p]   = DrawProfileClass(std::max_element(v.begin(), v.end()) - v.begin());
            std::uint32_t best = 0;
            for (const auto& [family, count] : familyVotes[i][p])
                if (count > best)
                {
                    best                = count;
                    frames[i].family[p] = family;
                }
        }
    }
    return frames;
}

std::string us(double nanoseconds)
{
    return std::format("{:.2f}", nanoseconds / 1e3);
}

std::string familyName(std::size_t family)
{
    const auto registry = NativeDrawFamilyRegistry();
    return family < registry.size() ? std::string(registry[family].name) : std::string("none");
}

// The timing report of unprofiled runs: per steady frame and per draw class.
void reportTiming(std::ostream& out, const std::vector<Run>& runs, const std::vector<SteadyFrame>& frames)
{
    out << std::format("-- timing, {} runs, {} steady frames (us; run totals are the sum of a frame's timed draws in one replay) --\n", runs.size(), frames.size());
    std::vector<double> denoised, medians;
    std::uint64_t       draws = 0;
    for (const auto& frame : frames)
    {
        std::vector<double> totals;
        for (const auto& run : frame.times)
        {
            std::uint64_t sum = 0;
            for (const auto value : run)
                sum += value;
            totals.push_back(double(sum));
        }
        const auto spread = summarize(totals);
        const auto clean  = denoisedTotal(frame.times);
        denoised.push_back(clean);
        medians.push_back(spread.median);
        draws += frame.draws;
        out << std::format("frame set {} #{} (capture frame {}): {} draws; per-draw medians summed {} ; run totals median {} min {} max {} (spread {:.1f}%); {} us per draw\n", frame.set, frame.frame, frame.captureFrame, frame.draws, us(clean), us(spread.median), us(spread.min), us(spread.max), spread.median > 0 ? 100.0 * (spread.max - spread.min) / spread.median : 0.0, us(clean / double(std::max<std::size_t>(frame.draws, 1))));
    }
    const auto cleanSpread = summarize(denoised);
    const auto rawSpread   = summarize(medians);
    out << std::format("steady frame mean: per-draw medians summed {} us, run totals median {} us, {:.1f} draws per frame, {} us per draw\n", us(cleanSpread.mean), us(rawSpread.mean), double(draws) / double(frames.size()), us(cleanSpread.mean * double(frames.size()) / double(std::max<std::uint64_t>(draws, 1))));
    out << std::format("BENCH frame_us_denoised={:.3f} frame_us_run_median={:.3f} draws_per_frame={:.1f} steady_frames={} runs={}\n", cleanSpread.mean / 1e3, rawSpread.mean / 1e3, double(draws) / double(frames.size()), frames.size(), runs.size());

    // Per class and per family, over the steady frames.
    struct Group
    {
        std::vector<double> perDraw, perFrameRun;
        std::uint64_t       draws = 0;
        double              clean = 0;
    };

    const auto tabulate = [&](const char* kind, const char* title, const auto& keyOf, const auto& nameOf)
    {
        std::map<std::size_t, Group> groups;
        for (const auto& frame : frames)
        {
            std::map<std::size_t, std::vector<std::size_t>> members;
            for (std::size_t p = 0; p < frame.draws; ++p)
                members[keyOf(frame, p)].push_back(p);
            for (const auto& [key, positions] : members)
            {
                auto& group = groups[key];
                group.draws += positions.size();
                std::vector<std::vector<std::uint64_t>> times(frame.times.size());
                for (std::size_t r = 0; r < frame.times.size(); ++r)
                {
                    std::uint64_t sum = 0;
                    for (const auto p : positions)
                    {
                        times[r].push_back(frame.times[r][p]);
                        group.perDraw.push_back(double(frame.times[r][p]));
                        sum += frame.times[r][p];
                    }
                    group.perFrameRun.push_back(double(sum));
                }
                group.clean += denoisedTotal(times);
            }
        }
        std::vector<std::pair<double, std::size_t>> order;
        for (const auto& [key, group] : groups)
            order.emplace_back(group.clean, key);
        std::ranges::sort(order, std::greater<>());
        out << std::format("{}: draws per frame; us per draw median [10th-90th percentile]; us per frame (per-draw medians summed); min-max of the class's total in one frame and replay; share of the frame\n", title);
        for (const auto& [clean, key] : order)
        {
            const auto& group = groups.at(key);
            const auto  per   = summarize(group.perDraw);
            const auto  tot   = summarize(group.perFrameRun);
            const auto  frame = clean / double(frames.size());
            out << std::format("  {:<28}{:>8.1f}{:>9} [{} - {}]{:>10}   {} - {}{:>7.1f}%\n", nameOf(key), double(group.draws) / double(frames.size()), us(per.median), us(per.low), us(per.high), us(frame), us(tot.min), us(tot.max), cleanSpread.mean > 0 ? 100.0 * frame / cleanSpread.mean : 0.0);
            out << std::format("BENCH {} {} draws_per_frame={:.2f} us_per_draw_median={:.3f} frame_us={:.3f}\n", kind, nameOf(key), double(group.draws) / double(frames.size()), per.median / 1e3, frame / 1e3);
        }
    };
    tabulate("class", "per profile class", [](const SteadyFrame& frame, std::size_t p)
             {
                 return std::size_t(frame.cls[p]);
             },
             [](std::size_t key)
             {
                 return std::string(kDrawProfileClassNames[key]);
             });
    tabulate("family", "per family", [](const SteadyFrame& frame, std::size_t p)
             {
                 return frame.family[p];
             },
             [](std::size_t key)
             {
                 return familyName(key);
             });
}

// The stage report of profiled runs: mean us per draw of each class in each stage, over the steady frames.
void reportStages(std::ostream& out, const std::vector<Run>& runs, std::size_t warm)
{
    out << std::format("-- stages, {} profiled runs (every draw is the sampled root; the marks add their clock reads; mean us per draw by stage, then the run-to-run min-max of the class's mean us per draw) --\n", runs.size());

    struct Sum
    {
        std::uint64_t                                     draws = 0, nanoseconds = 0;
        std::array<std::uint64_t, kDrawProfileStageCount> stages{};
    };

    std::array<Sum, kDrawProfileClassCount>                 pooled{};
    std::array<std::vector<double>, kDrawProfileClassCount> perRun;
    for (const auto& run : runs)
    {
        std::array<Sum, kDrawProfileClassCount> mine{};
        for (const auto& sample : run.samples)
        {
            if (sample.frame < warm)
                continue;
            auto&         row   = mine[std::size_t(sample.cls)];
            std::uint64_t total = 0;
            for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
            {
                row.stages[i] += sample.stages[i];
                total += sample.stages[i];
            }
            row.nanoseconds += total;
            ++row.draws;
        }
        for (std::size_t c = 0; c < kDrawProfileClassCount; ++c)
        {
            pooled[c].draws += mine[c].draws;
            pooled[c].nanoseconds += mine[c].nanoseconds;
            for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
                pooled[c].stages[i] += mine[c].stages[i];
            if (mine[c].draws)
                perRun[c].push_back(double(mine[c].nanoseconds) / double(mine[c].draws));
        }
    }
    for (std::size_t c = 0; c < kDrawProfileClassCount; ++c)
    {
        const auto& row = pooled[c];
        if (!row.draws)
            continue;
        const auto                                         spread = summarize(perRun[c]);
        std::string                                        line   = std::format("  {:<12} {:>8.1f} draws per run, {} us per draw (run min-max {} - {}):", kDrawProfileClassNames[c], double(row.draws) / double(runs.size()), us(double(row.nanoseconds) / double(row.draws)), us(spread.min), us(spread.max));
        std::vector<std::pair<std::uint64_t, std::size_t>> order;
        for (std::size_t i = 0; i < kDrawProfileStageCount; ++i)
            if (row.stages[i])
                order.emplace_back(row.stages[i], i);
        std::ranges::sort(order, std::greater<>());
        for (const auto& [nanoseconds, stage] : order)
            line += std::format(" {} {}", kDrawProfileStageNames[stage], us(double(nanoseconds) / double(row.draws)));
        out << line << "\n";
        out << std::format("BENCH stages {} draws_per_run={:.2f} us_per_draw={:.3f}", kDrawProfileClassNames[c], double(row.draws) / double(runs.size()), double(row.nanoseconds) / double(row.draws) / 1e3);
        for (const auto& [nanoseconds, stage] : order)
            out << std::format(" {}={:.3f}", kDrawProfileStageNames[stage], double(nanoseconds) / double(row.draws) / 1e3);
        out << "\n";
    }
}

} // namespace

// The host cost of the draw build over a capture's frames, replayed against warmed tables.
TEST_CASE("frame_capture_bench", "[.][renderer-research][frame-replay-bench][timeout-600]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = environment("REREVVED_FRAME_CAPTURE"), pack = environment("REREVVED_BLACK_PACK"), out = environment("REREVVED_BENCH_OUT"), baseline = environment("REREVVED_BENCH_BASELINE");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE (a capture folder) and REREVVED_BLACK_PACK to time a capture's draws; REREVVED_BENCH_OUT names a folder for the report, REREVVED_BENCH_BASELINE a workload file that is written when absent and checked when present, REREVVED_BENCH_REPS the replays per phase (default 15), REREVVED_BENCH_WARM the frames of each set left out as warm-up (default 2) and REREVVED_BENCH_COLD_SHADOW=1 leaves each draw's shadow cold");
    const auto reps       = environmentCount("REREVVED_BENCH_REPS", 15, 3, 200);
    const auto warm       = environmentCount("REREVVED_BENCH_WARM", 2, 1, 15);
    const bool warmShadow = environment("REREVVED_BENCH_COLD_SHADOW") != "1";
    const auto tolerance  = environmentCount("REREVVED_BENCH_TOLERANCE", 8, 0, 1000);
    Loaded     loaded;
    load(capture, pack, loaded);

    std::ostringstream report;
    report << std::format("frame replay bench: {}; {} replays per phase, the first {} frames of each set are warm-up, shadow {}\n", loaded.identity, reps, warm, warmShadow ? "warmed before each draw" : "cold");
    for (const auto& set : loaded.files.sets)
        report << std::format("capture set {}: from frame {}, {} frames, {} draws, ended {}\n", set.index, set.frame, set.frames.size(), set.draws.size(), int(set.endReason));

    // Two replays that are not timed: they read the blobs from disk and warm the process's caches.
    (void)replay(loaded, false, warmShadow);
    (void)replay(loaded, false, warmShadow);
    std::vector<Run> timing, profiled;
    for (std::size_t i = 0; i < reps; ++i)
        timing.push_back(replay(loaded, false, warmShadow));
    for (std::size_t i = 0; i < reps; ++i)
        profiled.push_back(replay(loaded, true, warmShadow));

    // The same workload in every replay, from the warm frames on: a draw a table served in one is served in all.
    std::string diverged;
    std::size_t exactlyEqual = 1;
    for (std::size_t i = 1; i < timing.size(); ++i)
    {
        diverged += DiffReplayWorkload(timing[0].workload, timing[i].workload, warm, tolerance);
        exactlyEqual += DiffReplayWorkload(timing[0].workload, timing[i].workload, warm).empty();
    }
    for (std::size_t i = 0; i < profiled.size(); ++i)
        diverged += DiffReplayWorkload(timing[0].workload, profiled[i].workload, warm, tolerance);
    report << std::format("workload: {} of {} timed replays equal the first exactly from the warm frames on; none differs by more than {} draws in a class, a count or a frame\n", exactlyEqual, timing.size(), tolerance);
    if (!diverged.empty())
    {
        // Which draws changed class from the first replay, so a flapping draw is told from a drifting table.
        const auto key = [](const ReplayDrawSample& sample)
        {
            return std::tuple(sample.set, sample.frame, sample.draw);
        };
        std::map<std::tuple<std::uint32_t, std::size_t, std::size_t>, DrawProfileClass> first;
        for (const auto& sample : timing[0].samples)
            first[key(sample)] = sample.cls;
        for (std::size_t i = 1; i < timing.size(); ++i)
            for (const auto& sample : timing[i].samples)
                if (const auto found = first.find(key(sample)); found != first.end() && found->second != sample.cls && sample.frame >= warm)
                    diverged += std::format("replay {} set {} frame {} draw {}: {} -> {}\n", i, sample.set, sample.frame, sample.draw, kDrawProfileClassNames[std::size_t(found->second)], kDrawProfileClassNames[std::size_t(sample.cls)]);
    }
    UNSCOPED_INFO("the replays are one workload:\n" + diverged);
    REQUIRE(diverged.empty());
    report << FormatReplayWorkload(timing[0].workload);

    const auto frames = gather(timing, warm);
    UNSCOPED_INFO("the capture has frames past the warm-up");
    REQUIRE(!frames.empty());
    reportTiming(report, timing, frames);
    reportStages(report, profiled, warm);

    std::string note;
    if (!baseline.empty())
    {
        std::vector<ReplayFrameWorkload> expected;
        if (std::filesystem::exists(baseline))
        {
            std::ifstream file(baseline, std::ios::binary);
            std::string   text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            UNSCOPED_INFO("the baseline workload file parses");
            REQUIRE(ParseReplayWorkload(text, expected));
            const auto changed = DiffReplayWorkload(expected, timing[0].workload, warm, tolerance);
            report << (changed.empty() ? "baseline workload: equal from the warm frames on\n" : "baseline workload DIFFERS:\n" + changed);
            note = changed;
        }
        else
        {
            std::ofstream file(baseline, std::ios::binary);
            file << FormatReplayWorkload(timing[0].workload);
            report << "baseline workload written to the REREVVED_BENCH_BASELINE file\n";
        }
    }
    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "frame-bench.txt", std::ios::binary) << report.str();
    }
    SetSceneCorpusDrawMemo(true, 0);
    UNSCOPED_INFO("the workload equals the baseline:\n" + note);
    REQUIRE(note.empty());
}

TEST_CASE("frame_replay_bench_statistics", "[ctest][frame-replay-bench]")
{
    const auto spread = summarize({ 5, 1, 3, 2, 4 });
    UNSCOPED_INFO("spread of five values");
    REQUIRE((spread.n == 5 && spread.min == 1 && spread.max == 5 && spread.median == 3 && spread.mean == 3));
    REQUIRE((spread.low > 1.3 && spread.low < 1.5 && spread.high > 4.5 && spread.high < 4.7));
    UNSCOPED_INFO("no values give an empty spread");
    REQUIRE(summarize({}).n == 0);
    // Three runs of three draws; the second run was preempted at its last draw.
    const std::vector<std::vector<std::uint64_t>> times{ { 10, 20, 30 }, { 12, 21, 300 }, { 11, 19, 31 } };
    UNSCOPED_INFO("a slow draw in one run does not move the per-draw median total");
    REQUIRE(denoisedTotal(times) == 11 + 20 + 31);
    UNSCOPED_INFO("no runs have no total");
    REQUIRE(denoisedTotal({}) == 0);
}

#endif
