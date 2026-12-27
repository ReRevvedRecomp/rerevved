#include "allocation_harness.hpp"
#include "gpu/diagnostics/swap_record.h"
#include "gpu/diagnostics/thread_pc_sampler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

namespace
{

using rerevved::gpu::LongSwapList;
using rerevved::gpu::SwapCounters;
using rerevved::gpu::SwapRecord;
using rerevved::gpu::SwapRecorder;
using rerevved::gpu::ThreadPcSampler;

static_assert(std::is_trivially_copyable_v<SwapRecord>);
static_assert(noexcept(std::declval<SwapRecorder&>().Swap(0, 0, 0, SwapCounters{})));
static_assert(noexcept(std::declval<LongSwapList&>().Note(0)));

std::uint64_t nowNs()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::vector<std::string> lines(const std::filesystem::path& path)
{
    std::ifstream            in(path, std::ios::binary);
    std::vector<std::string> out;
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}

// The value of ` name=` in a record line.
double field(const std::string& line, const std::string& name)
{
    const auto at = (" " + line).find(" " + name + "=");
    REQUIRE(at != std::string::npos);
    return std::stod(line.substr(at + name.size() + 1));
}

std::string windowLine(const SwapRecorder& recorder)
{
    std::array<char, 512> text;
    return std::string(text.data(), recorder.FormatWindow(text));
}

// The record lines of a window, slowest first, as the report writes them.
std::vector<std::string> recordLines(const SwapRecorder& recorder)
{
    std::array<const SwapRecord*, SwapRecorder::kLongCapacity> ranked;
    std::array<char, 512>                                      text;
    std::vector<std::string>                                   out;
    for (std::size_t rank = 0, count = recorder.Ranked(ranked); rank < count; ++rank)
        out.emplace_back(text.data(), recorder.FormatRecord(*ranked[rank], rank + 1, text));
    return out;
}

} // namespace

TEST_CASE("swap_record_long_swaps", "[ctest][swap-record][timeout-60]")
{
    constexpr std::uint64_t kThreshold = 25'000'000;
    SwapRecorder            recorder(kThreshold);
    LongSwapList            longSwaps;
    SwapCounters            counters;
    recorder.Begin(0, counters);
    const auto*           storage     = recorder.LongSwaps().data();
    std::uint64_t         allocations = 0, end = 0, longCount = 0;
    std::array<char, 512> text;
    std::size_t           written = 0;
    {
        // Recording, noting and formatting allocate nothing; more long swaps than
        // the capacity keep the first ones and count the rest.
        rerevved::tests::allocation::ScopedAllocationCount counting;
        for (std::uint64_t swap = 1; swap <= 4 * SwapRecorder::kLongCapacity; ++swap)
        {
            const std::uint64_t length = swap % 3 ? 16'000'000 : 30'000'000 + swap;
            end += length;
            counters.buildNs += 1000;
            recorder.Swap(swap, end, 100, counters);
            recorder.NoteReport(50);
            if (length >= kThreshold)
            {
                ++longCount;
                longSwaps.Note(swap);
            }
        }
        written = recorder.FormatWindow(text);
        written += recorder.FormatRecord(recorder.LongSwaps()[0], 1, std::span<char>(text).subspan(written));
        allocations = counting.Count();
    }
    UNSCOPED_INFO("the swap path or formatting allocated");
    REQUIRE((allocations == 0 && written > 0));
    REQUIRE(longCount > SwapRecorder::kLongCapacity);
    UNSCOPED_INFO("every long swap is kept or counted as dropped, in its own storage");
    REQUIRE((recorder.LongSwaps().size() == SwapRecorder::kLongCapacity && recorder.LongDropped() == longCount - SwapRecorder::kLongCapacity && recorder.LongSwaps().data() == storage));
    REQUIRE((longSwaps.Swaps().size() == LongSwapList::kCapacity && longSwaps.Dropped() == longCount - LongSwapList::kCapacity));
    UNSCOPED_INFO("the first long swap is not overwritten by later swaps of the window");
    REQUIRE((recorder.LongSwaps()[0].swap == 3 && recorder.LongSwaps()[0].DurationNs() == 30'000'003));
    const auto window = windowLine(recorder);
    UNSCOPED_INFO(window);
    REQUIRE(window == std::format("first_swap=1 last_swap={} swaps={} long_ms=25 long_swaps={} dumped={} dropped={} overlap=0", 4 * SwapRecorder::kLongCapacity, 4 * SwapRecorder::kLongCapacity, longCount, SwapRecorder::kLongCapacity, longCount - SwapRecorder::kLongCapacity));
    const auto records = recordLines(recorder);
    REQUIRE(records.size() == SwapRecorder::kLongCapacity);
    for (std::size_t i = 1; i < records.size(); ++i)
        REQUIRE(field(records[i - 1], "ms") >= field(records[i], "ms"));
    UNSCOPED_INFO("the slowest kept swap ranks first");
    REQUIRE(records[0].starts_with(std::format("swap={} rank=1 ", 3 * SwapRecorder::kLongCapacity)));

    UNSCOPED_INFO("a drain's list joins the previous window's long swaps and this one's");
    LongSwapList later;
    later.Note(9000);
    std::array<std::uint64_t, 2 * LongSwapList::kCapacity> joined{};
    const auto                                             both = rerevved::gpu::JoinLongSwaps(longSwaps, later, joined);
    REQUIRE((both.size() == LongSwapList::kCapacity + 1 && both.front() == 3 && both.back() == 9000));

    recorder.EndWindow();
    longSwaps.Clear();
    REQUIRE((recorder.LongSwaps().empty() && recorder.LongDropped() == 0 && windowLine(recorder).find(" swaps=0 ") != std::string::npos && longSwaps.Swaps().empty() && longSwaps.Dropped() == 0));
    end += 16'000'000;
    recorder.Swap(1000, end, 100, counters);
    UNSCOPED_INFO("a window without a long swap keeps none");
    REQUIRE((recorder.LongSwaps().empty() && windowLine(recorder).find(" swaps=1 ") != std::string::npos));
    UNSCOPED_INFO("a format buffer too short cuts the line");
    std::array<char, 8> tiny;
    REQUIRE(recorder.FormatWindow(tiny) == tiny.size());
}

