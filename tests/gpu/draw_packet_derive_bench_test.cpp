// An offline screening measurement over a frame capture: what one scene draw costs the game thread
// when the stored-draw fast path serves it (the replay of the capture through the live families),
// against building a compact draw packet from host-kept binding state plus the words the guest can
// change inline, with no stored-draw lookup and no read-set validation, and appending it to a
// preallocated ring.
//
// Limits (also printed in the report): the capture has no setter stream, so the host-kept state is
// produced by diffing consecutive captured device shadows outside the timed region; the capture
// answers resolved-texture queries and resource reads from its journal; surface-object words,
// resource stamps and the epochs are simulated by arrays of the same shape; nothing here is a frame time.
#include "gpu/guest_d3d/frame_replay.h"
#include "gpu/guest_d3d/hit_constant_delta.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_draw_hook.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/owned_state.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/scene_input_epoch.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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
#include <rex/hash.h>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#if REREVVED_DEVELOPER

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

namespace fc = rerevved::gpu::guest_d3d::frame_capture;
using Bytes  = std::shared_ptr<const std::vector<std::uint8_t>>;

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

// ---------------------------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------------------------

struct Spread
{
    std::size_t n   = 0;
    double      min = 0, p10 = 0, median = 0, mean = 0, p90 = 0, p99 = 0, max = 0;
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

Spread summarize(std::vector<double> values)
{
    Spread s;
    if (values.empty())
        return s;
    std::ranges::sort(values);
    double sum = 0;
    for (const auto v : values)
        sum += v;
    s.n      = values.size();
    s.min    = values.front();
    s.p10    = quantile(values, 0.1);
    s.median = quantile(values, 0.5);
    s.mean   = sum / double(values.size());
    s.p90    = quantile(values, 0.9);
    s.p99    = quantile(values, 0.99);
    s.max    = values.back();
    return s;
}

std::string line(const char* label, const Spread& s, const char* unit = "ns")
{
    return std::format("{:<44} n={:<7} median {:>9.1f} p90 {:>9.1f} mean {:>9.1f} p10 {:>9.1f} p99 {:>9.1f} min {:>8.1f} max {:>9.1f} {}\n", label, s.n, s.median, s.p90, s.mean, s.p10, s.p99, s.min, s.max, unit);
}

// ---------------------------------------------------------------------------------------------
// The pack and the capture, composed as the game composes its families over a replay's reads
// ---------------------------------------------------------------------------------------------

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
    if (const auto named = loaded.files.header.find("note.shader_pack_digest"); named != loaded.files.header.end())
    {
        UNSCOPED_INFO("the pack's digest equals the one the capture names");
        REQUIRE(loaded.pack->identity().packDigest == named->second);
    }
    loaded.identity = std::format("pack {}, capture build {}", loaded.pack->identity().packDigest, loaded.files.header.contains("note.build") ? loaded.files.header.at("note.build") : std::string("unnamed"));
}

// One replay of the capture's sets, with every draw's sample and, when asked, the stored lookup's answer.
struct Run
{
    std::vector<ReplayDrawSample>       samples;
    std::vector<NativeDrawRepeatAnswer> answers;
};

Run replay(const Loaded& loaded, bool profile, bool withAnswers)
{
    Run           run;
    ReplayOptions options;
    options.name    = "packet bench";
    options.compose = [&loaded](const ReadMemory& read, std::string& error)
    {
        return loaded.compose(read, error);
    };
    options.memo       = true;
    options.fast       = true;
    options.warmShadow = true;
    options.profile    = profile;
    options.sample     = [&run](const ReplayDrawSample& sample)
    {
        run.samples.push_back(sample);
    };
    if (withAnswers)
        options.wrapBuild = [&run](NativeFrameDrawBuilder inner) -> NativeFrameDrawBuilder
        {
            return [&run, inner = std::move(inner)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& recipe, std::string& detail)
            {
                auto& slot  = nativeDrawRepeatSlot;
                slot        = {};
                slot.wanted = true;
                bool built  = false;
                try
                {
                    built = inner(submission, recipe, detail);
                }
                catch (...)
                {
                    run.answers.push_back(slot.answer);
                    slot = {};
                    throw;
                }
                run.answers.push_back(slot.answer);
                slot = {};
                return built;
            };
        };
    const auto result  = ReplayFrameCapture(loaded.files, options);
    const auto unclean = CheckReplayClean(result);
    UNSCOPED_INFO("the replay equals the capture:\n" + unclean);
    REQUIRE(unclean.empty());
    return run;
}

// ---------------------------------------------------------------------------------------------
// The packet: layout, host-kept state, derive, decode
// ---------------------------------------------------------------------------------------------
//
// Packet layout (host-endian fields, guest words as the shadow holds them, big-endian):
//   head (72 bytes): bytes u32, flags u16 (bit 0 constants full, bit 1 bool/int block present), pad u16,
//        caller u32, arguments r3..r7 5 x u32, frame u64, operation mark u64, dirty cell mask u64,
//        shader epoch u64, scene input epoch u64
//   owned:  the bytes of each cell the host binding state marks dirty, ascending cell order
//   floats: vertex mask u64, pixel mask u64 (guest dirty qwords, normalized), then the 64-byte groups they
//           name, or all 7,680 bytes when the packet starts a chain or names more than half the groups
//   live:   dirty qwords 0x00..0x27, bool/int 0x2780..0x281F when its dirty bit is set, clip plane 0,
//           fetch slots (24 bytes) of the bound texture stages, vertex fetch pairs (8 bytes) of the bound
//           streams, the 13 assembler words, 0x2898, tiling 0x319C..0x3213 and 0x337C..0x3383,
//           viewport and scissor 0x3168..0x3193, index header flags and address and size words (12 bytes),
//           12 bytes of surface-object words for each of the five target words that is not null
//   checks: a stamp u64 for the index object, the bound streams and the bound textures; the resolved-texture
//           answers (count u32, then 16 bytes each: frame texture id u64, slot u32, present u8, miss u8)

constexpr unsigned kPartOwned = 1, kPartFloat = 2, kPartLive = 4, kPartChecks = 8, kPartAll = 15;

constexpr std::size_t kHeadBytes = 72, kMaxPacket = 16 * 1024, kRingBytes = std::size_t(8) << 20;
constexpr std::size_t kGuestDirtyBytes = 0x28, kBoolIntBegin = 0x2780, kBoolIntBytes = 0xA0, kClipBytes = 16, kFetchBegin = 0x480, kFetchSlotBytes = 24, kVertexFetchTop = 0x778;
constexpr std::size_t kTilingBegin = 0x319C, kTilingBytes = 0x78, kTiling2Begin = 0x337C, kTiling2Bytes = 8, kViewScissorBegin = 0x3168, kViewScissorBytes = 0x2C;
constexpr std::size_t kGapWord = 0x2898, kConstBegin = 0x780;
constexpr unsigned    kBoolIntDirtyBit = 56;

struct CellLayout
{
    std::array<std::uint16_t, kOwnedCellCount> offset{}, bytes{};
};

constexpr CellLayout MakeCellLayout() noexcept
{
    CellLayout    out;
    std::uint16_t at = 0;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        out.offset[cell] = at;
        out.bytes[cell]  = static_cast<std::uint16_t>(OwnedPackedBytes(OwnedCellBit(cell)));
        at               = static_cast<std::uint16_t>(at + out.bytes[cell]);
    }
    return out;
}

constexpr CellLayout kLayout = MakeCellLayout();
// The viewport and scissor words are read live (display-aspect code writes them without a hooked setter).
constexpr OwnedMask kHostCells = kOwnedAllCells & ~OwnedCellBit(kCellViewport) & ~OwnedCellBit(kCellScissor);

std::uint32_t be32(const std::uint8_t* p) noexcept
{
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return std::byteswap(v);
}

std::uint64_t be64(const std::uint8_t* p) noexcept
{
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return std::byteswap(v);
}

std::uint64_t Mix(std::uint64_t hash, std::uint64_t value) noexcept
{
    hash = (hash ^ value) * 0x9E3779B97F4A7C15ULL;
    return hash ^ (hash >> 29);
}

std::uint64_t FetchHash(const std::uint8_t* shadowSlot) noexcept
{
    std::uint64_t h = 2;
    for (unsigned i = 0; i < 6; ++i)
        h = Mix(h, be32(shadowSlot + i * 4));
    return h;
}

