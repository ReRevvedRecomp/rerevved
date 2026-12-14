// An offline screening measurement of a prepared admission for UI table hits. For every UI hit a capture's replay
// served, today's path (copy the entry's recipe, write the constant files, validate and admit it) is timed against
// admitting from parts prepared once per entry (AdmitLeanNativeDrawReplayRecipe, the idea of AdmitHitLean).
//
// Three paths run over the same hits in alternating blocks:
//   today   draw = entry recipe; constant files (held copy when the words are equal, else a refresh from the shadow);
//           TryAdmitNativeDrawReplayRecipe (validation, key, bindings, forecast, a move into the admission).
//   lean    the same edit on the lean copy of the entry's recipe from prepared parts; admissions equal today's field by field.
//   shared  lean over a source whose owned geometry and shader vectors were made shared payloads once; its admission
//           holds the same bytes but forecasts the shared payloads as owners, so it differs from today's in that member.
// Each call includes the copy, the constants, the admission, the detail assignment and the admission's destruction.
// It leaves out the lookup, the journal, the hand-off to the frame and any other thread's work.
#include "allocation_harness.hpp"
#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/guest_d3d/frame_capture.h"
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
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

constexpr std::size_t kShadowBytes = 0x3500;
// The shadow words a UI hit's constants come from: the float constant files and user clip plane 0.
constexpr std::size_t kConstantBegin = 0x780, kConstantEnd = 0x2580, kPlaneBegin = 0x2820, kPlaneEnd = 0x2830;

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

struct Stats
{
    double min = 0, median = 0, p90 = 0;
};

Stats statsOf(std::vector<double> values)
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

std::vector<std::uint8_t> constantBytes(std::span<const std::uint8_t> shadow)
{
    std::vector<std::uint8_t> bytes(shadow.begin() + kConstantBegin, shadow.begin() + kConstantEnd);
    bytes.insert(bytes.end(), shadow.begin() + kPlaneBegin, shadow.begin() + kPlaneEnd);
    return bytes;
}

bool constantsEqual(const std::vector<std::uint8_t>& held, std::span<const std::uint8_t> shadow) noexcept
{
    return std::memcmp(held.data(), shadow.data() + kConstantBegin, kConstantEnd - kConstantBegin) == 0 &&
           std::memcmp(held.data() + (kConstantEnd - kConstantBegin), shadow.data() + kPlaneBegin, kPlaneEnd - kPlaneBegin) == 0;
}

std::vector<std::uint8_t> randomShadow(std::uint32_t seed)
{
    std::vector<std::uint8_t> shadow(kShadowBytes);
    for (auto& value : shadow)
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        value = static_cast<std::uint8_t>(seed);
    }
    return shadow;
}

// The pack and the capture, composed as the game composes its families over a replay's reads.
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

// What a UI entry's recipe holds that a hit copies (owned bytes) and shares (shared payload bytes).
struct Sizes
{
    std::size_t owned = 0, shared = 0;
};

Sizes sizesOf(const NativeDrawReplayRecipe& recipe)
{
    Sizes sizes;
    sizes.owned += recipe.vertexData.size() + recipe.indices.size() * 4 + recipe.vertexShaderDxil.size() + recipe.pixelShaderDxil.size() + recipe.sharedConstants.size() + recipe.samplers.size() * sizeof(NativeDrawReplaySampler);
    sizes.shared += (recipe.sharedVertexData ? recipe.sharedVertexData->size() : 0) + (recipe.sharedIndices ? recipe.sharedIndices->Values().size() * 4 : 0) + (recipe.sharedVertexShaderDxil ? recipe.sharedVertexShaderDxil->size() : 0) +
                    (recipe.sharedPixelShaderDxil ? recipe.sharedPixelShaderDxil->size() : 0);
    for (const auto& texture : recipe.textures)
    {
        sizes.owned += texture.bytes.size();
        sizes.shared += texture.sharedBytes ? texture.sharedBytes->size() : 0;
    }
    return sizes;
}

// The UI hits of a replay: one recipe per distinct content, the constants and clip plane left out.
struct Collected
{
    std::vector<NativeDrawReplayRecipe> recipes;
    std::uint64_t                       uiHits = 0, uiDraws = 0;
    std::size_t                         indexedUp = 0, nonindexedUp = 0;
};

