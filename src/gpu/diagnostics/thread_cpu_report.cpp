#include "thread_cpu_report.h"

#include <fmt/format.h>

#include <algorithm>
#include <utility>

#if defined(_WIN32)
#include <Windows.h>

#include <TlHelp32.h>
#include <powerbase.h>

#pragma comment(lib, "PowrProf.lib")
#endif

namespace rerevved::gpu
{

#if defined(_WIN32)
namespace
{

std::uint64_t cpuNanoseconds(const FILETIME& kernel, const FILETIME& user)
{
    const auto ticks = [](const FILETIME& time)
    {
        return (std::uint64_t{ time.dwHighDateTime } << 32) | time.dwLowDateTime;
    };
    return (ticks(kernel) + ticks(user)) * 100;
}

std::uint64_t fileTimeTicks(const FILETIME& time)
{
    return (std::uint64_t{ time.dwHighDateTime } << 32) | time.dwLowDateTime;
}

// Layout of PROCESSOR_POWER_INFORMATION, which powerbase.h declares only for the ProcessorInformation level.
struct ProcessorPowerInformation
{
    ULONG number, maxMhz, currentMhz, mhzLimit, maxIdleState, currentIdleState;
};

CpuFrequencies sampleFrequencies(std::uint32_t cores)
{
    CpuFrequencies result;
    if (cores == 0)
        return result;
    std::vector<ProcessorPowerInformation> info(cores);
    if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, info.data(), ULONG(info.size() * sizeof(info[0]))) != 0)
        return result;
    std::uint64_t sum = 0;
    result.minMhz     = ~std::uint32_t{ 0 };
    for (const auto& core : info)
    {
        sum += core.currentMhz;
        result.minMhz = std::min<std::uint32_t>(result.minMhz, core.currentMhz);
        result.maxMhz = std::max<std::uint32_t>(result.maxMhz, core.maxMhz);
    }
    result.meanMhz = std::uint32_t(sum / info.size());
    result.valid   = true;
    return result;
}

} // namespace

MachineCpuSample SampleMachineCpu()
{
    MachineCpuSample sample;
    FILETIME         idle{}, kernel{}, user{}, creation{}, exit{}, processKernel{}, processUser{};
    if (GetSystemTimes(&idle, &kernel, &user))
        sample.times = { fileTimeTicks(idle), fileTimeTicks(kernel), fileTimeTicks(user) };
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &processKernel, &processUser))
        sample.processTicks = fileTimeTicks(processKernel) + fileTimeTicks(processUser);
    // Counts every processor group, unlike SYSTEM_INFO.
    sample.cores       = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    sample.frequencies = sampleFrequencies(sample.cores);
    return sample;
}

std::vector<ThreadCpuSample> SampleProcessThreadCpu()
{
    std::vector<ThreadCpuSample> samples;
    FILETIME                     creation{}, exit{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
        samples.push_back({ kThreadCpuWholeProcess, cpuNanoseconds(kernel, user) });
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return samples;
    const auto    process = GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (auto more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
    {
        if (entry.th32OwnerProcessID != process)
            continue;
        if (const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID))
        {
            if (GetThreadTimes(thread, &creation, &exit, &kernel, &user))
                samples.push_back({ entry.th32ThreadID, cpuNanoseconds(kernel, user) });
            CloseHandle(thread);
        }
    }
    CloseHandle(snapshot);
    return samples;
}

std::string ThreadCpuName(std::uint32_t id)
{
    std::string  name;
    const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!thread)
        return name;
    PWSTR wide = nullptr;
    if (SUCCEEDED(GetThreadDescription(thread, &wide)) && wide)
    {
        for (const wchar_t* at = wide; *at; ++at)
            name += *at > 0x20 && *at < 0x7F && *at != L'=' ? char(*at) : '_';
        LocalFree(wide);
    }
    CloseHandle(thread);
    return name;
}
#endif

MachineCpuShares MachineCpuInterval(const MachineCpuTimes& earlier, const MachineCpuTimes& later, std::uint64_t processTicksDelta)
{
    MachineCpuShares shares;
    if (later.kernel < earlier.kernel || later.user < earlier.user || later.idle < earlier.idle)
        return shares;
    const double total = double(later.kernel - earlier.kernel) + double(later.user - earlier.user);
    if (total <= 0)
        return shares;
    const double idle = double(later.idle - earlier.idle);
    shares.sysBusyPct = std::clamp((total - idle) / total * 100.0, 0.0, 100.0);
    shares.procPct    = std::min(double(processTicksDelta) / total * 100.0, 100.0);
    shares.otherPct   = std::max(shares.sysBusyPct - shares.procPct, 0.0);
    return shares;
}

