#pragma once

#include "hit_constant_delta.h"
#include "shadow_reads.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// The device shadow as a record: the dirty qwords and head, G+0x2580..0x277F, the register block and everything
// after it are copied on every record; the other groups are copied when their dirty bit is set. The five dirty
// qwords are big-endian, bit n counted from the least significant bit; bit 63-g names float group g and bit 31-s fetch slot s.
inline constexpr std::size_t kShadowRecordVertexDirty = 0x00, kShadowRecordPixelDirty = 0x08, kShadowRecordFetchDirty = 0x18, kShadowRecordConstDirty = 0x20;
inline constexpr std::size_t kShadowRecordHeadEnd = 0x480;

inline constexpr std::size_t kShadowRecordFetchBegin = 0x480, kShadowRecordFetchSlotBytes = 24, kShadowRecordFetchSlots = 32;
inline constexpr std::size_t kShadowRecordFloatGroupBytes = kHitDeltaGroupBytes, kShadowRecordVertexGroups = kHitDeltaVertexGroups, kShadowRecordPixelGroups = kHitDeltaPixelGroups;
inline constexpr std::size_t kShadowRecordVertexBegin = 0x780;
inline constexpr std::size_t kShadowRecordPixelBegin  = kShadowRecordVertexBegin + kShadowRecordVertexGroups * kShadowRecordFloatGroupBytes;
// Pixel dirty bits past group 55 select nothing; the bytes they would name are always copied.
inline constexpr std::size_t kShadowRecordPixelEnd     = kShadowRecordPixelBegin + kShadowRecordPixelGroups * kShadowRecordFloatGroupBytes;
inline constexpr std::size_t kShadowRecordBoolIntBegin = 0x2780;
inline constexpr std::size_t kShadowRecordBoolIntEnd   = 0x2820;
inline constexpr std::size_t kShadowRecordClipBegin = kShadowRecordBoolIntEnd, kShadowRecordClipPlaneBytes = 16, kShadowRecordClipPlanes = 6;
inline constexpr std::size_t kShadowRecordRegisterBegin = kShadowRecordClipBegin + kShadowRecordClipPlanes * kShadowRecordClipPlaneBytes;
inline constexpr std::size_t kShadowRecordRegisterEnd = 0x2A70, kShadowRecordMidEnd = 0x3090, kShadowRecordBindingsEnd = 0x3200;
inline constexpr std::size_t kShadowRecordBoolIntDirtyBit = 56, kShadowRecordClipFirstDirtyBit = 54;

static_assert(kShadowRecordFetchBegin + kShadowRecordFetchSlots * kShadowRecordFetchSlotBytes == kShadowRecordVertexBegin);
static_assert(kShadowRecordVertexBegin == kShadowFloatBegin && kShadowRecordPixelEnd == kShadowFloatEnd && kShadowRecordPixelEnd < kShadowRecordBoolIntBegin && kShadowRecordRegisterBegin == 0x2880);
static_assert(kShadowRecordClipBegin == kShadowClipBegin && kShadowRecordFloatGroupBytes == 64 && kShadowRecordVertexGroups == 64);
static_assert(kShadowRecordBindingsEnd < kShadowBytes);

enum class ShadowArea : std::uint8_t
{
    Head,        // 0x28..0x47F
    Fetch,       // 0x480..0x77F
    VertexFloat, // 0x780..0x177F
    PixelFloat,  // 0x1780..0x277F, of which 0x2580..0x277F is always copied
    BoolInt,     // 0x2780..0x281F
    Clip,        // 0x2820..0x287F
    Registers,   // 0x2880..0x2A6F
    Mid,         // 0x2A70..0x308F
    Bindings,    // 0x3090..0x31FF
    Tail,        // 0x3200..0x34FF
};
inline constexpr std::size_t kShadowAreaCount = static_cast<std::size_t>(ShadowArea::Tail) + 1;

inline constexpr std::array<const char*, kShadowAreaCount> kShadowAreaNames{
    "head",
    "fetch",
    "vs_float",
    "ps_float",
    "bool_int",
    "clip",
    "registers",
    "mid",
    "bindings",
    "tail",
};