Collected collectUiHits(const Loaded& loaded, std::size_t warm)
{
    Collected                             out;
    std::map<std::uint64_t, std::size_t>  seen;
    std::optional<NativeDrawReplayRecipe> pending;
    NativeDrawHook                        pendingHook = NativeDrawHook::IndexedBuffer;
    ReplayOptions                         options;
    options.name    = "ui admit bench";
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
        {
            pending     = recipe;
            pendingHook = submission.hook;
        }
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
        ++out.uiHits;
        taken->vertexConstants.clear();
        taken->pixelConstants.clear();
        if (taken->userClipPlane && taken->sharedConstants.size() >= kNativeGameplayUserClipPlaneOffset + 16)
            std::fill_n(taken->sharedConstants.begin() + kNativeGameplayUserClipPlaneOffset, 16, std::uint8_t{ 0 });
        const auto digest = NativeRecipeDigest(*taken);
        const auto found  = seen.find(digest);
        if (found != seen.end())
            return;
        seen[digest] = out.recipes.size();
        (pendingHook == NativeDrawHook::IndexedUp ? out.indexedUp : out.nonindexedUp) += 1;
        out.recipes.push_back(std::move(*taken));
    };
    const auto result  = ReplayFrameCapture(loaded.files, options);
    const auto unclean = CheckReplayClean(result);
    UNSCOPED_INFO("the replay equals the capture:\n" + unclean);
    REQUIRE(unclean.empty());
    return out;
}

// One UI table entry as the bench holds it: the recipe without constant files, the files and words it was made from,
// the parts prepared once, and the same recipe with its owned payloads shared.
struct Entry
{
    std::shared_ptr<const NativeDrawReplayRecipe>   source, shared;
    std::unique_ptr<const NativeDrawReplayPrepared> prepared, preparedShared;
    std::vector<std::uint8_t>                       held, vertexFile, pixelFile;
    std::string                                     detail;
    Sizes                                           sizes;
};

const std::string kDetail = "ui hit detail text of about fifty characters long";

std::shared_ptr<const NativeDrawReplayRecipe> shareOwned(const NativeDrawReplayRecipe& recipe)
{
    auto copy = std::make_shared<NativeDrawReplayRecipe>(recipe);
    if (!copy->sharedVertexData && !copy->vertexData.empty())
    {
        copy->sharedVertexData = std::make_shared<const std::vector<std::uint8_t>>(std::move(copy->vertexData));
        copy->vertexData.clear();
    }
    if (!copy->sharedIndices && !copy->indices.empty())
    {
        copy->sharedIndices = std::make_shared<const NativeDrawReplayIndices>(std::move(copy->indices));
        copy->indices.clear();
    }
    if (!copy->sharedVertexShaderDxil && !copy->vertexShaderDxil.empty())
    {
        copy->sharedVertexShaderDxil = std::make_shared<const std::vector<std::uint8_t>>(std::move(copy->vertexShaderDxil));
        copy->vertexShaderDxil.clear();
    }
    if (!copy->sharedPixelShaderDxil && !copy->pixelShaderDxil.empty())
    {
        copy->sharedPixelShaderDxil = std::make_shared<const std::vector<std::uint8_t>>(std::move(copy->pixelShaderDxil));
        copy->pixelShaderDxil.clear();
    }
    return copy;
}

// Makes the entry as UiDrawFastTable::Finish does: the recipe refreshed from the recording shadow, its full-size
// constant files kept apart, and the first admission the prepared parts come from. False with `why` when it cannot.
bool makeEntry(const NativeDrawReplayRecipe& built, std::span<const std::uint8_t> recording, Entry& entry, std::string& why)
{
    try
    {
        auto source = std::make_shared<NativeDrawReplayRecipe>(built);
        RefreshNativeRecipeConstants(recording, *source);
        entry.vertexFile = std::move(source->vertexConstants);
        entry.pixelFile  = std::move(source->pixelConstants);
        source->vertexConstants.clear();
        source->pixelConstants.clear();
        if (entry.vertexFile.size() != kNativeConstantFileBytes || entry.pixelFile.size() != kNativeConstantFileBytes)
        {
            why = "constant files are not full size";
            return false;
        }
        entry.held         = constantBytes(recording);
        entry.detail       = kDetail;
        entry.sizes        = sizesOf(*source);
        const auto prepare = [&](const std::shared_ptr<const NativeDrawReplayRecipe>& from, std::unique_ptr<const NativeDrawReplayPrepared>& prepared) -> bool
        {
            NativeDrawReplayRecipe first = *from;
            first.vertexConstants        = entry.vertexFile;
            first.pixelConstants         = entry.pixelFile;
            std::shared_ptr<const NativeDrawReplayAdmission> admission;
            std::string                                      error;
            if (!TryAdmitNativeDrawReplayRecipe(first, admission, error, false))
            {
                why = "first admission refused: " + error;
                return false;
            }
            prepared = PrepareNativeDrawReplayAdmission(from, *admission, 0);
            if (!prepared->usable)
            {
                why = "prepared parts not usable";
                return false;
            }
            return true;
        };
        entry.source = source;
        if (!prepare(entry.source, entry.prepared))
            return false;
        entry.shared = shareOwned(*source);
        return prepare(entry.shared, entry.preparedShared);
    }
    catch (const std::exception& failure)
    {
        why = failure.what();
        return false;
    }
}

