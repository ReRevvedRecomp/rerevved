#include "thread_pc_sampler.h"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>

#include <Windows.h>
#include <winternl.h>

extern "C" ULONG _tls_index;

namespace rerevved::gpu
{

namespace
{

// A sample is its program counter (user addresses stay below bit 47), the tag in bits 48 to 55 and the build flag.
constexpr std::uint64_t kBuildBit     = std::uint64_t{ 1 } << 63;
constexpr std::uint64_t kTruncatedBit = std::uint64_t{ 1 } << 32;
constexpr std::uint64_t kPcMask       = (std::uint64_t{ 1 } << 48) - 1;
constexpr int           kTagShift     = 48;
// The byte offset of ThreadLocalStoragePointer in the x64 TEB.
constexpr std::size_t kTebTlsPointer = 0x58;

// Every step is a ReadProcessMemory on this process, which fails instead of faulting when the
// thread is exiting. Runs while the target is suspended, so it allocates, logs and locks nothing.
std::uint8_t readTag(const void* teb, std::size_t offset) noexcept
{
    const HANDLE        self  = GetCurrentProcess();
    const std::uint8_t* slots = nullptr;
    const std::uint8_t* block = nullptr;
    std::uint8_t        tag   = 0;
    if (!ReadProcessMemory(self, static_cast<const std::uint8_t*>(teb) + kTebTlsPointer, &slots, sizeof(slots), nullptr) || !slots)
        return 0;
    if (!ReadProcessMemory(self, slots + sizeof(void*) * _tls_index, &block, sizeof(block), nullptr) || !block)
        return 0;
    return ReadProcessMemory(self, block + offset, &tag, 1, nullptr) ? tag : 0;
}

const std::uint8_t* tlsBlockOf(const void* teb) noexcept
{
    const auto* const* slots = *reinterpret_cast<const std::uint8_t* const* const*>(static_cast<const std::uint8_t*>(teb) + kTebTlsPointer);
    return slots ? slots[_tls_index] : nullptr;
}

struct ThreadBasicInfo
{
    LONG      exitStatus;
    PVOID     tebBase;
    ULONG_PTR clientId[2];
    ULONG_PTR affinityMask;
    LONG      priority;
    LONG      basePriority;
};

using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);

const NT_TIB* tebOf(HANDLE thread) noexcept
{
    static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    ThreadBasicInfo   info{};
    if (!query || query(thread, 0, &info, sizeof(info), nullptr) < 0)
        return nullptr;
    return static_cast<const NT_TIB*>(info.tebBase);
}

void moduleOf(std::uint64_t pc, std::string& name, std::uint64_t& base)
{
    HMODULE module = nullptr;
    name           = "?";
    base           = 0;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(pc), &module))
    {
        char file[MAX_PATH]{};
        if (GetModuleFileNameA(module, file, MAX_PATH))
            name = std::filesystem::path(file).filename().string();
        base = reinterpret_cast<std::uint64_t>(module);
    }
}

} // namespace

ThreadPcSampler::ThreadPcSampler()
: ring_(std::make_unique<std::uint64_t[]>(kRingSize))
, sampler_([this]
           {
               run();
           })
{
}

ThreadPcSampler::~ThreadPcSampler()
{
    Stop();
}

void ThreadPcSampler::Retarget(std::uint32_t thread) noexcept
{
    target_.store(thread, std::memory_order_relaxed);
}

std::size_t ThreadPcSampler::ringCap() const noexcept
{
    return maxFrames_.load(std::memory_order_relaxed) ? kStackRingSize : kRingSize;
}

void ThreadPcSampler::EnableStacks(std::size_t maxFrames)
{
    if (!maxFrames || head_.load(std::memory_order_relaxed) != 0 || maxFrames_.load(std::memory_order_relaxed))
        return;
    maxFrames  = std::min(maxFrames, kMaxFrames);
    stackRing_ = std::make_unique<std::uint64_t[]>(kStackRingSize * (maxFrames + 1));
    stackCopy_ = std::make_unique<std::uint8_t[]>(kStackCopyBytes + kStackCopyPad);
    maxFrames_.store(maxFrames, std::memory_order_release);
}

