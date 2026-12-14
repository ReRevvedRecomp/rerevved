// Offline gate for native_ui_hit_split: game-thread cost per UI table hit with the split off and on, over the UI
// hits of a capture's replay. Neither path counts the assembler's work around the build; the dispatcher bench in
// native_frame_assembler_test.cpp measures that, with the real worker and resolve drains.

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

constexpr std::size_t   kStateBytes    = 0x3500;
constexpr std::size_t   kConstantBegin = 0x780, kConstantEnd = 0x2580;
constexpr std::uint64_t kDevice = 0x10000000, kGeometryBase = 0x20000000, kGeometryStride = 0x40000;
constexpr std::uint32_t kCaller = 0x82303E90, kStack = 0x7000F000;
// Hits per burst swap that S2 measured, for a per-swap figure derived from the per-hit one.
constexpr double kBurstHitsLow = 118, kBurstHitsHigh = 143;

std::string benchEnv(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

std::size_t benchCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = benchEnv(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

double medianOf(std::vector<double> values)
{
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

double minOf(const std::vector<double>& values)
{
    return *std::ranges::min_element(values);
}

struct Loaded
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

// The UI hits of a replay in order, as indices of distinct recipes (constants and clip plane left out), and the
// compare mode's counts over the replay.
struct Collected
{
    std::vector<NativeDrawReplayRecipe> recipes;
    std::vector<std::size_t>            order;
    std::uint64_t                       uiDraws = 0;
    UiHitSplitCounts                    compare;
};

Collected collectUiHits(const Loaded& loaded, std::size_t warm)
{
    Collected                             out;
    std::map<std::uint64_t, std::size_t>  seen;
    std::optional<NativeDrawReplayRecipe> pending;
    ReplayOptions                         options;
    options.name    = "ui hit split bench";
    options.compose = [&loaded](const ReadMemory& read, std::string& error)
    {
        return loaded.compose(read, error);
    };
    options.memo       = true;
    options.fast       = true;
    options.warmShadow = true;
    options.profile    = true;
    options.observe    = [&](std::uint64_t, std::size_t, const NativeDrawSubmission& submission, const NativeDrawReplayRecipe& recipe)
    {
        pending.reset();
        if (submission.hook == NativeDrawHook::IndexedUp || submission.hook == NativeDrawHook::NonindexedUp)
            pending = recipe;
    };
    options.sample = [&](const ReplayDrawSample& sample)
    {
        auto taken = std::move(pending);
        pending.reset();
        if (!taken || sample.frame < warm)
            return;
        ++out.uiDraws;
        if (sample.cls != DrawProfileClass::UiHit)
            return;
        taken->vertexConstants.clear();
        taken->pixelConstants.clear();
        if (taken->userClipPlane && taken->sharedConstants.size() >= kNativeGameplayUserClipPlaneOffset + 16)
            std::fill_n(taken->sharedConstants.begin() + kNativeGameplayUserClipPlaneOffset, 16, std::uint8_t{ 0 });
        const auto digest = NativeRecipeDigest(*taken);
        auto       found  = seen.find(digest);
        if (found == seen.end())
        {
            found = seen.emplace(digest, out.recipes.size()).first;
            out.recipes.push_back(std::move(*taken));
        }
        out.order.push_back(found->second);
    };
    // As the assembler completes a compare-mode check with the served draw; with no worker it runs here.
    options.wrapBuild = [](NativeFrameDrawBuilder build) -> NativeFrameDrawBuilder
    {
        return [build = std::move(build)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            DropUiHitCheck();
            const bool built = build(submission, draw, detail);
            PostUiHitCheck(TakeUiHitCheck(submission), draw, detail);
            return built;
        };
    };
    static_cast<void>(TakeUiHitSplitCounts());
    // The worker's default admission: direct.
    SetUiHitSplit(false, true, true);
    const auto result = ReplayFrameCapture(loaded.files, options);
    SetUiHitSplit(false, false);
    out.compare        = TakeUiHitSplitCounts();
    const auto unclean = CheckReplayClean(result);
    UNSCOPED_INFO("the replay equals the capture:\n" + unclean);
    REQUIRE(unclean.empty());
    return out;
}

// Guest memory for the bench table: the device shadow (whose constants the bench switches between the recording's
// and a hit's by pointer) and each entry's geometry.
struct BenchMemory
{
    std::vector<std::uint8_t>                          recording, changed;
    const std::vector<std::uint8_t>*                   shadow = &recording;
    std::map<std::uint64_t, std::vector<std::uint8_t>> ranges;

    std::span<const std::uint8_t> View(std::uint64_t address, std::uint64_t size, bool physical) const
    {
        if (physical)
            return {};
        if (address == kDevice && size <= shadow->size())
            return { shadow->data(), static_cast<std::size_t>(size) };
        auto found = ranges.upper_bound(address);
        if (found == ranges.begin())
            return {};
        --found;
        if (address - found->first + size > found->second.size())
            return {};
        return { found->second.data() + (address - found->first), static_cast<std::size_t>(size) };
    }
};

std::vector<std::uint8_t> filled(std::size_t size, std::uint32_t seed)
{
    std::vector<std::uint8_t> bytes(size);
    for (auto& value : bytes)
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        value = static_cast<std::uint8_t>(seed);
    }
    return bytes;
}

// The reads a stand-in entry journals besides the shadow: its geometry, and a shader object header and pixel object
// sized as the UI families read them.
struct EntryReads
{
    std::uint64_t geometry = 0, objects = 0;
    std::size_t   geometryBytes = 0;
};

NativeDrawSubmission submissionFor(std::size_t entry, const EntryReads& reads)
{
    NativeDrawSubmission value;
    value.hook          = NativeDrawHook::IndexedUp;
    value.caller        = kCaller;
    value.stack         = kStack;
    value.arguments     = { static_cast<std::uint32_t>(kDevice), static_cast<std::uint32_t>(reads.geometry), 4, 0, 3, 0, 0, static_cast<std::uint32_t>(entry) };
    value.stateRead     = true;
    value.sequence      = entry + 1;
    value.operationMark = entry + 1;
    return value;
}

struct BenchTable
{
    std::shared_ptr<UiDrawFastTable> table;
    NativeDrawFamily                 family;
};

BenchTable makeTable(const BenchMemory& memory, const std::vector<NativeDrawReplayRecipe>& recipes, const std::vector<EntryReads>& reads)
{
    ReadMemory base = [&memory](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
    {
        const auto view = memory.View(address, size, physical);
        return GuestBytes(std::vector<std::uint8_t>(view.begin(), view.end()));
    };
    base.view = [&memory](std::uint64_t address, std::uint64_t size, bool physical)
    {
        return memory.View(address, size, physical);
    };
    BenchTable out;
    out.table  = std::make_shared<UiDrawFastTable>(base);
    out.family = [&recipes, &reads, read = out.table->Read()](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        const auto  index = static_cast<std::size_t>(submission.arguments[7]);
        const auto& at    = reads[index];
        const auto  state = read(submission.arguments[0], kStateBytes, false);
        if (state.size() != kStateBytes || read(at.geometry, at.geometryBytes, false).size() != at.geometryBytes || read(at.objects, 912, false).size() != 912 ||
            read(at.objects + 0x1000, 68, false).size() != 68)
            return NativeDrawFamilyResult::NotMine;
        draw = recipes[index];
        RefreshNativeRecipeConstants(std::span<const std::uint8_t>(state.data(), state.size()), draw);
        detail = "ui hit split bench draw";
        return NativeDrawFamilyResult::Built;
    };
    return out;
}

// One composed lookup: the family on a miss, then the table's Finish.
UiDrawFastTable::Serve drawOnce(const BenchTable& bench, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
{
    std::size_t                claimer = 0;
    UiDrawFastTable::Recording recording;
    const auto                 served = bench.table->Lookup(submission, 1, draw, detail, claimer, recording);
    if (served != UiDrawFastTable::Serve::Miss)
        return served;
    draw = {};
    detail.clear();
    const bool built = bench.family(submission, draw, detail) == NativeDrawFamilyResult::Built;
    bench.table->Finish(recording, submission, 1, built, built ? std::optional<std::size_t>(0) : std::nullopt, draw, detail);
    return served;
}

struct HitModeOn
{
    NativeDrawHitMode before = nativeDrawHitSlot.mode;

    HitModeOn()
    {
        nativeDrawHitSlot.mode = NativeDrawHitMode::On;
    }

    ~HitModeOn()
    {
        nativeDrawHitSlot.mode = before;
    }
};

enum class Mode
{
    Mixed,   // 29 of 100 hits have the entry's constants (the share a live run reused), the rest differ
    Changed, // every hit's constants differ from the entry's
    Equal,   // every hit has the entry's constants
};

const char* modeName(Mode mode)
{
    return mode == Mode::Mixed ? "mixed (29% equal)" : mode == Mode::Changed ? "changed constants"
                                                                             : "equal constants";
}

struct Runner
{
    BenchMemory&                                                  memory;
    const std::vector<NativeDrawSubmission>&                      submissions;
    const std::vector<std::size_t>&                               order;
    std::vector<std::shared_ptr<const NativeDrawReplayAdmission>> held;
    std::mutex                                                    queueMutex;
    std::deque<std::function<void()>>                             queue;
    std::uint64_t                                                 failures = 0, tick = 0;
    std::size_t                                                   cursor = 0;

    const NativeDrawSubmission& Next(Mode mode)
    {
        const auto& submission = submissions[order[cursor]];
        cursor                 = cursor + 1 == order.size() ? 0 : cursor + 1;
        const bool equal       = mode == Mode::Equal || (mode == Mode::Mixed && (tick++ % 100) < 29);
        memory.shadow          = equal ? &memory.recording : &memory.changed;
        return submission;
    }

    void Before(const BenchTable& off, Mode mode)
    {
        const auto&                submission = Next(mode);
        NativeDrawReplayRecipe     draw;
        std::string                detail, error;
        std::size_t                claimer = 0;
        UiDrawFastTable::Recording recording;
        if (off.table->Lookup(submission, 1, draw, detail, claimer, recording) != UiDrawFastTable::Serve::Hit)
            ++failures;
        auto& admission = held.emplace_back();
        if (!TryAdmitNativeDrawReplayRecipe(draw, admission, error))
            ++failures;
    }

    void After(const BenchTable& on, Mode mode)
    {
        const auto&                submission = Next(mode);
        NativeDrawReplayRecipe     draw;
        std::string                detail;
        std::size_t                claimer = 0;
        UiDrawFastTable::Recording recording;
        if (on.table->Lookup(submission, 1, draw, detail, claimer, recording) != UiDrawFastTable::Serve::Hit)
            ++failures;
        auto hit = TakeNativeDrawHit();
        // As the assembler counts the staged hit it captured.
        ResolveUiHitStage(true);
        if (!hit)
        {
            ++failures;
            return;
        }
        {
            std::lock_guard lock(queueMutex);
            queue.push_back([raw = hit.get()]
                            {
                                static_cast<void>(raw);
                            });
        }
        {
            std::lock_guard lock(queueMutex);
            queue.pop_front();
        }
        ReleaseNativeDrawHit(std::move(hit));
    }

    double BeforeBlock(const BenchTable& off, Mode mode, std::size_t calls)
    {
        held.clear();
        held.reserve(calls);
        const auto begin = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            Before(off, mode);
        const auto end = std::chrono::steady_clock::now();
        held.clear();
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()) / double(calls);
    }

    double AfterBlock(const BenchTable& on, Mode mode, std::size_t calls)
    {
        const HitModeOn hitMode;
        const auto      begin = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            After(on, mode);
        const auto end = std::chrono::steady_clock::now();
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()) / double(calls);
    }
};

} // namespace

TEST_CASE("ui_hit_split_bench", "[.][renderer-research][ui-hit-split-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = benchEnv("REREVVED_FRAME_CAPTURE"), pack = benchEnv("REREVVED_BLACK_PACK"), out = benchEnv("REREVVED_BENCH_OUT");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE (a capture folder) and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names a folder for the report, REREVVED_UI_BENCH_BLOCKS (default 40, even) and REREVVED_UI_BENCH_CALLS (default 2000) size the timing");
    const auto blocks = benchCount("REREVVED_UI_BENCH_BLOCKS", 40, 30, 400) / 2 * 2;
    const auto calls  = benchCount("REREVVED_UI_BENCH_CALLS", 2000, 200, 20000);

    Loaded loaded;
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
    // The first replay reads the blobs from disk; the second is the one collected from. Both run compare mode.
    const auto warmup    = collectUiHits(loaded, 2);
    const auto collected = collectUiHits(loaded, 2);
    REQUIRE(!collected.recipes.empty());

    std::ostringstream report;
    report << std::format("ui hit split bench: {} blocks of {} calls per path and mode, before/after alternating, steady_clock per block\n", blocks, calls);
    report << std::format("capture: {} UI draws in the steady frames, {} UI hits over {} distinct recipes\n", collected.uiDraws, collected.order.size(), collected.recipes.size());
    for (const auto* run : { &warmup, &collected })
        report << std::format("compare mode over the {} replay: compared {} mismatched {} check failed {} capture failed {}\n", run == &warmup ? "first" : "second", run->compare.compared, run->compare.mismatched, run->compare.checkFailed, run->compare.failed);
    // The replay has no assembler, so only the worker's recipe and admission check runs here.
    report << "settlement compare (captured begin state, words, coverage, worker settlement): not run by this replay; covered by "
              "the assembler tests testSplitUiHits, testSplitUiWordCheck and testSplitUiCaptureFallback\n";

    // The bench table's memory and its entries: one per distinct recipe, filed by the table's own Finish.
    SetUiDrawFast(true, 0);
    SetUiDrawFastRoute(true, 0);
    SetUiDrawFastGroupReads(true);
    BenchMemory memory;
    memory.recording = std::vector<std::uint8_t>(kStateBytes);
    std::ranges::copy(filled(kConstantEnd - kConstantBegin, 0x51A7E001), memory.recording.begin() + kConstantBegin);
    memory.changed = memory.recording;
    std::ranges::copy(filled(kConstantEnd - kConstantBegin, 0x51A7E002), memory.changed.begin() + kConstantBegin);
    // The table keys the words it reads, such as the viewport scale at 0x1780; a hit keeps them.
    for (std::size_t offset = kConstantBegin; offset < kConstantEnd; offset += 4)
        if (UiDrawShadowReads().Has(offset))
            std::copy_n(memory.recording.begin() + offset, 4, memory.changed.begin() + offset);
    std::vector<EntryReads>           reads(collected.recipes.size());
    std::vector<NativeDrawSubmission> submissions;
    for (std::size_t i = 0; i < collected.recipes.size(); ++i)
    {
        auto& at                   = reads[i];
        at.geometry                = kGeometryBase + i * kGeometryStride;
        at.objects                 = at.geometry + 0x20000;
        at.geometryBytes           = std::clamp<std::size_t>(collected.recipes[i].vertexData.size(), 64, 16 * 1024);
        memory.ranges[at.geometry] = filled(at.geometryBytes, 0x1000 + std::uint32_t(i));
        memory.ranges[at.objects]  = filled(0x1100, 0x2000 + std::uint32_t(i));
        submissions.push_back(submissionFor(i, at));
    }

    // Each path's table is filed with its own options, as at startup: the split table's entries hold plans.
    const auto file = [&](bool split, std::vector<bool>& usable)
    {
        SetUiHitSplit(split, false);
        auto bench = makeTable(memory, collected.recipes, reads);
        bench.table->NameFamily(0, "panel");
        usable.assign(collected.recipes.size(), false);
        memory.shadow = &memory.recording;
        for (std::size_t i = 0; i < collected.recipes.size(); ++i)
        {
            NativeDrawReplayRecipe draw;
            std::string            detail;
            drawOnce(bench, submissions[i], draw, detail);
            drawOnce(bench, submissions[i], draw, detail);
            usable[i] = bench.table->Counters(false).admitted == std::size_t(std::ranges::count(usable, true)) + 1;
        }
        SetUiHitSplit(false, false);
        return bench;
    };
    std::vector<bool> usableOff, usableOn;
    const auto        off = file(false, usableOff);
    const auto        on  = file(true, usableOn);
    REQUIRE(usableOff == usableOn);
    std::vector<std::size_t> order;
    for (const auto index : collected.order)
        if (usableOff[index])
            order.push_back(index);
    report << std::format("entries filed: {} of {} distinct recipes; {} of {} hits in the replay's order use them\n", std::ranges::count(usableOff, true), usableOff.size(), order.size(), collected.order.size());
    REQUIRE(!order.empty());

    // Equality: for every filed entry, with the recording's constants and with changed ones, the worker's recipe from
    // the split table's block is the recipe the table without the split serves.
    std::uint64_t compared = 0, mismatched = 0;
    for (std::size_t i = 0; i < collected.recipes.size(); ++i)
    {
        if (!usableOff[i])
            continue;
        for (const auto* shadow : { &memory.recording, &memory.changed })
        {
            memory.shadow = shadow;
            NativeDrawReplayRecipe inlined, split, worker;
            std::string            inlinedDetail, splitDetail, workerDetail;
            REQUIRE(drawOnce(off, submissions[i], inlined, inlinedDetail) == UiDrawFastTable::Serve::Hit);
            SetUiHitSplit(true, false);
            {
                const HitModeOn hitMode;
                REQUIRE(drawOnce(on, submissions[i], split, splitDetail) == UiDrawFastTable::Serve::Hit);
            }
            SetUiHitSplit(false, false);
            auto hit = TakeNativeDrawHit();
            ResolveUiHitStage(true);
            REQUIRE(hit);
            FinishHit(hit->block, worker, workerDetail);
            ReleaseNativeDrawHit(std::move(hit));
            ++compared;
            mismatched += NativeRecipeDifference(worker, inlined) || workerDetail != inlinedDetail || split.width != 0;
        }
    }
    report << std::format("equality: {} worker recipes compared with the inline recipe, {} differ\n", compared, mismatched);

    // Timing.
    Runner     runner{ memory, submissions, order };
    const auto warmCalls = std::max<std::size_t>(order.size() * 2, 500);

    struct Row
    {
        Mode   mode;
        double before = 0, after = 0, paired = 0, beforeMin = 0, afterMin = 0;
    };

    std::vector<Row> rows;
    for (const auto mode : { Mode::Mixed, Mode::Changed, Mode::Equal })
    {
        static_cast<void>(runner.BeforeBlock(off, mode, warmCalls));
        SetUiHitSplit(true, false);
        static_cast<void>(runner.AfterBlock(on, mode, warmCalls));
        SetUiHitSplit(false, false);
        std::vector<double> before, after, paired;
        const auto          clock0 = std::chrono::steady_clock::now();
        for (std::size_t block = 0; block < blocks; ++block)
        {
            double b = 0, a = 0;
            if (block % 2 == 0)
            {
                b = runner.BeforeBlock(off, mode, calls);
                SetUiHitSplit(true, false);
                a = runner.AfterBlock(on, mode, calls);
                SetUiHitSplit(false, false);
            }
            else
            {
                SetUiHitSplit(true, false);
                a = runner.AfterBlock(on, mode, calls);
                SetUiHitSplit(false, false);
                b = runner.BeforeBlock(off, mode, calls);
            }
            before.push_back(b);
            after.push_back(a);
            paired.push_back(b - a);
        }
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - clock0).count();
        rows.push_back({ mode, medianOf(before), medianOf(after), medianOf(paired), minOf(before), minOf(after) });
        report << std::format("\n=== constants: {} ({:.1f} s) ===\n", modeName(mode), seconds);
        report << std::format("  before  ns per hit: min {:7.0f} median {:7.0f}\n", rows.back().beforeMin, rows.back().before);
        report << std::format("  after   ns per hit: min {:7.0f} median {:7.0f}\n", rows.back().afterMin, rows.back().after);
        report << std::format("  saving  median {:7.0f} ns per hit (paired-block median {:7.0f}); times {:.0f} to {:.0f} hits per burst swap: {:.3f} to {:.3f} ms\n", rows.back().before - rows.back().after, rows.back().paired, kBurstHitsLow, kBurstHitsHigh, (rows.back().before - rows.back().after) * kBurstHitsLow / 1e6, (rows.back().before - rows.back().after) * kBurstHitsHigh / 1e6);
    }
    const auto& gate = rows.front();
    const bool  pass = gate.before - gate.after >= 2000.0 && collected.compare.mismatched == 0 && collected.compare.checkFailed == 0 && collected.compare.compared > 0 && mismatched == 0 &&
                       warmup.compare.failed == 0 && collected.compare.failed == 0;
    report << std::format("\ntimed failures (a lookup that did not hit, an admission refused, no staged hit): {}\n", runner.failures);
    report << std::format("gate: median saving {:.0f} ns per hit in the mixed mode (needs >= 2000), compare mismatches {} over {} checks, capture failures {}, equality mismatches {}: {}\n", gate.before - gate.after, collected.compare.mismatched, collected.compare.compared, warmup.compare.failed + collected.compare.failed, mismatched, pass ? "PASS" : "FAIL");
    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "ui-hit-split-bench.txt", std::ios::binary) << report.str();
    }
    REQUIRE(collected.compare.compared > 0);
    REQUIRE(collected.compare.mismatched == 0);
    REQUIRE(collected.compare.checkFailed == 0);
    REQUIRE((warmup.compare.failed == 0 && collected.compare.failed == 0));
    REQUIRE(mismatched == 0);
    REQUIRE(runner.failures == 0);
    UNSCOPED_INFO("the gate: a median saving of at least 2000 ns per UI hit in the mixed mode");
    REQUIRE(pass);
}