// The dirty qwords at 0x00..0x27 count as Head.
constexpr ShadowArea ShadowAreaOf(std::size_t offset) noexcept
{
    if (offset < kShadowRecordFetchBegin)
        return ShadowArea::Head;
    if (offset < kShadowRecordVertexBegin)
        return ShadowArea::Fetch;
    if (offset < kShadowRecordPixelBegin)
        return ShadowArea::VertexFloat;
    if (offset < kShadowRecordBoolIntBegin)
        return ShadowArea::PixelFloat;
    if (offset < kShadowRecordBoolIntEnd)
        return ShadowArea::BoolInt;
    if (offset < kShadowRecordRegisterBegin)
        return ShadowArea::Clip;
    if (offset < kShadowRecordRegisterEnd)
        return ShadowArea::Registers;
    if (offset < kShadowRecordMidEnd)
        return ShadowArea::Mid;
    if (offset < kShadowRecordBindingsEnd)
        return ShadowArea::Bindings;
    return ShadowArea::Tail;
}

using ShadowView    = std::span<const std::uint8_t, kShadowBytes>;
using ShadowStorage = std::span<std::uint8_t, kShadowBytes>;

// Conservative segment bound before adjacent ranges merge.
inline constexpr std::size_t kShadowRecordMaxSegments   = 1 + kShadowRecordFetchSlots + kShadowRecordVertexGroups + kShadowRecordPixelGroups + 1 + 1 + kShadowRecordClipPlanes + 1;
inline constexpr std::size_t kShadowRecordSegmentHeader = 4;
inline constexpr std::size_t kShadowRecordCapacity      = kShadowBytes + kShadowRecordMaxSegments * kShadowRecordSegmentHeader;

// Self-contained bytes: segments of a 16-bit shadow offset, a 16-bit length and the
// bytes themselves, in ascending offset order, adjacent ones merged.
struct ShadowRecord
{
    bool                      keyframe      = false;
    std::uint32_t             used          = 0;
    std::uint32_t             selectedBytes = 0;
    std::vector<std::uint8_t> storage;
};

// A keyframe holds the whole shadow. Otherwise the record holds the always-copied areas and the groups the
// shadow's own dirty qwords select.
void BuildShadowRecord(ShadowView shadow, bool keyframe, ShadowRecord& out);

// False, with `running` partly written up to the bad segment, when the record is malformed.
bool ApplyShadowRecord(const ShadowRecord& record, ShadowStorage running) noexcept;

struct ShadowMismatchWord
{
    std::uint32_t offset  = 0;
    std::uint32_t running = 0, shadow = 0;
};

inline constexpr std::size_t kShadowMismatchWords = 8;

struct ShadowMismatch
{
    std::size_t                                          words = 0;
    std::array<std::size_t, kShadowAreaCount>            area{};
    std::array<ShadowMismatchWord, kShadowMismatchWords> first{};
    std::size_t                                          firstCount = 0;
};

std::size_t CompareShadow(ShadowView running, ShadowView shadow, ShadowMismatch& out) noexcept;

struct ShadowCause
{
    bool afterClear = false, afterResolve = false, shaderChanged = false;

    constexpr bool None() const noexcept
    {
        return !afterClear && !afterResolve && !shaderChanged;
    }
};

std::string DescribeShadowCause(const ShadowCause& cause);

struct ShadowRecordCounts
{
    std::uint64_t                               records = 0, keyframes = 0, recordBytes = 0, selectedBytes = 0;
    std::uint64_t                               captureNanoseconds = 0, captureSamples = 0;
    std::uint64_t                               verified = 0, mismatchRecords = 0, mismatchWords = 0;
    std::array<std::uint64_t, kShadowAreaCount> areaWords{};
    std::uint64_t                               afterClear = 0, afterResolve = 0, shaderChanged = 0, none = 0;
    std::uint64_t                               unreadable = 0, evictions = 0;
};

class ShadowRecordStats
{
public:
    void NoteRecord(bool keyframe, std::size_t bytes, std::size_t selected) noexcept;
    void NoteCapture(std::uint64_t nanoseconds) noexcept;
    void NoteVerified() noexcept;
    void NoteMismatch(const ShadowMismatch& mismatch, const ShadowCause& cause) noexcept;
    void NoteUnreadable() noexcept;
    void NoteEviction() noexcept;