TEST_CASE("swap_record_format", "[ctest][swap-record][timeout-60]")
{
    SwapRecorder recorder(25'000'000);
    SwapCounters counters;
    counters.cyclesRead  = true;
    counters.cycleThread = 7;
    recorder.Begin(0, counters);
    counters.buildNs     = 12'000'000;
    counters.builds      = 300;
    counters.mirrorNs    = 3'000'000;
    counters.mirrorBytes = 5 << 20;
    counters.fenceWaitUs = 6'000;
    recorder.NoteReport(2'500'000);
    recorder.Swap(42, 40'000'000, 1'500'000, counters);
    counters.fenceWaitUs += 30'000;
    counters.gameCycles += 45'000'000;
    recorder.Swap(43, 70'000'000, 1'500'000, counters);
    const auto records = recordLines(recorder);
    REQUIRE(records.size() == 2);
    UNSCOPED_INFO(records[0]);
    REQUIRE(records[0] == "swap=42 rank=1 start_us=0 end_us=40000 ms=40.00 assembly_ms=1.50 report_ms=2.50 guest_ms=36.00 game_cpu_mcycles=0.00 "
                          "build_ms=12.00 builds=300 mirror_read_ms=3.00 mirror_read_kib=5120 fence_wait_ms=6.00");
    UNSCOPED_INFO(records[1]);
    UNSCOPED_INFO("guest time is the swap thread's rest of the interval whatever other threads waited, and cycles are the difference of the thread's readings");
    REQUIRE((records[1].starts_with("swap=43 rank=2 start_us=40000 end_us=70000 ms=30.00 assembly_ms=1.50 report_ms=0.00 guest_ms=28.50 game_cpu_mcycles=45.00 ") &&
             records[1].ends_with(" fence_wait_ms=30.00")));
    REQUIRE(windowLine(recorder) == "first_swap=42 last_swap=43 swaps=2 long_ms=25 long_swaps=2 dumped=2 dropped=0 overlap=0");
}

// Overlapping swap callbacks are counted, not untangled, and no part exceeds its swap.
TEST_CASE("swap_record_overlap", "[ctest][swap-record][timeout-60]")
{
    SwapRecorder recorder(0);
    SwapCounters counters;
    recorder.Begin(0, counters);
    recorder.Swap(10, 30'000'000, 1'000'000, counters);
    UNSCOPED_INFO("a swap that reaches the timing point while another is in flight overlaps");
    recorder.NoteReport(50'000'000);
    recorder.Swap(12, 40'000'000, 25'000'000, counters, true);
    UNSCOPED_INFO("a swap behind the sequence already reported overlaps");
    recorder.Swap(11, 45'000'000, 0, counters);
    recorder.Swap(13, 60'000'000, 0, counters);
    UNSCOPED_INFO(windowLine(recorder));
    REQUIRE(windowLine(recorder).ends_with(" dropped=0 overlap=2"));
    const auto records = recordLines(recorder);
    const auto at      = std::ranges::find_if(records, [](const std::string& line)
                                              {
                                             return line.starts_with("swap=12 ");
                                              });
    REQUIRE(at != records.end());
    UNSCOPED_INFO(*at);
    REQUIRE(at->find(" ms=10.00 assembly_ms=10.00 report_ms=10.00 guest_ms=0.00 ") != std::string::npos);
    recorder.EndWindow();
    REQUIRE(windowLine(recorder).ends_with(" overlap=0"));
}