void ThreadPcSampler::EnableMarks(const std::atomic<std::uint64_t>& mark)
{
    if (head_.load(std::memory_order_relaxed) != 0 || mark_.load(std::memory_order_relaxed))
        return;
    markRing_ = std::make_unique<std::uint64_t[]>(kRingSize);
    timeRing_ = std::make_unique<std::uint64_t[]>(kRingSize);
    timeline_.reserve(kMaxTimelineRows);
    mark_.store(&mark, std::memory_order_release);
}

void ThreadPcSampler::EnableTag(const std::atomic<std::uint8_t>& tag, std::vector<std::string> names)
{
    if (head_.load(std::memory_order_relaxed) != 0 || tagOffset_.load(std::memory_order_relaxed) != kNoTag)
        return;
    const auto* const block   = tlsBlockOf(NtCurrentTeb());
    const auto* const address = reinterpret_cast<const std::uint8_t*>(&tag);
    if (!block || address < block || static_cast<std::size_t>(address - block) >= (1u << 20))
        return;
    tagNames_ = std::move(names);
    tagOffset_.store(static_cast<std::size_t>(address - block), std::memory_order_release);
}

// Registers pointing into the original slice are rebased into the copy before each step, since
// frame-pointer frames derive Rsp from them. The walk is complete only at a null return address
// or the top of a fully copied stack.
void ThreadPcSampler::walkStack(const void* captured, std::size_t copied, bool full, std::uint64_t* slot) noexcept
{
    CONTEXT     context = *static_cast<const CONTEXT*>(captured);
    const auto  limit   = maxFrames_.load(std::memory_order_relaxed);
    auto*       frames  = slot + 1;
    const auto  lo      = context.Rsp;
    const auto  hi      = lo + copied;
    const auto  copy    = reinterpret_cast<std::uint64_t>(stackCopy_.get());
    const auto  copyEnd = copy + copied;
    const auto  delta   = copy - lo;
    std::size_t depth   = 0;
    bool        leaf    = true;
    bool        done    = false;
    DWORD64*    regs[]  = { &context.Rax, &context.Rcx, &context.Rdx, &context.Rbx, &context.Rbp, &context.Rsi, &context.Rdi, &context.R8, &context.R9, &context.R10, &context.R11, &context.R12, &context.R13, &context.R14, &context.R15, &context.Rsp };
    frames[depth++]     = context.Rip;
    while (copied)
    {
        if (depth >= limit)
            break;
        for (auto* reg : regs)
            if (*reg >= lo && *reg < hi)
                *reg += delta;
        if (context.Rsp < copy || context.Rsp >= copyEnd)
            break;
        DWORD64 imageBase = 0;
        auto*   entry     = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
        if (entry)
        {
            frames[depth - 1]   = imageBase + entry->BeginAddress;
            PVOID   handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, entry, &context, &handlerData, &establisher, nullptr);
        }
        else if (leaf)
        {
            context.Rip = *reinterpret_cast<const std::uint64_t*>(context.Rsp);
            context.Rsp += 8;
        }
        else
            break;
        leaf = false;
        if (!context.Rip || (full && context.Rsp >= copyEnd))
        {
            done = true;
            break;
        }
        if (!RtlPcToFileHeader(reinterpret_cast<PVOID>(context.Rip), reinterpret_cast<PVOID*>(&imageBase)))
            break;
        frames[depth++] = context.Rip;
    }
    slot[0] = depth | (done ? 0 : kTruncatedBit);
}

