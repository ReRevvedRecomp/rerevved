// Offline gate for native_ui_state_patch, and a probe of where a GFx draw's full build spends its time. The gate
// replays one frame's UI draws, read from a capture, over a memory image of what their builds read, for many frames
// through one table, with state misses injected: a draw's state words taken from another draw of its family.

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/gfx_draw_adapter.h"
#include "gpu/guest_d3d/gfx_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_draw_profile.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

std::string probeEnv(const char* name)
{
    char       buffer[4096]{};
    const auto size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size && size < sizeof(buffer) ? std::string(buffer) : std::string();
}

struct ProbeLoaded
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

std::shared_ptr<const GfxDrawCatalog> probeForms()
{
    auto catalog = std::make_shared<GfxDrawCatalog>();
    for (const auto& pair : kGfxPairs)
    {
        GfxDrawShader entry;
        entry.shader.pixelGuestWordDigest = std::string(pair.pixelWords);
        entry.stride                      = pair.stride;
        entry.textures                    = pair.textures;
        for (std::uint32_t i = 0; i < pair.stride / 4; ++i)
            entry.attributeOffsets.push_back(i * 4);
        catalog->entries.push_back(std::move(entry));
    }
    return catalog;
}

template <typename F>
double timedNs(std::size_t repeats, F&& body)
{
    const auto begin = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < repeats; ++i)
        body();
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count()) / double(repeats);
}

} // namespace

