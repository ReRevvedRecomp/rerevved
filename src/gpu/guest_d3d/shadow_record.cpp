#include "shadow_record.h"

#include <bit>
#include <cstring>
#include <format>

namespace rerevved::gpu::guest_d3d
{

static_assert(std::endian::native == std::endian::little);

namespace
{

std::uint64_t loadBigEndian64(const std::uint8_t* at) noexcept
{
    std::uint64_t value;
    std::memcpy(&value, at, sizeof(value));
    return std::byteswap(value);
}

std::uint32_t loadBigEndian32(const std::uint8_t* at) noexcept
{
    std::uint32_t value;
    std::memcpy(&value, at, sizeof(value));
    return std::byteswap(value);
}

class SegmentWriter
{
public:
    SegmentWriter(ShadowRecord& record, ShadowView shadow) noexcept
    : record_(record)
    , shadow_(shadow)
    {
    }

    void Add(std::size_t begin, std::size_t end, bool selected) noexcept
    {
        if (open_ && begin == end_)
            end_ = end;
        else
        {
            Flush();
            begin_ = begin;
            end_   = end;
            open_  = true;
        }
        if (selected)
            record_.selectedBytes += static_cast<std::uint32_t>(end - begin);
    }

    void Flush() noexcept
    {
        if (!open_)
            return;
        open_               = false;
        auto*      at       = record_.storage.data() + record_.used;
        const auto offset16 = static_cast<std::uint16_t>(begin_);
        const auto length16 = static_cast<std::uint16_t>(end_ - begin_);
        std::memcpy(at, &offset16, sizeof(offset16));
        std::memcpy(at + 2, &length16, sizeof(length16));
        std::memcpy(at + kShadowRecordSegmentHeader, shadow_.data() + begin_, end_ - begin_);
        record_.used += static_cast<std::uint32_t>(kShadowRecordSegmentHeader + end_ - begin_);
    }

private:
    ShadowRecord& record_;
    ShadowView    shadow_;
    std::size_t   begin_ = 0, end_ = 0;
    bool          open_ = false;
};

} // namespace

void BuildShadowRecord(ShadowView shadow, bool keyframe, ShadowRecord& out)
{
    if (out.storage.size() < kShadowRecordCapacity)
        out.storage.resize(kShadowRecordCapacity);
    out.keyframe      = keyframe;
    out.used          = 0;
    out.selectedBytes = 0;
    SegmentWriter writer(out, shadow);
    if (keyframe)
    {
        writer.Add(0, kShadowBytes, false);
        writer.Flush();
        return;
    }
    const auto vertexDirty = loadBigEndian64(shadow.data() + kShadowRecordVertexDirty);
    const auto pixelDirty  = loadBigEndian64(shadow.data() + kShadowRecordPixelDirty);
    const auto fetchDirty  = loadBigEndian64(shadow.data() + kShadowRecordFetchDirty);
    const auto constDirty  = loadBigEndian64(shadow.data() + kShadowRecordConstDirty);
    writer.Add(0, kShadowRecordHeadEnd, false);
    for (std::size_t slot = 0; slot < kShadowRecordFetchSlots; ++slot)
        if (fetchDirty >> (kShadowRecordFetchSlots - 1 - slot) & 1)
            writer.Add(kShadowRecordFetchBegin + slot * kShadowRecordFetchSlotBytes, kShadowRecordFetchBegin + (slot + 1) * kShadowRecordFetchSlotBytes, true);
    for (std::size_t group = 0; group < kShadowRecordVertexGroups; ++group)
        if (vertexDirty >> (63 - group) & 1)
            writer.Add(kShadowRecordVertexBegin + group * kShadowRecordFloatGroupBytes, kShadowRecordVertexBegin + (group + 1) * kShadowRecordFloatGroupBytes, true);
    for (std::size_t group = 0; group < kShadowRecordPixelGroups; ++group)
        if (pixelDirty >> (63 - group) & 1)
            writer.Add(kShadowRecordPixelBegin + group * kShadowRecordFloatGroupBytes, kShadowRecordPixelBegin + (group + 1) * kShadowRecordFloatGroupBytes, true);
    writer.Add(kShadowRecordPixelEnd, kShadowRecordBoolIntBegin, false);
    if (constDirty >> kShadowRecordBoolIntDirtyBit & 1)
        writer.Add(kShadowRecordBoolIntBegin, kShadowRecordBoolIntEnd, true);
    for (std::size_t plane = 0; plane < kShadowRecordClipPlanes; ++plane)
        if (constDirty >> (kShadowRecordClipFirstDirtyBit - plane) & 1)
            writer.Add(kShadowRecordClipBegin + plane * kShadowRecordClipPlaneBytes, kShadowRecordClipBegin + (plane + 1) * kShadowRecordClipPlaneBytes, true);
    writer.Add(kShadowRecordRegisterBegin, kShadowBytes, false);
    writer.Flush();
}

bool ApplyShadowRecord(const ShadowRecord& record, ShadowStorage running) noexcept
{
    if (record.used > record.storage.size())
        return false;
    const auto* bytes = record.storage.data();
    std::size_t at    = 0;
    while (at < record.used)
    {
        if (record.used - at < kShadowRecordSegmentHeader)
            return false;
        std::uint16_t offset, length;
        std::memcpy(&offset, bytes + at, sizeof(offset));
        std::memcpy(&length, bytes + at + 2, sizeof(length));
        at += kShadowRecordSegmentHeader;
        if (std::size_t{ offset } + length > kShadowBytes || record.used - at < length)
            return false;
        std::memcpy(running.data() + offset, bytes + at, length);
        at += length;
    }
    return true;
}

std::size_t CompareShadow(ShadowView running, ShadowView shadow, ShadowMismatch& out) noexcept
{
    out = {};
    // Skip the five dirty qwords when comparing shadows.
    constexpr std::size_t kBegin = 0x28;
    if (std::memcmp(running.data() + kBegin, shadow.data() + kBegin, kShadowBytes - kBegin) == 0)
        return 0;
    for (std::size_t offset = kBegin; offset < kShadowBytes; offset += 4)
    {
        const auto have = loadBigEndian32(running.data() + offset);
        const auto want = loadBigEndian32(shadow.data() + offset);
        if (have == want)
            continue;
        ++out.words;
        ++out.area[static_cast<std::size_t>(ShadowAreaOf(offset))];
        if (out.firstCount < out.first.size())
            out.first[out.firstCount++] = { static_cast<std::uint32_t>(offset), have, want };
    }
    return out.words;
}

std::string DescribeShadowCause(const ShadowCause& cause)
{
    if (cause.None())
        return "none";
    std::string text;
    const auto  add = [&](bool on, const char* name)
    {
        if (!on)
            return;
        if (!text.empty())
            text += '+';
        text += name;
    };
    add(cause.afterClear, "after_clear");
    add(cause.afterResolve, "after_resolve");
    add(cause.shaderChanged, "shader_changed");
    return text;
}

void ShadowRecordStats::NoteRecord(bool keyframe, std::size_t bytes, std::size_t selected) noexcept
{
    records_.fetch_add(1, std::memory_order_relaxed);
    if (keyframe)
        keyframes_.fetch_add(1, std::memory_order_relaxed);
    recordBytes_.fetch_add(bytes, std::memory_order_relaxed);
    selectedBytes_.fetch_add(selected, std::memory_order_relaxed);
}

void ShadowRecordStats::NoteCapture(std::uint64_t nanoseconds) noexcept
{
    captureNanoseconds_.fetch_add(nanoseconds, std::memory_order_relaxed);
    captureSamples_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowRecordStats::NoteVerified() noexcept
{
    verified_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowRecordStats::NoteMismatch(const ShadowMismatch& mismatch, const ShadowCause& cause) noexcept
{
    mismatchRecords_.fetch_add(1, std::memory_order_relaxed);
    mismatchWords_.fetch_add(mismatch.words, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        if (mismatch.area[i])
            areaWords_[i].fetch_add(mismatch.area[i], std::memory_order_relaxed);
    if (cause.afterClear)
        afterClear_.fetch_add(1, std::memory_order_relaxed);
    if (cause.afterResolve)
        afterResolve_.fetch_add(1, std::memory_order_relaxed);
    if (cause.shaderChanged)
        shaderChanged_.fetch_add(1, std::memory_order_relaxed);
    if (cause.None())
        none_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowRecordStats::NoteUnreadable() noexcept
{
    unreadable_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowRecordStats::NoteEviction() noexcept
{
    evictions_.fetch_add(1, std::memory_order_relaxed);
}

ShadowRecordCounts ShadowRecordStats::Snapshot() const noexcept
{
    ShadowRecordCounts counts;
    counts.records            = records_.load(std::memory_order_relaxed);
    counts.keyframes          = keyframes_.load(std::memory_order_relaxed);
    counts.recordBytes        = recordBytes_.load(std::memory_order_relaxed);
    counts.selectedBytes      = selectedBytes_.load(std::memory_order_relaxed);
    counts.captureNanoseconds = captureNanoseconds_.load(std::memory_order_relaxed);
    counts.captureSamples     = captureSamples_.load(std::memory_order_relaxed);
    counts.verified           = verified_.load(std::memory_order_relaxed);
    counts.mismatchRecords    = mismatchRecords_.load(std::memory_order_relaxed);
    counts.mismatchWords      = mismatchWords_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        counts.areaWords[i] = areaWords_[i].load(std::memory_order_relaxed);
    counts.afterClear    = afterClear_.load(std::memory_order_relaxed);
    counts.afterResolve  = afterResolve_.load(std::memory_order_relaxed);
    counts.shaderChanged = shaderChanged_.load(std::memory_order_relaxed);
    counts.none          = none_.load(std::memory_order_relaxed);
    counts.unreadable    = unreadable_.load(std::memory_order_relaxed);
    counts.evictions     = evictions_.load(std::memory_order_relaxed);
    return counts;
}

std::string FormatShadowRecordCounts(const ShadowRecordCounts& counts)
{
    auto text = std::format("records={} keyframes={} record_bytes={} selected_bytes={} capture_ns={} capture_samples={} verified={} mismatch_records={} mismatch_words={}",
                            counts.records,
                            counts.keyframes,
                            counts.recordBytes,
                            counts.selectedBytes,
                            counts.captureNanoseconds,
                            counts.captureSamples,
                            counts.verified,
                            counts.mismatchRecords,
                            counts.mismatchWords);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        text += std::format(" words_{}={}", kShadowAreaNames[i], counts.areaWords[i]);
    text += std::format(" after_clear={} after_resolve={} shader_changed={} none={} unreadable={} evictions={}", counts.afterClear, counts.afterResolve, counts.shaderChanged, counts.none, counts.unreadable, counts.evictions);
    return text;
}

void ShadowWorkerStats::NotePosted(bool keyframe) noexcept
{
    posted_.fetch_add(1, std::memory_order_relaxed);
    if (keyframe)
        keyframes_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteDropped() noexcept
{
    dropped_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteSkipped() noexcept
{
    skipped_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteOutOfSequence() noexcept
{
    outOfSequence_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteEviction() noexcept
{
    evictions_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteVerified() noexcept
{
    verified_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteMismatch(const ShadowMismatch& mismatch) noexcept
{
    mismatchRecords_.fetch_add(1, std::memory_order_relaxed);
    mismatchWords_.fetch_add(mismatch.words, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        if (mismatch.area[i])
            areaWords_[i].fetch_add(mismatch.area[i], std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteIdentified(bool keySame, ShadowEntry entry) noexcept
{
    identified_.fetch_add(1, std::memory_order_relaxed);
    (keySame ? keySame_ : keyDiff_).fetch_add(1, std::memory_order_relaxed);
    // The entries of two different keys are not compared, but a lookup that did not run is told.
    switch (entry)
    {
        case ShadowEntry::Same:
            if (keySame)
                entrySame_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ShadowEntry::Moved:
            if (keySame)
                entryMoved_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ShadowEntry::Diff:
            if (keySame)
                entryDiff_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ShadowEntry::Busy:
            busy_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ShadowEntry::Unavailable:
            unavailable_.fetch_add(1, std::memory_order_relaxed);
            break;
    }
}

void ShadowWorkerStats::NoteIdentifySkipped() noexcept
{
    identifySkipped_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteDeferred() noexcept
{
    deferred_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteAux(std::uint64_t depth) noexcept
{
    auxPosted_.fetch_add(1, std::memory_order_relaxed);
    auto seen = auxMaxDepth_.load(std::memory_order_relaxed);
    while (seen < depth && !auxMaxDepth_.compare_exchange_weak(seen, depth, std::memory_order_relaxed))
    {
    }
}

void ShadowWorkerStats::NoteNoHeader() noexcept
{
    noHeader_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteGuestTime(std::uint64_t buildNanoseconds, std::uint64_t postNanoseconds) noexcept
{
    guestBuildNanoseconds_.fetch_add(buildNanoseconds, std::memory_order_relaxed);
    guestBuildSamples_.fetch_add(1, std::memory_order_relaxed);
    guestPostNanoseconds_.fetch_add(postNanoseconds, std::memory_order_relaxed);
    guestPostSamples_.fetch_add(1, std::memory_order_relaxed);
}

void ShadowWorkerStats::NoteWorkerTime(std::uint64_t nanoseconds) noexcept
{
    workerNanoseconds_.fetch_add(nanoseconds, std::memory_order_relaxed);
    workerSamples_.fetch_add(1, std::memory_order_relaxed);
}

ShadowWorkerCounts ShadowWorkerStats::Snapshot() const noexcept
{
    ShadowWorkerCounts counts;
    counts.posted          = posted_.load(std::memory_order_relaxed);
    counts.dropped         = dropped_.load(std::memory_order_relaxed);
    counts.keyframes       = keyframes_.load(std::memory_order_relaxed);
    counts.skipped         = skipped_.load(std::memory_order_relaxed);
    counts.outOfSequence   = outOfSequence_.load(std::memory_order_relaxed);
    counts.evictions       = evictions_.load(std::memory_order_relaxed);
    counts.verified        = verified_.load(std::memory_order_relaxed);
    counts.mismatchRecords = mismatchRecords_.load(std::memory_order_relaxed);
    counts.mismatchWords   = mismatchWords_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        counts.areaWords[i] = areaWords_[i].load(std::memory_order_relaxed);
    counts.identified            = identified_.load(std::memory_order_relaxed);
    counts.keySame               = keySame_.load(std::memory_order_relaxed);
    counts.keyDiff               = keyDiff_.load(std::memory_order_relaxed);
    counts.entrySame             = entrySame_.load(std::memory_order_relaxed);
    counts.entryDiff             = entryDiff_.load(std::memory_order_relaxed);
    counts.entryMoved            = entryMoved_.load(std::memory_order_relaxed);
    counts.noHeader              = noHeader_.load(std::memory_order_relaxed);
    counts.busy                  = busy_.load(std::memory_order_relaxed);
    counts.unavailable           = unavailable_.load(std::memory_order_relaxed);
    counts.identifySkipped       = identifySkipped_.load(std::memory_order_relaxed);
    counts.deferred              = deferred_.load(std::memory_order_relaxed);
    counts.auxPosted             = auxPosted_.load(std::memory_order_relaxed);
    counts.auxMaxDepth           = auxMaxDepth_.load(std::memory_order_relaxed);
    counts.guestBuildNanoseconds = guestBuildNanoseconds_.load(std::memory_order_relaxed);
    counts.guestBuildSamples     = guestBuildSamples_.load(std::memory_order_relaxed);
    counts.guestPostNanoseconds  = guestPostNanoseconds_.load(std::memory_order_relaxed);
    counts.guestPostSamples      = guestPostSamples_.load(std::memory_order_relaxed);
    counts.workerNanoseconds     = workerNanoseconds_.load(std::memory_order_relaxed);
    counts.workerSamples         = workerSamples_.load(std::memory_order_relaxed);
    return counts;
}

std::string FormatShadowWorkerCounts(const ShadowWorkerCounts& counts)
{
    auto text = std::format("posted={} dropped={} keyframes={} skipped={} out_of_sequence={} evictions={} verified={} mismatch_records={} mismatch_words={}",
                            counts.posted,
                            counts.dropped,
                            counts.keyframes,
                            counts.skipped,
                            counts.outOfSequence,
                            counts.evictions,
                            counts.verified,
                            counts.mismatchRecords,
                            counts.mismatchWords);
    for (std::size_t i = 0; i < kShadowAreaCount; ++i)
        text += std::format(" words_{}={}", kShadowAreaNames[i], counts.areaWords[i]);
    text += std::format(" identified={} key_same={} key_diff={} entry_same={} entry_diff={} entry_moved={} no_header={} busy={} unavailable={} identify_skipped={} deferred={} aux_posted={} aux_max_depth={} guest_build_ns={} guest_build_samples={} guest_post_ns={} guest_post_samples={} worker_ns={} worker_samples={}",
                        counts.identified,
                        counts.keySame,
                        counts.keyDiff,
                        counts.entrySame,
                        counts.entryDiff,
                        counts.entryMoved,
                        counts.noHeader,
                        counts.busy,
                        counts.unavailable,
                        counts.identifySkipped,
                        counts.deferred,
                        counts.auxPosted,
                        counts.auxMaxDepth,
                        counts.guestBuildNanoseconds,
                        counts.guestBuildSamples,
                        counts.guestPostNanoseconds,
                        counts.guestPostSamples,
                        counts.workerNanoseconds,
                        counts.workerSamples);
    return text;
}

} // namespace rerevved::gpu::guest_d3d