    ShadowRecordCounts Snapshot() const noexcept;

private:
    std::atomic<std::uint64_t>                               records_{ 0 }, keyframes_{ 0 }, recordBytes_{ 0 }, selectedBytes_{ 0 };
    std::atomic<std::uint64_t>                               captureNanoseconds_{ 0 }, captureSamples_{ 0 };
    std::atomic<std::uint64_t>                               verified_{ 0 }, mismatchRecords_{ 0 }, mismatchWords_{ 0 };
    std::array<std::atomic<std::uint64_t>, kShadowAreaCount> areaWords_{};
    std::atomic<std::uint64_t>                               afterClear_{ 0 }, afterResolve_{ 0 }, shaderChanged_{ 0 }, none_{ 0 };
    std::atomic<std::uint64_t>                               unreadable_{ 0 }, evictions_{ 0 };
};

std::string FormatShadowRecordCounts(const ShadowRecordCounts& counts);

struct ShadowWorkerCounts
{
    std::uint64_t                               posted = 0, dropped = 0, keyframes = 0, skipped = 0, outOfSequence = 0, evictions = 0;
    std::uint64_t                               verified = 0, mismatchRecords = 0, mismatchWords = 0;
    std::array<std::uint64_t, kShadowAreaCount> areaWords{};
    std::uint64_t                               identified = 0, keySame = 0, keyDiff = 0, entrySame = 0, entryDiff = 0, entryMoved = 0;
    std::uint64_t                               noHeader = 0, busy = 0, unavailable = 0, identifySkipped = 0, deferred = 0;
    std::uint64_t                               auxPosted = 0, auxMaxDepth = 0;
    std::uint64_t                               guestBuildNanoseconds = 0, guestBuildSamples = 0, guestPostNanoseconds = 0, guestPostSamples = 0;
    std::uint64_t                               workerNanoseconds = 0, workerSamples = 0;
};

enum class ShadowEntry : std::uint8_t
{
    Same,
    Moved,
    Diff,
    Busy,
    Unavailable,
};

class ShadowWorkerStats
{
public:
    void NotePosted(bool keyframe) noexcept;
    void NoteDropped() noexcept;
    void NoteSkipped() noexcept;
    void NoteOutOfSequence() noexcept;
    void NoteEviction() noexcept;
    void NoteVerified() noexcept;
    void NoteMismatch(const ShadowMismatch& mismatch) noexcept;
    void NoteIdentified(bool keySame, ShadowEntry entry) noexcept;
    void NoteIdentifySkipped() noexcept;
    void NoteDeferred() noexcept;
    void NoteAux(std::uint64_t depth) noexcept;
    void NoteNoHeader() noexcept;
    void NoteGuestTime(std::uint64_t buildNanoseconds, std::uint64_t postNanoseconds) noexcept;
    void NoteWorkerTime(std::uint64_t nanoseconds) noexcept;

    ShadowWorkerCounts Snapshot() const noexcept;

private:
    std::atomic<std::uint64_t>                               posted_{ 0 }, dropped_{ 0 }, keyframes_{ 0 }, skipped_{ 0 }, outOfSequence_{ 0 }, evictions_{ 0 };
    std::atomic<std::uint64_t>                               verified_{ 0 }, mismatchRecords_{ 0 }, mismatchWords_{ 0 };
    std::array<std::atomic<std::uint64_t>, kShadowAreaCount> areaWords_{};
    std::atomic<std::uint64_t>                               identified_{ 0 }, keySame_{ 0 }, keyDiff_{ 0 }, entrySame_{ 0 }, entryDiff_{ 0 }, entryMoved_{ 0 };
    std::atomic<std::uint64_t>                               noHeader_{ 0 }, busy_{ 0 }, unavailable_{ 0 }, identifySkipped_{ 0 }, deferred_{ 0 };
    std::atomic<std::uint64_t>                               auxPosted_{ 0 }, auxMaxDepth_{ 0 };
    std::atomic<std::uint64_t>                               guestBuildNanoseconds_{ 0 }, guestBuildSamples_{ 0 }, guestPostNanoseconds_{ 0 }, guestPostSamples_{ 0 };
    std::atomic<std::uint64_t>                               workerNanoseconds_{ 0 }, workerSamples_{ 0 };
};

std::string FormatShadowWorkerCounts(const ShadowWorkerCounts& counts);

} // namespace rerevved::gpu::guest_d3d