TEST_CASE("ui_state_profile_probe", "[.][renderer-research][ui-state-patch-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = probeEnv("REREVVED_FRAME_CAPTURE"), pack = probeEnv("REREVVED_BLACK_PACK");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE and REREVVED_BLACK_PACK");
    ProbeLoaded loaded;
    {
        std::string             error;
        NativeCorpusPackOptions options;
        options.prepareVertex = &PrepareCorpusVertexStage;
        REQUIRE(LoadNativeCorpusPack(pack, *loaded.pack, error, options));
        REQUIRE(CaptureFiles::Load(capture, loaded.files, error));
    }
    const auto  forms    = probeForms();
    const auto* manifest = loaded.pack->FindFamily("gfx");
    REQUIRE(manifest);

    struct Totals
    {
        std::uint64_t draws = 0, gfx = 0, built = 0;
        double        reader = 0, builder = 0, builderId = 0, fold = 0, registers = 0, identity = 0, family = 0, digest = 0, copyId = 0, corpus = 0, textures = 0;
    } totals;

    NativeGameplayDecodeTiming decode;
    ReadMemory                 current;
    LabelTextureCache          cache(LabelTextureCache::kUiEntries);
    constexpr std::size_t      kRepeats = 20;

    for (const bool route : { false, true })
    {
        totals = {};
        decode = {};
        ReplayOptions options;
        options.name    = "ui state profile probe";
        options.compose = [&](const ReadMemory& read, std::string& error)
        {
            return loaded.compose(read, error);
        };
        options.memo       = true;
        options.fast       = true;
        options.warmShadow = true;
        options.wrapReads  = [&](ReadMemory read)
        {
            current = read;
            return read;
        };
        options.sample = [&](const ReplayDrawSample& sample)
        {
            if (sample.frame < 2)
                return;
            ++totals.draws;
        };
        options.wrapBuild = [&](NativeFrameDrawBuilder build) -> NativeFrameDrawBuilder
        {
            return [&, build = std::move(build)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
            {
                const auto start = std::chrono::steady_clock::now();
                const bool built = build(submission, draw, detail);
                const auto spent = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
                if (submission.hook != NativeDrawHook::IndexedUp || submission.caller != kGfxDrawCaller)
                    return built;
                ++totals.gfx;
                totals.family += spent;
                if (!built)
                    return built;
                ++totals.built;
                GfxDrawInputs inputs;
                std::string   error;
                totals.reader += timedNs(kRepeats, [&]
                                         {
                                             static_cast<void>(ReadGfxDrawInputs(submission, current, *forms, inputs, error, true));
                                         });
                CorpusVertexIdentity identity;
                totals.identity += timedNs(kRepeats, [&]
                                           {
                                               static_cast<void>(ReadDrawCorpusIdentity(current, inputs, identity, error));
                                           });
                const NativeCorpusIdentitySource live = [&](CorpusVertexIdentity& out, std::string& failure)
                {
                    return ReadDrawCorpusIdentity(current, inputs, out, failure);
                };
                const NativeCorpusIdentitySource held = [&](CorpusVertexIdentity& out, std::string&)
                {
                    out = identity;
                    return true;
                };
                NativeDrawReplayRecipe recipe;
                SetNativeGameplayDecodeTiming(&decode);
                totals.builder += timedNs(kRepeats, [&]
                                          {
                                              static_cast<void>(BuildGfxCorpusDraw(inputs, live, *loaded.pack, *manifest, *forms, recipe, error, &cache));
                                          });
                totals.builderId += timedNs(kRepeats, [&]
                                            {
                                                static_cast<void>(BuildGfxCorpusDraw(inputs, held, *loaded.pack, *manifest, *forms, recipe, error, &cache));
                                            });
                SetNativeGameplayDecodeTiming(nullptr);
                totals.digest += timedNs(kRepeats, [&]
                                         {
                                             static_cast<void>(forms->Find(GfxMicrocodeWordDigest(inputs.pixelCode)));
                                         });
                CorpusVertexIdentity copied;
                totals.copyId += timedNs(kRepeats, [&]
                                         {
                                             copied = identity;
                                         });
                NativeCorpusDraw corpus;
                totals.corpus += timedNs(kRepeats, [&]
                                         {
                                             static_cast<void>(MakeNativeCorpusDraw(*loaded.pack, inputs, identity, corpus, error));
                                         });
                const auto* form = forms->Find(GfxMicrocodeWordDigest(inputs.pixelCode));
                totals.textures += timedNs(kRepeats, [&]
                                           {
                                               NativeDrawReplayTexture texture;
                                               NativeDrawReplaySampler sampler;
                                               if (form && form->textures > 0)
                                                   static_cast<void>(DecodeGfxTextureShared(inputs.textureFetch, inputs.textureBytes, inputs.textureMipBytes, texture, sampler, error, &cache));
                                               if (form && form->textures > 1)
                                                   static_cast<void>(DecodeGfxTextureShared(inputs.secondTextureFetch, inputs.secondTextureBytes, inputs.secondTextureMipBytes, texture, sampler, error, &cache));
                                           });
                std::vector<std::uint8_t> folded, effective;
                totals.fold += timedNs(kRepeats, [&]
                                       {
                                           folded.assign(inputs.vertexCode.begin(), inputs.vertexCode.end());
                                           static_cast<void>(FoldSolidShaderMetadata(inputs, folded, effective, error));
                                       });
                totals.registers += timedNs(kRepeats, [&]
                                            {
                                                auto registers = GuestDrawRegisters(effective);
                                                static_cast<void>(registers);
                                            });
                return built;
            };
        };
        SetUiDrawFastRoute(route, 0);
        const auto result = ReplayFrameCapture(loaded.files, options);
        SetUiDrawFastRoute(true, 0);
        const auto per = [&](double value)
        {
            return totals.built ? value / double(totals.built) : 0.0;
        };
        std::cout << std::format("route {}: draws {} gfx {} built {}; family call {:.0f} ns per gfx draw; per built draw: reader {:.0f} identity {:.0f} builder {:.0f} builder(held identity) {:.0f} fold {:.0f} registers {:.0f} digest {:.0f} identity copy {:.0f} corpus {:.0f} textures {:.0f}; decode index {:.0f} vertex {:.0f} ns over {} builds\n",
                                 route,
                                 totals.draws,
                                 totals.gfx,
                                 totals.built,
                                 totals.gfx ? totals.family / double(totals.gfx) : 0.0,
                                 per(totals.reader),
                                 per(totals.identity),
                                 per(totals.builder),
                                 per(totals.builderId),
                                 per(totals.fold),
                                 per(totals.registers),
                                 per(totals.digest),
                                 per(totals.copyId),
                                 per(totals.corpus),
                                 per(totals.textures),
                                 double(decode.indexNanoseconds) / double(std::max<std::uint64_t>(1, totals.built * kRepeats * 2)),
                                 double(decode.vertexNanoseconds) / double(std::max<std::uint64_t>(1, totals.built * kRepeats * 2)),
                                 totals.built * kRepeats * 2);
    }
}