void ThreadPcSampler::run() noexcept
{
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer)
        return;
    HANDLE        thread  = nullptr;
    const NT_TIB* teb     = nullptr;
    std::uint32_t current = 0;
    while (!stopping_.load(std::memory_order_relaxed))
    {
        LARGE_INTEGER due{};
        due.QuadPart = -20'000; // 2 ms
        if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(timer, INFINITE) != WAIT_OBJECT_0)
            break;
        const auto        frames    = maxFrames_.load(std::memory_order_acquire);
        const auto        tagOffset = tagOffset_.load(std::memory_order_acquire);
        const auto        cap       = frames ? kStackRingSize : kRingSize;
        const auto* const mark      = mark_.load(std::memory_order_acquire);
        const auto        wanted    = target_.load(std::memory_order_relaxed);
        if (wanted != current)
        {
            if (thread)
                CloseHandle(thread);
            thread  = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | ((frames || tagOffset != kNoTag) ? THREAD_QUERY_LIMITED_INFORMATION : 0), FALSE, wanted);
            teb     = (thread && (frames || tagOffset != kNoTag)) ? tebOf(thread) : nullptr;
            current = wanted;
        }
        if (!thread || SuspendThread(thread) == static_cast<DWORD>(-1))
            continue;
        CONTEXT context{};
        context.ContextFlags = frames ? (CONTEXT_CONTROL | CONTEXT_INTEGER) : CONTEXT_CONTROL;
        const bool    read   = GetThreadContext(thread, &context);
        const bool    build  = buildDepth_.load(std::memory_order_relaxed) > 0;
        std::size_t   copied = 0;
        bool          full   = false;
        std::uint64_t tag    = 0;
        if (read && teb && tagOffset != kNoTag)
            tag = readTag(teb, tagOffset);
        // The mark is read while the target is suspended; another swap thread can advance it afterwards.
        std::uint64_t markValue = 0, stamp = 0;
        if (read && mark)
        {
            markValue = mark->load(std::memory_order_relaxed);
            stamp     = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        if (read && teb && frames)
        {
            const auto base = reinterpret_cast<std::uint64_t>(teb->StackBase);
            const auto low  = reinterpret_cast<std::uint64_t>(teb->StackLimit);
            if (context.Rsp >= low && context.Rsp < base)
            {
                copied = static_cast<std::size_t>(std::min<std::uint64_t>(base - context.Rsp, kStackCopyBytes));
                full   = base - context.Rsp <= kStackCopyBytes;
                std::memcpy(stackCopy_.get(), reinterpret_cast<const void*>(context.Rsp), copied);
            }
        }
        ResumeThread(thread);
        if (!read)
            continue;
        const auto head = head_.load(std::memory_order_relaxed);
        if (head - tail_.load(std::memory_order_acquire) >= cap)
        {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (frames)
            walkStack(&context, copied, full, stackRing_.get() + (head % cap) * (frames + 1));
        ring_[head % cap] = context.Rip | (tag << kTagShift) | (build ? kBuildBit : 0);
        if (mark)
        {
            markRing_[head % cap] = markValue;
            timeRing_[head % cap] = stamp;
        }
        head_.store(head + 1, std::memory_order_release);
    }
    if (thread)
        CloseHandle(thread);
    CloseHandle(timer);
}

const std::vector<std::uint64_t>* ThreadPcSampler::tallyStack(const std::uint64_t* slot)
{
    const auto depth = static_cast<std::size_t>(slot[0] & 0xffffffffu);
    if (slot[0] & kTruncatedBit)
        ++stacksTruncated_;
    std::vector<std::uint64_t>        key(slot + 1, slot + 1 + depth);
    const std::vector<std::uint64_t>* kept  = nullptr;
    const auto                        found = stackTally_.find(key);
    if (found != stackTally_.end())
    {
        ++found->second;
        kept = &found->first;
    }
    else if (stackTally_.size() >= kMaxDistinctStacks)
        ++stacksDropped_;
    else
        kept = &stackTally_.emplace(std::move(key), 1).first->first;
    ++stacksKept_;
    return kept;
}

void ThreadPcSampler::EndWindow(bool keep)
{
    if (mark_.load(std::memory_order_relaxed))
    {
        drainMarked(keep, {}, ~std::uint64_t{ 0 });
        return;
    }
    const auto head   = head_.load(std::memory_order_acquire);
    auto       tail   = tail_.load(std::memory_order_relaxed);
    const auto cap    = ringCap();
    const auto frames = maxFrames_.load(std::memory_order_relaxed);
    for (; tail != head; ++tail)
    {
        if (keep)
        {
            ++tally_[ring_[tail % cap]];
            ++kept_;
            if (frames)
                tallyStack(stackRing_.get() + (tail % cap) * (frames + 1));
        }
        else
            ++discarded_;
    }
    tail_.store(tail, std::memory_order_release);
}

void ThreadPcSampler::EndWindow(bool keep, std::span<const std::uint64_t> marks, std::uint64_t lastMark)
{
    if (!mark_.load(std::memory_order_relaxed))
    {
        EndWindow(keep);
        return;
    }
    drainMarked(keep, marks, lastMark);
}