// The path every hit takes today without the hand-off: Lookup's copy and constants, then shareDraw's admission.
bool admitToday(const Entry& entry, std::span<const std::uint8_t> shadow, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::string& detail, std::string& error)
{
    NativeDrawReplayRecipe draw;
    draw                 = *entry.source;
    const bool unchanged = constantsEqual(entry.held, shadow);
    if (unchanged)
    {
        draw.vertexConstants = TakeNativeConstantFile();
        draw.pixelConstants  = TakeNativeConstantFile();
        std::memcpy(draw.vertexConstants.data(), entry.vertexFile.data(), kNativeConstantFileBytes);
        std::memcpy(draw.pixelConstants.data(), entry.pixelFile.data(), kNativeConstantFileBytes);
    }
    else
        RefreshNativeRecipeConstants(shadow, draw);
    detail = entry.detail;
    return TryAdmitNativeDrawReplayRecipe(draw, admission, error, false);
}

// The same edit, applied to the lean copy of the prepared source.
bool admitLean(const Entry& entry, const NativeDrawReplayPrepared& prepared, std::span<const std::uint8_t> shadow, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::string& detail)
{
    const bool unchanged = constantsEqual(entry.held, shadow);
    const auto edit      = [&](NativeDrawReplayRecipe& recipe)
    {
        if (unchanged)
        {
            recipe.vertexConstants = TakeNativeConstantFile();
            recipe.pixelConstants  = TakeNativeConstantFile();
            std::memcpy(recipe.vertexConstants.data(), entry.vertexFile.data(), kNativeConstantFileBytes);
            std::memcpy(recipe.pixelConstants.data(), entry.pixelFile.data(), kNativeConstantFileBytes);
        }
        else
            RefreshNativeRecipeConstants(shadow, recipe);
    };
    detail = entry.detail;
    return AdmitLeanNativeDrawReplayRecipe(prepared, edit, admission);
}

enum class Path
{
    Today,
    Lean,
    Shared,
};

enum class Mode
{
    Changed, // every hit's constants differ from the entry's: a refresh from the shadow
    Mixed,   // 29 of 100 hits have the entry's constants (the share a live run reused), the rest differ
    Equal,   // every hit has the entry's constants: the held files are copied
};

const char* modeName(Mode mode)
{
    return mode == Mode::Changed ? "changed constants" : mode == Mode::Mixed ? "mixed (29% equal)"
                                                                             : "equal constants";
}

struct Shadows
{
    std::span<const std::uint8_t> recording, hit;
};

struct Runner
{
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::string                                      detail, error;
    std::uint64_t                                    failures = 0, tick = 0;
    std::size_t                                      cursor = 0;

    template <Path P>
    void Call(const std::vector<const Entry*>& list, const Shadows& shadows, Mode mode)
    {
        const Entry& entry = *list[cursor];
        cursor             = cursor + 1 == list.size() ? 0 : cursor + 1;
        const bool equal   = mode == Mode::Equal || (mode == Mode::Mixed && (tick++ % 100) < 29);
        const auto shadow  = equal ? shadows.recording : shadows.hit;
        bool       ok      = false;
        if constexpr (P == Path::Today)
            ok = admitToday(entry, shadow, admission, detail, error);
        else
            ok = admitLean(entry, P == Path::Lean ? *entry.prepared : *entry.preparedShared, shadow, admission, detail);
        failures += (!ok || !admission) ? 1 : 0;
        admission.reset();
    }