std::string FormatMachineCpu(const MachineCpuSample& earlier, const MachineCpuSample& later)
{
    if (later.processTicks < earlier.processTicks)
        return {};
    const auto shares = MachineCpuInterval(earlier.times, later.times, later.processTicks - earlier.processTicks);
    auto       fields = fmt::format(" sys_busy_pct={:.0f} proc_pct_of_machine={:.0f} other_pct={:.0f} cores={}", shares.sysBusyPct, shares.procPct, shares.otherPct, later.cores);
    if (later.frequencies.valid)
        fields += fmt::format(" mhz_mean={} mhz_min={} mhz_max={}", later.frequencies.meanMhz, later.frequencies.minMhz, later.frequencies.maxMhz);
    return fields;
}

std::string FormatMachineCpuLine(const MachineCpuSample& earlier, const MachineCpuSample& later, double wallMilliseconds)
{
    const auto machine = FormatMachineCpu(earlier, later);
    if (machine.empty() || wallMilliseconds <= 0)
        return {};
    // Process ticks are 100 ns.
    const auto processPct = double(later.processTicks - earlier.processTicks) / 1e4 / wallMilliseconds * 100.0;
    return fmt::format("wall_ms={:.0f} process_pct={:.0f}{}", wallMilliseconds, processPct, machine);
}

std::string FormatThreadCpu(std::span<const ThreadCpuSample> earlier, std::span<const ThreadCpuSample> later, std::uint32_t swapThread, std::uint32_t streamThread)
{
    double                                        process = 0, swap = 0, stream = 0;
    std::vector<std::pair<double, std::uint32_t>> others;
    for (const auto& sample : later)
    {
        const auto before = std::find_if(earlier.begin(), earlier.end(), [&](const ThreadCpuSample& old)
                                         {
                                             return old.id == sample.id;
                                         });
        // A lower total means the system reused the ID for a new thread.
        const auto start = before == earlier.end() || before->nanoseconds > sample.nanoseconds ? 0 : before->nanoseconds;
        const auto spent = double(sample.nanoseconds - start) / 1e6;
        if (sample.id == kThreadCpuWholeProcess)
            process = spent;
        else if (sample.id == swapThread)
            swap = spent;
        else if (sample.id == streamThread)
            stream = spent;
        else if (spent >= 1.0)
            others.emplace_back(spent, sample.id);
    }
    std::sort(others.begin(), others.end(), [](const auto& a, const auto& b)
              {
                  return a.first > b.first;
              });
    if (others.size() > 8)
        others.resize(8);
    auto fields = fmt::format(" thread_cpu_process_ms={:.1f} thread_cpu_swap_ms={:.1f} thread_cpu_stream_ms={:.1f}", process, swap, stream);
    for (const auto& [spent, id] : others)
        fields += fmt::format(" thread_cpu_t{}_ms={:.1f}", id, spent);
    return fields;
}

std::string FormatThreadCpuSummary(std::span<const ThreadCpuSample> earlier, std::span<const ThreadCpuSample> later, double wallMilliseconds, std::string (*name)(std::uint32_t))
{
    if (wallMilliseconds <= 0)
        return {};
    double                                        process = 0;
    std::vector<std::pair<double, std::uint32_t>> threads;
    for (const auto& sample : later)
    {
        const auto before = std::find_if(earlier.begin(), earlier.end(), [&](const ThreadCpuSample& old)
                                         {
                                             return old.id == sample.id;
                                         });
        const auto start  = before == earlier.end() || before->nanoseconds > sample.nanoseconds ? 0 : before->nanoseconds;
        const auto share  = double(sample.nanoseconds - start) / 1e6 / wallMilliseconds * 100.0;
        if (sample.id == kThreadCpuWholeProcess)
            process = share;
        else if (share >= 1.0)
            threads.emplace_back(share, sample.id);
    }
    std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b)
              {
                  return a.first > b.first;
              });
    if (threads.size() > 12)
        threads.resize(12);
    auto fields = fmt::format("wall_ms={:.0f} process_pct={:.0f}", wallMilliseconds, process);
    for (const auto& [share, id] : threads)
    {
        const auto label = name ? name(id) : std::string{};
        fields += label.empty() ? fmt::format(" t{}={:.0f}", id, share) : fmt::format(" t{}:{}={:.0f}", id, label, share);
    }
    return fields;
}

} // namespace rerevved::gpu