namespace
{

constexpr std::size_t kStateBytes = 0x3500;
// The shadow words state misses differ in, most frequent first.
constexpr std::array<std::uint32_t, 22> kStateMissWords{ 0x2900, 0x2934, 0x1780, 0x28C8, 0x2914, 0x28C4, 0x316C, 0x290C, 0x3168, 0x3094, 0x2904, 0x2910, 0x3174, 0x2ABC, 0x2908, 0x3170, 0x2940, 0x293C, 0x2938, 0x2958, 0x295C, 0x2960 };
// The range of UI state misses per heavy swap the per-miss saving is projected over.
constexpr double kBurstStateLow = 11.7, kBurstStateHigh = 29.7;

std::size_t benchSetting(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = probeEnv(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

bool uiHook(const NativeDrawSubmission& submission)
{
    return (submission.hook == NativeDrawHook::IndexedUp || submission.hook == NativeDrawHook::NonindexedUp) && !submission.deferral;
}

std::uint64_t mix(std::uint64_t a, std::uint64_t b)
{
    std::uint64_t x = a * 0x9E3779B97F4A7C15ULL ^ (b + 0x632BE59BD9B4E019ULL);
    x ^= x >> 31;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 29;
    return x;
}

// What one draw's build read, logged by the harvest replay.
struct ReadLog
{
    struct Read
    {
        std::uint64_t             address  = 0;
        bool                      physical = false;
        std::vector<std::uint8_t> bytes;
    };

    struct Bind
    {
        GuestResourceRead         request;
        std::optional<GuestBytes> bytes;
    };

    std::vector<Read> reads;
    std::vector<Bind> binds;
};

// One frame's draws on the UI hooks and the guest memory their builds read: the device shadow per draw, and one
// image of everything else.
struct Harvest
{
    struct Draw
    {
        NativeDrawSubmission      submission;
        std::vector<std::uint8_t> shadow;
        std::size_t               family = kNoFamily;
    };

    std::vector<Draw>                                                 draws;
    std::array<std::map<std::uint64_t, std::vector<std::uint8_t>>, 2> segments;
    std::vector<ReadLog::Bind>                                        binds;
    std::uint64_t                                                     device = 0, conflicts = 0, dropped = 0;
};

bool sameRequest(const GuestResourceRead& a, const GuestResourceRead& b)
{
    return a.kind == b.kind && a.address == b.address && a.size == b.size && a.header == b.header && a.words == b.words;
}

Harvest harvestFrame(const ProbeLoaded& loaded)
{
    struct Pages
    {
        std::array<std::uint8_t, 4096> bytes{};
        std::bitset<4096>              have;
    };

    std::array<std::map<std::uint64_t, Pages>, 2> pages;
    Harvest                                       out;
    ReadLog                                       current;
    NativeDrawSubmission                          submission;
    bool                                          done = false;
    std::optional<std::uint32_t>                  firstSet;
    ReplayOptions                                 options;
    options.name    = "ui state patch harvest";
    options.compose = [&](const ReadMemory& read, std::string& error)
    {
        return loaded.compose(read, error);
    };
    options.memo      = true;
    options.fast      = true;
    options.wrapReads = [&](ReadMemory read)
    {
        ReadMemory wrapped                     = read;
        static_cast<GuestMemoryRead&>(wrapped) = [&current, inner = static_cast<const GuestMemoryRead&>(read)](std::uint64_t address, std::uint64_t size, bool physical)
        {
            auto bytes = inner(address, size, physical);
            if (bytes.size() == size && size)
                current.reads.push_back({ address, physical, std::vector<std::uint8_t>(bytes.begin(), bytes.end()) });
            return bytes;
        };
        wrapped.view = [&current, inner = read.view](std::uint64_t address, std::uint64_t size, bool physical)
        {
            const auto bytes = inner(address, size, physical);
            if (bytes.size() == size && size)
                current.reads.push_back({ address, physical, std::vector<std::uint8_t>(bytes.begin(), bytes.end()) });
            return bytes;
        };
        wrapped.mirroredResource = [&current, inner = read.mirroredResource](const GuestResourceRead& request) -> std::optional<GuestBytes>
        {
            auto bytes = inner(request);
            auto kept  = request;
            kept.hint  = nullptr;
            kept.stamp = nullptr;
            std::optional<GuestBytes> held;
            if (bytes)
                held = GuestBytes::Shared(std::make_shared<const std::vector<std::uint8_t>>(bytes->begin(), bytes->end()));
            current.binds.push_back({ kept, std::move(held) });
            return bytes;
        };
        return wrapped;
    };
    options.wrapBuild = [&](NativeFrameDrawBuilder build) -> NativeFrameDrawBuilder
    {
        return [&, build = std::move(build)](const NativeDrawSubmission& draw, NativeDrawReplayRecipe& recipe, std::string& detail)
        {
            current    = {};
            submission = draw;
            return build(draw, recipe, detail);
        };
    };
    options.sample = [&](const ReplayDrawSample& sample)
    {
        if (!firstSet)
            firstSet = sample.set;
        if (done || sample.set != *firstSet || sample.frame != 0)
        {
            done = done || sample.set != *firstSet || sample.frame != 0;
            return;
        }
        if (!uiHook(submission))
            return;
        out.device = submission.arguments[0];
        Harvest::Draw draw;
        draw.submission = submission;
        draw.family     = sample.family;
        for (const auto& read : current.reads)
        {
            const bool shadow = !read.physical && read.address == out.device && read.bytes.size() == kStateBytes;
            if (shadow && draw.shadow.empty())
                draw.shadow = read.bytes;
            if (!read.physical && read.address < out.device + kStateBytes && read.address + read.bytes.size() > out.device)
                continue;
            auto& space = pages[read.physical ? 1 : 0];
            bool  clash = false;
            for (std::size_t i = 0; i < read.bytes.size(); ++i)
            {
                const auto address = read.address + i;
                auto&      page    = space[address >> 12];
                const auto at      = address & 4095;
                if (page.have[at] && page.bytes[at] != read.bytes[i])
                    clash = true;
                else
                {
                    page.bytes[at] = read.bytes[i];
                    page.have[at]  = true;
                }
            }
            out.conflicts += clash;
        }
        for (auto& bind : current.binds)
            if (std::ranges::none_of(out.binds, [&](const ReadLog::Bind& held)
                                     {
                                         return sameRequest(held.request, bind.request);
                                     }))
                out.binds.push_back(std::move(bind));
        if (draw.shadow.empty())
        {
            ++out.dropped;
            return;
        }
        out.draws.push_back(std::move(draw));
    };
    static_cast<void>(ReplayFrameCapture(loaded.files, options));
    for (std::size_t space = 0; space < 2; ++space)
    {
        std::uint64_t              start = 0, next = ~std::uint64_t(0);
        std::vector<std::uint8_t>* segment = nullptr;
        for (const auto& [page, held] : pages[space])
        {
            if (!segment || page != next)
            {
                start   = page << 12;
                segment = &out.segments[space][start];
            }
            segment->insert(segment->end(), held.bytes.begin(), held.bytes.end());
            next = page + 1;
        }
    }
    return out;
}

// The harvested memory, with the device shadow of the draw being built.
struct BenchImage
{
    const Harvest&                              harvest;
    const std::vector<std::uint8_t>*            shadow  = nullptr;
    std::shared_ptr<std::atomic<std::uint64_t>> counter = std::make_shared<std::atomic<std::uint64_t>>(1);

    std::span<const std::uint8_t> View(std::uint64_t address, std::uint64_t size, bool physical) const
    {
        if (!physical && address >= harvest.device && address + size <= harvest.device + kStateBytes)
            return { shadow->data() + (address - harvest.device), static_cast<std::size_t>(size) };
        const auto& space = harvest.segments[physical ? 1 : 0];
        auto        found = space.upper_bound(address);
        if (found == space.begin())
            return {};
        --found;
        if (address + size > found->first + found->second.size())
            return {};
        return { found->second.data() + (address - found->first), static_cast<std::size_t>(size) };
    }

    ReadMemory Memory()
    {
        ReadMemory read = [this](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
        {
            const auto view = View(address, size, physical);
            return GuestBytes(std::vector<std::uint8_t>(view.begin(), view.end()));
        };
        read.view = [this](std::uint64_t address, std::uint64_t size, bool physical)
        {
            return View(address, size, physical);
        };
        read.mirroredResource = [this](const GuestResourceRead& request) -> std::optional<GuestBytes>
        {
            for (const auto& bind : harvest.binds)
                if (sameRequest(bind.request, request))
                {
                    if (bind.bytes && request.stamp)
                        *request.stamp = { counter, counter->load() };
                    return bind.bytes;
                }
            return std::nullopt;
        };
        read.resolvedTexture = [](const std::array<std::uint32_t, 6>&, std::uint64_t, NativeResolvedTextureMiss& miss) -> std::optional<NativeResolvedTexture>
        {
            miss = NativeResolvedTextureMiss::Unmodeled;
            return std::nullopt;
        };
        return read;
    }
};

// Which draws get another draw's state words in which frame, and the shadows they then read.
struct Schedule
{
    std::size_t                                                              warm = 3, frames = 0;
    std::map<std::pair<std::size_t, std::size_t>, std::vector<std::uint8_t>> perturbed;
};

Schedule makeSchedule(const Harvest& harvest, std::size_t frames, double perFrame)
{
    Schedule out;
    out.frames = frames;
    std::vector<std::size_t> ui;
    for (std::size_t i = 0; i < harvest.draws.size(); ++i)
        if (harvest.draws[i].family < 3)
            ui.push_back(i);
    if (ui.empty())
        return out;
    const auto words = [&](const std::vector<std::uint8_t>& shadow)
    {
        std::vector<std::uint32_t> values;
        for (const auto offset : kStateMissWords)
            values.push_back(std::uint32_t(shadow[offset]) << 24 | std::uint32_t(shadow[offset + 1]) << 16 | std::uint32_t(shadow[offset + 2]) << 8 | shadow[offset + 3]);
        return values;
    };
    const auto threshold = std::uint64_t(perFrame / double(ui.size()) * 1e6);
    for (std::size_t frame = out.warm; frame < frames; ++frame)
        for (const auto index : ui)
        {
            if (mix(frame, index) % 1000000 >= threshold)
                continue;
            const auto& target = harvest.draws[index];
            const auto  mine   = words(target.shadow);
            for (std::size_t attempt = 0; attempt < ui.size(); ++attempt)
            {
                const auto& donor = harvest.draws[ui[(mix(index, frame) + attempt) % ui.size()]];
                if (donor.family != target.family || words(donor.shadow) == mine)
                    continue;
                auto shadow = target.shadow;
                for (const auto offset : kStateMissWords)
                    std::copy_n(donor.shadow.begin() + offset, 4, shadow.begin() + offset);
                out.perturbed.emplace(std::pair{ frame, index }, std::move(shadow));
                break;
            }
        }
    return out;
}

struct RunResult
{
    // Per measured frame: the UI hooks' timed nanoseconds.
    std::vector<double> frameNs;
    // Per draw of every frame: built, recipe digest, detail and family.
    std::vector<std::tuple<bool, std::uint64_t, std::string, std::size_t>> served;
    UiDrawFastCounters                                                     counters;
    // Formatted while the patch mode is still set, as Format() prints the patch counters only when it is on.
    std::string counterText;
    // Timed nanoseconds and draws by what the table did, over the measured frames.
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> classes;
    // With the profile on: the draw profile's stages by class, over the measured frames.
    std::map<std::string, std::array<std::uint64_t, kDrawProfileStageCount>> stages;
    std::uint64_t                                                            perturbedBuilt = 0, perturbed = 0;
};

RunResult runBench(const ProbeLoaded& loaded, const Harvest& harvest, const Schedule& schedule, UiStatePatchMode mode, bool profile = false)
{
    SetUiDrawFast(true, 0);
    SetUiDrawFastRoute(true, 0);
    SetUiDrawFastGroupReads(true);
    SetUiTextureCacheRoute(true);
    SetUiHitSplit(true, false, true);
    SetUiStatePatch(mode == UiStatePatchMode::Serve, mode == UiStatePatchMode::Compare);
    RunResult  result;
    BenchImage image{ harvest };
    image.shadow                          = &harvest.draws.front().shadow;
    const auto                       read = image.Memory();
    std::shared_ptr<UiDrawFastTable> table;
    NativeFrameDrawBuilder           build;
    {
        std::vector<NativeDrawFamily> families;
        table = MakeUiDrawFastTable(read);
        for (const auto& registration : NativeDrawFamilyRegistry())
        {
            NativeDrawFamily family;
            std::string      summary, error;
            const bool       uiFamily = IsUiDrawFamilyDirectory(registration.directory);
            REQUIRE(registration.admitPack);
            REQUIRE(registration.admitPack(loaded.pack, uiFamily ? table->Read() : read, family, summary, error));
            if (uiFamily)
                family = MakeUiDrawFastFamily(table, std::move(family), registration.name);
            if (const auto* scene = family.target<SceneCorpusFamily>())
                scene->Vouch(families.size());
            families.push_back(std::move(family));
        }
        build = ComposeNativeDrawFamilies(families);
    }
    const auto classOf = [](const UiDrawFastCounters& before, const UiDrawFastCounters& after) -> std::string
    {
        if (after.hits != before.hits)
            return "hit";
        if (after.patchServed != before.patchServed)
            return "patched";
        if (after.state != before.state)
            return "state";
        if (after.noEntry != before.noEntry)
            return "new";
        if (after.reads != before.reads || after.stamp != before.stamp)
            return "reads";
        return "other";
    };
    for (std::size_t frame = 0; frame < schedule.frames; ++frame)
    {
        double frameNs = 0;
        for (std::size_t index = 0; index < harvest.draws.size(); ++index)
        {
            const auto& draw               = harvest.draws[index];
            const auto  found              = schedule.perturbed.find({ frame, index });
            image.shadow                   = found != schedule.perturbed.end() ? &found->second : &draw.shadow;
            auto submission                = draw.submission;
            submission.thread              = std::this_thread::get_id();
            const auto              before = table->Counters(false);
            NativeDrawReplayRecipe  recipe;
            std::string             detail;
            bool                    built = false;
            const NativeDrawHitMode was   = nativeDrawHitSlot.mode;
            nativeDrawHitSlot.mode        = NativeDrawHitMode::On;
            DropUiHitCheck();
            if (profile)
            {
                rerevved::gpu::guest_d3d::detail::drawProfileRoot    = {};
                rerevved::gpu::guest_d3d::detail::drawProfileSeen[7] = kDrawProfileSampleEvery - 1;
                DrawProfileBegin(7);
            }
            const auto start = std::chrono::steady_clock::now();
            try
            {
                built = build(submission, recipe, detail);
            }
            catch (const std::exception& failure)
            {
                detail = std::string("threw: ") + failure.what();
            }
            const auto spent       = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            nativeDrawHitSlot.mode = was;
            std::array<std::uint64_t, kDrawProfileStageCount> stages{};
            if (profile)
            {
                DrawProfileMark(DrawProfileStage::Close);
                stages = rerevved::gpu::guest_d3d::detail::drawProfileRoot.stages;
                DrawProfileDrop();
            }
            const auto family = LastNativeDrawFamily();
            if (auto hit = TakeNativeDrawHit())
            {
                ResolveUiHitStage(true);
                FinishHit(hit->block, recipe, detail);
                ReleaseNativeDrawHit(std::move(hit));
            }
            result.served.emplace_back(built, built ? NativeRecipeDigest(recipe) : 0, detail, family);
            if (frame >= schedule.warm)
            {
                frameNs += spent;
                const auto name = classOf(before, table->Counters(false));
                auto&      row  = result.classes[name];
                ++row.first;
                row.second += std::uint64_t(spent);
                if (profile)
                {
                    auto& sum = result.stages[name];
                    for (std::size_t stage = 0; stage < sum.size(); ++stage)
                        sum[stage] += stages[stage];
                }
                if (found != schedule.perturbed.end())
                {
                    ++result.perturbed;
                    result.perturbedBuilt += built;
                }
            }
        }
        if (frame >= schedule.warm)
            result.frameNs.push_back(frameNs);
    }
    result.counters    = table->Counters(false);
    result.counterText = result.counters.Format();
    SetUiStatePatch(false, false);
    SetUiHitSplit(false, false);
    return result;
}

double meanOf(const std::vector<double>& values)
{
    double total = 0;
    for (const auto value : values)
        total += value;
    return values.empty() ? 0 : total / double(values.size());
}

double medianOfValues(std::vector<double> values)
{
    if (values.empty())
        return 0;
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

} // namespace

TEST_CASE("ui_state_patch_bench", "[.][renderer-research][ui-state-patch-bench][timeout-1800]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capture = probeEnv("REREVVED_FRAME_CAPTURE"), pack = probeEnv("REREVVED_BLACK_PACK"), out = probeEnv("REREVVED_BENCH_OUT");
    if (capture.empty() || pack.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names a folder for the report, REREVVED_PATCH_FRAMES (default 60), REREVVED_PATCH_PER_FRAME "
             "(default 7) and REREVVED_PATCH_RUNS (default 5) size the bench");
    const auto  frames   = benchSetting("REREVVED_PATCH_FRAMES", 60, 10, 1000);
    const auto  perFrame = double(benchSetting("REREVVED_PATCH_PER_FRAME", 7, 1, 100));
    const auto  runs     = benchSetting("REREVVED_PATCH_RUNS", 5, 1, 50);
    ProbeLoaded loaded;
    {
        std::string             error;
        NativeCorpusPackOptions options;
        options.prepareVertex = &PrepareCorpusVertexStage;
        REQUIRE(LoadNativeCorpusPack(pack, *loaded.pack, error, options));
        REQUIRE(CaptureFiles::Load(capture, loaded.files, error));
    }
    SetUiStatePatch(false, false);
    const auto harvest = harvestFrame(loaded);
    REQUIRE(!harvest.draws.empty());
    const auto schedule = makeSchedule(harvest, frames, perFrame);

    std::ostringstream                 report;
    std::map<std::size_t, std::size_t> byFamily;
    for (const auto& draw : harvest.draws)
        ++byFamily[draw.family];
    report << std::format("harvest: {} draws on the UI hooks in the first frame ({} without a shadow read dropped), {} image conflicts, {} binds; by family:", harvest.draws.size(), harvest.dropped, harvest.conflicts, harvest.binds.size());
    for (const auto& [family, count] : byFamily)
        report << std::format(" {}={}", family == kNoFamily ? std::string("none") : std::to_string(family), count);
    report << std::format("\nschedule: {} frames ({} warm), {} injected state changes ({:.2f} per measured frame)\n", schedule.frames, schedule.warm, schedule.perturbed.size(), double(schedule.perturbed.size()) / double(schedule.frames - schedule.warm));

    // Equality and compare mode first, then timing runs alternating off and on.
    const auto    off     = runBench(loaded, harvest, schedule, UiStatePatchMode::Off);
    const auto    on      = runBench(loaded, harvest, schedule, UiStatePatchMode::Serve);
    const auto    compare = runBench(loaded, harvest, schedule, UiStatePatchMode::Compare);
    std::uint64_t differ = 0, compareDiffer = 0;
    REQUIRE(off.served.size() == on.served.size());
    for (std::size_t i = 0; i < off.served.size(); ++i)
    {
        differ += off.served[i] != on.served[i];
        compareDiffer += off.served[i] != compare.served[i];
    }
    for (const auto* run : { &off, &on, &compare })
    {
        report << std::format("{}: {}\n", run == &off ? "off" : run == &on ? "patch"
                                                                           : "compare",
                              run->counterText);
        for (const auto& cause : run->counters.causes)
            report << "  cause: " << cause << "\n";
        report << std::format("  injected draws in measured frames: {} built {}\n", run->perturbed, run->perturbedBuilt);
    }
    report << std::format("served draws differing from the option-off run: patch {}, compare {} (of {})\n", differ, compareDiffer, off.served.size());
    if (benchSetting("REREVVED_PATCH_PROFILE", 0, 0, 1))
        for (const auto patchMode : { UiStatePatchMode::Off, UiStatePatchMode::Serve })
        {
            const auto profiled = runBench(loaded, harvest, schedule, patchMode, true);
            report << (patchMode == UiStatePatchMode::Off ? "profile off, ns per draw by stage:\n" : "profile patch, ns per draw by stage:\n");
            for (const auto& [name, sum] : profiled.stages)
            {
                const auto count = profiled.classes.at(name).first;
                report << std::format("  {} ({} draws):", name, count);
                for (std::size_t stage = 0; stage < sum.size(); ++stage)
                    if (sum[stage])
                        report << std::format(" {} {:.0f}", kDrawProfileStageNames[stage], double(sum[stage]) / double(count));
                report << "\n";
            }
        }

    std::vector<double>                              offFrame, onFrame, paired, offMiss, onMiss, pairedMiss;
    std::map<std::string, std::pair<double, double>> offClass, onClass;
    for (std::size_t run = 0; run < runs; ++run)
    {
        const bool first  = run % 2 == 0;
        auto       a      = runBench(loaded, harvest, schedule, first ? UiStatePatchMode::Off : UiStatePatchMode::Serve);
        auto       b      = runBench(loaded, harvest, schedule, first ? UiStatePatchMode::Serve : UiStatePatchMode::Off);
        auto&      offRun = first ? a : b;
        auto&      onRun  = first ? b : a;
        offFrame.push_back(meanOf(offRun.frameNs));
        onFrame.push_back(meanOf(onRun.frameNs));
        paired.push_back(offFrame.back() - onFrame.back());
        // The state misses' own time per frame: every other draw does the same work on both paths.
        const auto missNs = [&](const RunResult& result)
        {
            double total = 0;
            for (const auto* name : { "state", "patched" })
                if (const auto found = result.classes.find(name); found != result.classes.end())
                    total += double(found->second.second);
            return total / double(schedule.frames - schedule.warm);
        };
        offMiss.push_back(missNs(offRun));
        onMiss.push_back(missNs(onRun));
        pairedMiss.push_back(offMiss.back() - onMiss.back());
        for (const auto& [name, row] : offRun.classes)
        {
            offClass[name].first += double(row.first);
            offClass[name].second += double(row.second);
        }
        for (const auto& [name, row] : onRun.classes)
        {
            onClass[name].first += double(row.first);
            onClass[name].second += double(row.second);
        }
    }
    const auto measuredFrames = double(runs * (schedule.frames - schedule.warm));
    report << std::format("\ntiming: {} runs per path, alternating; UI hooks' timed build per measured frame (mean of a run), median of runs\n", runs);
    report << std::format("  off   {:9.0f} ns per frame (runs:", medianOfValues(offFrame));
    for (const auto value : offFrame)
        report << std::format(" {:.0f}", value);
    report << std::format(")\n  patch {:9.0f} ns per frame (runs:", medianOfValues(onFrame));
    for (const auto value : onFrame)
        report << std::format(" {:.0f}", value);
    report << std::format(")\n  saving median {:.0f} ns per frame, paired median {:.0f}\n", medianOfValues(offFrame) - medianOfValues(onFrame), medianOfValues(paired));
    for (const auto* rows : { &offClass, &onClass })
    {
        report << (rows == &offClass ? "  off by class:" : "  patch by class:");
        for (const auto& [name, row] : *rows)
            report << std::format(" {} {:.2f}/frame at {:.0f} ns", name, row.first / measuredFrames, row.first ? row.second / row.first : 0.0);
        report << "\n";
    }
    const auto offState = offClass["state"].first / measuredFrames;
    const auto onState  = onClass["state"].first / measuredFrames;
    const auto drop     = offState > 0 ? 1.0 - onState / offState : 0.0;
    report << std::format("  state misses' own time per frame: off {:.0f} ns, patch {:.0f} ns, paired median saving {:.0f} ns (runs:", medianOfValues(offMiss), medianOfValues(onMiss), medianOfValues(pairedMiss));
    for (const auto value : pairedMiss)
        report << std::format(" {:.0f}", value);
    report << ")\n";
    const auto saving     = medianOfValues(paired);
    const auto missSaving = offState > 0 ? medianOfValues(pairedMiss) / offState : 0.0;
    const auto perMiss    = offState > 0 ? saving / offState : 0.0;
    report << std::format("\nfull-rebuild state misses per frame: off {:.2f}, patch {:.2f}: {:.0f}% fewer (gate >= 70%)\n", offState, onState, drop * 100);
    report << std::format("UI path saving {:.0f} ns per frame at {:.2f} state misses per frame, {:.0f} ns per state miss; at {:.1f} to {:.1f} per heavy swap: {:.3f} to {:.3f} ms (gate >= 3500 ns per state miss)\n", saving, offState, perMiss, kBurstStateLow, kBurstStateHigh, perMiss * kBurstStateLow / 1e6, perMiss * kBurstStateHigh / 1e6);
    report << std::format("by the state misses' own time: {:.0f} ns per state miss; at {:.1f} to {:.1f} per heavy swap: {:.3f} to {:.3f} ms\n", missSaving, kBurstStateLow, kBurstStateHigh, missSaving * kBurstStateLow / 1e6, missSaving * kBurstStateHigh / 1e6);
    report << std::format("compare mode: {} compared, {} mismatched; served draws differing: {}\n", compare.counters.patchCompared, compare.counters.patchMismatch, differ + compareDiffer);
    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "ui-state-patch-bench.txt", std::ios::binary) << report.str();
    }
    REQUIRE(on.counters.patchServed > 0);
    REQUIRE(compare.counters.patchCompared > 0);
    REQUIRE(compare.counters.patchMismatch == 0);
    REQUIRE(differ == 0);
    REQUIRE(compareDiffer == 0);
}

#endif
