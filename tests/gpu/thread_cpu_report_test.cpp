#include "gpu/diagnostics/thread_cpu_report.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{

using rerevved::gpu::kThreadCpuWholeProcess;
using rerevved::gpu::ThreadCpuSample;

constexpr std::uint64_t kMs = 1'000'000;

} // namespace

TEST_CASE("thread_cpu_report", "[ctest][thread-cpu-report][timeout-60]")
{
    const std::array<ThreadCpuSample, 5> earlier{ { { kThreadCpuWholeProcess, 100 * kMs },
                                                    { 7, 10 * kMs },
                                                    { 8, 20 * kMs },
                                                    { 9, 30 * kMs },
                                                    { 10, 40 * kMs } } };
    const std::array<ThreadCpuSample, 6> later{ { { kThreadCpuWholeProcess, 400 * kMs },
                                                  { 7, 110 * kMs },
                                                  { 8, 70 * kMs },
                                                  { 9, 30 * kMs + kMs / 2 },
                                                  { 10, 43 * kMs },
                                                  { 11, 9 * kMs } } };
    UNSCOPED_INFO("named threads first, then others by CPU, a new thread counts in full and a small one is dropped");
    REQUIRE(rerevved::gpu::FormatThreadCpu(earlier, later, 7, 8) ==
            " thread_cpu_process_ms=300.0 thread_cpu_swap_ms=100.0 thread_cpu_stream_ms=50.0 thread_cpu_t11_ms=9.0 thread_cpu_t10_ms=3.0");

    const std::array<ThreadCpuSample, 1> older{ { { 12, 50 * kMs } } };
    const std::array<ThreadCpuSample, 1> reused{ { { 12, 2 * kMs } } };
    UNSCOPED_INFO("a reused thread ID counts the new thread's total");
    REQUIRE(rerevved::gpu::FormatThreadCpu(older, reused, 1, 2).ends_with(" thread_cpu_t12_ms=2.0"));

    std::array<ThreadCpuSample, 11> many{};
    for (std::uint32_t i = 0; i < many.size(); ++i)
        many[i] = { 100 + i, (i + 2) * kMs };
    const auto fields = rerevved::gpu::FormatThreadCpu({}, many, 1, 2);
    UNSCOPED_INFO("eight other threads at most, the busiest");
    REQUIRE((fields.find("thread_cpu_t110_ms=12.0") != std::string::npos && fields.find("thread_cpu_t103_ms=5.0") != std::string::npos && fields.find("thread_cpu_t102_ms") == std::string::npos));

    UNSCOPED_INFO("shares of wall time, busiest first, labelled where a name exists, under 1% dropped");
    REQUIRE(rerevved::gpu::FormatThreadCpuSummary(earlier, later, 200.0, [](std::uint32_t id)
                                                  {
                                                      return std::string(id == 8 ? "Main" : "");
                                                  }) == "wall_ms=200 process_pct=150 t7=50 t8:Main=25 t11=4 t10=2");
    REQUIRE(rerevved::gpu::FormatThreadCpuSummary(earlier, later, 0.0, nullptr).empty());

#if defined(_WIN32)
    const auto samples = rerevved::gpu::SampleProcessThreadCpu();
    const auto present = [&](std::uint32_t id)
    {
        return std::any_of(samples.begin(), samples.end(), [&](const ThreadCpuSample& sample)
                           {
                               return sample.id == id;
                           });
    };
    UNSCOPED_INFO("a live sample holds the process and this thread");
    REQUIRE((present(kThreadCpuWholeProcess) && present(GetCurrentThreadId())));
#endif
}

TEST_CASE("machine_cpu_interval", "[ctest][thread-cpu-report][timeout-60]")
{
    using rerevved::gpu::FormatMachineCpu;
    using rerevved::gpu::MachineCpuInterval;
    using rerevved::gpu::MachineCpuSample;
    using rerevved::gpu::MachineCpuTimes;

    UNSCOPED_INFO("kernel includes idle: 1000 total ticks, 400 idle is 60% busy; 150 process ticks is 15%, the rest 45%");
    const auto shares = MachineCpuInterval({ 100, 500, 300 }, { 500, 900, 900 }, 150);
    REQUIRE(shares.sysBusyPct == Catch::Approx(60.0));
    REQUIRE(shares.procPct == Catch::Approx(15.0));
    REQUIRE(shares.otherPct == Catch::Approx(45.0));

    UNSCOPED_INFO("a process share above the busy share leaves other at zero");
    REQUIRE(MachineCpuInterval({ 0, 0, 0 }, { 90, 100, 100 }, 150).otherPct == 0.0);

    UNSCOPED_INFO("an empty or backwards interval reports nothing");
    REQUIRE(MachineCpuInterval({ 1, 2, 3 }, { 1, 2, 3 }, 5).sysBusyPct == 0.0);
    REQUIRE(MachineCpuInterval({ 9, 9, 9 }, { 1, 1, 1 }, 5).procPct == 0.0);

    MachineCpuSample earlier, later;
    earlier.times      = { 100, 500, 300 };
    later.times        = { 500, 900, 900 };
    later.processTicks = 150;
    later.cores        = 16;
    REQUIRE(FormatMachineCpu(earlier, later) == " sys_busy_pct=60 proc_pct_of_machine=15 other_pct=45 cores=16");
    later.frequencies = { true, 3500, 3000, 4200 };
    REQUIRE(FormatMachineCpu(earlier, later).ends_with(" cores=16 mhz_mean=3500 mhz_min=3000 mhz_max=4200"));

    UNSCOPED_INFO("the one-second line: 150 process ticks of 100 ns over 0.01 ms of wall time is 150% of one core");
    later.frequencies = {};
    REQUIRE(rerevved::gpu::FormatMachineCpuLine(earlier, later, 0.01) == "wall_ms=0 process_pct=150 sys_busy_pct=60 proc_pct_of_machine=15 other_pct=45 cores=16");
    UNSCOPED_INFO("no line without wall time or a valid interval");
    REQUIRE(rerevved::gpu::FormatMachineCpuLine(earlier, later, 0.0).empty());
    REQUIRE(rerevved::gpu::FormatMachineCpuLine(later, earlier, 1000.0).empty());

#if defined(_WIN32)
    const auto live = rerevved::gpu::SampleMachineCpu();
    UNSCOPED_INFO("a live sample has cores and a nonzero system clock");
    REQUIRE((live.cores > 0 && live.times.kernel > 0));
#endif
}