// Stamps by resource word: one atomic per distinct pointer a setter named, as the registry keeps one per resource.
class StampPool
{
public:
    const std::atomic<std::uint64_t>* For(std::uint32_t word)
    {
        auto& slot = map[word];
        if (!slot)
            slot = std::make_unique<std::atomic<std::uint64_t>>(1);
        return slot.get();
    }

private:
    std::unordered_map<std::uint32_t, std::unique_ptr<std::atomic<std::uint64_t>>> map;
};

// The host-kept binding state: the owned cells, in-use masks and stamp pointers a setter leaves, and the
// cells changed since the last packet.
struct HostBinding
{
    alignas(64) std::array<std::uint8_t, kOwnedPackedBytes> image{};
    OwnedMask                                                      dirty   = 0;
    std::uint32_t                                                  texMask = 0, streamMask = 0;
    bool                                                           indexBound = false;
    std::array<const std::atomic<std::uint64_t>*, kOwnedCellCount> stamp{};

    void Reset() noexcept
    {
        image      = {};
        dirty      = kHostCells;
        texMask    = 0;
        streamMask = 0;
        indexBound = false;
        stamp      = {};
    }

    // What a setter does: store the cell's words and mark it. Outside the timed region.
    void Set(unsigned cell, const std::uint8_t* shadow, StampPool& stamps)
    {
        const auto def = OwnedCellDefOf(cell);
        auto       at  = std::size_t(kLayout.offset[cell]);
        for (unsigned i = 0; i < def.count; ++i)
        {
            std::memcpy(image.data() + at, shadow + def.ranges[i].begin, def.ranges[i].size);
            at += def.ranges[i].size;
        }
        dirty |= OwnedCellBit(cell);
        const auto first = be32(shadow + def.ranges[0].begin);
        if (cell >= kCellTexture && cell < kCellViewport)
        {
            const auto bit = 1U << (cell - kCellTexture);
            texMask        = first ? (texMask | bit) : (texMask & ~bit);
            stamp[cell]    = first ? stamps.For(first) : nullptr;
        }
        else if (cell >= kCellStream && cell < kCellIndex)
        {
            const auto bit = 1U << (cell - kCellStream);
            streamMask     = first ? (streamMask | bit) : (streamMask & ~bit);
            stamp[cell]    = first ? stamps.For(first) : nullptr;
        }
        else if (cell == kCellIndex)
        {
            indexBound  = first != 0;
            stamp[cell] = first ? stamps.For(first) : nullptr;
        }
    }
};

struct Answer
{
    std::uint64_t                hash = 0, frameTextureId = 0;
    std::array<std::uint32_t, 6> fetch{};
    std::uint8_t                 present = 0, miss = 0;
};

struct Extra
{
    std::array<std::uint8_t, 32>                header{};
    std::array<std::array<std::uint8_t, 12>, 5> surface{};
    bool                                        headerFound = false;
    std::array<bool, 5>                         surfaceFound{};
};

struct DrawIn
{
    std::uint32_t                set = 0, frame = 0, draw = 0;
    NativeDrawHook               hook      = NativeDrawHook::IndexedBuffer;
    bool                         hasShadow = false, scene = false, built = false, chainStart = false;
    std::uint32_t                caller = 0;
    std::array<std::uint32_t, 5> args{};
    std::uint64_t                frameId = 0, mark = 0, digest = 0;
    const std::uint8_t*          shadow = nullptr;
    std::uint32_t                extra = 0, answerBegin = 0, answerCount = 0;
    OwnedMask                    changed = 0; // cells that differ from the previous chain draw: the setters' events
    fc::BlobId                   content;
    // Diagnostics of the previous chain draw's difference.
    std::uint32_t changedWords = 0, trueDirtyGroups = 0, guestDirtyGroups = 0, missedGroups = 0;
};

struct Ring
{
    std::unique_ptr<std::uint8_t[]> data     = std::make_unique<std::uint8_t[]>(kRingBytes);
    std::uint64_t                   produced = 0;
    std::atomic<std::uint64_t>      published{ 0 }, consumed{ 0 };

    void Reset() noexcept
    {
        produced = 0;
        published.store(0);
        consumed.store(0);
    }
};

// Builds one packet and appends it. Returns its size, or zero when the ring is full.
template <unsigned Parts>
std::uint32_t Derive([[maybe_unused]] const DrawIn& in, [[maybe_unused]] const Extra& extra, [[maybe_unused]] const Answer* answers, [[maybe_unused]] HostBinding& host, Ring& ring) noexcept
{
    std::uint64_t pos = ring.produced % kRingBytes;
    if (pos + kMaxPacket > kRingBytes)
    {
        ring.produced += kRingBytes - pos;
        pos = 0;
    }
    if (ring.produced - ring.consumed.load(std::memory_order_acquire) + kMaxPacket > kRingBytes) [[unlikely]]
        return 0;
    std::uint8_t* const       base        = ring.data.get() + pos;
    std::uint8_t*             p           = base + kHeadBytes;
    const std::uint8_t* const sh          = in.shadow;
    std::uint16_t             flags       = 0;
    std::uint64_t             dirty       = 0;
    std::uint64_t             shaderEpoch = 0, inputEpoch = 0;

    if constexpr (Parts & kPartOwned)
    {
        dirty = host.dirty & kHostCells;
        host.dirty &= ~kHostCells;
        for (auto bits = dirty; bits; bits &= bits - 1)
        {
            const auto cell = unsigned(std::countr_zero(bits));
            std::memcpy(p, host.image.data() + kLayout.offset[cell], kLayout.bytes[cell]);
            p += kLayout.bytes[cell];
        }
    }
    if constexpr (Parts & kPartFloat)
    {
        HitDeltaMasks masks{ be64(sh), be64(sh + 8) };
        masks            = NormalizeHitDeltaMasks(masks);
        const auto count = HitDeltaGroups(masks);
        std::memcpy(p, &masks.vertex, 8);
        std::memcpy(p + 8, &masks.pixel, 8);
        p += 16;
        if (in.chainStart || count > kHitDeltaMaxGroups)
        {
            flags |= 1;
            std::memcpy(p, sh + kConstBegin, kHitDeltaImageBytes);
            p += kHitDeltaImageBytes;
        }
        else
            p += PackHitDelta(std::span<const std::uint8_t, kHitDeltaImageBytes>(sh + kConstBegin, kHitDeltaImageBytes), masks, std::span<std::uint8_t, kHitDeltaImageBytes>(p, kHitDeltaImageBytes));
    }
    if constexpr (Parts & kPartLive)
    {
        std::memcpy(p, sh, kGuestDirtyBytes);
        p += kGuestDirtyBytes;
        if ((be64(sh + 0x20) >> kBoolIntDirtyBit) & 1)
        {
            flags |= 2;
            std::memcpy(p, sh + kBoolIntBegin, kBoolIntBytes);
            p += kBoolIntBytes;
        }
        std::memcpy(p, sh + kSceneClipPlaneWords.begin, kClipBytes);
        p += kClipBytes;
        for (auto bits = host.texMask; bits; bits &= bits - 1)
        {
            const auto slot = std::size_t(std::countr_zero(bits));
            std::memcpy(p, sh + kFetchBegin + slot * kFetchSlotBytes, kFetchSlotBytes);
            p += kFetchSlotBytes;
        }
        for (auto bits = host.streamMask; bits; bits &= bits - 1)
        {
            const auto stream = std::size_t(std::countr_zero(bits));
            std::memcpy(p, sh + kVertexFetchTop - 8 * stream, 8);
            p += 8;
        }
        for (const auto offset : kHitGuestWordOffsets)
        {
            std::memcpy(p, sh + offset, 4);
            p += 4;
        }
        std::memcpy(p, sh + kGapWord, 4);
        std::memcpy(p + 4, sh + kTilingBegin, kTilingBytes);
        std::memcpy(p + 4 + kTilingBytes, sh + kTiling2Begin, kTiling2Bytes);
        p += 4 + kTilingBytes + kTiling2Bytes;
        std::memcpy(p, sh + kViewScissorBegin, kViewScissorBytes);
        p += kViewScissorBytes;
        std::memcpy(p, extra.header.data(), 4);
        std::memcpy(p + 4, extra.header.data() + 24, 8);
        p += 12;
        for (unsigned i = 0; i < 5; ++i)
        {
            std::uint32_t word;
            std::memcpy(&word, host.image.data() + kLayout.offset[kCellTargets] + 4 * i, 4);
            if (word)
            {
                std::memcpy(p, extra.surface[i].data(), 12);
                p += 12;
            }
        }
    }
    if constexpr (Parts & kPartChecks)
    {
        const auto load = [&](unsigned cell)
        {
            const auto*         counter = host.stamp[cell];
            const std::uint64_t value   = counter ? counter->load(std::memory_order_acquire) : 0;
            std::memcpy(p, &value, 8);
            p += 8;
        };
        if (host.indexBound)
            load(kCellIndex);
        for (auto bits = host.streamMask; bits; bits &= bits - 1)
            load(kCellStream + unsigned(std::countr_zero(bits)));
        for (auto bits = host.texMask; bits; bits &= bits - 1)
            load(kCellTexture + unsigned(std::countr_zero(bits)));
        shaderEpoch                 = GuestShaderEpoch();
        inputEpoch                  = SceneInputEpoch();
        std::uint32_t       found   = 0;
        std::uint8_t* const countAt = p;
        p += 4;
        for (auto bits = host.texMask; bits; bits &= bits - 1)
        {
            const auto slot = std::size_t(std::countr_zero(bits));
            const auto hash = FetchHash(sh + kFetchBegin + slot * kFetchSlotBytes);
            for (std::uint32_t i = 0; i < in.answerCount; ++i)
                if (answers[i].hash == hash)
                {
                    const auto& answer = answers[i];
                    const auto  id     = answer.frameTextureId;
                    const auto  s32    = std::uint32_t(slot);
                    std::memcpy(p, &id, 8);
                    std::memcpy(p + 8, &s32, 4);
                    p[12] = answer.present;
                    p[13] = answer.miss;
                    p[14] = p[15] = 0;
                    p += 16;
                    ++found;
                    break;
                }
        }
        std::memcpy(countAt, &found, 4);
    }

    const auto bytes = std::uint32_t(p - base);
    const auto small = static_cast<std::uint16_t>(flags);
    std::memcpy(base, &bytes, 4);
    std::memcpy(base + 4, &small, 2);
    std::memcpy(base + 8, &in.caller, 4);
    std::memcpy(base + 12, in.args.data(), 20);
    std::memcpy(base + 32, &in.frameId, 8);
    std::memcpy(base + 40, &in.mark, 8);
    std::memcpy(base + 48, &dirty, 8);
    std::memcpy(base + 56, &shaderEpoch, 8);
    std::memcpy(base + 64, &inputEpoch, 8);
    ring.produced += bytes;
    ring.published.store(ring.produced, std::memory_order_release);
    return bytes;
}