    template <Path P>
    double Block(const std::vector<const Entry*>& list, const Shadows& shadows, Mode mode, std::size_t calls)
    {
        const auto begin = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            Call<P>(list, shadows, mode);
        const auto end = std::chrono::steady_clock::now();
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()) / double(calls);
    }
};

struct Check
{
    std::uint64_t                        checked = 0, leanMismatch = 0, sharedMismatch = 0;
    std::map<std::string, std::uint64_t> leanNames, sharedMembers;
    std::string                          first;
};

// The admissions of one entry and shadow by every path, compared field by field.
void verify(const Entry& entry, std::size_t index, std::span<const std::uint8_t> shadow, Check& check)
{
    std::shared_ptr<const NativeDrawReplayAdmission> a, b, s;
    std::string                                      da, db, ds, error;
    const bool                                       okA = admitToday(entry, shadow, a, da, error);
    const bool                                       okB = admitLean(entry, *entry.prepared, shadow, b, db);
    const bool                                       okS = admitLean(entry, *entry.preparedShared, shadow, s, ds);
    ++check.checked;
    const auto name = [&](const NativeDrawReplayAdmission* x, const NativeDrawReplayAdmission* y, bool ok, const std::string& dx, const std::string& dy, bool strict) -> const char*
    {
        if (!ok || !x || !y)
            return "not admitted";
        if (const char* difference = NativeRecipeDifference(x->Recipe(), y->Recipe()))
            return difference;
        if (NativeRecipeDigest(x->Recipe()) != NativeRecipeDigest(y->Recipe()))
            return "digest";
        if (dx != dy)
            return "detail";
        if (!(x->PipelineStateKey() == y->PipelineStateKey()) || x->ChargesEachOccurrence() != y->ChargesEachOccurrence())
            return "key or charge";
        if (const char* difference = NativeDrawReplayAdmissionDifference(*x, *y))
        {
            if (strict)
                return difference;
            ++check.sharedMembers[difference];
        }
        return nullptr;
    };
    if (!okA || !a)
    {
        ++check.leanMismatch;
        ++check.sharedMismatch;
        check.leanNames["today not admitted"]++;
        return;
    }
    if (const char* difference = name(a.get(), b.get(), okB, da, db, true))
    {
        ++check.leanMismatch;
        ++check.leanNames[difference];
        if (check.first.empty())
            check.first = std::format("entry {} lean differs in {}", index, difference);
    }
    if (const char* difference = name(a.get(), s.get(), okS, da, ds, false))
    {
        ++check.sharedMismatch;
        ++check.leanNames[std::string("shared: ") + difference];
        if (check.first.empty())
            check.first = std::format("entry {} shared differs in {}", index, difference);
    }
}

} // namespace

