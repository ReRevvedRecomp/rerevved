#include "gpu/guest_d3d/drain_census.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <utility>

namespace rerevved::gpu::guest_d3d
{

std::atomic<bool> drainCensusOn{ false };

namespace
{

using Counter = std::atomic<std::uint64_t>;

constexpr std::size_t  kTextureSlots = 32, kStreamSlots = 16, kUnboundEntries = 1024;
constexpr std::uint8_t kNoFamily = 0xFF;

// The worker's jobs posted in the high 40 bits and posted and not finished in the low 24, so one
// load reads both. Never reset: a sequencer finishes every job it took before it is destroyed.
constexpr unsigned      kPostedShift     = 24;
constexpr std::uint64_t kOutstandingMask = (std::uint64_t(1) << kPostedShift) - 1;
// The worker's timed jobs in the high 24 bits and their nanoseconds in the low 40, per window.
constexpr unsigned      kJobShift           = 40;
constexpr std::uint64_t kJobNanosecondsMask = (std::uint64_t(1) << kJobShift) - 1;

// A binding slot or unbound entry: the header in the low word and, in the high word, the low 32
// bits of the draw sequence at its bind (or unbind), published together.
using Packed = std::atomic<std::uint64_t>;

struct Census
{
    // Taken by every event that is not a draw and by the take; a draw only tries it.
    std::mutex                                                       mutex;
    DrainCensusWindow                                                window;
    std::uint64_t                                                    eventDraws = 0, eventRecords = 0, eventPosted = 0, postedTaken = 0;
    std::int64_t                                                     openLocks = 0;
    Counter                                                          worker{ 0 }, workerJobs{ 0 }, drawSequence{ 0 }, recordSequence{ 0 }, resolveDraws{ 0 }, swapDraws{ 0 }, runMissed{ 0 };
    std::array<Counter, kDrainCensusRecordCount>                     records;
    std::atomic<bool>                                                inLock{ false };
    std::atomic<std::uintptr_t>                                      drawThread{ 0 };
    std::atomic<std::uint8_t>                                        lastFamily{ kNoFamily };
    std::array<Counter, kDrainCensusFamilyCount>                     draws, inLockWindow;
    std::array<std::atomic<std::uintptr_t>, kDrainCensusThreadSlots> threadTags;
    std::array<Counter, kDrainCensusThreadSlots>                     drawsByThread;
    Counter                                                          drawThreadOverflow{ 0 }, drawThreadChanges{ 0 };
    std::array<Packed, kTextureSlots>                                textures;
    std::array<Packed, kStreamSlots>                                 streams;
    Packed                                                           indices{ 0 };
    std::array<Packed, kUnboundEntries>                              unbound;
};

constinit Census census;

constexpr std::size_t kReleaseDepth = 16;

struct ReleaseSamples
{
    std::array<DrainCensusSample, kReleaseDepth> samples;
    std::uint32_t                                depth;
};

thread_local ReleaseSamples releases;

std::uintptr_t threadTag() noexcept
{
    thread_local char tag = 0;
    return reinterpret_cast<std::uintptr_t>(&tag);
}

std::uint64_t pack(std::uint32_t header, std::uint64_t draws) noexcept
{
    return (std::uint64_t(std::uint32_t(draws)) << 32) | header;
}

std::size_t unboundIndex(std::uint32_t header) noexcept
{
    return (header * 2654435761U) >> 22;
}

static_assert(kUnboundEntries == (std::size_t(1) << 10));

DrainCensusBinding classify(std::uint32_t header) noexcept
{
    const auto draws = std::uint32_t(census.drawSequence.load(std::memory_order_relaxed));
    bool       bound = false, drawn = false;
    const auto check = [&](const Packed& slot)
    {
        const auto value = slot.load(std::memory_order_relaxed);
        if (std::uint32_t(value) != header)
            return;
        bound = true;
        drawn |= draws != std::uint32_t(value >> 32);
    };
    for (const auto& slot : census.textures)
        check(slot);
    for (const auto& slot : census.streams)
        check(slot);
    check(census.indices);
    if (bound)
        return drawn ? DrainCensusBinding::BoundDrawn : DrainCensusBinding::BoundIdle;
    const auto entry = census.unbound[unboundIndex(header)].load(std::memory_order_relaxed);
    const auto swap  = std::uint32_t(census.swapDraws.load(std::memory_order_relaxed));
    if (header && std::uint32_t(entry) == header && std::int32_t(std::uint32_t(entry >> 32) - swap) > 0)
        return DrainCensusBinding::UnboundNamed;
    return DrainCensusBinding::Unnamed;
}

DrainCensusSample sampleNow() noexcept
{
    const auto        word = census.worker.load(std::memory_order_acquire);
    DrainCensusSample sample;
    sample.jobs    = word & kOutstandingMask;
    sample.posted  = word >> kPostedShift;
    sample.draws   = census.drawSequence.load(std::memory_order_relaxed);
    sample.records = census.recordSequence.load(std::memory_order_relaxed);
    sample.other   = census.drawThread.load(std::memory_order_relaxed) != threadTag();
    return sample;
}

// Counts against watermarks that never move back, so of two events that saw the same draws the first filed keeps them.
void file(DrainCensusClass cls, const DrainCensusSample& sample) noexcept
{
    const auto sinceEvent   = sample.draws > census.eventDraws ? sample.draws - census.eventDraws : 0;
    const auto records      = sample.records > census.eventRecords ? sample.records - census.eventRecords : 0;
    const auto postedSince  = sample.posted > census.eventPosted ? sample.posted - census.eventPosted : 0;
    census.eventDraws       = std::max(census.eventDraws, sample.draws);
    census.eventRecords     = std::max(census.eventRecords, sample.records);
    census.eventPosted      = std::max(census.eventPosted, sample.posted);
    const auto pending      = std::min(sample.jobs, postedSince);
    const auto resolvedAt   = census.resolveDraws.load(std::memory_order_relaxed);
    const auto sinceResolve = sample.draws > resolvedAt ? sample.draws - resolvedAt : 0;
    auto&      bucket       = census.window.classes[std::size_t(cls)][sample.other ? 1 : 0];
    ++bucket.events;
    bucket.jobsSum += sample.jobs;
    bucket.jobsMax = std::max(bucket.jobsMax, sample.jobs);
    bucket.pendingSum += pending;
    bucket.pendingMax = std::max(bucket.pendingMax, pending);
    bucket.heldSum += std::max(sinceEvent + records, pending);
    bucket.readerOnlySum += sinceEvent > postedSince ? sinceEvent - postedSince : 0;
    bucket.sinceEvent += sinceEvent;
    bucket.recordsSinceEvent += records;
    bucket.sinceResolve += sinceResolve;
}

void retire(std::int64_t count) noexcept
{
    const auto retired = std::min(census.openLocks, count);
    census.openLocks -= retired;
    census.window.retiredLocks += std::uint64_t(retired);
    census.inLock.store(census.openLocks > 0, std::memory_order_relaxed);
}

std::uint64_t take(Counter& counter) noexcept
{
    return counter.exchange(0, std::memory_order_relaxed);
}

} // namespace

void EnableDrainCensus(bool on) noexcept
{
    drainCensusOn.store(false, std::memory_order_relaxed);
    {
        std::lock_guard lock(census.mutex);
        census.window       = {};
        census.eventDraws   = 0;
        census.eventRecords = 0;
        census.eventPosted = census.postedTaken = census.worker.load(std::memory_order_relaxed) >> kPostedShift;
        census.openLocks                        = 0;
    }
    for (auto* counter : { &census.workerJobs, &census.drawSequence, &census.recordSequence, &census.resolveDraws, &census.swapDraws, &census.runMissed, &census.drawThreadOverflow, &census.drawThreadChanges })
        counter->store(0, std::memory_order_relaxed);
    for (auto& counter : census.records)
        counter.store(0, std::memory_order_relaxed);
    for (auto* counters : { &census.draws, &census.inLockWindow })
        for (auto& counter : *counters)
            counter.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kDrainCensusThreadSlots; ++i)
    {
        census.threadTags[i].store(0, std::memory_order_relaxed);
        census.drawsByThread[i].store(0, std::memory_order_relaxed);
    }
    census.inLock.store(false, std::memory_order_relaxed);
    census.drawThread.store(0, std::memory_order_relaxed);
    census.lastFamily.store(kNoFamily, std::memory_order_relaxed);
    for (auto& slot : census.textures)
        slot.store(0, std::memory_order_relaxed);
    for (auto& slot : census.streams)
        slot.store(0, std::memory_order_relaxed);
    census.indices.store(0, std::memory_order_relaxed);
    for (auto& entry : census.unbound)
        entry.store(0, std::memory_order_relaxed);
    drainCensusOn.store(on, std::memory_order_relaxed);
}