// The recorder side, outside the timed region: applies a full packet to its mirror and checks it against
// the draw's captured shadow.
struct Recorder
{
    std::array<std::uint8_t, kOwnedPackedBytes> owned{};
    std::array<std::uint8_t, kShadowBytes>      shadow{};
    std::uint32_t                               texMask = 0, streamMask = 0;
    bool                                        indexBound = false;
    // What the last packet carried, for the identity hash.
    std::vector<std::uint8_t>                            carried;
    std::uint32_t                                        answersFound = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> answers;
    std::array<std::uint8_t, 32>                         header{};
    std::array<std::array<std::uint8_t, 12>, 5>          surface{};
    std::array<bool, 5>                                  surfaceCarried{};

    void Reset()
    {
        *this = Recorder{};
    }
};

enum Region : unsigned
{
    kRegionOwned,
    kRegionFloat,
    kRegionBoolInt,
    kRegionHeadWords,
    kRegionClip,
    kRegionFetch,
    kRegionVertexFetch,
    kRegionGuestWords,
    kRegionTiling,
    kRegionViewScissor,
    kRegionHeader,
    kRegionSurface,
    kRegionAnswers,
    kRegionCount,
};

constexpr std::array<const char*, kRegionCount> kRegionNames{ "owned cells", "float constants", "bool/int constants", "guest dirty qwords", "clip plane 0", "fetch slots in use", "vertex fetch in use", "assembler words and 0x2898", "tiling words", "viewport and scissor", "index header words", "surface-object words", "resolved answers" };

struct Decoded
{
    std::array<bool, kRegionCount> bad{};
    bool                           any = false;
};

void Append(std::vector<std::uint8_t>& out, const void* data, std::size_t size)
{
    const auto* p = static_cast<const std::uint8_t*>(data);
    out.insert(out.end(), p, p + size);
}

Decoded DecodeAndCheck(const std::uint8_t* packet, const DrawIn& in, const Extra& extra, const Answer* answers, Recorder& rec)
{
    Decoded       out;
    const auto*   q = packet;
    std::uint32_t bytes;
    std::uint16_t flags;
    std::uint64_t dirty;
    std::memcpy(&bytes, q, 4);
    std::memcpy(&flags, q + 4, 2);
    std::memcpy(&dirty, q + 48, 8);
    q += kHeadBytes;
    auto* sh = rec.shadow.data();
    for (auto bits = dirty; bits; bits &= bits - 1)
    {
        const auto cell = unsigned(std::countr_zero(bits));
        std::memcpy(rec.owned.data() + kLayout.offset[cell], q, kLayout.bytes[cell]);
        q += kLayout.bytes[cell];
        // The recorder keeps the words where the shadow has them.
        const auto def = OwnedCellDefOf(cell);
        auto       at  = std::size_t(kLayout.offset[cell]);
        for (unsigned i = 0; i < def.count; ++i)
        {
            std::memcpy(sh + def.ranges[i].begin, rec.owned.data() + at, def.ranges[i].size);
            at += def.ranges[i].size;
        }
    }
    rec.texMask = rec.streamMask = 0;
    for (unsigned t = 0; t < kOwnedTextureStages; ++t)
    {
        std::uint32_t w;
        std::memcpy(&w, rec.owned.data() + kLayout.offset[kCellTexture + t], 4);
        rec.texMask |= w ? 1U << t : 0;
    }
    for (unsigned s = 0; s < kOwnedStreams; ++s)
    {
        std::uint32_t w;
        std::memcpy(&w, rec.owned.data() + kLayout.offset[kCellStream + s], 4);
        rec.streamMask |= w ? 1U << s : 0;
    }
    {
        std::uint32_t w;
        std::memcpy(&w, rec.owned.data() + kLayout.offset[kCellIndex], 4);
        rec.indexBound = w != 0;
    }
    rec.carried.clear();
    const auto* actual = in.shadow;
    // Owned cells (all but viewport and scissor), compared whether or not this packet carried them: the chain's completeness.
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        if (!(kHostCells & OwnedCellBit(cell)))
            continue;
        const auto def = OwnedCellDefOf(cell);
        for (unsigned i = 0; i < def.count; ++i)
        {
            if (std::memcmp(sh + def.ranges[i].begin, actual + def.ranges[i].begin, def.ranges[i].size) != 0)
                out.bad[kRegionOwned] = true;
            Append(rec.carried, sh + def.ranges[i].begin, def.ranges[i].size);
        }
    }
    // Floats.
    {
        std::uint64_t vm, pm;
        std::memcpy(&vm, q, 8);
        std::memcpy(&pm, q + 8, 8);
        q += 16;
        if (flags & 1)
        {
            std::memcpy(sh + kConstBegin, q, kHitDeltaImageBytes);
            q += kHitDeltaImageBytes;
        }
        else
        {
            const HitDeltaMasks masks{ vm, pm };
            std::size_t         read = 0;
            ForEachHitDeltaGroup(masks, [&](std::size_t offset)
                                 {
                                     std::memcpy(sh + kConstBegin + offset, q + read, kHitDeltaGroupBytes);
                                     read += kHitDeltaGroupBytes;
                                 });
            q += read;
        }
        if (std::memcmp(sh + kConstBegin, actual + kConstBegin, kHitDeltaImageBytes) != 0)
            out.bad[kRegionFloat] = true;
        Append(rec.carried, sh + kConstBegin, kHitDeltaImageBytes);
    }
    // Live words.
    const auto take = [&](std::size_t offset, std::size_t size, Region region)
    {
        std::memcpy(sh + offset, q, size);
        q += size;
        if (std::memcmp(sh + offset, actual + offset, size) != 0)
            out.bad[region] = true;
        Append(rec.carried, sh + offset, size);
    };
    take(0, kGuestDirtyBytes, kRegionHeadWords);
    if (flags & 2)
        take(kBoolIntBegin, kBoolIntBytes, kRegionBoolInt);
    else
    {
        // Not carried: the recorder keeps its last copy, which must still be the guest's.
        if (std::memcmp(sh + kBoolIntBegin, actual + kBoolIntBegin, kBoolIntBytes) != 0)
            out.bad[kRegionBoolInt] = true;
        Append(rec.carried, sh + kBoolIntBegin, kBoolIntBytes);
    }
    take(kSceneClipPlaneWords.begin, kClipBytes, kRegionClip);
    for (auto bits = rec.texMask; bits; bits &= bits - 1)
        take(kFetchBegin + std::size_t(std::countr_zero(bits)) * kFetchSlotBytes, kFetchSlotBytes, kRegionFetch);
    for (auto bits = rec.streamMask; bits; bits &= bits - 1)
        take(kVertexFetchTop - 8 * std::size_t(std::countr_zero(bits)), 8, kRegionVertexFetch);
    for (const auto offset : kHitGuestWordOffsets)
        take(offset, 4, kRegionGuestWords);
    take(kGapWord, 4, kRegionGuestWords);
    take(kTilingBegin, kTilingBytes, kRegionTiling);
    take(kTiling2Begin, kTiling2Bytes, kRegionTiling);
    take(kViewScissorBegin, kViewScissorBytes, kRegionViewScissor);
    {
        std::memcpy(rec.header.data(), q, 4);
        std::memcpy(rec.header.data() + 24, q + 4, 8);
        q += 12;
        if (std::memcmp(rec.header.data(), extra.header.data(), 4) != 0 || std::memcmp(rec.header.data() + 24, extra.header.data() + 24, 8) != 0)
            out.bad[kRegionHeader] = true;
        Append(rec.carried, rec.header.data(), 4);
        Append(rec.carried, rec.header.data() + 24, 8);
    }
    for (unsigned i = 0; i < 5; ++i)
    {
        std::uint32_t word;
        std::memcpy(&word, rec.owned.data() + kLayout.offset[kCellTargets] + 4 * i, 4);
        rec.surfaceCarried[i] = word != 0;
        if (word)
        {
            std::memcpy(rec.surface[i].data(), q, 12);
            q += 12;
            if (std::memcmp(rec.surface[i].data(), extra.surface[i].data(), 12) != 0)
                out.bad[kRegionSurface] = true;
            Append(rec.carried, rec.surface[i].data(), 12);
        }
    }
    // Checks: stamps, then answers.
    q += 8 * (std::size_t(rec.indexBound) + std::size_t(std::popcount(rec.streamMask)) + std::size_t(std::popcount(rec.texMask)));
    rec.answers.clear();
    {
        std::uint32_t found;
        std::memcpy(&found, q, 4);
        q += 4;
        rec.answersFound = found;
        for (std::uint32_t i = 0; i < found; ++i)
        {
            std::uint64_t id;
            std::uint32_t slot;
            std::memcpy(&id, q, 8);
            std::memcpy(&slot, q + 8, 4);
            rec.answers.emplace_back(slot, id);
            Append(rec.carried, q, 16);
            q += 16;
        }
        // Every captured answer of the draw must be one the packet answered, with the same texture.
        for (std::uint32_t i = 0; i < in.answerCount; ++i)
        {
            const bool matched = std::ranges::any_of(rec.answers, [&](const auto& got)
                                                     {
                                                         return got.second == answers[i].frameTextureId && ((rec.texMask >> got.first) & 1);
                                                     });
            if (!matched && answers[i].present)
                out.bad[kRegionAnswers] = true;
        }
    }
    if (std::uint32_t(q - packet) != bytes)
        out.bad[kRegionAnswers] = true;
    for (const auto b : out.bad)
        out.any |= b;
    return out;
}