// A failed cycle reading, or one on another thread, prints na and never yields a delta
// from a zero or foreign baseline.
TEST_CASE("swap_record_cycles", "[ctest][swap-record][timeout-60]")
{
    SwapRecorder recorder(0);
    SwapCounters counters;
    counters.cyclesRead  = true;
    counters.cycleThread = 7;
    counters.gameCycles  = 100;
    recorder.Begin(0, counters);
    std::uint64_t end      = 0;
    std::uint64_t sequence = 0;
    const auto    swap     = [&](bool read, std::uint32_t thread, std::uint64_t cycles)
    {
        counters.cyclesRead  = read;
        counters.cycleThread = thread;
        counters.gameCycles  = read ? counters.gameCycles + cycles : 0;
        end += 16'000'000;
        recorder.Swap(++sequence, end, 0, counters);
    };
    swap(true, 7, 1'000'000);
    swap(false, 7, 0);
    counters.gameCycles = 50'000'000; // the next good reading, far from the last
    swap(true, 7, 5'000'000);
    swap(true, 7, 2'000'000);
    swap(true, 8, 9'000'000);
    swap(true, 8, 3'000'000);
    std::array<char, 512>    text;
    std::vector<std::string> cycles;
    for (const auto& r : recorder.LongSwaps())
    {
        const std::string line(text.data(), recorder.FormatRecord(r, 1, text));
        const auto        at = line.find(" game_cpu_mcycles=");
        REQUIRE(at != std::string::npos);
        cycles.push_back(line.substr(at + 18, line.find(' ', at + 1) - at - 18));
    }
    UNSCOPED_INFO("good, failed, stale baseline, good, new thread, good");
    REQUIRE(cycles == std::vector<std::string>{ "1.00", "na", "na", "2.00", "na", "3.00" });
}

// G1: a thread's swaps of measured length, with the real sampler marking each sample by
// swap. A window floor that keeps nothing still keeps the long swaps' samples.
TEST_CASE("swap_record_timeline", "[ctest][swap-record][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("swap_record_timeline_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);
    constexpr std::uint64_t kThreshold = 25'000'000;

    ThreadPcSampler            sampler;
    std::atomic<std::uint64_t> mark{ 0 };
    sampler.EnableStacks(48);
    sampler.EnableMarks(mark);
    SwapRecorder               recorder(kThreshold);
    LongSwapList               longSwaps;
    std::atomic<std::uint32_t> id{ 0 };
    std::atomic<bool>          go{ false };
    constexpr std::uint64_t    kSwaps = 24;
    std::thread                worker([&]
                                      {
                           id.store(GetCurrentThreadId());
                           while (!go.load())
                               Sleep(1);
                           SwapCounters counters;
                           auto         last = nowNs();
                           recorder.Begin(last, counters);
                           mark.store(1);
                           for (std::uint64_t swap = 1; swap <= kSwaps; ++swap)
                           {
                               const DWORD length = swap % 8 == 3 ? 40 : 4;
                               auto        start  = nowNs();
                               Sleep(length / 2);
                               counters.buildNs += nowNs() - start;
                               ++counters.builds;
                               start = nowNs();
                               Sleep(length - length / 2);
                               counters.fenceWaitUs += (nowNs() - start) / 1000;
                               const auto end = nowNs();
                               recorder.Swap(swap, end, 0, counters);
                               mark.store(swap + 1);
                               if (end - last >= kThreshold)
                                   longSwaps.Note(swap);
                               last = end;
                           }
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());
    Sleep(20);
    go.store(true);
    worker.join();
    sampler.EndWindow(false, longSwaps.Swaps(), kSwaps + 1);

    const auto window = recordLines(recorder);
    REQUIRE((!longSwaps.Swaps().empty() && window.size() == longSwaps.Swaps().size() && recorder.LongDropped() == 0));
    REQUIRE(windowLine(recorder).starts_with(std::format("first_swap=1 last_swap={} swaps={} ", kSwaps, kSwaps)));
    double previous = 1e9;
    for (const auto& line : window)
    {
        UNSCOPED_INFO(line);
        const auto ms  = field(line, "ms");
        const auto own = field(line, "assembly_ms") + field(line, "report_ms") + field(line, "guest_ms");
        // This test's thread builds and waits in turn, so those parts fit in the interval too.
        const auto parts = field(line, "build_ms") + field(line, "fence_wait_ms");
        UNSCOPED_INFO("a record's swap-thread parts split its duration, and the records run slowest first");
        REQUIRE((own <= ms + 0.02 && own >= ms - 0.02 && parts <= ms + 0.01 && ms <= previous));
        previous = ms;
    }

    std::map<std::uint64_t, const SwapRecord*> bySwap;
    for (const auto& r : recorder.LongSwaps())
        bySwap[r.swap] = &r;
    const auto timelinePath = folder / "samples.timeline";
    const auto stacksPath   = folder / "samples.stacks";
    REQUIRE(sampler.WriteStacks(stacksPath));
    REQUIRE(sampler.WriteTimeline(timelinePath));
    const auto stackRows = lines(stacksPath).size() - 1;
    const auto rows      = lines(timelinePath);
    REQUIRE(rows.size() > 1);
    UNSCOPED_INFO(rows[0]);
    REQUIRE((rows[0].starts_with("timeline kept=") && rows[0].ends_with(" dropped=0 period_us=2000")));
    const std::set<std::uint64_t> kept(longSwaps.Swaps().begin(), longSwaps.Swaps().end());
    for (std::size_t i = 1; i < rows.size(); ++i)
    {
        std::istringstream in(rows[i]);
        std::uint64_t      swap = 0, us = 0;
        std::string        build, module, offset, stack;
        in >> swap >> us >> build >> module >> offset >> stack;
        UNSCOPED_INFO(rows[i]);
        UNSCOPED_INFO("only the long swaps' samples are kept, each inside its swap");
        REQUIRE(kept.contains(swap));
        const auto* r = bySwap.at(swap);
        REQUIRE((us * 1000 + 1000 >= r->startNs && us * 1000 <= r->endNs + 2'000'000));
        REQUIRE(((build == "build" || build == "other") && stack != "-" && std::stoull(stack) >= 1 && std::stoull(stack) <= stackRows));
    }
    std::filesystem::remove_all(folder);
}

