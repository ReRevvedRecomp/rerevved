#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rerevved::gpu
{

struct ThreadCpuSample
{
    std::uint32_t id          = 0;
    std::uint64_t nanoseconds = 0;
};

// A thread ID the system never assigns, holding the whole process's total.
inline constexpr std::uint32_t kThreadCpuWholeProcess = 0;

// Cumulative whole-machine CPU times in 100 ns ticks. `idle` is included in `kernel`.
struct MachineCpuTimes
{
    std::uint64_t idle   = 0;
    std::uint64_t kernel = 0;
    std::uint64_t user   = 0;
};

struct CpuFrequencies
{
    bool          valid   = false;
    std::uint32_t meanMhz = 0;
    std::uint32_t minMhz  = 0;
    std::uint32_t maxMhz  = 0;
};

struct MachineCpuSample
{
    MachineCpuTimes times;
    std::uint64_t   processTicks = 0;
    std::uint32_t   cores        = 0;
    CpuFrequencies  frequencies;
};

struct MachineCpuShares
{
    double sysBusyPct = 0, procPct = 0, otherPct = 0;
};

// The process share is its CPU ticks over total ticks of all cores, so it is in the same unit;
// other = busy - process, floored at 0 because the clocks are read at slightly different instants.
MachineCpuShares MachineCpuInterval(const MachineCpuTimes& earlier, const MachineCpuTimes& later, std::uint64_t processTicksDelta);

std::string FormatMachineCpu(const MachineCpuSample& earlier, const MachineCpuSample& later);
std::string FormatMachineCpuLine(const MachineCpuSample& earlier, const MachineCpuSample& later, double wallMilliseconds);

#if defined(_WIN32)
MachineCpuSample             SampleMachineCpu();
std::vector<ThreadCpuSample> SampleProcessThreadCpu();
std::string                  ThreadCpuName(std::uint32_t id);
#endif

std::string FormatThreadCpu(std::span<const ThreadCpuSample> earlier, std::span<const ThreadCpuSample> later, std::uint32_t swapThread, std::uint32_t streamThread);

std::string FormatThreadCpuSummary(std::span<const ThreadCpuSample> earlier, std::span<const ThreadCpuSample> later, double wallMilliseconds, std::string (*name)(std::uint32_t));

} // namespace rerevved::gpu