TEST_CASE("ui_admit_bench", "[.][renderer-research][ui-admit-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = benchEnv("REREVVED_FRAME_CAPTURE"), pack = benchEnv("REREVVED_BLACK_PACK"), out = benchEnv("REREVVED_BENCH_OUT");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE (a capture folder) and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names a folder for the report, REREVVED_UI_BENCH_BLOCKS (default 36, multiple of 6) and REREVVED_UI_BENCH_CALLS (default 20000) size the timing");
    const auto blocks = benchCount("REREVVED_UI_BENCH_BLOCKS", 36, 30, 600) / 6 * 6;
    const auto calls  = benchCount("REREVVED_UI_BENCH_CALLS", 20000, 1000, 1000000);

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
    // The first replay reads the blobs from disk; the second is the one collected from.
    (void)collectUiHits(loaded, 2);
    const auto collected = collectUiHits(loaded, 2);
    REQUIRE(!collected.recipes.empty());

    const auto recording = randomShadow(0x51A7E001);
    const auto hit       = randomShadow(0x51A7E002);
    REQUIRE(!constantsEqual(constantBytes(recording), hit));
    const Shadows shadows{ recording, hit };

    std::ostringstream report;
    report << std::format("ui admit bench: {} blocks of {} calls per path, scenario and mode, alternating (order cycles through the six permutations), steady_clock per block\n", blocks, calls);
    report << std::format("capture: {} UI draws in the steady frames, {} served as UI hits ({} distinct recipes: {} indexed_up, {} nonindexed_up)\n", collected.uiDraws, collected.uiHits, collected.recipes.size(), collected.indexedUp, collected.nonindexedUp);

    // Entries: every distinct recipe, then deep copies of them while a scenario needs more.
    std::vector<std::unique_ptr<Entry>> entries;
    std::vector<std::size_t>            usableRecipes;
    std::size_t                         unusable = 0;
    std::map<std::string, std::size_t>  whyNot;
    for (std::size_t i = 0; i < collected.recipes.size(); ++i)
    {
        auto        entry = std::make_unique<Entry>();
        std::string why;
        if (!makeEntry(collected.recipes[i], recording, *entry, why))
        {
            ++unusable;
            ++whyNot[why];
            continue;
        }
        usableRecipes.push_back(i);
        entries.push_back(std::move(entry));
    }
    REQUIRE(!entries.empty());
    const std::size_t realEntries = entries.size();
    for (std::size_t i = 0; entries.size() < 200; ++i)
    {
        auto        entry = std::make_unique<Entry>();
        std::string why;
        UNSCOPED_INFO("a deep copy of a usable entry is usable: " + why);
        REQUIRE(makeEntry(collected.recipes[usableRecipes[i % usableRecipes.size()]], recording, *entry, why));
        entries.push_back(std::move(entry));
    }
    report << std::format("entries: {} real usable, {} not usable", realEntries, unusable);
    for (const auto& [why, count] : whyNot)
        report << std::format(" [{}: {}]", why, count);
    report << std::format("; {} deep copies of real entries fill the 200-entry rotation\n", entries.size() - realEntries);
    {
        std::vector<double> owned, shared;
        for (std::size_t i = 0; i < realEntries; ++i)
        {
            owned.push_back(double(entries[i]->sizes.owned));
            shared.push_back(double(entries[i]->sizes.shared));
        }
        const auto o = statsOf(owned);
        const auto s = statsOf(shared);
        report << std::format("per-entry bytes the lean copy still copies (vertex, indices, owned shaders, textures, shared constants, samplers): min {:.0f} median {:.0f} p90 {:.0f}; bytes already shared payloads: min {:.0f} median {:.0f} p90 {:.0f}\n", o.min, o.median, o.p90, s.min, s.median, s.p90);
    }

    // The hot case's entry is the real one of median owned bytes.
    std::vector<std::size_t> bySize(realEntries);
    for (std::size_t i = 0; i < realEntries; ++i)
        bySize[i] = i;
    std::ranges::sort(bySize, [&](std::size_t x, std::size_t y)
                      {
                          return entries[x]->sizes.owned < entries[y]->sizes.owned;
                      });
    const auto hotIndex = bySize[bySize.size() / 2];

    // Rotations: strides over the real entries, in the capture's order.
    const auto pick = [&](std::size_t count)
    {
        std::vector<const Entry*> list;
        if (count == 1)
        {
            list.push_back(entries[hotIndex].get());
            return list;
        }
        if (count <= realEntries)
            for (std::size_t i = 0; i < count; ++i)
                list.push_back(entries[i * realEntries / count].get());
        else
            for (std::size_t i = 0; i < count; ++i)
                list.push_back(entries[i].get());
        return list;
    };

    struct Scenario
    {
        const char* name;
        std::size_t count;
    };

    const std::array<Scenario, 3> scenarios{ Scenario{ "hot: one entry repeated", 1 }, Scenario{ "64 entries round-robin", 64 }, Scenario{ "200 entries round-robin", 200 } };

    // Equality, over every entry of every rotation, with the entry's own constants and with changed ones.
    Check check;
    for (std::size_t i = 0; i < entries.size(); ++i)
        for (const auto shadow : { std::span<const std::uint8_t>(recording), std::span<const std::uint8_t>(hit) })
            verify(*entries[i], i, shadow, check);
    report << std::format("equality: {} admissions compared field by field (recipe by content and digest, detail, pipeline key, forecast, bindings, extents, charge); lean mismatches {}, shared mismatches {}\n", check.checked, check.leanMismatch, check.sharedMismatch);
    for (const auto& [name, count] : check.leanNames)
        report << std::format("  mismatch {}: {}\n", name, count);
    for (const auto& [name, count] : check.sharedMembers)
        report << std::format("  shared differs from today's in the admission member '{}' by design in {} of {} comparisons\n", name, count, check.checked);
    if (!check.first.empty())
        report << "  first: " << check.first << "\n";

    const std::array<std::array<Path, 3>, 6> orders{ { { Path::Today, Path::Lean, Path::Shared }, { Path::Lean, Path::Shared, Path::Today }, { Path::Shared, Path::Today, Path::Lean }, { Path::Shared, Path::Lean, Path::Today }, { Path::Lean, Path::Today, Path::Shared }, { Path::Today, Path::Shared, Path::Lean } } };
    std::uint64_t                            timedFailures = 0;
    for (const auto mode : { Mode::Mixed, Mode::Changed, Mode::Equal })
    {
        report << std::format("\n=== constants: {} ===\n", modeName(mode));
        for (const auto& scenario : scenarios)
        {
            const auto list = pick(scenario.count);
            Runner     today, lean, shared;
            for (std::size_t i = 0; i < list.size() * 3 + 200; ++i)
            {
                today.Call<Path::Today>(list, shadows, mode);
                lean.Call<Path::Lean>(list, shadows, mode);
                shared.Call<Path::Shared>(list, shadows, mode);
            }
            today                         = Runner{};
            lean                          = Runner{};
            shared                        = Runner{};
            const auto            counted = std::min<std::size_t>(calls, list.size() * 4 + 400);
            std::array<double, 3> allocations{};
            {
                const auto count = [&](auto& runner, auto call, std::size_t slot)
                {
                    rerevved::tests::allocation::ScopedAllocationCount allocation;
                    for (std::size_t i = 0; i < counted; ++i)
                        call(runner);
                    allocations[slot] = double(allocation.Count()) / double(counted);
                };
                count(today, [&](Runner& r)
                      {
                          r.Call<Path::Today>(list, shadows, mode);
                      },
                      0);
                count(lean, [&](Runner& r)
                      {
                          r.Call<Path::Lean>(list, shadows, mode);
                      },
                      1);
                count(shared, [&](Runner& r)
                      {
                          r.Call<Path::Shared>(list, shadows, mode);
                      },
                      2);
            }
            std::vector<double> todayMeans, leanMeans, sharedMeans;
            const auto          clock0 = std::chrono::steady_clock::now();
            for (std::size_t block = 0; block < blocks; ++block)
                for (const auto path : orders[block % 6])
                {
                    if (path == Path::Today)
                        todayMeans.push_back(today.Block<Path::Today>(list, shadows, mode, calls));
                    else if (path == Path::Lean)
                        leanMeans.push_back(lean.Block<Path::Lean>(list, shadows, mode, calls));
                    else
                        sharedMeans.push_back(shared.Block<Path::Shared>(list, shadows, mode, calls));
                }
            const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - clock0).count();
            timedFailures += today.failures + lean.failures + shared.failures;
            const auto          t = statsOf(todayMeans);
            const auto          l = statsOf(leanMeans);
            const auto          s = statsOf(sharedMeans);
            std::vector<double> pairedLean, pairedShared;
            for (std::size_t i = 0; i < todayMeans.size(); ++i)
            {
                pairedLean.push_back(todayMeans[i] - leanMeans[i]);
                pairedShared.push_back(todayMeans[i] - sharedMeans[i]);
            }
            const auto pl = statsOf(pairedLean);
            const auto ps = statsOf(pairedShared);
            report << std::format("{} ({:.1f} s; ns per hit, min / median / p90 of block means)\n", scenario.name, seconds);
            report << std::format("  today   {:8.0f} {:8.0f} {:8.0f}   allocations per call {:.2f}\n", t.min, t.median, t.p90, allocations[0]);
            report << std::format("  lean    {:8.0f} {:8.0f} {:8.0f}   allocations per call {:.2f}\n", l.min, l.median, l.p90, allocations[1]);
            report << std::format("  shared  {:8.0f} {:8.0f} {:8.0f}   allocations per call {:.2f}\n", s.min, s.median, s.p90, allocations[2]);
            report << std::format("  saving lean   min {:7.0f}  median {:7.0f}  paired-block median {:7.0f}\n", t.min - l.min, t.median - l.median, pl.median);
            report << std::format("  saving shared min {:7.0f}  median {:7.0f}  paired-block median {:7.0f}\n", t.min - s.min, t.median - s.median, ps.median);
        }
    }
    report << std::format("\ntimed failures (an admission that was refused or empty): {}\n", timedFailures);
    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "ui-admit-bench.txt", std::ios::binary) << report.str();
    }
    UNSCOPED_INFO("the prepared admissions equal today's field by field");
    REQUIRE(check.leanMismatch == 0);
    REQUIRE(check.sharedMismatch == 0);
    REQUIRE(timedFailures == 0);
}

#endif
