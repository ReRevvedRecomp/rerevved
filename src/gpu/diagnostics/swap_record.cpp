#include "swap_record.h"

#include <fmt/format.h>

#include <algorithm>

namespace rerevved::gpu
{

void SwapRecorder::Begin(std::uint64_t endNs, const SwapCounters& counters) noexcept
{
    last_            = counters;
    lastEndNs_       = endNs;
    pendingReportNs_ = 0;
}

void SwapRecorder::Swap(std::uint64_t sequence, std::uint64_t endNs, std::uint64_t assemblyNs, const SwapCounters& counters, bool concurrent) noexcept
{
    const auto since = [](std::uint64_t now, std::uint64_t before)
    {
        return now > before ? now - before : 0;
    };
    SwapRecord record;
    record.swap    = sequence;
    record.startNs = lastEndNs_;
    record.endNs   = std::max(endNs, lastEndNs_);
    // Under overlap the parts can start before the interval; none may exceed it.
    record.assemblyNs        = std::min(assemblyNs, record.DurationNs());
    record.reportNs          = std::min(pendingReportNs_, record.DurationNs());
    record.delta.buildNs     = since(counters.buildNs, last_.buildNs);
    record.delta.builds      = since(counters.builds, last_.builds);
    record.delta.mirrorNs    = since(counters.mirrorNs, last_.mirrorNs);
    record.delta.mirrorBytes = since(counters.mirrorBytes, last_.mirrorBytes);
    record.delta.fenceWaitUs = since(counters.fenceWaitUs, last_.fenceWaitUs);
    // A failed reading, or one on another thread, leaves this swap's cycles unknown and
    // never makes a delta from a zero or foreign baseline; the next good reading restarts it.
    if (counters.cyclesRead && last_.cyclesRead && counters.cycleThread == last_.cycleThread && counters.gameCycles >= last_.gameCycles)
    {
        record.delta.gameCycles = counters.gameCycles - last_.gameCycles;
        record.cyclesKnown      = true;
    }
    if (concurrent || sequence <= maxSequence_)
        ++windowOverlaps_;
    maxSequence_ = std::max(maxSequence_, sequence);
    if (!windowSwaps_++)
        windowFirst_ = sequence;
    windowLast_ = sequence;
    if (record.DurationNs() >= thresholdNs_)
    {
        if (longKept_ < kLongCapacity)
            long_[longKept_++] = record;
        else
            ++longDropped_;
    }
    last_            = counters;
    lastEndNs_       = record.endNs;
    pendingReportNs_ = 0;
}

std::size_t SwapRecorder::Ranked(std::array<const SwapRecord*, kLongCapacity>& out) const noexcept
{
    for (std::size_t i = 0; i < longKept_; ++i)
        out[i] = &long_[i];
    std::stable_sort(out.begin(), out.begin() + longKept_, [](const SwapRecord* a, const SwapRecord* b)
                     {
                         return a->DurationNs() > b->DurationNs();
                     });
    return longKept_;
}

void SwapRecorder::EndWindow() noexcept
{
    longKept_    = 0;
    longDropped_ = windowSwaps_ = windowFirst_ = windowLast_ = windowOverlaps_ = 0;
}

namespace
{

double ms(std::uint64_t ns)
{
    return double(ns) / 1e6;
}

} // namespace

std::size_t SwapRecorder::FormatWindow(std::span<char> out) const
{
    const auto kept    = longKept_;
    const auto written = fmt::format_to_n(out.data(), out.size(), "first_swap={} last_swap={} swaps={} long_ms={:.0f} long_swaps={} dumped={} dropped={} overlap={}", windowFirst_, windowLast_, windowSwaps_, ms(thresholdNs_), kept + longDropped_, kept, longDropped_, windowOverlaps_)
                             .size;
    return std::min(written, out.size());
}

std::size_t SwapRecorder::FormatRecord(const SwapRecord& record, std::size_t rank, std::span<char> out) const
{
    const auto&          d        = record.delta;
    const auto           duration = record.DurationNs();
    const auto           own      = record.assemblyNs + record.reportNs;
    std::array<char, 32> cycles{ 'n', 'a' };
    std::size_t          cycleChars = 2;
    if (record.cyclesKnown)
        cycleChars = std::min(fmt::format_to_n(cycles.data(), cycles.size(), "{:.2f}", double(d.gameCycles) / 1e6).size, cycles.size());
    const auto written = fmt::format_to_n(out.data(),
                                          out.size(),
                                          "swap={} rank={} start_us={} end_us={} ms={:.2f} assembly_ms={:.2f} report_ms={:.2f} guest_ms={:.2f} game_cpu_mcycles={} "
                                          "build_ms={:.2f} builds={} mirror_read_ms={:.2f} mirror_read_kib={} fence_wait_ms={:.2f}",
                                          record.swap,
                                          rank,
                                          record.startNs / 1000,
                                          record.endNs / 1000,
                                          ms(duration),
                                          ms(record.assemblyNs),
                                          ms(record.reportNs),
                                          ms(duration > own ? duration - own : 0),
                                          fmt::string_view(cycles.data(), cycleChars),
                                          ms(d.buildNs),
                                          d.builds,
                                          ms(d.mirrorNs),
                                          d.mirrorBytes >> 10,
                                          ms(d.fenceWaitUs * 1000))
                             .size;
    return std::min(written, out.size());
}

} // namespace rerevved::gpu