// The capture's UI hit recipes, distinct, and the hits in the replay's order, for the dispatcher bench; false
// without the capture and pack.
bool LoadUiSplitBenchRecipes(std::vector<NativeDrawReplayRecipe>& recipes, std::vector<std::size_t>& order, std::string& report)
{
    const auto capture = benchEnv("REREVVED_FRAME_CAPTURE"), pack = benchEnv("REREVVED_BLACK_PACK");
    if (capture.empty() || pack.empty())
        return false;
    Loaded                  loaded;
    std::string             error;
    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    UNSCOPED_INFO("the pack loads: " + error);
    REQUIRE(LoadNativeCorpusPack(pack, *loaded.pack, error, options));
    UNSCOPED_INFO("the capture loads: " + error);
    REQUIRE(CaptureFiles::Load(capture, loaded.files, error));
    static_cast<void>(collectUiHits(loaded, 2));
    auto collected = collectUiHits(loaded, 2);
    report += std::format("capture: {} UI hits over {} distinct recipes; compare mode compared {} mismatched {} check failed {}\n", collected.order.size(), collected.recipes.size(), collected.compare.compared, collected.compare.mismatched, collected.compare.checkFailed);
    recipes = std::move(collected.recipes);
    order   = std::move(collected.order);
    return !recipes.empty();
}

#endif