DrainCensusSample SampleDrainCensus() noexcept
{
    return sampleNow();
}

void NoteDrainCensusEventOn(DrainCensusClass cls) noexcept
{
    // Before the mutex, which another event may hold while the worker drains.
    const auto      sample = sampleNow();
    std::lock_guard lock(census.mutex);
    file(cls, sample);
}

void BeginDrainCensusRelease() noexcept
{
    const auto sample = sampleNow();
    auto&      held   = releases;
    if (held.depth < kReleaseDepth)
        held.samples[held.depth] = sample;
    ++held.depth;
    std::lock_guard lock(census.mutex);
    ++census.window.releaseCalls;
}

void EndDrainCensusRelease(bool destroyed) noexcept
{
    auto& held = releases;
    // None at its entry: the census turned on inside the release.
    if (!held.depth)
        return;
    --held.depth;
    if (!destroyed)
        return;
    // Past the stack's depth the destroy is sampled at its return.
    const auto      sample = held.depth < kReleaseDepth ? held.samples[held.depth] : sampleNow();
    std::lock_guard lock(census.mutex);
    file(DrainCensusClass::Destroy, sample);
}

void CountDrainCensusRecord(DrainCensusRecord record) noexcept
{
    census.records[std::size_t(record)].fetch_add(1, std::memory_order_relaxed);
    census.recordSequence.fetch_add(1, std::memory_order_relaxed);
}