// ---------------------------------------------------------------------------------------------
// The capture's draws, prepared outside the timed region
// ---------------------------------------------------------------------------------------------

struct Prepared
{
    std::vector<DrawIn>                           draws;
    std::vector<Extra>                            extras;
    std::vector<Answer>                           answers;
    std::vector<std::uint8_t>                     arena;
    StampPool                                     stamps;
    std::size_t                                   withShadow = 0;
    std::array<std::size_t, kNativeDrawHookCount> hooks{}, hooksWithShadow{};
    std::size_t                                   surfaceMissing = 0, surfaceNeeded = 0;
};

bool SceneCaller(std::uint32_t caller) noexcept
{
    return std::ranges::find(kSceneDrawCallers, caller) != kSceneDrawCallers.end();
}

void Prepare(const CaptureFiles& capture, Prepared& out)
{
    // The replay's order: sets that hold draws, each set's frames, each frame's draw steps.
    std::size_t total = 0;
    for (const auto& set : capture.sets)
        if (!(set.endReason == 255 && set.draws.empty()))
            for (const auto& frame : set.frames)
                for (const auto& step : frame.steps)
                    total += step.draw;
    out.draws.reserve(total);
    out.extras.reserve(total);
    out.arena.assign(total * kShadowBytes, 0);
    std::size_t slot = 0;
    for (const auto& set : capture.sets)
    {
        if (set.endReason == 255 && set.draws.empty())
            continue;
        bool                first    = true;
        const std::uint8_t* previous = nullptr;
        for (std::size_t frameIndex = 0; frameIndex < set.frames.size(); ++frameIndex)
        {
            std::uint32_t drawInFrame = 0;
            for (const auto& step : set.frames[frameIndex].steps)
            {
                if (!step.draw)
                    continue;
                const auto& draw = set.draws[step.index];
                DrawIn      in;
                in.set    = set.index;
                in.frame  = std::uint32_t(frameIndex);
                in.draw   = drawInFrame++;
                in.hook   = draw.submission.hook;
                in.caller = draw.submission.caller;
                for (std::size_t i = 0; i < 5; ++i)
                    in.args[i] = draw.submission.arguments[i];
                in.frameId = draw.submission.frame;
                in.mark    = draw.submission.operationMark;
                in.scene   = in.hook == NativeDrawHook::IndexedBuffer && SceneCaller(in.caller);
                in.built   = draw.outcome.result == 1;
                in.digest  = draw.outcome.digest;
                ++out.hooks[std::size_t(in.hook)];
                Extra extra;
                // The shadow and what the draw read beside it.
                const std::uint64_t device     = draw.submission.arguments[0];
                const Bytes*        shadowBlob = nullptr;
                Bytes               held;
                for (const auto& item : draw.items)
                    if (item.kind == CapturedItem::Kind::View && !item.physical && item.address == device && item.size == kShadowBytes)
                    {
                        held = capture.Blob(item.bytes);
                        if (held && held->size() == kShadowBytes)
                            shadowBlob = &held;
                        break;
                    }
                std::vector<std::uint8_t> content;
                if (shadowBlob)
                {
                    in.hasShadow = true;
                    ++out.withShadow;
                    ++out.hooksWithShadow[std::size_t(in.hook)];
                    auto* copy = out.arena.data() + slot * kShadowBytes;
                    std::memcpy(copy, (*shadowBlob)->data(), kShadowBytes);
                    in.shadow = copy;
                    ++slot;
                    const auto                   headerAddress = be32(copy + 0x3094);
                    std::array<std::uint32_t, 5> targets{};
                    for (unsigned i = 0; i < 5; ++i)
                        targets[i] = i < 4 ? be32(copy + 0x3098 + 4 * i) : be32(copy + 0x30A8);
                    for (const auto& item : draw.items)
                    {
                        if (item.kind == CapturedItem::Kind::Event || item.kind == CapturedItem::Kind::Resolved)
                            continue;
                        if (item.kind == CapturedItem::Kind::View && !item.physical && item.address == device && item.size == kShadowBytes)
                            continue;
                        const auto bytes = (item.kind == CapturedItem::Kind::Read || item.kind == CapturedItem::Kind::View) ? capture.Blob(item.bytes) : Bytes{};
                        if (headerAddress && item.kind != CapturedItem::Kind::Bind && !item.physical && item.address == headerAddress && item.size == 32 && bytes && bytes->size() == 32)
                        {
                            std::memcpy(extra.header.data(), bytes->data(), 32);
                            extra.headerFound = true;
                            continue;
                        }
                        bool surface = false;
                        for (unsigned i = 0; i < 5 && !surface; ++i)
                            if (targets[i] && item.kind != CapturedItem::Kind::Bind && !item.physical && bytes && item.size <= 256 && item.address <= targets[i] + 0x18ULL && item.address + item.size >= targets[i] + 0x28ULL)
                            {
                                std::memcpy(extra.surface[i].data(), bytes->data() + (targets[i] + 0x18 - item.address), 12);
                                extra.surfaceFound[i] = true;
                                surface               = true;
                            }
                        if (surface)
                            continue;
                        // The capture's stand-in for resource stamps: what the draw read of memory outside the device state.
                        if (item.address >= device && item.address < device + kShadowBytes + 0x100)
                            continue;
                        const std::uint64_t head[4] = { std::uint64_t(item.kind), item.address, item.size, std::uint64_t(item.physical) };
                        Append(content, head, sizeof(head));
                        Append(content, &item.bytes, sizeof(item.bytes));
                        if (item.kind == CapturedItem::Kind::Bind)
                        {
                            Append(content, &item.resultHash, sizeof(item.resultHash));
                            Append(content, &item.resultPresent, 1);
                        }
                    }
                    for (unsigned i = 0; i < 5; ++i)
                        if (targets[i])
                        {
                            ++out.surfaceNeeded;
                            out.surfaceMissing += !extra.surfaceFound[i];
                        }
                    in.content     = fc::HashBytes(content);
                    in.answerBegin = std::uint32_t(out.answers.size());
                    for (const auto& item : draw.items)
                        if (item.kind == CapturedItem::Kind::Resolved)
                        {
                            Answer a;
                            a.fetch          = item.fetch;
                            a.frameTextureId = item.present ? item.answer.frameTextureId : 0;
                            a.present        = item.present;
                            a.miss           = std::uint8_t(item.miss);
                            std::uint64_t h  = 2;
                            for (const auto w : item.fetch)
                                h = Mix(h, w);
                            a.hash = h;
                            out.answers.push_back(a);
                        }
                    in.answerCount = std::uint32_t(out.answers.size()) - in.answerBegin;
                    in.chainStart  = first;
                    // The setters' events: the owned cells that differ from the previous chain draw's shadow.
                    OwnedMask     changed = 0;
                    std::uint32_t words   = 0;
                    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
                    {
                        if (!(kHostCells & OwnedCellBit(cell)))
                            continue;
                        const auto def = OwnedCellDefOf(cell);
                        for (unsigned i = 0; i < def.count; ++i)
                            if (first || std::memcmp(copy + def.ranges[i].begin, previous + def.ranges[i].begin, def.ranges[i].size) != 0)
                            {
                                changed |= OwnedCellBit(cell);
                                if (!first)
                                    for (std::size_t w = 0; w < def.ranges[i].size; w += 4)
                                        words += std::memcmp(copy + def.ranges[i].begin + w, previous + def.ranges[i].begin + w, std::min<std::size_t>(4, def.ranges[i].size - w)) != 0;
                            }
                    }
                    in.changed      = changed;
                    in.changedWords = words;
                    if (!first)
                    {
                        HitDeltaMasks masks{ be64(copy), be64(copy + 8) };
                        masks               = NormalizeHitDeltaMasks(masks);
                        in.guestDirtyGroups = std::uint32_t(HitDeltaGroups(masks));
                        for (std::size_t g = 0; g < kHitDeltaVertexGroups + kHitDeltaPixelGroups; ++g)
                        {
                            const bool differs = std::memcmp(copy + kConstBegin + g * 64, previous + kConstBegin + g * 64, 64) != 0;
                            in.trueDirtyGroups += differs;
                            const bool marked = g < 64 ? (masks.vertex >> (63 - g)) & 1 : (masks.pixel >> (63 - (g - 64))) & 1;
                            in.missedGroups += differs && !marked;
                        }
                    }
                    first    = false;
                    previous = copy;
                }
                out.draws.push_back(in);
                out.extras.push_back(extra);
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Clocks
// ---------------------------------------------------------------------------------------------

double TscNanosecondsPerTick()
{
    unsigned   aux;
    const auto c0 = std::chrono::steady_clock::now();
    const auto t0 = __rdtscp(&aux);
    while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(300))
    {
    }
    const auto c1 = std::chrono::steady_clock::now();
    const auto t1 = __rdtscp(&aux);
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count()) / double(t1 - t0);
}

struct TimedSample
{
    float tsc = 0, steady = 0;
};

volatile std::uint32_t touchSink = 0;

void Touch(const std::uint8_t* p)
{
    std::uint32_t sum = 0;
    for (std::size_t offset = 0; offset < kShadowBytes; offset += 64)
        sum += p[offset];
    touchSink = touchSink + sum;
}

// One pass over every draw with a shadow, in capture order. The setters' events and the warm touch of the shadow
// are outside the timed region; only the derive of an in-scope draw is timed.
template <unsigned Parts>
void Pass(Prepared& prep, const std::vector<std::uint8_t>& scope, HostBinding& host, Ring& ring, double tscNs, std::vector<TimedSample>* timed, std::vector<std::uint32_t>* sizes)
{
    host.Reset();
    ring.Reset();
    for (std::size_t g = 0; g < prep.draws.size(); ++g)
    {
        const auto& in = prep.draws[g];
        if (!in.hasShadow)
            continue;
        if (in.chainStart)
            host.Reset();
        for (auto bits = in.changed; bits; bits &= bits - 1)
            host.Set(unsigned(std::countr_zero(bits)), in.shadow, prep.stamps);
        const auto* answers = prep.answers.data() + in.answerBegin;
        if (scope[g])
        {
            Touch(in.shadow);
            const auto c0 = std::chrono::steady_clock::now();
            _mm_lfence();
            const auto t0 = __rdtsc();
            _mm_lfence();
            const auto size = Derive<Parts>(in, prep.extras[g], answers, host, ring);
            unsigned   aux;
            const auto t1 = __rdtscp(&aux);
            _mm_lfence();
            const auto c1 = std::chrono::steady_clock::now();
            if (timed)
                (*timed)[g] = { float(double(t1 - t0) * tscNs), float(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count()) };
            if (sizes)
                (*sizes)[g] = size;
        }
        else
            Derive<Parts>(in, prep.extras[g], answers, host, ring);
        ring.consumed.store(ring.produced, std::memory_order_release);
    }
}

} // namespace

TEST_CASE("draw_packet_derive_bench", "[.][renderer-research][draw-packet-bench][timeout-900]")
{
    rerevved::tests::ScopedLogging logging;
    const auto                     capturePath = environment("REREVVED_FRAME_CAPTURE"), packPath = environment("REREVVED_BLACK_PACK"), out = environment("REREVVED_BENCH_OUT");
    if (capturePath.empty() || packPath.empty())
        SKIP("Set REREVVED_FRAME_CAPTURE and REREVVED_BLACK_PACK; REREVVED_BENCH_OUT names the report folder; REREVVED_BENCH_REPS (15) and REREVVED_PACKET_REPS (25) set the replays and derive passes; REREVVED_BENCH_WARM (2) the warm-up frames of each set");
    const auto reps       = environmentCount("REREVVED_BENCH_REPS", 15, 3, 200);
    const auto packetReps = environmentCount("REREVVED_PACKET_REPS", 25, 3, 400);
    const auto warm       = environmentCount("REREVVED_BENCH_WARM", 2, 1, 15);
    Loaded     loaded;
    load(capturePath, packPath, loaded);

    std::ostringstream report;
    report << std::format("draw packet derive bench: {}; {} replays per phase, {} derive passes per variant, the first {} frames of each set are warm-up\n", loaded.identity, reps, packetReps, warm);

    // The draws, prepared once.
    Prepared prep;
    Prepare(loaded.files, prep);
    const auto n = prep.draws.size();
    report << std::format("capture draws {} ({} with a 0x3500-byte device shadow view); by hook:", n, prep.withShadow);
    for (std::size_t h = 0; h < kNativeDrawHookCount; ++h)
        report << std::format(" hook{}={}/{}", h, prep.hooksWithShadow[h], prep.hooks[h]);
    report << "\n";

    // Replays: two untimed, then the stored lookup's answers, then timed and profiled reps.
    (void)replay(loaded, false, false);
    (void)replay(loaded, false, false);
    const auto identityRun = replay(loaded, false, true);
    REQUIRE(identityRun.samples.size() == n);
    REQUIRE(identityRun.answers.size() == n);
    std::vector<Run> timing, profiled;
    for (std::size_t i = 0; i < reps; ++i)
        timing.push_back(replay(loaded, false, false));
    for (std::size_t i = 0; i < reps; ++i)
        profiled.push_back(replay(loaded, true, false));
    for (const auto* runs : { &timing, &profiled })
        for (const auto& run : *runs)
        {
            REQUIRE(run.samples.size() == n);
            for (std::size_t g = 0; g < n; g += 97)
                REQUIRE((run.samples[g].set == prep.draws[g].set && run.samples[g].frame == prep.draws[g].frame && run.samples[g].draw == prep.draws[g].draw));
        }

    // The scope: bound indexed scene draws the stored path served, in the steady frames.
    std::vector<std::uint8_t>                       scope(n, 0);
    std::size_t                                     scoped = 0, sceneIndexed = 0, sceneIndexedSteady = 0;
    std::array<std::size_t, kDrawProfileClassCount> classCounts{};
    for (std::size_t g = 0; g < n; ++g)
    {
        const auto& d   = prep.draws[g];
        const auto  cls = identityRun.samples[g].cls;
        if (d.scene && d.hasShadow)
        {
            ++sceneIndexed;
            sceneIndexedSteady += d.frame >= warm;
        }
        if (d.frame >= warm)
            ++classCounts[std::size_t(cls)];
        if (d.scene && d.hasShadow && d.frame >= warm && cls == DrawProfileClass::SceneHit)
        {
            scope[g] = 1;
            ++scoped;
        }
    }
    report << std::format("scene indexed draws with a shadow {} (steady frames {}); in scope (steady frames, class scene_hit): {}\nsteady-frame draws by class:", sceneIndexed, sceneIndexedSteady, scoped);
    for (std::size_t c = 0; c < kDrawProfileClassCount; ++c)
        report << std::format(" {}={}", kDrawProfileClassNames[c], classCounts[c]);
    report << "\n";
    REQUIRE(scoped > 100);

    // (1) The stored-draw fast path as the replay exercises it: per-position median over the timed replays.
    {
        std::vector<double> medians, pooled, means;
        for (std::size_t g = 0; g < n; ++g)
            if (scope[g])
            {
                std::vector<double> across;
                double              sum = 0;
                for (const auto& run : timing)
                {
                    across.push_back(double(run.samples[g].nanoseconds));
                    pooled.push_back(double(run.samples[g].nanoseconds));
                    sum += double(run.samples[g].nanoseconds);
                }
                medians.push_back(summarize(across).median);
                means.push_back(sum / double(timing.size()));
            }
        report << "\n(1) stored-draw fast path as the replay exercises it (ServeRepeat through the families; one steady_clock pair per draw; replay-excluded registry time removed)\n";
        report << line("per-draw median across replays", summarize(medians));
        report << line("per-draw mean across replays", summarize(means));
        report << line("pooled samples", summarize(pooled));
        // Stages from the profiled replays (every draw the sampled root; the marks add clock reads).
        report << "(1) phases, profiled replays (per-draw median across replays, then median / p90 over the in-scope draws; marks add about 8 clock reads per draw)\n";
        const std::array<std::size_t, 5> validate{ std::size_t(DrawProfileStage::ServeKey), std::size_t(DrawProfileStage::ServeRecord), std::size_t(DrawProfileStage::ServeChecks), std::size_t(DrawProfileStage::ServeSlots), std::size_t(DrawProfileStage::Serve) };
        std::vector<double>              validateSum, profiledTotal, validateNoServe;
        for (std::size_t stage = 0; stage < kDrawProfileStageCount; ++stage)
        {
            std::vector<double> perDraw;
            for (std::size_t g = 0; g < n; ++g)
                if (scope[g])
                {
                    std::vector<double> across;
                    for (const auto& run : profiled)
                        across.push_back(double(run.samples[g].stages[stage]));
                    perDraw.push_back(summarize(across).median);
                }
            const auto s = summarize(perDraw);
            if (s.mean > 1)
                report << line(std::format("stage {}", kDrawProfileStageNames[stage]).c_str(), s);
        }
        for (std::size_t g = 0; g < n; ++g)
            if (scope[g])
            {
                std::vector<double> sumAcross, noServe, totalAcross;
                for (const auto& run : profiled)
                {
                    double s = 0, t = 0;
                    for (const auto stage : validate)
                        s += double(run.samples[g].stages[stage]);
                    sumAcross.push_back(s);
                    noServe.push_back(s - double(run.samples[g].stages[std::size_t(DrawProfileStage::Serve)]));
                    for (std::size_t stage = 0; stage < kDrawProfileStageCount; ++stage)
                        t += double(run.samples[g].stages[stage]);
                    totalAcross.push_back(t);
                }
                validateSum.push_back(summarize(sumAcross).median);
                validateNoServe.push_back(summarize(noServe).median);
                profiledTotal.push_back(summarize(totalAcross).median);
            }
        report << line("serve_key+record+checks+slots+serve", summarize(validateSum));
        report << line("serve_key+record+checks+slots (no serve)", summarize(validateNoServe));
        report << line("all stages, profiled root", summarize(profiledTotal));
    }

    // (2) The packet derive.
    const double tscNs = TscNanosecondsPerTick();
    report << std::format("\n(2) packet derive (rdtsc, {:.4f} ns per tick; steady_clock figures in brackets use the same clock as (1) and a {} ns tick)\n", tscNs, 1e9 * double(std::chrono::steady_clock::period::num) / double(std::chrono::steady_clock::period::den));
    {
        // Clock floors.
        std::vector<double> floorTsc, floorSteady;
        for (int i = 0; i < 20000; ++i)
        {
            const auto c0 = std::chrono::steady_clock::now();
            _mm_lfence();
            const auto t0 = __rdtsc();
            _mm_lfence();
            unsigned   aux;
            const auto t1 = __rdtscp(&aux);
            _mm_lfence();
            const auto c1 = std::chrono::steady_clock::now();
            floorTsc.push_back(double(t1 - t0) * tscNs);
            floorSteady.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count()));
        }
        report << line("floor, empty region (rdtsc pair)", summarize(floorTsc));
        report << line("floor, empty region (steady_clock pair)", summarize(floorSteady));
    }
    HostBinding                host;
    Ring                       ring;
    std::vector<std::uint32_t> sizes(n, 0);

    // Verification pass first: a full packet per draw, decoded and checked against the captured shadow.
    struct Verdict
    {
        bool                           keyOk = false, reconOk = false, answersOk = false;
        fc::BlobId                     identity;
        std::array<bool, kRegionCount> bad{};
        std::uint32_t                  expectedAnswers = 0, foundAnswers = 0;
    };

    std::vector<Verdict> verdicts(n);
    {
        host.Reset();
        ring.Reset();
        Recorder recorder;
        for (std::size_t g = 0; g < n; ++g)
        {
            const auto& in = prep.draws[g];
            if (!in.hasShadow)
                continue;
            if (in.chainStart)
            {
                host.Reset();
                recorder.Reset();
            }
            for (auto bits = in.changed; bits; bits &= bits - 1)
                host.Set(unsigned(std::countr_zero(bits)), in.shadow, prep.stamps);
            const auto* answers = prep.answers.data() + in.answerBegin;
            const auto  pos     = ring.produced % kRingBytes + kMaxPacket > kRingBytes ? 0 : ring.produced % kRingBytes;
            const auto  size    = Derive<kPartAll>(in, prep.extras[g], answers, host, ring);
            REQUIRE(size > 0);
            sizes[g]           = size;
            const auto decoded = DecodeAndCheck(ring.data.get() + pos, in, prep.extras[g], answers, recorder);
            auto&      v       = verdicts[g];
            v.bad              = decoded.bad;
            v.reconOk          = !decoded.any;
            for (std::uint32_t i = 0; i < in.answerCount; ++i)
                v.expectedAnswers += answers[i].present;
            v.foundAnswers = recorder.answersFound;
            // The stored key, as the packet's carried words reproduce it: scalars, lookup words, masked header.
            std::array<std::uint8_t, 24 + 24 + 32> keyBytes{};
            const std::uint32_t                    scalars[6] = { in.caller, in.args[0], in.args[1], in.args[2], in.args[3], in.args[4] };
            std::memcpy(keyBytes.data(), scalars, 24);
            constexpr std::size_t lookup[6] = { 0x3198, 0x3194, 0x2E2C, 0x3094, 0x778, 0x77C };
            for (std::size_t i = 0; i < 6; ++i)
                std::memcpy(keyBytes.data() + 24 + i * 4, recorder.shadow.data() + lookup[i], 4);
            std::memcpy(keyBytes.data() + 48, recorder.header.data(), 4);
            std::memcpy(keyBytes.data() + 48 + 24, recorder.header.data() + 24, 8);
            const auto& stored = identityRun.answers[g];
            v.keyOk            = stored.Keyed() && stored.hash == XXH3_64bits(keyBytes.data(), keyBytes.size());
            // The identity: what the recorder holds of the draw, plus the capture's content ids.
            std::vector<std::uint8_t> id = recorder.carried;
            Append(id, &in.caller, 4);
            Append(id, in.args.data(), 20);
            Append(id, &in.content, sizeof(in.content));
            v.identity = fc::HashBytes(id);
            ring.consumed.store(ring.produced, std::memory_order_release);
        }
    }

    // Timed variants, cumulative: head and ring only, then + owned delta, + float delta, + live words, + checks.
    struct Variant
    {
        const char*                           name;
        unsigned                              parts;
        std::vector<std::vector<TimedSample>> reps;
    };

    std::vector<Variant> variants{ { "head+ring append", 0, {} }, { "+ owned delta", kPartOwned, {} }, { "+ float delta", kPartOwned | kPartFloat, {} }, { "+ live words", kPartOwned | kPartFloat | kPartLive, {} }, { "+ checks (full packet)", kPartAll, {} } };
    for (auto& variant : variants)
    {
        const auto run = [&](std::vector<TimedSample>* timed)
        {
            switch (variant.parts)
            {
                case 0:
                    Pass<0>(prep, scope, host, ring, tscNs, timed, nullptr);
                    break;
                case kPartOwned:
                    Pass<kPartOwned>(prep, scope, host, ring, tscNs, timed, nullptr);
                    break;
                case kPartOwned | kPartFloat:
                    Pass<kPartOwned | kPartFloat>(prep, scope, host, ring, tscNs, timed, nullptr);
                    break;
                case kPartOwned | kPartFloat | kPartLive:
                    Pass<kPartOwned | kPartFloat | kPartLive>(prep, scope, host, ring, tscNs, timed, nullptr);
                    break;
                default:
                    Pass<kPartAll>(prep, scope, host, ring, tscNs, timed, nullptr);
                    break;
            }
        };
        run(nullptr);
        run(nullptr);
        for (std::size_t r = 0; r < packetReps; ++r)
        {
            std::vector<TimedSample> samples(n);
            run(&samples);
            variant.reps.push_back(std::move(samples));
        }
    }
    double              previousMedian = 0, previousSteady = 0;
    std::vector<double> fullPooled, fullMeans;
    for (const auto& variant : variants)
    {
        std::vector<double> medians, steady, pooled, means;
        for (std::size_t g = 0; g < n; ++g)
            if (scope[g])
            {
                std::vector<double> across, acrossSteady;
                double              sum = 0;
                for (const auto& rep : variant.reps)
                {
                    across.push_back(rep[g].tsc);
                    acrossSteady.push_back(rep[g].steady);
                    pooled.push_back(rep[g].tsc);
                    sum += rep[g].tsc;
                }
                medians.push_back(summarize(across).median);
                steady.push_back(summarize(acrossSteady).median);
                means.push_back(sum / double(variant.reps.size()));
            }
        const auto sm = summarize(medians), ss = summarize(steady);
        report << line(variant.name, sm) << std::format("{:<44} (steady_clock) median {:>9.1f} p90 {:>9.1f}; step over previous variant: rdtsc {:+.1f}, steady {:+.1f} ns\n", "", ss.median, ss.p90, sm.median - previousMedian, ss.median - previousSteady);
        previousMedian = sm.median;
        previousSteady = ss.median;
        if (variant.parts == kPartAll)
        {
            fullPooled = pooled;
            fullMeans  = means;
        }
    }
    report << line("full packet, pooled passes (rdtsc)", summarize(fullPooled));
    report << line("full packet, per-draw mean over passes", summarize(fullMeans));

    // Packet bytes.
    {
        std::vector<double> bytes;
        for (std::size_t g = 0; g < n; ++g)
            if (scope[g])
                bytes.push_back(double(sizes[g]));
        report << line("bytes per packet (delta chain)", summarize(bytes), "bytes");
        report << std::format("full-state packet for comparison: head {} + owned {} + floats {} + live words, constants and the checks; the chain-start packet of a set is that size\n", kHeadBytes, std::size_t(kOwnedPackedBytes), kHitDeltaImageBytes);
    }

    // (3) Equivalence.
    report << "\n(3) equivalence over the in-scope draws\n";
    {
        std::size_t                           keyOk = 0, reconOk = 0, answersOk = 0, identityOk = 0, all = 0;
        std::array<std::size_t, kRegionCount> regionBad{};
        std::size_t                           surfaceFlagged = 0, headerFlagged = 0, notKeyed = 0;
        // Identity -> digest over every scene indexed draw that built, in any frame.
        std::unordered_map<fc::BlobId, std::pair<std::uint64_t, bool>, fc::BlobIdHash> identityDigest;
        std::unordered_map<fc::BlobId, std::size_t, fc::BlobIdHash>                    identityCount;
        std::size_t                                                                    conflictDraws = 0;
        for (std::size_t g = 0; g < n; ++g)
        {
            const auto& d = prep.draws[g];
            if (!d.scene || !d.hasShadow || !d.built)
                continue;
            auto& slot = identityDigest[verdicts[g].identity];
            if (identityCount[verdicts[g].identity]++ == 0)
                slot = { d.digest, false };
            else if (slot.first != d.digest)
                slot.second = true;
        }
        std::unordered_map<std::uint64_t, std::unordered_map<fc::BlobId, std::size_t, fc::BlobIdHash>> serialIdentities;
        for (std::size_t g = 0; g < n; ++g)
        {
            if (!scope[g])
                continue;
            const auto& v = verdicts[g];
            ++all;
            const bool answersGood  = v.foundAnswers >= v.expectedAnswers && !v.bad[kRegionAnswers];
            const bool identityGood = !identityDigest[v.identity].second;
            keyOk += v.keyOk;
            notKeyed += !identityRun.answers[g].Keyed();
            reconOk += v.reconOk;
            answersOk += answersGood;
            identityOk += identityGood;
            conflictDraws += !identityGood;
            for (unsigned r = 0; r < kRegionCount; ++r)
                regionBad[r] += v.bad[r];
            surfaceFlagged += std::ranges::any_of(prep.extras[g].surfaceFound, [](bool b)
                                                  {
                                                      return !b;
                                                  });
            headerFlagged += !prep.extras[g].headerFound;
            if (identityRun.answers[g].serial)
                ++serialIdentities[identityRun.answers[g].serial][v.identity];
        }
        const auto pct = [&](std::size_t x)
        {
            return all ? 100.0 * double(x) / double(all) : 0.0;
        };
        report << std::format("draws in scope {}\n", all);
        report << std::format("  packet reproduces the stored lookup key (scalars, shader/declaration/index/stream-0 words, masked header; XXH3 equals the replay's answer.hash): {} ({:.2f}%); lookups not keyed: {}\n", keyOk, pct(keyOk), notKeyed);
        report << std::format("  decoded packet chain equals the captured words it carries (every owned cell, floats, live regions, in-use fetch): {} ({:.2f}%)\n", reconOk, pct(reconOk));
        for (unsigned r = 0; r < kRegionCount; ++r)
            if (regionBad[r])
                report << std::format("      region differs: {} in {} draws\n", kRegionNames[r], regionBad[r]);
        report << std::format("  resolved answers carried for every captured present answer: {} ({:.2f}%)\n", answersOk, pct(answersOk));
        report << std::format("  packet identity (decoded state + capture content ids) maps to one recipe digest: {} ({:.2f}%); draws sharing an identity with a different digest: {}\n", identityOk, pct(identityOk), conflictDraws);
        std::size_t groups = 0, repeated = 0;
        for (const auto& [identity, count] : identityCount)
        {
            ++groups;
            repeated += count > 1 ? count : 0;
        }
        std::unordered_map<std::uint64_t, int> digests;
        for (std::size_t g = 0; g < n; ++g)
            if (prep.draws[g].scene && prep.draws[g].hasShadow && prep.draws[g].built)
                digests[prep.draws[g].digest] = 1;
        report << std::format("      the check has teeth for: identities {} (of which shared by more than one draw: {} draws), distinct recipe digests {}\n", groups, repeated, digests.size());
        std::size_t serials = 0, finer = 0, extra = 0;
        for (const auto& [serial, ids] : serialIdentities)
        {
            ++serials;
            finer += ids.size() > 1;
            extra += ids.size() - 1;
        }
        report << std::format("  stored entries (serials) serving in-scope draws: {}; entries whose draws carry more than one packet identity: {} ({} extra identities): the packet is finer than the entry's read set\n", serials, finer, extra);
        report << std::format("  capture coverage: draws without the index header view {}; draws with a target word whose surface-object words were not in the capture {} (the packet carries zeros for them; of {} non-null target words, {} unfound over all draws)\n", headerFlagged, surfaceFlagged, prep.surfaceNeeded, prep.surfaceMissing);
        std::size_t expectedTotal = 0, foundTotal = 0, drawsWithAnswers = 0;
        for (std::size_t g = 0; g < n; ++g)
            if (scope[g])
            {
                expectedTotal += verdicts[g].expectedAnswers;
                foundTotal += verdicts[g].foundAnswers;
                drawsWithAnswers += verdicts[g].expectedAnswers > 0;
            }
        report << std::format("  resolved answers per in-scope draw: captured present {} in {} draws, matched to in-use slots {}\n", expectedTotal, drawsWithAnswers, foundTotal);
    }

    // Owned state changes versus the previous draw.
    report << "\nowned-state changes of the in-scope draws\n";
    {
        std::size_t         count = 0, pipelineChain = 0, pipelineScene = 0, anyChain = 0, anyScene = 0;
        constexpr OwnedMask pipelineCells = []
        {
            OwnedMask m = 0;
            for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
            {
                const auto group = OwnedCellDefOf(cell).group;
                if (group == OwnedGroup::Targets || group == OwnedGroup::VertexShader || group == OwnedGroup::PixelShader || group == OwnedGroup::Declaration || group == OwnedGroup::RenderState)
                    m |= OwnedCellBit(cell);
            }
            return m;
        }();
        const DrawIn*       previousScope = nullptr;
        std::vector<double> words, vertexGroups, pixelGroups, guestGroups, trueGroups, cellsChanged;
        std::size_t         vertexAny = 0, pixelAny = 0, fullCopies = 0, missed = 0, missedDraws = 0, firstSkipped = 0;
        for (std::size_t g = 0; g < n; ++g)
        {
            if (!scope[g])
                continue;
            const auto& d = prep.draws[g];
            if (d.chainStart || !previousScope)
            {
                ++firstSkipped;
                previousScope = &d;
                continue;
            }
            ++count;
            const auto mask = d.changed;
            anyChain += mask != 0;
            pipelineChain += (mask & pipelineCells) != 0;
            OwnedMask versus = 0;
            for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
            {
                if (!(kHostCells & OwnedCellBit(cell)))
                    continue;
                const auto def = OwnedCellDefOf(cell);
                for (unsigned i = 0; i < def.count; ++i)
                    if (std::memcmp(d.shadow + def.ranges[i].begin, previousScope->shadow + def.ranges[i].begin, def.ranges[i].size) != 0)
                        versus |= OwnedCellBit(cell);
            }
            anyScene += versus != 0;
            pipelineScene += (versus & pipelineCells) != 0;
            words.push_back(double(d.changedWords));
            cellsChanged.push_back(double(std::popcount(mask)));
            HitDeltaMasks masks{ be64(d.shadow), be64(d.shadow + 8) };
            masks = NormalizeHitDeltaMasks(masks);
            vertexAny += masks.vertex != 0;
            pixelAny += masks.pixel != 0;
            vertexGroups.push_back(double(std::popcount(masks.vertex)));
            pixelGroups.push_back(double(std::popcount(masks.pixel)));
            guestGroups.push_back(double(d.guestDirtyGroups));
            trueGroups.push_back(double(d.trueDirtyGroups));
            fullCopies += d.guestDirtyGroups > kHitDeltaMaxGroups;
            missed += d.missedGroups;
            missedDraws += d.missedGroups != 0;
            previousScope = &d;
        }
        const auto frac = [&](std::size_t x)
        {
            return count ? 100.0 * double(x) / double(count) : 0.0;
        };
        report << std::format("draws compared with the previous chain draw {} (first draw of a set skipped: {})\n", count, firstSkipped);
        report << std::format("  any owned cell changed: chain {:.1f}% (previous draw of any family) | previous scene draw {:.1f}%\n", frac(anyChain), frac(anyScene));
        report << std::format("  pipeline-affecting (targets, shaders, declaration, render-state registers): chain {:.1f}% | previous scene draw {:.1f}%\n", frac(pipelineChain), frac(pipelineScene));
        for (std::size_t grp = 0; grp < kOwnedGroupCount; ++grp)
        {
            // Per group: the number of draws in which any cell of the group changed.
            std::size_t   c1 = 0, c2 = 0;
            const DrawIn* prev = nullptr;
            for (std::size_t g = 0; g < n; ++g)
            {
                if (!scope[g])
                    continue;
                const auto& d = prep.draws[g];
                if (d.chainStart || !prev)
                {
                    prev = &d;
                    continue;
                }
                bool a = false, b = false;
                for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
                {
                    if (std::size_t(OwnedCellDefOf(cell).group) != grp)
                        continue;
                    a |= (d.changed & OwnedCellBit(cell)) != 0;
                    const auto def = OwnedCellDefOf(cell);
                    for (unsigned i = 0; i < def.count; ++i)
                        b |= std::memcmp(d.shadow + def.ranges[i].begin, prev->shadow + def.ranges[i].begin, def.ranges[i].size) != 0;
                }
                c1 += a;
                c2 += b;
                prev = &d;
            }
            report << std::format("  group {:<14} chain {:>5.1f}% | previous scene draw {:>5.1f}%{}\n", kOwnedGroupNames[grp], frac(c1), frac(c2), (grp == std::size_t(OwnedGroup::Viewport) || grp == std::size_t(OwnedGroup::Scissor)) ? " (viewport and scissor are read live, not host-kept; the previous-scene column is the real change rate)" : "");
        }
        report << line("changed owned words per draw (chain)", summarize(words), "words");
        report << line("changed owned cells per draw (chain)", summarize(cellsChanged), "cells");
        report << std::format("  float constants by range: vertex groups dirty in {:.1f}% of draws, pixel groups in {:.1f}%; delta sent as a full copy (more than {} of 120 groups) in {:.1f}%\n", frac(vertexAny), frac(pixelAny), kHitDeltaMaxGroups, frac(fullCopies));
        report << line("guest-dirty float groups per draw (of 120)", summarize(guestGroups), "groups");
        report << line("  of which vertex (of 64)", summarize(vertexGroups), "groups");
        report << line("  of which pixel (of 56)", summarize(pixelGroups), "groups");
        report << line("groups whose bytes truly differ from the previous chain draw", summarize(trueGroups), "groups");
        report << std::format("  groups that differ from the previous chain draw without a guest dirty bit: {} groups in {} draws\n", missed, missedDraws);
    }

    report << R"(