void ThreadPcSampler::drainMarked(bool keep, std::span<const std::uint64_t> marks, std::uint64_t lastMark)
{
    const auto head   = head_.load(std::memory_order_acquire);
    auto       tail   = tail_.load(std::memory_order_relaxed);
    const auto cap    = ringCap();
    const auto frames = maxFrames_.load(std::memory_order_relaxed);
    for (; tail != head; ++tail)
    {
        const auto slot = tail % cap;
        if (markRing_[slot] > lastMark)
            break;
        if (keep || std::ranges::find(marks, markRing_[slot]) != marks.end())
        {
            ++tally_[ring_[slot]];
            ++kept_;
            const std::vector<std::uint64_t>* stack = nullptr;
            if (frames)
                stack = tallyStack(stackRing_.get() + slot * (frames + 1));
            if (timeline_.size() < kMaxTimelineRows)
                timeline_.push_back({ markRing_[slot], timeRing_[slot], ring_[slot], stack });
            else
                ++timelineDropped_;
        }
        else
            ++discarded_;
    }
    tail_.store(tail, std::memory_order_release);
}

void ThreadPcSampler::Stop()
{
    stopping_.store(true, std::memory_order_relaxed);
    if (sampler_.joinable())
        sampler_.join();
}

bool ThreadPcSampler::Write(const std::filesystem::path& path)
{
    Stop();
    std::ofstream out(path, std::ios::binary);
    const bool    tagged = tagOffset_.load(std::memory_order_relaxed) != kNoTag;
    out << fmt::format("kept={} discarded={} dropped={} period_us=2000", kept_, discarded_, dropped_.load(std::memory_order_relaxed));
    if (tagged)
    {
        out << " tags=";
        for (std::size_t i = 0; i < tagNames_.size(); ++i)
            out << (i ? "," : "") << tagNames_[i];
    }
    out << '\n';
    for (const auto& [sample, count] : tally_)
    {
        const auto    pc = sample & kPcMask;
        std::string   name;
        std::uint64_t base = 0;
        moduleOf(pc, name, base);
        out << fmt::format("{} {} {:x} {}", (sample & kBuildBit) ? "build" : "other", name, pc - base, count);
        if (tagged)
            out << fmt::format(" {}", (sample >> kTagShift) & 0xff);
        out << '\n';
    }
    return out.good();
}

bool ThreadPcSampler::WriteStacks(const std::filesystem::path& path)
{
    Stop();
    const auto frames = maxFrames_.load(std::memory_order_relaxed);
    if (!frames)
        return false;
    std::ofstream out(path, std::ios::binary);
    out << fmt::format("stacks kept={} dropped={} truncated={} period_us=2000 max_frames={}\n", stacksKept_ - stacksDropped_, stacksDropped_, stacksTruncated_, frames);
    for (const auto& [stack, count] : stackTally_)
    {
        std::string row = fmt::format("{} ", count);
        for (const auto pc : stack)
        {
            std::string   name;
            std::uint64_t base = 0;
            moduleOf(pc, name, base);
            row += fmt::format("{}+{:x};", name, pc - base);
        }
        row.back() = '\n';
        out << row;
    }
    return out.good();
}

bool ThreadPcSampler::WriteTimeline(const std::filesystem::path& path)
{
    Stop();
    if (!mark_.load(std::memory_order_relaxed))
        return false;
    std::unordered_map<const std::vector<std::uint64_t>*, std::size_t> rows;
    std::size_t                                                        row = 0;
    for (const auto& entry : stackTally_)
        rows.emplace(&entry.first, ++row);
    std::ofstream out(path, std::ios::binary);
    const bool    tagged = tagOffset_.load(std::memory_order_relaxed) != kNoTag;
    out << fmt::format("timeline kept={} dropped={} period_us=2000", timeline_.size(), timelineDropped_);
    if (tagged)
    {
        out << " tags=";
        for (std::size_t i = 0; i < tagNames_.size(); ++i)
            out << (i ? "," : "") << tagNames_[i];
    }
    out << '\n';
    for (const auto& sample : timeline_)
    {
        const auto    pc = sample.sample & kPcMask;
        std::string   name;
        std::uint64_t base = 0;
        moduleOf(pc, name, base);
        const auto found = sample.stack ? rows.find(sample.stack) : rows.end();
        out << fmt::format("{} {} {} {} {:x} {}", sample.mark, sample.ns / 1000, (sample.sample & kBuildBit) ? "build" : "other", name, pc - base, found != rows.end() ? std::to_string(found->second) : std::string("-"));
        if (tagged)
            out << fmt::format(" {}", (sample.sample >> kTagShift) & 0xff);
        out << '\n';
    }
    return out.good();
}

} // namespace rerevved::gpu