// G2: without marks the sampler writes no timeline and a window floor keeps only what its flag keeps.
TEST_CASE("swap_record_marks_off", "[ctest][swap-record][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("swap_record_marks_off_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);
    ThreadPcSampler            sampler;
    std::atomic<bool>          done{ false };
    std::atomic<std::uint32_t> id{ 0 };
    std::thread                worker([&]
                                      {
                           id.store(GetCurrentThreadId());
                           while (!done.load())
                               Sleep(1);
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());
    Sleep(100);
    const std::uint64_t marks[] = { 0, 1 };
    sampler.EndWindow(false, marks, 0);
    done.store(true);
    worker.join();
    REQUIRE_FALSE(sampler.WriteTimeline(folder / "off.timeline"));
    REQUIRE_FALSE(std::filesystem::exists(folder / "off.timeline"));
    REQUIRE(sampler.Write(folder / "off.txt"));
    const auto rows = lines(folder / "off.txt");
    UNSCOPED_INFO("marks are ignored without EnableMarks");
    REQUIRE((rows.size() == 1 && rows[0].starts_with("kept=0 discarded=")));
    std::filesystem::remove_all(folder);
}

// A window drains only its own swaps' samples: those of the next swap, marked before the
// window is reported, are judged with the next window, which may keep them as long.
TEST_CASE("swap_record_mark_bound", "[ctest][swap-record][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("swap_record_mark_bound_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);
    ThreadPcSampler            sampler;
    std::atomic<std::uint64_t> mark{ 1 };
    sampler.EnableMarks(mark);
    std::atomic<bool>          done{ false };
    std::atomic<std::uint32_t> id{ 0 };
    std::thread                worker([&]
                                      {
                           id.store(GetCurrentThreadId());
                           while (!done.load())
                               Sleep(1);
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());
    Sleep(60);
    mark.store(2);
    Sleep(60);
    // Window 1 ends: swap 1 was short, and swap 2 has begun but is not yet known.
    sampler.EndWindow(false, {}, 1);
    mark.store(3);
    Sleep(20);
    // Window 2 ends: swap 2 was long.
    const std::uint64_t longSwap[] = { 2 };
    sampler.EndWindow(false, longSwap, 2);
    done.store(true);
    worker.join();
    REQUIRE(sampler.WriteTimeline(folder / "bound.timeline"));
    const auto rows = lines(folder / "bound.timeline");
    UNSCOPED_INFO("swap 2's samples taken before window 1 ended are kept");
    REQUIRE(rows.size() > 10);
    for (std::size_t i = 1; i < rows.size(); ++i)
    {
        UNSCOPED_INFO(rows[i]);
        REQUIRE(rows[i].starts_with("2 "));
    }
    std::filesystem::remove_all(folder);
}