limits
- The capture has no setter stream. Host-kept state is the owned cells of owned_state.h (the viewport and scissor cells excluded: read live),
  updated before each timed derive from the differences between consecutive captured shadows (each draw with a shadow, any family, in
  capture order, the chain restarting at the start of a set). Real setter traffic is not represented and not charged.
- Surface-object words, resource stamps, the epochs, and the resolved-texture query are simulated: surface words come from the capture when
  it holds a read of them (see coverage above), else zeros; stamps are atomics, one per distinct resource word; the shader epoch and the
  scene input epoch are the process's real atomics, constant here; resolved answers are the capture's recorded answers, located by the
  slot's fetch words. The live query's side effects (alias binds, flush) are not represented.
- The live-word set is the design's list, not a measured read set; a word the build reads that the list lacks cannot show up as a failure
  unless it separates two draws of equal packet identity and different recipe digest.
- The packet stores no vertex, index or texture data; the capture's content ids stand in for the stamps that would identify them.
- Fetch slots in use are the bound texture stages (stage n -> fetch slot n) and bound streams (stream s -> vertex fetch pair 95-s).
- Per-draw replay of (1) builds a full recipe (copy and patch) that the live lane leaves to the worker, and leaves out the lane's consume,
  ledger, tail and post. (1) and (2) each time one draw with one clock pair; the warm touch of the device shadow precedes both.
- One capture: a battle view of about 1,200 draws per frame, from a single set; not a map view.
- Nothing here is a frame time.
)";

    std::cout << report.str();
    if (!out.empty())
    {
        std::filesystem::create_directories(out);
        std::ofstream(std::filesystem::path(out) / "packet-derive-bench.txt", std::ios::binary) << report.str();
    }
    SetSceneCorpusDrawMemo(true, 0);
}

#endif