void CountDrainCensusPost() noexcept
{
    census.worker.fetch_add((std::uint64_t(1) << kPostedShift) | 1, std::memory_order_release);
}

void CountDrainCensusFinish() noexcept
{
    census.worker.fetch_sub(1, std::memory_order_release);
}

void CountDrainCensusJob(std::uint64_t nanoseconds) noexcept
{
    census.workerJobs.fetch_add((std::uint64_t(1) << kJobShift) | std::min(nanoseconds, kJobNanosecondsMask), std::memory_order_relaxed);
}

void CountDrainCensusDraw(DrainCensusFamily family) noexcept
{
    const auto self    = threadTag();
    const bool changed = census.drawThread.load(std::memory_order_relaxed) != self;
    if (changed)
        census.drawThread.store(self, std::memory_order_relaxed);
    const auto index    = std::size_t(family);
    const auto previous = census.lastFamily.exchange(std::uint8_t(index), std::memory_order_relaxed);
    // Filed before this draw counts, so the run's own draw is not one issued before its event. A
    // draw never waits: with the mutex held elsewhere the event is counted as missed instead.
    if (family != DrainCensusFamily::IndexedBuffer && (previous == std::uint8_t(DrainCensusFamily::IndexedBuffer) || previous == kNoFamily))
    {
        const auto       sample = sampleNow();
        std::unique_lock lock(census.mutex, std::try_to_lock);
        if (lock.owns_lock())
            file(DrainCensusClass::Run, sample);
        else
            census.runMissed.fetch_add(1, std::memory_order_relaxed);
    }
    census.drawSequence.fetch_add(1, std::memory_order_relaxed);
    census.draws[index].fetch_add(1, std::memory_order_relaxed);
    if (census.inLock.load(std::memory_order_relaxed))
        census.inLockWindow[index].fetch_add(1, std::memory_order_relaxed);
    if (changed)
        census.drawThreadChanges.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t slot = 0; slot < kDrainCensusThreadSlots; ++slot)
    {
        auto tag = census.threadTags[slot].load(std::memory_order_relaxed);
        if (!tag && census.threadTags[slot].compare_exchange_strong(tag, self, std::memory_order_relaxed))
            tag = self;
        if (tag == self)
        {
            census.drawsByThread[slot].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    census.drawThreadOverflow.fetch_add(1, std::memory_order_relaxed);
}

void NoteDrainCensusBind(GuestResourceKind kind, std::uint32_t slot, std::uint32_t header) noexcept
{
    Packed* bound = nullptr;
    switch (kind)
    {
        case GuestResourceKind::Texture:
            bound = slot < kTextureSlots ? &census.textures[slot] : nullptr;
            break;
        case GuestResourceKind::VertexBuffer:
            bound = slot < kStreamSlots ? &census.streams[slot] : nullptr;
            break;
        case GuestResourceKind::IndexBuffer:
            bound = &census.indices;
            break;
        default:
            break;
    }
    if (!bound)
        return;
    const auto draws = census.drawSequence.load(std::memory_order_relaxed);
    const auto old   = bound->load(std::memory_order_relaxed);
    if (std::uint32_t(old) == header)
        return;
    bound->store(pack(header, draws), std::memory_order_relaxed);
    // The old header was bound across a draw: a later lock of it names a draw since this swap.
    if (const auto oldHeader = std::uint32_t(old); oldHeader && std::uint32_t(draws) != std::uint32_t(old >> 32))
        census.unbound[unboundIndex(oldHeader)].store(pack(oldHeader, draws), std::memory_order_relaxed);
}

void NoteDrainCensusRegister(const DrainCensusSample& entry, bool overlapping) noexcept
{
    std::lock_guard lock(census.mutex);
    if (overlapping)
        file(DrainCensusClass::Register, entry);
    else
        ++census.window.registerDisjoint;
}

void NoteDrainCensusNotice(bool exact) noexcept
{
    const auto      sample = sampleNow();
    std::lock_guard lock(census.mutex);
    if (exact)
        ++census.window.noticeOther;
    else
        file(DrainCensusClass::NoticeLb, sample);
}

void NoteDrainCensusLocked(std::uint32_t header) noexcept
{
    const auto      binding = classify(header);
    std::lock_guard lock(census.mutex);
    ++census.openLocks;
    census.inLock.store(true, std::memory_order_relaxed);
    ++census.window.bindings[0][std::size_t(binding)];
}

void NoteDrainCensusUnlocked(std::uint32_t header, bool closed) noexcept
{
    const auto      binding = classify(header);
    std::lock_guard lock(census.mutex);
    if (closed && census.openLocks > 0)
    {
        --census.openLocks;
        census.inLock.store(census.openLocks > 0, std::memory_order_relaxed);
    }
    ++census.window.bindings[1][std::size_t(binding)];
}

void RetireDrainCensusLocks(std::uint32_t count) noexcept
{
    std::lock_guard lock(census.mutex);
    retire(count);
}

void ClearDrainCensusLocks() noexcept
{
    std::lock_guard lock(census.mutex);
    retire(census.openLocks);
}

void NoteDrainCensusResolve() noexcept
{
    census.resolveDraws.store(census.drawSequence.load(std::memory_order_relaxed), std::memory_order_relaxed);
    CountDrainCensusRecord(DrainCensusRecord::Resolve);
}

void NoteDrainCensusSwap() noexcept
{
    census.swapDraws.store(census.drawSequence.load(std::memory_order_relaxed), std::memory_order_relaxed);
    CountDrainCensusRecord(DrainCensusRecord::Swap);
}

DrainCensusWindow TakeDrainCensus() noexcept
{
    std::lock_guard lock(census.mutex);
    auto            taken = std::exchange(census.window, {});
    // Draw counters move without the mutex: a draw racing the take lands in this window or the next.
    for (std::size_t i = 0; i < kDrainCensusFamilyCount; ++i)
    {
        taken.draws[i]        = take(census.draws[i]);
        taken.inLockWindow[i] = take(census.inLockWindow[i]);
    }
    for (std::size_t i = 0; i < kDrainCensusThreadSlots; ++i)
    {
        taken.drawsByThread[i] = take(census.drawsByThread[i]);
        census.threadTags[i].store(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kDrainCensusRecordCount; ++i)
        taken.records[i] = take(census.records[i]);
    taken.runMissed            = take(census.runMissed);
    taken.drawThreadOverflow   = take(census.drawThreadOverflow);
    taken.drawThreadChanges    = take(census.drawThreadChanges);
    const auto jobs            = take(census.workerJobs);
    taken.workerJobs           = jobs >> kJobShift;
    taken.workerJobNanoseconds = jobs & kJobNanosecondsMask;
    const auto posted          = census.worker.load(std::memory_order_acquire) >> kPostedShift;
    taken.workerPosted         = posted - std::min(posted, census.postedTaken);
    census.postedTaken         = posted;
    return taken;
}

std::string FormatDrainCensus(const DrainCensusWindow& window, std::uint64_t swaps)
{
    const double  meanJobNanoseconds = window.workerJobs ? double(window.workerJobNanoseconds) / double(window.workerJobs) : 0.0;
    const double  highNanoseconds    = std::max(kDrainCensusC1MicrosecondsPerRecord * 1e3, meanJobNanoseconds);
    std::uint64_t events = 0, jobs = 0, pending = 0, held = 0, readerOnly = 0, records = 0;
    for (const auto& perClass : window.classes)
        for (const auto& bucket : perClass)
        {
            events += bucket.events;
            jobs += bucket.jobsSum;
            pending += bucket.pendingSum;
            held += bucket.heldSum;
            readerOnly += bucket.readerOnlySum;
            records += bucket.recordsSinceEvent;
        }
    const auto c1Ms = [](std::uint64_t count)
    {
        return double(count) * kDrainCensusC1RecordScale * kDrainCensusC1MicrosecondsPerRecord / 1e3;
    };
    const auto perSwap = [&](double ms)
    {
        return swaps ? ms / double(swaps) : 0.0;
    };
    std::uint64_t draws = 0, threads = 0, top = 0;
    for (const auto count : window.draws)
        draws += count;
    for (const auto count : window.drawsByThread)
    {
        threads += count != 0;
        top = std::max(top, count);
    }
    threads += window.drawThreadOverflow != 0;
    std::string text = std::format(" events={} c1_ms={:.3f} c1_ms_per_swap={:.3f} c1_reader_only={} low_ms_per_swap={:.3f} high_ms_per_swap={:.3f} jobs_at_events={} pending_at_events={} held_at_events={} "
                                   "records_at_events={} c1_record_scale={:.3f} c1_us_per_record={:.1f} reader_records={} worker_posted={} worker_jobs={} worker_job_us={:.3f}",
                                   events,
                                   c1Ms(jobs),
                                   perSwap(c1Ms(jobs)),
                                   readerOnly,
                                   perSwap(double(pending) * meanJobNanoseconds / 1e6),
                                   perSwap(double(held) * highNanoseconds / 1e6),
                                   jobs,
                                   pending,
                                   held,
                                   records,
                                   kDrainCensusC1RecordScale,
                                   kDrainCensusC1MicrosecondsPerRecord,
                                   draws,
                                   window.workerPosted,
                                   window.workerJobs,
                                   meanJobNanoseconds / 1e3);
    text += std::format(" draws={} draw_threads={} draws_top_thread={} draws_other_threads={} draw_thread_changes={}", draws, threads, top, draws - std::min(draws, top), window.drawThreadChanges);
    for (std::size_t i = 0; i < kDrainCensusFamilyCount; ++i)
        text += std::format(" draws_{}={}", kDrainCensusFamilyNames[i], window.draws[i]);
    for (std::size_t i = 0; i < kDrainCensusFamilyCount; ++i)
        text += std::format(" in_lock_{}={}", kDrainCensusFamilyNames[i], window.inLockWindow[i]);
    for (std::size_t i = 0; i < kDrainCensusRecordCount; ++i)
        text += std::format(" records_{}={}", kDrainCensusRecordNames[i], window.records[i]);
    text += std::format(" release_calls={} register_disjoint={} notice_other={} retired_locks={} run_missed={}", window.releaseCalls, window.registerDisjoint, window.noticeOther, window.retiredLocks, window.runMissed);
    for (std::size_t kind = 0; kind < 2; ++kind)
        for (std::size_t i = 0; i < kDrainCensusBindingCount; ++i)
            text += std::format(" {}_{}={}", kind ? "unlock" : "lock", kDrainCensusBindingNames[i], window.bindings[kind][i]);
    // Paths no hook here observes; their events are missing from the counts above.
    text += " uncounted=release_82518678,free_826B0A90,free_826A4638,notice_unarmed";
    for (std::size_t cls = 0; cls < kDrainCensusClassCount; ++cls)
    {
        const auto& drawing = window.classes[cls][0];
        const auto& other   = window.classes[cls][1];
        const auto* name    = kDrainCensusClassNames[cls];
        const auto  jobsMax = std::max(drawing.jobsMax, other.jobsMax);
        text += std::format(" {0}={1} {0}_other={2} {0}_jobs_sum={3} {0}_jobs_max={4} {0}_pending_sum={5} {0}_pending_max={6} {0}_held_sum={7} {0}_reader_only_sum={8} {0}_drain_ms={9:.3f} {0}_drain_max_us={10:.1f} "
                            "{0}_c1_ms={11:.3f} {0}_draws_since_event={12} {0}_draws_since_resolve={13} {0}_other_jobs_sum={14} {0}_other_pending_sum={15}",
                            name,
                            drawing.events + other.events,
                            other.events,
                            drawing.jobsSum + other.jobsSum,
                            jobsMax,
                            drawing.pendingSum + other.pendingSum,
                            std::max(drawing.pendingMax, other.pendingMax),
                            drawing.heldSum + other.heldSum,
                            drawing.readerOnlySum + other.readerOnlySum,
                            double(drawing.jobsSum + other.jobsSum) * meanJobNanoseconds / 1e6,
                            double(jobsMax) * meanJobNanoseconds / 1e3,
                            c1Ms(drawing.jobsSum + other.jobsSum),
                            drawing.sinceEvent + other.sinceEvent,
                            drawing.sinceResolve + other.sinceResolve,
                            other.jobsSum,
                            other.pendingSum);
    }
    return text;
}

} // namespace rerevved::gpu::guest_d3d
