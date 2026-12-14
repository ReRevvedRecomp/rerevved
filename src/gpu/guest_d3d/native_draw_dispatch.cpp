#include "native_draw_dispatch.h"

#include "drain_census.h"
#include "guest_memory.h"
#include "guest_page_proofs.h"
#include "lean_hooks.h"
#include "native_draw_hit.h"
#include "native_draw_profile.h"
#include "scene_input_epoch.h"
#include "shadow_race_probe.h"
#include "shadow_reads.h"

#if REREVVED_DEVELOPER
#include "draw_effect_probe.h"
#endif

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <format>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace rerevved::gpu::guest_d3d
{

std::atomic<NativeDrawDispatcher*> nativeDrawDispatcher{ nullptr };
// Removal waits for zero, so a root never touches a dispatcher its owner already destroyed.
std::atomic<std::uint64_t> nativeDrawInFlight{ 0 };
std::atomic<std::uint32_t> nativeShadowRecordEvents{ 0 };
std::atomic<bool>          nativeDrawUiHitsPost{ false };

namespace
{

auto& inFlight = nativeDrawInFlight;

struct Pending;
struct Orphan;
struct ShadowJob;

enum class RootEnd
{
    Complete,
    Unwound,
    Discarded,
    Uncommitted,
};
void finishRoot(Pending& pending, RootEnd end) noexcept;

struct Pending
{
    NativeDrawState*                                owner       = nullptr;
    std::uint32_t                                   depth       = 0;
    std::uint64_t                                   generation  = 0;
    std::uint32_t                                   rootStack   = 0;
    bool                                            unwound     = false;
    bool                                            effectProbe = false;
    bool                                            held        = false;
    GuestBlockProof                                 dirtyClear;
    const std::uint8_t*                             base       = nullptr;
    std::uint32_t                                   pendingEnd = 0;
    NativeDrawSubmission                            submission;
    std::array<std::uint32_t, kNativeDrawHookCount> calls{};
    // Allocated when the root is held, so a thread exit queues it without allocating.
    Orphan*    spare     = nullptr;
    ShadowJob* shadowJob = nullptr;

    // Releases a root on thread exit, touching no other thread_local: other per-thread state may already be destroyed.
    ~Pending();
};

// Teardown only appends its node to one FIFO list; std::mutex is an SRW lock, so locking it allocates nothing.
struct Orphan
{
    NativeDrawState* owner = nullptr;
    Pending          pending;
    Orphan*          next = nullptr;
};

std::mutex               orphanMutex;
Orphan*                  orphanHead = nullptr;
Orphan*                  orphanTail = nullptr;
std::atomic<std::size_t> orphanCount{ 0 };

// The caller holds orphanMutex.
Orphan* unlinkOrphans(const NativeDrawState* owner) noexcept
{
    Orphan *taken = nullptr, **end = &taken;
    for (Orphan** link = &orphanHead; *link;)
    {
        Orphan* node = *link;
        if (node->owner != owner)
        {
            orphanTail = node;
            link       = &node->next;
            continue;
        }
        *link      = node->next;
        node->next = nullptr;
        orphanCount.fetch_sub(1, std::memory_order_relaxed);
        *end = node;
        end  = &node->next;
    }
    if (!orphanHead)
        orphanTail = nullptr;
    return taken;
}

std::timed_mutex                   removalMutex;
std::atomic<NativeDrawDispatcher*> removing{ nullptr };
thread_local bool                  removalHeld = false;

thread_local Pending       active;
thread_local std::uint64_t generations = 0;

constexpr std::size_t slot(NativeDrawHook hook) noexcept
{
    return static_cast<std::size_t>(hook);
}

constexpr std::size_t slot(NativeDrawReason reason) noexcept
{
    return static_cast<std::size_t>(reason);
}

std::atomic<bool>                                                             drawCensusEnabled{ false };
std::array<std::atomic<std::uint64_t>, kNativeDrawHookCount>                  drawCensusRoots{}, drawCensusNested{}, drawCensusUnread{};
std::array<std::array<std::atomic<std::uint64_t>, 256>, kNativeDrawHookCount> drawCensusTile{};

LeanCounter pageProofHits, pageProofQueries;

struct PageProofState
{
    GuestPageProofs      proofs;
    rex::memory::Memory* memory = nullptr;
    std::uint32_t        depth  = 0;
    bool                 hosts  = false;
};

thread_local PageProofState pageProofs;

std::atomic<bool> pageProofHostsOn{ false };

std::optional<unsigned> provenAccess(std::uint32_t address, std::uint32_t last) noexcept
{
    auto& state = pageProofs;
    if (!state.memory)
        return std::nullopt;
    if (state.hosts)
        return state.proofs.Access(address, last, [&state](std::uint32_t low, std::uint32_t high) -> std::optional<GuestPageProofs::PageAnswer>
                                   {
                                       auto* heap = state.memory->LookupHeap(low);
                                       if (!heap || state.memory->LookupHeap(high) != heap)
                                           return std::nullopt;
                                       return GuestPageProofs::PageAnswer{ static_cast<std::uint8_t>(heap->QueryRangeAccess(low, high)), state.memory->virtual_membase() + low + heap->host_address_offset() };
                                   });
    return state.proofs.Access(address, last, [&state](std::uint32_t low, std::uint32_t high) -> std::optional<std::uint8_t>
                               {
                                   auto* heap = state.memory->LookupHeap(low);
                                   if (!heap || state.memory->LookupHeap(high) != heap)
                                       return std::nullopt;
                                   return static_cast<std::uint8_t>(heap->QueryRangeAccess(low, high));
                               });
}

bool hostedProof(std::uint32_t address, std::uint32_t last, unsigned& access, std::uint8_t*& host) noexcept
{
    auto&        state  = pageProofs;
    std::uint8_t answer = 0;
    if ((host = state.proofs.RecentHit(address, last, answer)))
    {
        access = answer;
        return true;
    }
    const auto proven = provenAccess(address, last);
    if (!proven)
        return false;
    access           = *proven;
    auto* const page = state.proofs.RecentHost();
    host             = page ? page + (address & ((1U << GuestPageProofs::kPageShift) - 1)) : state.memory->TranslateVirtual<std::uint8_t*>(address);
    return true;
}

// Stores keep their own proof: a page can lose write access between roots.
LeanCounter                devicePinHits, devicePinProofs;
std::atomic<std::uint64_t> devicePinGeneration{ 1 };

struct DevicePinState
{
    GuestDevicePin       pin;
    rex::memory::Memory* memory = nullptr;
    NativeDrawState*     owner  = nullptr;
};

thread_local DevicePinState devicePin;

void dropDevicePins() noexcept
{
    devicePinGeneration.fetch_add(1, std::memory_order_relaxed);
}

void flushDevicePinCounts() noexcept
{
    auto& pin = devicePin.pin;
    if (pin.hits)
        LeanAdd(devicePinHits, std::exchange(pin.hits, 0));
    if (pin.proofs)
        LeanAdd(devicePinProofs, std::exchange(pin.proofs, 0));
}

std::optional<unsigned> pinnedAccess(std::uint32_t address, std::uint32_t last) noexcept
{
    auto& pin = devicePin.pin;
    if (!pin.length || !active.depth || active.owner != devicePin.owner)
        return std::nullopt;
    if (const auto access = pin.Access(address, last, devicePinGeneration.load(std::memory_order_relaxed)))
        return static_cast<unsigned>(*access);
    return std::nullopt;
}

NativeDrawDeviceView pinnedDeviceView() noexcept
{
    auto& state = devicePin;
    auto& pin   = state.pin;
    if (!pin.length || !active.depth || active.owner != state.owner || !state.memory || pin.generation != devicePinGeneration.load(std::memory_order_relaxed) ||
        !(pin.access & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
        return {};
    return { state.memory->TranslateVirtual<const std::uint8_t*>(pin.base), pin.base, pin.length, &pin.hits, &devicePinGeneration, pin.generation };
}

bool readViewed(const NativeDrawDeviceView& device, NativeDrawWordReader read, const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
{
    return device.Word(address, value) || read(base, address, value);
}

void proveDevicePin(NativeDrawState* owner, std::uint32_t graphics) noexcept
{
    auto& state  = devicePin;
    auto* kernel = rex::system::kernel_state();
    auto* memory = kernel ? kernel->memory() : nullptr;
    if (!memory || memory != state.memory || owner != state.owner)
        state.pin.Drop();
    state.memory = memory;
    state.owner  = owner;
    if (!memory)
        return;
    state.pin.Prove(graphics, static_cast<std::uint32_t>(kShadowBytes), devicePinGeneration.load(std::memory_order_relaxed), [memory](std::uint32_t low, std::uint32_t high) -> std::optional<std::uint8_t>
                    {
                        auto* heap = memory->LookupHeap(low);
                        if (!heap || memory->LookupHeap(high) != heap)
                            return std::nullopt;
                        const auto access = static_cast<std::uint8_t>(heap->QueryRangeAccess(low, high));
                        if (!(access & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
                            return std::nullopt;
                        return access;
                    });
}

bool readKernelWord(const std::uint8_t*, std::uint32_t address, std::uint32_t& value)
{
    if (const auto& pin = devicePin.pin; pageProofs.hosts && address <= 0xFFFFFFFCU && (!pin.length || address < pin.base || address + 3 - pin.base >= pin.length))
    {
        unsigned      access = 0;
        std::uint8_t* host   = nullptr;
        if (hostedProof(address, address + 3, access, host))
        {
            if (!(access & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
                return false;
            std::uint32_t raw = 0;
            std::memcpy(&raw, host, sizeof(raw));
            value = rex::byte_swap(raw);
            return true;
        }
    }
    else if (address <= 0xFFFFFFFCU)
    {
        rex::memory::Memory*    proofMemory = nullptr;
        std::optional<unsigned> proven      = pinnedAccess(address, address + 3);
        if (proven)
            proofMemory = devicePin.memory;
        else if ((proven = provenAccess(address, address + 3)))
            proofMemory = pageProofs.memory;
        if (proven)
        {
            if (!(*proven & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
                return false;
            std::uint32_t raw = 0;
            std::memcpy(&raw, proofMemory->TranslateVirtual<const std::uint8_t*>(address), sizeof(raw));
            value = rex::byte_swap(raw);
            return true;
        }
    }
    auto* kernel = rex::system::kernel_state();
    if (!kernel || !kernel->memory() || address > 0xFFFFFFFCU)
        return false;
    auto*      memory = kernel->memory();
    auto*      heap   = memory->LookupHeap(address);
    const auto last   = address + 3;
    if (!heap || memory->LookupHeap(last) != heap ||
        !(static_cast<unsigned>(heap->QueryRangeAccess(address, last)) & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
        return false;
    std::uint32_t raw = 0;
    std::memcpy(&raw, memory->TranslateVirtual<const std::uint8_t*>(address), sizeof(raw));
    value = rex::byte_swap(raw);
    return true;
}

// The chain repeats the work of a root the lane declines, so these stay apart until the lane keeps the root.
struct LaneCounts
{
    bool          speculative = false;
    std::uint64_t pageHits = 0, pageQueries = 0;
    std::uint64_t pinHits = 0;
};

thread_local LaneCounts laneCounts;

const std::uint8_t* kernelBlockSource(std::uint32_t address, std::size_t size)
{
    auto* kernel = rex::system::kernel_state();
    if (!kernel || !kernel->memory() || !size || address > 0xFFFFFFFFU - (size - 1))
        return nullptr;
    auto*      memory = kernel->memory();
    auto*      heap   = memory->LookupHeap(address);
    const auto last   = static_cast<std::uint32_t>(address + (size - 1));
    if (!heap || memory->LookupHeap(last) != heap ||
        !(static_cast<unsigned>(heap->QueryRangeAccess(address, last)) & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
        return nullptr;
    return memory->TranslateVirtual<const std::uint8_t*>(address);
}

bool readKernelBlock(const std::uint8_t*, std::uint32_t address, std::span<std::uint8_t> bytes)
{
    const auto* source = kernelBlockSource(address, bytes.size());
    if (!source)
        return false;
    std::memcpy(bytes.data(), source, bytes.size());
    return true;
}

// For a read that races guest threads, which may decommit the page.
bool readKernelBlockGuarded(std::uint32_t address, std::span<std::uint8_t> bytes)
{
    const auto* source = kernelBlockSource(address, bytes.size());
    return source && CopyGuestGuarded(bytes.data(), source, bytes.size());
}

bool writableKernel(const std::uint8_t*, std::uint32_t address, std::uint32_t size)
{
    const auto needed = static_cast<unsigned>(rex::memory::PageAccess::kReadWrite);
    if (size && address >= 0x10000 && address <= 0xFFFFFFFFU - (size - 1))
        if (const auto proven = provenAccess(address, address + size - 1))
            return (*proven & needed) == needed;
    auto* kernel = rex::system::kernel_state();
    if (!kernel || !kernel->memory() || !size || address < 0x10000 || address > 0xFFFFFFFFU - (size - 1))
        return false;
    auto*      memory = kernel->memory();
    auto*      heap   = memory->LookupHeap(address);
    const auto last   = address + size - 1;
    return heap && memory->LookupHeap(last) == heap && (static_cast<unsigned>(heap->QueryRangeAccess(address, last)) & needed) == needed;
}

bool writeKernelWord(const std::uint8_t* base, std::uint32_t address, std::uint32_t value)
{
    if (pageProofs.hosts && address >= 0x10000 && address <= 0xFFFFFFFCU)
    {
        unsigned      access = 0;
        std::uint8_t* host   = nullptr;
        if (hostedProof(address, address + 3, access, host))
        {
            const auto needed = static_cast<unsigned>(rex::memory::PageAccess::kReadWrite);
            if ((access & needed) != needed)
                return false;
            const std::uint32_t raw = rex::byte_swap(value);
            std::memcpy(host, &raw, sizeof(raw));
            return true;
        }
    }
    if (!writableKernel(base, address, 4))
        return false;
    const std::uint32_t raw = rex::byte_swap(value);
    std::memcpy(rex::system::kernel_state()->memory()->TranslateVirtual<std::uint8_t*>(address), &raw, sizeof(raw));
    return true;
}

std::optional<std::pair<NativeDrawHook, std::uint32_t>> expectedChild(NativeDrawHook root) noexcept
{
    switch (root)
    {
        case NativeDrawHook::IndexedUp:
            return std::pair{ NativeDrawHook::IndexedUpLowerer, kIndexedUpLowererReturn };
        case NativeDrawHook::NonindexedUp:
            return std::pair{ NativeDrawHook::NonindexedSink, kNonindexedSinkReturn };
        default:
            return std::nullopt;
    }
}

bool orphanChild(NativeDrawHook hook, std::uint32_t caller) noexcept
{
    return (hook == NativeDrawHook::IndexedUpLowerer && caller == kIndexedUpLowererReturn) ||
           (hook == NativeDrawHook::NonindexedSink && caller == kNonindexedSinkReturn);
}

void addCounters(NativeDrawFrameCounters& counters, const std::array<std::uint32_t, kNativeDrawHookCount>& calls, const NativeDrawSubmission& submission, bool unwound)
{
    for (std::size_t i = 0; i < kNativeDrawHookCount; ++i)
        counters.invocations[i] += calls[i];
    counters.nested += submission.nested;
    if (unwound)
        ++counters.abandoned;
}

ShadowWorkerStats shadowWorkerStats;

// Relaxed atomics: a snapshot is not one instant.
struct DrainSiteCounters
{
    std::atomic<std::uint64_t>                calls{ 0 }, jobsSum{ 0 }, jobsMax{ 0 };
    std::array<std::atomic<std::uint64_t>, 5> jobsAtEntry{};
    std::array<std::atomic<std::uint64_t>, 3> workerState{};
    std::array<std::atomic<std::uint64_t>, 4> exits{};
    std::array<std::atomic<std::uint64_t>, 4> waitNanoseconds{};
};

struct DrainCounters
{
    std::array<DrainSiteCounters, kNativeDrawDrainSiteCount> sites;
    std::array<std::atomic<std::uint64_t>, 3>                jobs{};
    std::array<std::atomic<std::uint64_t>, 3>                jobNanoseconds{};
};

DrainCounters drainCounters;

void resetDrainCounters() noexcept
{
    const auto zero = [](auto& values)
    {
        for (auto& value : values)
            value.store(0, std::memory_order_relaxed);
    };
    for (auto& site : drainCounters.sites)
    {
        site.calls.store(0, std::memory_order_relaxed);
        site.jobsSum.store(0, std::memory_order_relaxed);
        site.jobsMax.store(0, std::memory_order_relaxed);
        zero(site.jobsAtEntry);
        zero(site.workerState);
        zero(site.exits);
        zero(site.waitNanoseconds);
    }
    zero(drainCounters.jobs);
    zero(drainCounters.jobNanoseconds);
}

enum class DrainExit : std::size_t
{
    Entry,  // nothing was outstanding when the drain sampled the queue
    Spin,   // finished while the drain polled without the lock
    Locked, // finished by the time the lock was taken, with no condition-variable wait
    Wait,   // blocked on the condition variable
};

constexpr std::size_t kWorkerRunning = 0, kWorkerPolling = 1, kWorkerAsleep = 2;

enum class JobClass : std::uint8_t
{
    Hit,
    Ended,
    Other,
};

struct DrainHelpHooks
{
    std::function<void(NativeDrawHit&, NativeDrawHitPrepared&)>                                   join;
    std::function<void(const NativeDrawHit&, const NativeDrawHitPrepared&, NativeDrawHitResult&)> prepare;
    bool                                                                                          drains = false, worker = false;
    std::function<void()>                                                                         workerStarted;
    std::function<void(NativeDrawPrepareStage, NativeDrawHit*)>                                   workerProbe;
};

// Set while a prepare or join callback runs: a drain from one returns at once, since the draw worker may wait for it.
thread_local bool nativeDrawPreparing = false;

struct PreparingScope
{
    PreparingScope() noexcept
    {
        nativeDrawPreparing = true;
    }

    ~PreparingScope()
    {
        nativeDrawPreparing = false;
    }
};

constexpr std::uint32_t kHelpIndexFlag = 0x80000000U, kHelpIndexMask = 0x7FFFFFFFU;

std::atomic<std::uint64_t> helpIndexStartForTest{ 0 };
std::atomic<bool>          workerCreateFailForTest{ false };
std::atomic<bool>          helperCreateFailForTest{ false };

class DrawSequencer
{
public:
    DrawSequencer(std::size_t capacity, std::uint32_t spinMicroseconds, std::function<void()> started = {}, bool drainStats = false, bool drainCensus = false, DrainHelpHooks helpHooks = {})
    : capacity(capacity ? capacity : 1)
    , spin(spinMicroseconds)
    , statsOn(drainStats)
    , countJobs(spinMicroseconds != 0 || drainStats)
    , census(drainCensus)
    , timed(drainStats || drainCensus)
    , help(helpHooks.join && helpHooks.prepare)
    , hooks(std::move(helpHooks))
    , slowDrain(drainStats || help)
    {
        if (help)
        {
            // Hits outstanding are at most a full queue plus the batch the worker took from a full queue.
            ringMask = std::bit_ceil(2 * this->capacity + 2) - 1;
            ring     = std::make_unique<HelpSlot[]>(ringMask + 1);
            if (const auto start = helpIndexStartForTest.exchange(0, std::memory_order_relaxed)) [[unlikely]]
            {
                helpPublished = start;
                joinNext.store(start + 1, std::memory_order_relaxed);
                claimCursor.store(start + 1, std::memory_order_relaxed);
                line.helpPosted.store(start, std::memory_order_relaxed);
            }
        }
        if (help && workerCreateFailForTest.exchange(false, std::memory_order_relaxed)) [[unlikely]]
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        worker = std::thread([this, started = std::move(started)]
                             {
                                 if (started)
                                     started();
                                 run();
                             });
        if (help && hooks.worker)
        {
            try
            {
                OpenNativeConstantFileSupply();
                supplyOpen = true;
                if (helperCreateFailForTest.exchange(false, std::memory_order_relaxed)) [[unlikely]]
                    throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
                helper        = std::thread([this]
                                            {
                                         RunHelper();
                                            });
                helperStarted = true;
            }
            catch (...)
            {
                helperGone.store(true, std::memory_order_release);
                CloseSupply();
                REXLOG_WARN("Native draw prepare worker could not start; the draw worker prepares every hit");
            }
        }
    }

    ~DrawSequencer()
    {
        StopHelper(std::nullopt);
        {
            std::lock_guard lock(mutex);
            stopping = true;
            SignalSpin();
        }
        ready.notify_all();
        worker.join();
        for (std::size_t i = 0; ring && i <= ringMask; ++i)
            if (ring[i].orphan)
                ReleaseNativeDrawHit(std::move(ring[i].orphan));
    }

    DrawSequencer(const DrawSequencer&)            = delete;
    DrawSequencer& operator=(const DrawSequencer&) = delete;

    void RequestHelperStop() noexcept
    {
        if (!helperStarted)
            return;
        helperStop.store(true, std::memory_order_release);
        WakeHelper(true);
    }

    // The join after the exit flag waits out the thread's teardown, which no deadline bounds.
    bool StopHelper(std::optional<std::chrono::steady_clock::time_point> deadline) noexcept
    {
        if (!helperStarted)
            return true;
        RequestHelperStop();
        if (helperGone.load(std::memory_order_acquire))
            return true;
        std::unique_lock lock(stopMutex, std::defer_lock);
        if (deadline)
        {
            if (!lock.try_lock_until(*deadline))
                return false;
        }
        else
            lock.lock();
        if (helperGone.load(std::memory_order_acquire))
            return true;
        while (deadline && !helperExited.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() >= *deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        helper.join();
        helperGone.store(true, std::memory_order_release);
        CloseSupply();
        return true;
    }

    void CloseSupply() noexcept
    {
        if (supplyOpen.exchange(false, std::memory_order_acq_rel))
            CloseNativeConstantFileSupply();
    }

    // A hit the prepare worker may still be reading stays in its slot until the next post or teardown returns it.
    bool RetireHit(std::unique_ptr<NativeDrawHit>& hit) noexcept
    {
        const auto index      = std::exchange(currentHelp, 0);
        nativeDrawHitPrepared = nullptr;
        if (!index)
            return false;
        auto& slot = SlotOf(index);
        if (slot.prepared->givenUp)
            JoinPassed(index);
        if (hooks.worker && !helperGone.load(std::memory_order_acquire))
        {
            auto stolen = HelpTag(index, HelpStolen);
            if (slot.tag.load(std::memory_order_acquire) == stolen)
            {
                slot.orphan = std::move(hit);
                if (slot.tag.compare_exchange_strong(stolen, HelpTag(index, HelpOrphaned), std::memory_order_acq_rel, std::memory_order_acquire))
                    return true;
                hit = std::move(slot.orphan);
            }
        }
        GiveBlock(slot.prepared);
        return false;
    }

    bool OnWorker() const noexcept
    {
        return std::this_thread::get_id() == worker.get_id();
    }

    // Waits while the queue is full; the worker runs its own posts inline.
    void Post(std::function<void()> job)
    {
        if (OnWorker())
        {
            job();
            return;
        }
        std::unique_lock lock(mutex);
        if (jobs.size() - auxQueued >= capacity)
        {
            const auto started = std::chrono::steady_clock::now();
            room.wait(lock, [&]
                      {
                          return jobs.size() - auxQueued < capacity;
                      });
            stats.fullNanoseconds += elapsed(started);
        }
        jobs.push_back({ std::move(job), false, JobClass::Ended });
        CountOutstanding();
        ++stats.posted;
        stats.maxDepth = std::max<std::uint64_t>(stats.maxDepth, jobs.size() - auxQueued);
        SignalSpin();
        const bool wake = waiting;
        stats.wakes += wake;
        lock.unlock();
        if (wake)
            ready.notify_one();
    }

    enum class PostResult
    {
        Posted,
        Full,
        Stopping,
    };

    PostResult TryPost(std::function<void()> job, NativeDrawHit* hit = nullptr)
    {
        if (help) [[unlikely]]
            return TryPostHelped(std::move(job), hit);
        bool wake;
        {
            std::lock_guard lock(mutex);
            if (stopping)
                return PostResult::Stopping;
            if (jobs.size() - auxQueued >= capacity)
                return PostResult::Full;
            jobs.push_back({ std::move(job), false, JobClass::Hit, hit });
            CountOutstanding();
            ++stats.posted;
            stats.maxDepth = std::max<std::uint64_t>(stats.maxDepth, jobs.size() - auxQueued);
            SignalSpin();
            wake = waiting;
            stats.wakes += wake;
        }
        if (wake)
            ready.notify_one();
        return PostResult::Posted;
    }

    PostResult TryPostHelped(std::function<void()> job, NativeDrawHit* hit)
    {
        bool          wake;
        std::uint64_t posted = 0;
        {
            std::lock_guard lock(mutex);
            if (stopping)
                return PostResult::Stopping;
            if (jobs.size() - auxQueued >= capacity)
                return PostResult::Full;
            if (!SlotFree())
                return PostResult::Full;
            if (auto& left = SlotOf(helpPublished + 1).orphan)
                ReleaseNativeDrawHit(std::move(left));
            NativeDrawHitPrepared* const block = TakeBlock();
            try
            {
                jobs.push_back({ std::move(job), false, JobClass::Hit, hit });
            }
            catch (...)
            {
                GiveBlock(block);
                throw;
            }
            PublishHelped(*hit, *block);
            posted = helpPublished;
            CountOutstanding();
            ++stats.posted;
            stats.maxDepth = std::max<std::uint64_t>(stats.maxDepth, jobs.size() - auxQueued);
            SignalSpin();
            wake = waiting;
            stats.wakes += wake;
        }
        if (wake)
            ready.notify_one();
        if (posted && hooks.worker && line.helperWake.load(std::memory_order_seq_cst) == 1 && posted > claimCursor.load(std::memory_order_relaxed))
            WakeHelper(true);
        return PostResult::Posted;
    }

    PostResult TryPostAux(std::function<void()> job, bool shadow = true)
    {
        bool wake;
        {
            std::lock_guard lock(mutex);
            if (stopping)
                return PostResult::Stopping;
            if (jobs.size() >= std::max<std::size_t>(1, capacity / 2))
                return PostResult::Full;
            jobs.push_back({ std::move(job), true, JobClass::Other });
            ++auxQueued;
            CountOutstanding(true);
            if (shadow)
                shadowWorkerStats.NoteAux(auxQueued);
            SignalSpin();
            wake = waiting;
        }
        if (wake)
            ready.notify_one();
        return PostResult::Posted;
    }

    bool Drain(std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt, NativeDrawDrainSite site = NativeDrawDrainSite::Other)
    {
        if (OnWorker())
            return true;
        if (slowDrain) [[unlikely]]
            return DrainSlow(deadline, site);
        return DrainImpl<false>(deadline, nullptr);
    }

    // A prepare callback never waits for a drain.
    bool DrainSlow(std::optional<std::chrono::steady_clock::time_point> deadline, NativeDrawDrainSite site)
    {
        if (nativeDrawPreparing)
            return true;
        const bool helps = !deadline && help && hooks.drains && (site == NativeDrawDrainSite::Resolve || site == NativeDrawDrainSite::ResolveCopyHook);
        if (statsOn)
            return DrainCounted(deadline, site, helps);
        if (helps)
            Help();
        return DrainImpl<false>(deadline, nullptr);
    }

    bool DrainForRemoval(std::chrono::steady_clock::time_point deadline)
    {
        if (OnWorker())
            return true;
        RequestHelperStop();
        const bool drained = Drain(deadline, NativeDrawDrainSite::Other);
        const bool stopped = StopHelper(deadline);
        return drained && stopped;
    }

    NativeDrawSequencerStats Stats() const
    {
        std::lock_guard lock(mutex);
        auto            snapshot = stats;
        snapshot.ran += finished.load(std::memory_order_relaxed);
        // Read before the call count, which a polling drain raises first.
        snapshot.drainPolls      = drainPolls.load(std::memory_order_relaxed);
        snapshot.drainSleeps     = drainSleeps.load(std::memory_order_relaxed);
        snapshot.prefetchJobs    = prefetchJobs.load(std::memory_order_relaxed);
        snapshot.prefetchBatches = prefetchBatches.load(std::memory_order_relaxed);
        snapshot.drainCalls += lockFreeDrains.load(std::memory_order_relaxed);
        snapshot.helpOn                 = help;
        snapshot.helpDrains             = helpDrains.load(std::memory_order_relaxed);
        snapshot.helpJobs               = helpJobs.load(std::memory_order_relaxed);
        snapshot.helpWorkerAhead        = helpWorkerAhead.load(std::memory_order_relaxed);
        snapshot.helpWorkerWaits        = helpWorkerWaits.load(std::memory_order_relaxed);
        snapshot.helpNanoseconds        = helpNanoseconds.load(std::memory_order_relaxed);
        snapshot.prepareOn              = help && hooks.worker && helperStarted;
        snapshot.prepareJobs            = prepareJobs.load(std::memory_order_relaxed);
        snapshot.prepareSteals          = prepareSteals.load(std::memory_order_relaxed);
        snapshot.prepareWakes           = prepareWakes.load(std::memory_order_relaxed);
        snapshot.prepareSpinNanoseconds = prepareSpinNanoseconds.load(std::memory_order_relaxed);
        snapshot.prepareJoinWaits       = prepareJoinWaits.load(std::memory_order_relaxed);
        snapshot.prepareIdleClaims      = prepareIdleClaims.load(std::memory_order_relaxed);
        return snapshot;
    }

private:
    template <bool Counted>
    bool DrainImpl(std::optional<std::chrono::steady_clock::time_point> deadline, [[maybe_unused]] DrainExit* exit)
    {
        if (spin && DrainWithoutLock<Counted>(deadline, exit))
            return true;
        std::unique_lock lock(mutex);
        ++stats.drainCalls;
        if (jobs.empty() && taken == 0)
        {
            if constexpr (Counted)
                *exit = DrainExit::Locked;
            return true;
        }
        const std::size_t main  = (jobs.size() - auxQueued) + (taken - auxTaken);
        const bool        found = main != 0;
        stats.drainedJobs += main - finished.load(std::memory_order_relaxed);
        const auto started = std::chrono::steady_clock::now();
        const auto done    = [&]
        {
            return jobs.empty() && taken == 0;
        };
        bool drained = true;
        if (deadline)
            drained = idle.wait_until(lock, *deadline, done);
        else
            idle.wait(lock, done);
        if (found)
        {
            ++stats.drains;
            stats.drainNanoseconds += elapsed(started);
        }
        return drained;
    }

    bool DrainCounted(std::optional<std::chrono::steady_clock::time_point> deadline, NativeDrawDrainSite site, bool helps)
    {
        const auto began   = std::chrono::steady_clock::now();
        const auto jobsNow = static_cast<std::uint64_t>(outstanding.load(std::memory_order_relaxed));
        const auto state   = workerState.load(std::memory_order_relaxed);
        const auto index   = static_cast<std::size_t>(site < NativeDrawDrainSite::Count ? site : NativeDrawDrainSite::Other);
        auto&      counts  = drainCounters.sites[index];
        const auto bin     = jobsNow == 0 ? 0U : jobsNow <= 3 ? 1U
                                             : jobsNow <= 9   ? 2U
                                             : jobsNow <= 29  ? 3U
                                                              : 4U;
        // Recorded before the wait, so a snapshot taken while the drain is blocked shows it and its backlog.
        counts.calls.fetch_add(1, std::memory_order_relaxed);
        counts.jobsSum.fetch_add(jobsNow, std::memory_order_relaxed);
        for (auto seen = counts.jobsMax.load(std::memory_order_relaxed); seen < jobsNow && !counts.jobsMax.compare_exchange_weak(seen, jobsNow, std::memory_order_relaxed);)
        {
        }
        counts.jobsAtEntry[bin].fetch_add(1, std::memory_order_relaxed);
        counts.workerState[state].fetch_add(1, std::memory_order_relaxed);
        DrainExit exit = DrainExit::Wait;
        if (helps)
            Help();
        const bool drained = DrainImpl<true>(deadline, &exit);
        const auto wait    = elapsed(began);
        if (jobsNow == 0 && exit != DrainExit::Wait)
            exit = DrainExit::Entry;
        counts.exits[static_cast<std::size_t>(exit)].fetch_add(1, std::memory_order_relaxed);
        counts.waitNanoseconds[static_cast<std::size_t>(exit)].fetch_add(wait, std::memory_order_relaxed);
        return drained;
    }

    struct Job;

    void NoteWorkerState(std::size_t state) noexcept
    {
        if (statsOn)
            workerState.store(state, std::memory_order_relaxed);
    }

    // Counts `started` hits that were just prefetched, and the batch with the first of them, before any of them
    // runs, so a drain that returned has seen them.
    std::uint64_t NotePrefetched(std::size_t started, std::uint64_t before) noexcept
    {
        if (started)
        {
            if (!before)
                prefetchBatches.fetch_add(1, std::memory_order_relaxed);
            prefetchJobs.fetch_add(started, std::memory_order_relaxed);
        }
        return started;
    }

    static const HitBlock* HitBlockOf(const Job& job) noexcept
    {
        return job.hit ? &job.hit->block : nullptr;
    }

    static void RunJob(Job& job) noexcept
    {
        try
        {
            job.run();
        }
        catch (...)
        {
        }
    }

    void RunHelped(Job& job) noexcept
    {
        const auto began = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (job.hit)
            ReadyHelped(job.hit->helpIndex & kHelpIndexMask);
        if (timed)
            RunTimed(job, began);
        else
            RunJob(job);
    }

    void RunTimed(Job& job, std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now()) noexcept
    {
        RunJob(job);
        const auto nanoseconds = elapsed(began);
        if (statsOn)
        {
            const auto cls = static_cast<std::size_t>(job.cls);
            drainCounters.jobs[cls].fetch_add(1, std::memory_order_relaxed);
            drainCounters.jobNanoseconds[cls].fetch_add(nanoseconds, std::memory_order_relaxed);
        }
        if (census && !job.aux)
            CountDrainCensusJob(nanoseconds);
    }

    static std::uint64_t elapsed(std::chrono::steady_clock::time_point started) noexcept
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    }

    void run()
    {
        // Its jobs run draw callbacks: a removal from one withdraws without waiting on this thread.
        nativeDrawThreadActive = true;
        std::vector<Job> batch;
        std::unique_lock lock(mutex);
        for (;;)
        {
            // Set under the mutex around the wait, so a poster that finds it
            // clear knows the worker will see its job before it next blocks.
            waiting = true;
            if (jobs.empty())
                NoteWorkerState(kWorkerAsleep);
            ready.wait(lock, [&]
                       {
                           return stopping || !jobs.empty();
                       });
            waiting = false;
            if (jobs.empty())
                return;
            NoteWorkerState(kWorkerRunning);
            batch.swap(jobs);
            taken     = batch.size();
            auxTaken  = auxQueued;
            auxQueued = 0;
            finished.store(0, std::memory_order_relaxed);
            lock.unlock();
            room.notify_all();
            std::uint64_t prefetchedJobs = 0;
            std::size_t   running        = 0;
            prefetchedJobs += NotePrefetched(PrefetchHitsPrime(batch.size(), [&](std::size_t at) noexcept
                                                               {
                                                                   return HitBlockOf(batch[at]);
                                                               }),
                                             prefetchedJobs);
            for (auto& job : batch)
            {
                prefetchedJobs += NotePrefetched(PrefetchHitsAhead(running++, batch.size(), [&](std::size_t at) noexcept
                                                                   {
                                                                       return HitBlockOf(batch[at]);
                                                                   }),
                                                 prefetchedJobs);
                if (help) [[unlikely]]
                    RunHelped(job);
                else if (timed) [[unlikely]]
                    RunTimed(job);
                else
                    RunJob(job);
                job.run = nullptr;
                if (!job.aux)
                    finished.fetch_add(1, std::memory_order_relaxed);
                // Release: what the job wrote is visible to a drain that sees the count drop.
                if (countJobs)
                    outstanding.fetch_sub(1, std::memory_order_release);
                if (census && !job.aux) [[unlikely]]
                    CountDrainCensusFinish();
            }
            batch.clear();
            lock.lock();
            stats.ran += taken - auxTaken;
            taken    = 0;
            auxTaken = 0;
            finished.store(0, std::memory_order_relaxed);
            if (jobs.empty())
                idle.notify_all();
            if (spin && jobs.empty() && !stopping)
            {
                // Cleared under the mutex that posters set it under, so a post
                // after this point is seen by the poll or the recheck below.
                line.spinWake.store(false, std::memory_order_relaxed);
                lock.unlock();
                NoteWorkerState(kWorkerPolling);
                const bool signalled = PollForWork();
                lock.lock();
                if (signalled && !jobs.empty())
                    ++stats.spinTakes;
                else if (!signalled && !stopping)
                    ++stats.spinSleeps;
            }
        }
    }

    // The caller holds the mutex.
    void SignalSpin() noexcept
    {
        if (spin)
            line.spinWake.store(true, std::memory_order_release);
    }

    // The caller holds the mutex, after a push, when jobs are counted lock-free.
    void CountOutstanding(bool aux = false) noexcept
    {
        if (census && !aux) [[unlikely]]
            CountDrainCensusPost();
        if (countJobs)
            outstanding.fetch_add(1, std::memory_order_relaxed);
    }

    static void Pause() noexcept
    {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
    }

    bool PollForWork() const noexcept
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(spin);
        for (std::uint32_t i = 1; !line.spinWake.load(std::memory_order_acquire); ++i)
        {
            Pause();
            if ((i & 31) == 0 && std::chrono::steady_clock::now() >= deadline)
                return false;
        }
        return true;
    }

    template <bool Counted>
    bool DrainWithoutLock(std::optional<std::chrono::steady_clock::time_point> deadline, [[maybe_unused]] DrainExit* exit) noexcept
    {
        auto left = outstanding.load(std::memory_order_acquire);
        if (left == 0)
        {
            if constexpr (Counted)
                *exit = DrainExit::Spin;
            lockFreeDrains.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        const auto now     = std::chrono::steady_clock::now();
        const auto window  = std::chrono::microseconds(spin);
        auto       hardEnd = now + window * kDrainProgressFactor;
        auto       end     = now + window;
        if (deadline && *deadline < hardEnd)
            hardEnd = *deadline;
        if (hardEnd < end)
            end = hardEnd;
        for (std::uint32_t i = 1; end > now; ++i)
        {
            Pause();
            const auto seen = outstanding.load(std::memory_order_acquire);
            if (seen == 0)
            {
                if constexpr (Counted)
                    *exit = DrainExit::Spin;
                lockFreeDrains.fetch_add(1, std::memory_order_relaxed);
                drainPolls.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (seen < left)
            {
                end = std::min(std::chrono::steady_clock::now() + window, hardEnd);
            }
            left = seen;
            if ((i & 31) == 0 && std::chrono::steady_clock::now() >= end)
                break;
        }
        drainSleeps.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    static constexpr std::int64_t kDrainProgressFactor = 8;

    // Each posted hit takes the next index and a ring slot whose tag holds the index and state, so a stale look at
    // a reused slot never matches. A stolen hit stays retained until the prepare worker stops reading it.
    enum HelpState : std::uint64_t
    {
        HelpRaw       = 1,
        HelpClaimed   = 2,
        HelpHeld      = 3,
        HelpPublished = 4,
        HelpPrepared  = 5,
        HelpStolen    = 6,
        HelpLeft      = 7,
        HelpOrphaned  = 8,
    };

    struct HelpSlot
    {
        std::atomic<std::uint64_t>     tag{ 0 };
        NativeDrawHit*                 hit      = nullptr;
        NativeDrawHitPrepared*         prepared = nullptr;
        std::unique_ptr<NativeDrawHit> orphan;
    };

    static constexpr std::uint64_t HelpTag(std::uint64_t index, HelpState state) noexcept
    {
        return (index << 4) | state;
    }

    static constexpr HelpState HelpStateOf(std::uint64_t tag) noexcept
    {
        return static_cast<HelpState>(tag & 15);
    }

    HelpSlot& SlotOf(std::uint64_t index) const noexcept
    {
        return ring[index & ringMask];
    }

    bool SlotFree() const noexcept
    {
        const auto state = HelpStateOf(SlotOf(helpPublished + 1).tag.load(std::memory_order_acquire));
        return state != HelpStolen && state != HelpOrphaned;
    }

    NativeDrawHitPrepared* TakeBlock()
    {
        if (!freeLocal)
            freeLocal = freeShared.exchange(nullptr, std::memory_order_acquire);
        if (auto* block = freeLocal)
        {
            freeLocal   = block->next;
            block->next = nullptr;
            return block;
        }
        blocks.push_back(std::make_unique<NativeDrawHitPrepared>());
        return blocks.back().get();
    }

    // From any thread. Posts take the whole list at once, so no pop meets a push of the same block again.
    void GiveBlock(NativeDrawHitPrepared* block) noexcept
    {
        block->Reset();
        auto head = freeShared.load(std::memory_order_relaxed);
        do
            block->next = head;
        while (!freeShared.compare_exchange_weak(head, block, std::memory_order_release, std::memory_order_relaxed));
    }

    void PublishHelped(NativeDrawHit& hit, NativeDrawHitPrepared& block) noexcept
    {
        const auto index = ++helpPublished;
        auto&      slot  = SlotOf(index);
        slot.hit         = &hit;
        slot.prepared    = &block;
        hit.helpIndex    = kHelpIndexFlag | static_cast<std::uint32_t>(index & kHelpIndexMask);
        slot.tag.store(HelpTag(index, HelpRaw), std::memory_order_release);
        // Sequentially consistent: the prepare worker's last look before it sleeps and this post's look at whether it sleeps meet.
        line.helpPosted.store(index, std::memory_order_seq_cst);
    }

    std::uint64_t ClaimLowest(std::uint64_t from, std::uint64_t last, HelpState to) noexcept
    {
        const auto posted = line.helpPosted.load(std::memory_order_acquire);
        last              = last ? std::min(last, posted) : posted;
        for (auto index = std::max(from, claimCursor.load(std::memory_order_relaxed)); index <= last; ++index)
        {
            auto& tag = SlotOf(index).tag;
            auto  raw = HelpTag(index, HelpRaw);
            if (tag.load(std::memory_order_relaxed) != raw || !tag.compare_exchange_strong(raw, HelpTag(index, to), std::memory_order_acq_rel, std::memory_order_relaxed))
                continue;
            Probe(NativeDrawPrepareStage::Claiming, SlotOf(index).hit);
            ClaimedThrough(index);
            return index;
        }
        return 0;
    }

    void ClaimedThrough(std::uint64_t index) noexcept
    {
        for (auto seen = claimCursor.load(std::memory_order_relaxed); seen <= index && !claimCursor.compare_exchange_weak(seen, index + 1, std::memory_order_relaxed);)
        {
        }
    }

    // Joins every unjoined hit through `index` in post order, under the join lock. A join that threw before
    // applying its delta stops the run.
    bool JoinThrough(std::uint64_t index, bool ownTurn) noexcept
    {
        std::unique_lock lock(joinMutex, std::try_to_lock);
        if (!lock.owns_lock())
        {
            if (std::this_thread::get_id() == worker.get_id())
                prepareJoinWaits.fetch_add(1, std::memory_order_relaxed);
            lock.lock();
        }
        const PreparingScope preparing;
        auto                 next = joinNext.load(std::memory_order_relaxed);
        for (; next <= index; ++next)
        {
            auto& block = *SlotOf(next).prepared;
            if (block.givenUp)
                break;
            try
            {
                hooks.join(*SlotOf(next).hit, block);
                block.joined = true;
            }
            catch (...)
            {
                // A join marks the block when it applies its delta: one that threw after that keeps its failure for
                // the finish, which raises it where a join of its own would.
                if (block.joined)
                {
                    if (!block.joinFailure)
                        block.joinFailure = std::current_exception();
                }
                else
                {
                    block.givenUp = ownTurn;
                    break;
                }
            }
        }
        joinNext.store(next, std::memory_order_release);
        return SlotOf(index).prepared->joined;
    }

    void JoinPassed(std::uint64_t index) noexcept
    {
        const std::lock_guard lock(joinMutex);
        if (joinNext.load(std::memory_order_relaxed) == index)
            joinNext.store(index + 1, std::memory_order_release);
    }

    // A speculative failure is discarded, so the finish prepares the hit again on its own turn.
    void RunPrepare(std::uint64_t index, NativeDrawHitResult& result, bool helped, bool early) noexcept
    {
        auto& slot    = SlotOf(index);
        result.helped = helped;
        result.early  = early;
        const PreparingScope preparing;
        try
        {
            hooks.prepare(*slot.hit, *slot.prepared, result);
            if ((helped || early) && result.failure)
                result.Reset();
        }
        catch (...)
        {
            result.Reset();
        }
    }

    void PrepareHeld(std::uint64_t index, bool helped, bool early = false) noexcept
    {
        auto& slot = SlotOf(index);
        if (JoinThrough(index, !helped && !early))
            RunPrepare(index, slot.prepared->result, helped, early);
        slot.tag.store(HelpTag(index, HelpPrepared), std::memory_order_release);
        if (helped)
            slot.tag.notify_all();
    }

    // A hit the draw worker took back is never written.
    void PrepareClaimed(std::uint64_t index) noexcept
    {
        auto&          slot   = SlotOf(index);
        NativeDrawHit* hit    = slot.hit;
        auto&          block  = *slot.prepared;
        auto&          result = block.helper;
        Probe(NativeDrawPrepareStage::Claimed, hit);
        if (JoinThrough(index, false))
            RunPrepare(index, result, true, false);
        Probe(NativeDrawPrepareStage::Prepared, hit);
        auto claimed = HelpTag(index, HelpClaimed);
        if (slot.tag.compare_exchange_strong(claimed, HelpTag(index, HelpPublished), std::memory_order_acq_rel, std::memory_order_acquire))
        {
            // Published: the draw worker owns the hit now, and this is the last write to it.
            prepareJobs.fetch_add(1, std::memory_order_relaxed);
            slot.tag.notify_all();
            Probe(NativeDrawPrepareStage::Published, nullptr);
        }
        else
        {
            result.Reset();
            prepareSteals.fetch_add(1, std::memory_order_relaxed);
            LeaveStolen(index);
        }
        Probe(NativeDrawPrepareStage::Left, nullptr);
    }

    void LeaveStolen(std::uint64_t index) noexcept
    {
        auto& slot = SlotOf(index);
        for (;;)
        {
            auto seen = slot.tag.load(std::memory_order_acquire);
            if (seen == HelpTag(index, HelpStolen))
            {
                if (slot.tag.compare_exchange_strong(seen, HelpTag(index, HelpLeft), std::memory_order_acq_rel, std::memory_order_acquire))
                    return;
                continue;
            }
            if (seen == HelpTag(index, HelpOrphaned))
            {
                // The hit stays in its slot for the post that reuses it, or the sequencer's end, to pool: the draw worker
                // never waits on the pool lock.
                GiveBlock(slot.prepared);
                slot.tag.store(HelpTag(index, HelpLeft), std::memory_order_release);
            }
            return;
        }
    }

    void Probe(NativeDrawPrepareStage stage, NativeDrawHit* hit) const noexcept
    {
        if (!hooks.workerProbe) [[likely]]
            return;
        try
        {
            hooks.workerProbe(stage, hit);
        }
        catch (...)
        {
        }
    }

    static void WaitForChange(const std::atomic<std::uint64_t>& tag, std::uint64_t seen, std::chrono::steady_clock::time_point deadline) noexcept
    {
        for (std::uint32_t i = 1; tag.load(std::memory_order_acquire) == seen; ++i)
        {
            Pause();
            if ((i & 31) == 0 && std::chrono::steady_clock::now() >= deadline)
                return;
        }
    }

    void ReadyHelped(std::uint32_t low) noexcept
    {
        const auto posted     = line.helpPosted.load(std::memory_order_acquire);
        const auto index      = posted - ((posted - low) & kHelpIndexMask);
        currentHelp           = index;
        nativeDrawHitPrepared = SlotOf(index).prepared;
        if (hooks.worker) [[unlikely]]
            WakeHelper(false, index);
        auto& tag = SlotOf(index).tag;
        auto  raw = HelpTag(index, HelpRaw);
        if (tag.compare_exchange_strong(raw, HelpTag(index, HelpHeld), std::memory_order_acq_rel, std::memory_order_acquire))
        {
            ClaimedThrough(index);
            PrepareHeld(index, false);
            return;
        }
        bool                                  waited = false, timed = false;
        std::chrono::steady_clock::time_point stealAt;
        for (;;)
        {
            const auto seen  = tag.load(std::memory_order_acquire);
            const auto state = HelpStateOf(seen);
            if (state == HelpPrepared || state == HelpPublished)
            {
                auto& block      = *SlotOf(index).prepared;
                block.fromHelper = state == HelpPublished;
                if (joinNext.load(std::memory_order_acquire) <= index)
                    JoinThrough(index, true);
                return;
            }
            if (state == HelpClaimed)
            {
                if (!timed)
                {
                    timed   = true;
                    stealAt = std::chrono::steady_clock::now() + std::chrono::microseconds(spin);
                }
                if (helperGone.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= stealAt)
                {
                    auto claimed = seen;
                    if (tag.compare_exchange_strong(claimed, HelpTag(index, HelpStolen), std::memory_order_acq_rel, std::memory_order_acquire))
                    {
                        if (JoinThrough(index, true))
                            RunPrepare(index, SlotOf(index).prepared->result, false, false);
                        return;
                    }
                    continue;
                }
            }
            if (const auto later = ClaimLowest(index + 1, 0, HelpHeld))
            {
                PrepareHeld(later, false, true);
                helpWorkerAhead.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (state == HelpClaimed)
            {
                if (!waited)
                {
                    waited = true;
                    helpWorkerWaits.fetch_add(1, std::memory_order_relaxed);
                }
                WaitForChange(tag, seen, stealAt);
                continue;
            }
            helpWorkerWaits.fetch_add(1, std::memory_order_relaxed);
            tag.wait(seen, std::memory_order_acquire);
        }
    }

    void Help() noexcept
    {
        const auto    last     = line.helpPosted.load(std::memory_order_acquire);
        const auto    began    = std::chrono::steady_clock::now();
        std::uint64_t prepared = 0;
        while (const auto index = last ? ClaimLowest(1, last, HelpHeld) : 0)
        {
            PrepareHeld(index, true);
            ++prepared;
        }
        if (!prepared)
            return;
        helpDrains.fetch_add(1, std::memory_order_relaxed);
        helpJobs.fetch_add(prepared, std::memory_order_relaxed);
        helpNanoseconds.fetch_add(elapsed(began), std::memory_order_relaxed);
    }

    bool Claimable() const noexcept
    {
        return line.helpPosted.load(std::memory_order_seq_cst) >= claimCursor.load(std::memory_order_relaxed);
    }

    void RunHelper() noexcept
    {
        constexpr std::uint32_t kSpinPasses = 32, kSleepPasses = 256;
        std::uint32_t           idlePasses = 0;
        nativeDrawThreadActive             = true;
        SetNativeConstantFileRole(NativeConstantFileRole::PrepareWorker);
        if (hooks.workerStarted)
            hooks.workerStarted();
        while (!helperStop.load(std::memory_order_acquire))
        {
            if (const auto index = ClaimLowest(1, 0, HelpClaimed))
            {
                idlePasses = 0;
                PrepareClaimed(index);
                continue;
            }
            const auto began    = std::chrono::steady_clock::now();
            const auto deadline = began + std::chrono::microseconds(spin);
            bool       found    = false;
            for (std::uint32_t i = 1; !helperStop.load(std::memory_order_relaxed); ++i)
            {
                if (Claimable())
                {
                    found = true;
                    break;
                }
                Pause();
                if ((i & 31) == 0 && std::chrono::steady_clock::now() >= deadline)
                    break;
            }
            prepareSpinNanoseconds.fetch_add(elapsed(began), std::memory_order_relaxed);
            if (found)
            {
                prepareIdleClaims.fetch_add(1, std::memory_order_relaxed);
                if (++idlePasses < kSpinPasses)
                    continue;
                if (idlePasses < kSleepPasses)
                {
                    std::this_thread::yield();
                    continue;
                }
            }
            idlePasses = 0;
            // Asleep is published before the last look, and the waker looks after it publishes the post, so one of them sees the other.
            // The last look claims, not Claimable(), which a lagging cursor keeps true.
            line.helperWake.store(1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (helperStop.load(std::memory_order_relaxed))
            {
                line.helperWake.store(0, std::memory_order_relaxed);
                continue;
            }
            if (const auto index = ClaimLowest(1, 0, HelpClaimed))
            {
                line.helperWake.store(0, std::memory_order_relaxed);
                PrepareClaimed(index);
                continue;
            }
            line.helperWake.wait(1, std::memory_order_relaxed);
        }
        // A join still waits for the thread's teardown after this, which no deadline bounds; it is never detached.
        helperExited.store(true, std::memory_order_release);
    }

    void WakeHelper(bool always, std::uint64_t index = 0) noexcept
    {
        if (!always)
        {
            const auto posted = line.helpPosted.load(std::memory_order_acquire);
            const auto first  = std::max(claimCursor.load(std::memory_order_relaxed), index + 1);
            if (posted < first + 1)
                return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (line.helperWake.load(std::memory_order_relaxed) == 1 && line.helperWake.exchange(0, std::memory_order_relaxed) == 1)
        {
            line.helperWake.notify_one();
            prepareWakes.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const std::size_t          capacity;
    const std::uint32_t        spin;
    const bool                 statsOn, countJobs;
    const bool                 census, timed;
    std::atomic<std::uint64_t> prefetchJobs{ 0 }, prefetchBatches{ 0 };
    std::atomic<std::size_t>   workerState{ kWorkerAsleep };

    // The poll flag and the last hit index published share one cache line, so the split adds none to a post.
    struct alignas(64) PostLine
    {
        std::atomic<bool>          spinWake{ false };
        std::atomic<std::uint64_t> helpPosted{ 0 };
        std::atomic<std::uint32_t> helperWake{ 0 };
    };

    PostLine                line;
    mutable std::mutex      mutex;
    std::condition_variable ready, room, idle;

    struct Job
    {
        std::function<void()> run;
        bool                  aux = false;
        JobClass              cls = JobClass::Other;
        const NativeDrawHit*  hit = nullptr;
    };

    std::vector<Job>            jobs;
    std::size_t                 taken     = 0;
    std::size_t                 auxQueued = 0, auxTaken = 0;
    std::atomic<std::size_t>    finished{ 0 };
    std::atomic<std::size_t>    outstanding{ 0 };
    std::atomic<std::uint64_t>  lockFreeDrains{ 0 }, drainPolls{ 0 }, drainSleeps{ 0 };
    bool                        waiting = false, stopping = false;
    NativeDrawSequencerStats    stats;
    const bool                  help;
    const DrainHelpHooks        hooks;
    const bool                  slowDrain;
    std::uint64_t               ringMask = 0;
    std::unique_ptr<HelpSlot[]> ring;
    std::uint64_t               helpPublished = 0;
    std::atomic<bool>           supplyOpen{ false };
    alignas(64) std::atomic<std::uint64_t> claimCursor{ 1 };
    std::mutex                                          joinMutex;
    std::atomic<std::uint64_t>                          joinNext{ 1 };
    std::vector<std::unique_ptr<NativeDrawHitPrepared>> blocks;
    NativeDrawHitPrepared*                              freeLocal = nullptr;
    std::atomic<NativeDrawHitPrepared*>                 freeShared{ nullptr };
    std::uint64_t                                       currentHelp = 0;
    std::atomic<std::uint64_t>                          helpDrains{ 0 }, helpJobs{ 0 }, helpWorkerAhead{ 0 }, helpWorkerWaits{ 0 }, helpNanoseconds{ 0 };
    std::atomic<bool>                                   helperStop{ false }, helperGone{ false }, helperExited{ false };
    bool                                                helperStarted = false;
    std::timed_mutex                                    stopMutex;
    std::atomic<std::uint64_t>                          prepareJobs{ 0 }, prepareSteals{ 0 }, prepareWakes{ 0 }, prepareSpinNanoseconds{ 0 }, prepareJoinWaits{ 0 }, prepareIdleClaims{ 0 };
    std::thread                                         worker;
    std::thread                                         helper;
};

constexpr std::uint64_t kShadowTimingEvery = 64;

struct ShadowLink
{
    std::atomic<bool> needKeyframe{ false };
};

struct ShadowJob
{
    std::uint64_t                                          thread = 0, epoch = 0, seq = 0;
    std::uint32_t                                          graphics = 0;
    NativeDrawHook                                         hook     = NativeDrawHook::IndexedBuffer;
    std::uint32_t                                          caller   = 0;
    std::array<std::uint32_t, 5>                           arguments{};
    ShadowRecord                                           record;
    bool                                                   hasHeader = false;
    std::array<std::uint8_t, kNativeDrawRepeatHeaderBytes> header{};
    bool                                                   compare = false;
    std::array<std::uint8_t, kShadowBytes>                 snapshot{};
    NativeDrawRepeatAnswer                                 answer;
    std::shared_ptr<ShadowLink>                            link;
    bool                                                   timed                 = false;
    std::uint64_t                                          guestBuildNanoseconds = 0;
};

class ShadowJobPool
{
public:
    static constexpr std::size_t kLimit = 1024;

    // Before the first Acquire, so a release never allocates.
    void Reserve()
    {
        std::lock_guard lock(mutex);
        owned.reserve(kLimit);
        idle.reserve(kLimit);
    }

    ShadowJob* Acquire() noexcept
    {
        try
        {
            std::lock_guard lock(mutex);
            if (!idle.empty())
            {
                auto* job = idle.back();
                idle.pop_back();
                return job;
            }
            if (owned.size() >= kLimit)
                return nullptr;
            owned.push_back(std::make_unique<ShadowJob>());
            return owned.back().get();
        }
        catch (...)
        {
            return nullptr;
        }
    }

    void Release(ShadowJob* job) noexcept
    {
        job->link.reset();
        job->answer = {};
        std::lock_guard lock(mutex);
        idle.push_back(job);
    }

private:
    std::mutex                              mutex;
    std::vector<std::unique_ptr<ShadowJob>> owned;
    std::vector<ShadowJob*>                 idle;
};

struct ShadowWorkerCopy
{
    std::uint64_t                          thread = 0, epoch = 0, expected = 0;
    std::uint32_t                          graphics = 0;
    bool                                   valid    = false;
    std::array<std::uint8_t, kShadowBytes> running{};
};

struct ShadowWorkerCopies
{
    static constexpr std::size_t                           kCopies = 16;
    std::array<std::unique_ptr<ShadowWorkerCopy>, kCopies> copies;
    std::size_t                                            next = 0;
    std::uint64_t                                          tick = 0;
};

// It outlives the sequencer's jobs.
struct ShadowWorkerState
{
    ShadowJobPool      pool;
    ShadowWorkerCopies copies;
};

std::atomic<std::uint32_t> shadowKeyLogged{ 0 }, shadowEntryLogged{ 0 };
std::atomic<std::uint64_t> shadowThreadNumbers{ 0 };

std::uint64_t shadowThreadNumber() noexcept
{
    thread_local const std::uint64_t number = ++shadowThreadNumbers;
    return number;
}

std::atomic<std::uint32_t> shadowPostRefusals{ 0 };

} // namespace

struct NativeDrawState
{
    NativeDrawDispatchConfig config;
    mutable std::mutex       mutex;
    std::uint64_t            sequence = 0;
    NativeDrawFrameCounters  frame, totals;
    // The open frame's number for the guest thread's began, which runs before Count.
    std::atomic<std::uint64_t>       frameNumber{ 0 };
    std::optional<NativeDrawFailure> failure;
    HitDeltaState                    hitDelta;
    std::atomic<std::uint64_t>       shadowEpoch{ 0 };
    std::atomic<bool>                shadowCounted{ false };
    // native_shadow_worker is on and the sequencer exists; set before the dispatcher is installed.
    bool shadowWorkerOn = false;
    // native_scene_lane: the owner's parts, read only under a held in-flight reference.
    std::atomic<const void*> lane{ nullptr };

    std::optional<NativeDrawReason> Classify(const NativeDrawSubmission& submission) const;
    void                            Count(NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason, std::optional<NativeDrawFailure>& raised);
    void                            Finish(Pending& pending, RootEnd end) noexcept;
    void                            FinishRoot(Pending& pending, RootEnd end) noexcept;
    void                            FinishShadow(Pending& pending) noexcept;
    void                            RunShadow(ShadowJob* job) noexcept;
    void                            FinishSplit(Pending& pending, std::unique_ptr<NativeDrawHit> hit) noexcept;
    void                            RunHit(NativeDrawHit* hit) noexcept;
    void                            Conclude(NativeDrawSubmission& submission, const std::array<std::uint32_t, kNativeDrawHookCount>& calls, RootEnd end, NativeDrawHit* hit = nullptr) noexcept;
    bool                            ReadBlock(const std::uint8_t* base, std::uint32_t address, std::span<std::uint8_t> bytes) const;

    ShadowWorkerState shadow;

    // Last, so it drains and joins before the state its jobs use goes.
    std::unique_ptr<DrawSequencer> sequencer;
};

struct NativeDrawAccess
{
    static NativeDrawState* State(NativeDrawDispatcher& dispatcher) noexcept
    {
        return dispatcher.state.get();
    }
};

std::optional<NativeDrawReason> NativeDrawState::Classify(const NativeDrawSubmission& submission) const
{
    if (submission.nestingMismatch)
        return NativeDrawReason::NestingMismatch;
    if (submission.hook == NativeDrawHook::AutomaticIndex)
        return NativeDrawReason::AutomaticIndex;
    if (!submission.stateRead)
        return NativeDrawReason::StateUnreadable;
    return config.admit ? config.admit(submission) : std::optional{ NativeDrawReason::NoNativeRoute };
}

// Caller holds the mutex.
void NativeDrawState::Count(NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason, std::optional<NativeDrawFailure>& raised)
{
    submission.sequence = ++sequence;
    if (config.numberOperation)
        submission.operationMark = config.numberOperation();
    submission.frame = frame.frame;
    ++frame.attempted;
    ++totals.attempted;
    if (!reason)
    {
        ++frame.admitted;
        ++totals.admitted;
    }
    else if (config.mode != NativeDrawMode::Strict)
    {
        ++frame.skipped[slot(*reason)];
        ++totals.skipped[slot(*reason)];
    }
    else
    {
        ++frame.rejected[slot(*reason)];
        ++totals.rejected[slot(*reason)];
        if (!failure)
        {
            failure = NativeDrawFailure{ submission, *reason };
            raised  = failure;
        }
    }
}

bool NativeDrawState::ReadBlock(const std::uint8_t* base, std::uint32_t address, std::span<std::uint8_t> bytes) const
{
    if (config.readBlock)
        return config.readBlock(base, address, bytes);
    if (bytes.size() % 4 || address > 0xFFFFFFFFU - bytes.size())
        return false;
    for (std::size_t offset = 0; offset < bytes.size(); offset += 4)
    {
        std::uint32_t value = 0;
        if (!config.read(base, static_cast<std::uint32_t>(address + offset), value))
            return false;
        for (unsigned i = 0; i < 4; ++i)
            bytes[offset + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
    }
    return true;
}

void NativeDrawState::Finish(Pending& pending, RootEnd end) noexcept
{
    FinishRoot(pending, end);
    // After the root's own posts, so no hit or verdict waits behind its record.
    if (config.shadowRecord) [[unlikely]]
        FinishShadow(pending);
}

void NativeDrawState::FinishRoot(Pending& pending, RootEnd end) noexcept
{
    if (auto hit = TakeNativeDrawHit())
    {
        try
        {
            if (end == RootEnd::Complete)
            {
                FinishSplit(pending, std::move(hit));
                return;
            }
            NoteNativeDrawHitDropped(*hit);
            if (config.hitAbandoned)
                config.hitAbandoned(pending.submission, *hit);
        }
        catch (...)
        {
        }
        ReleaseNativeDrawHit(std::move(hit));
    }
    if (pending.submission.deferral && sequencer)
    {
        try
        {
            struct Ended
            {
                NativeDrawSubmission                            submission;
                std::array<std::uint32_t, kNativeDrawHookCount> calls;
                RootEnd                                         end;
            };

            auto ended = std::make_shared<Ended>(Ended{ pending.submission, pending.calls, end });
            sequencer->Post([this, ended]
                            {
                                Conclude(ended->submission, ended->calls, ended->end);
                            });
            return;
        }
        catch (...)
        {
            try
            {
                sequencer->Drain();
            }
            catch (...)
            {
            }
        }
    }
    if (sequencer && config.splitWorker && !config.defer && end != RootEnd::Unwound && end != RootEnd::Discarded)
    {
        try
        {
            sequencer->Drain();
        }
        catch (...)
        {
        }
    }
    DrawProfileMark(DrawProfileStage::EndDrain);
    Conclude(pending.submission, pending.calls, end);
}

void NativeDrawState::FinishSplit(Pending& pending, std::unique_ptr<NativeDrawHit> hit) noexcept
{
    std::optional<NativeDrawSplitDecline> declined;
    if (!sequencer || !config.splitWorker || config.defer)
        declined = NativeDrawSplitDecline::NoSequencer;
    else
    {
        try
        {
            hit->submission    = pending.submission;
            hit->calls         = pending.calls;
            hit->end           = static_cast<int>(RootEnd::Complete);
            auto* const raw    = hit.get();
            const auto  result = sequencer->TryPost([this, raw]
                                                    {
                                                       RunHit(raw);
                                                    },
                                                    raw);
            if (result == DrawSequencer::PostResult::Posted)
            {
                static_cast<void>(hit.release());
                CountNativeDrawSplitPosted();
                DrawProfileMark(DrawProfileStage::EndDrain);
                return;
            }
            declined = result == DrawSequencer::PostResult::Full ? NativeDrawSplitDecline::QueueFull : NativeDrawSplitDecline::Shutdown;
        }
        catch (...)
        {
            declined = NativeDrawSplitDecline::PostFailed;
        }
    }
    CountNativeDrawSplitInline(*declined);
    if (sequencer)
    {
        try
        {
            sequencer->Drain();
        }
        catch (...)
        {
        }
    }
    Conclude(pending.submission, pending.calls, RootEnd::Complete, hit.get());
    ReleaseNativeDrawHit(std::move(hit));
}

void NativeDrawState::RunHit(NativeDrawHit* raw) noexcept
{
    std::unique_ptr<NativeDrawHit> hit(raw);
    Conclude(hit->submission, hit->calls, static_cast<RootEnd>(hit->end), raw);
    if (raw->helpIndex) [[unlikely]]
        if (sequencer->RetireHit(hit))
            return;
    ReleaseNativeDrawHit(std::move(hit));
}

void NativeDrawState::Conclude(NativeDrawSubmission& submission, const std::array<std::uint32_t, kNativeDrawHookCount>& calls, RootEnd end, NativeDrawHit* hit) noexcept
{
    if (expectedChild(submission.hook) && submission.nested != 1)
        submission.nestingMismatch = true;
    const bool unwound = end == RootEnd::Unwound || end == RootEnd::Discarded;
    if (hit)
    {
        try
        {
            if (config.hitBegan)
                config.hitBegan(submission, *hit);
        }
        catch (...)
        {
        }
    }
    else if (submission.deferral)
    {
        try
        {
            if (!unwound && config.began)
                config.began(submission);
            else if (unwound && config.abandoned)
                config.abandoned(submission);
        }
        catch (...)
        {
        }
    }
    std::optional<NativeDrawReason> reason;
    if (end == RootEnd::Uncommitted)
        reason = NativeDrawReason::UncommittedSinkDraw;
    else if (!unwound)
    {
        try
        {
            // The commit's build runs before admission reads its result.
            if (submission.commit && config.committed)
                config.committed(submission);
        }
        catch (...)
        {
        }
        try
        {
            reason = Classify(submission);
        }
        catch (...)
        {
            reason = NativeDrawReason::DispatchFailure;
        }
    }
    std::optional<NativeDrawFailure> raised;
    bool                             counted = false;
    std::optional<NativeDrawReason>  verdict;
    try
    {
        std::lock_guard lock(mutex);
        addCounters(frame, calls, submission, end == RootEnd::Unwound);
        addCounters(totals, calls, submission, end == RootEnd::Unwound);
        if (unwound)
            return;
        Count(submission, reason, raised);
        counted = true;
        verdict = reason;
    }
    catch (...)
    {
        // Bookkeeping never unwinds into guest code; the lost record has its own reason.
        try
        {
            std::lock_guard lock(mutex);
            if (!counted)
            {
                Count(submission, NativeDrawReason::DispatchFailure, raised);
                counted = true;
                verdict = NativeDrawReason::DispatchFailure;
            }
        }
        catch (...)
        {
        }
    }
    DrawProfileMark(DrawProfileStage::Count);
    if (counted && hit && config.hitRecorded)
    {
        try
        {
            config.hitRecorded(submission, *hit, verdict);
        }
        catch (...)
        {
        }
    }
    else if (counted && config.recorded)
    {
        try
        {
            config.recorded(submission, verdict);
        }
        catch (...)
        {
        }
    }
    else if (hit && !counted && config.hitAbandoned)
    {
        try
        {
            config.hitAbandoned(submission, *hit);
        }
        catch (...)
        {
        }
    }
    DrawProfileMark(DrawProfileStage::Recorded);
    if (!raised)
        return;
    try
    {
        if (config.failed)
            config.failed(*raised);
        else
            REXLOG_ERROR("Native draw dispatch rejected {} from {:#010x}: {}; VS {:#010x}, PS {:#010x}",
                         NativeDrawHookName(raised->submission.hook),
                         raised->submission.caller,
                         NativeDrawReasonName(raised->reason),
                         raised->submission.vertexShader,
                         raised->submission.pixelShader);
    }
    catch (...)
    {
    }
}

namespace
{

Pending::~Pending()
{
    if (!depth)
        return;
    depth        = 0;
    auto* spare  = std::exchange(this->spare, nullptr);
    bool  queued = false;
    if (owner && held && spare)
    {
        spare->owner         = owner;
        spare->pending       = *this;
        spare->pending.owner = nullptr;
        spare->pending.held  = false;
        try
        {
            std::lock_guard lock(orphanMutex);
            (orphanTail ? orphanTail->next : orphanHead) = spare;
            orphanTail                                   = spare;
            orphanCount.fetch_add(1, std::memory_order_release);
            queued = true;
        }
        catch (...)
        {
        }
    }
    if (!queued)
    {
        delete spare;
        if (owner)
            owner->Finish(*this, RootEnd::Unwound);
    }
    owner = nullptr;
    // Released after queueing, so removal that waits for it also drains it.
    inFlight.fetch_sub(1, std::memory_order_release);
}

// Refuse owner's queued orphans oldest-first outside the list lock. Hold the in-flight count and inside-hook
// state across the batch, so a callback removal returns false immediately.
void drainOrphans(NativeDrawState* owner) noexcept
{
    if (!orphanCount.load(std::memory_order_acquire))
        return;
    Orphan* ordered = nullptr;
    try
    {
        std::lock_guard lock(orphanMutex);
        ordered = unlinkOrphans(owner);
    }
    catch (...)
    {
        return;
    }
    const bool inside      = nativeDrawThreadActive;
    nativeDrawThreadActive = true;
    while (ordered)
    {
        std::unique_ptr<Orphan> orphan(std::exchange(ordered, ordered->next));
        orphan->owner->Finish(orphan->pending, RootEnd::Uncommitted);
    }
    nativeDrawThreadActive = inside;
}

void finishRoot(Pending& pending, RootEnd end) noexcept
{
    if (laneCounts.speculative)
        NoteNativeLaneTaken();
    pending.depth = 0;
    pending.held  = false;
    pending.dirtyClear.Clear();
#if REREVVED_DEVELOPER
    if (std::exchange(pending.effectProbe, false))
        if (auto* probe = drawEffectProbe.load(std::memory_order_relaxed))
            probe->AbandonRoot();
#endif
    delete std::exchange(pending.spare, nullptr);
    if (pending.owner)
        pending.owner->Finish(pending, end);
    flushDevicePinCounts();
    pending.owner = nullptr;
    DrawProfileEnd();
    inFlight.fetch_sub(1, std::memory_order_release);
    // Cleared last so a Finish callback that calls Remove sees it is inside a hook.
    nativeDrawThreadActive = false;
}

// The constant flush 0x826ACFF8 and the stores that zero these words run only inside a root's Original (or its
// consume's replay), after this read.
void noteHitMasks(NativeDrawState* state, const NativeDrawSubmission& submission, const std::uint8_t* base, const NativeDrawDeviceView& device) noexcept
{
    const auto                   graphics = submission.Graphics();
    std::array<std::uint32_t, 4> words{};
    HitDeltaMasks                masks;
    bool                         readable = graphics && graphics <= 0xFFFFFFFFU - 0xF;
    try
    {
        for (std::uint32_t i = 0; readable && i < 4; ++i)
            readable = readViewed(device, state->config.read, base, graphics + i * 4, words[i]);
    }
    catch (...)
    {
        readable = false;
    }
    masks.vertex = (std::uint64_t{ words[0] } << 32) | words[1];
    masks.pixel  = (std::uint64_t{ words[2] } << 32) | words[3];
    state->hitDelta.producer.NoteRoot(submission.thread, graphics, readable ? &masks : nullptr);
}

struct ShadowRunning
{
    std::uint64_t                          epoch        = 0;
    std::uint32_t                          graphics     = 0;
    bool                                   needKeyframe = true;
    std::uint8_t                           pending      = 0;
    std::uint64_t                          records = 0, compareTick = 0;
    std::array<std::uint8_t, kShadowBytes> running{}, shadow{};
    ShadowRecord                           record;
    std::shared_ptr<ShadowLink>            link;
    std::uint64_t                          nextSeq = 0;
};

struct ShadowThread
{
    static constexpr std::size_t                         kDevices = 4;
    std::array<std::unique_ptr<ShadowRunning>, kDevices> devices;
    std::size_t                                          next = 0;
};

thread_local ShadowThread  shadowThread;
ShadowRecordStats          shadowStats;
std::atomic<std::uint64_t> shadowEpochs{ 0 };
std::atomic<std::uint32_t> shadowMismatchLogged{ 0 };
constexpr std::uint32_t    kShadowMismatchLogLimit = 32;

bool takeLogSlot(std::atomic<std::uint32_t>& logged) noexcept
{
    auto count = logged.load(std::memory_order_relaxed);
    while (count < kShadowMismatchLogLimit)
    {
        if (logged.compare_exchange_weak(count, count + 1, std::memory_order_relaxed))
            return true;
    }
    return false;
}

bool takeShadowLogSlot() noexcept
{
    return takeLogSlot(shadowMismatchLogged);
}

constexpr std::size_t kShadowCauseWords[] = { 0x3194, 0x3198, 0x2E2C };

std::uint64_t bigEndian64(const std::uint8_t* at) noexcept
{
    std::uint64_t value;
    std::memcpy(&value, at, sizeof(value));
    return std::byteswap(value);
}

std::uint32_t bigEndian32(const std::uint8_t* at) noexcept
{
    std::uint32_t value;
    std::memcpy(&value, at, sizeof(value));
    return std::byteswap(value);
}

ShadowRunning& shadowRunningFor(std::uint32_t graphics, std::uint64_t epoch)
{
    auto&                           thread = shadowThread;
    std::unique_ptr<ShadowRunning>* slot   = nullptr;
    for (auto& device : thread.devices)
    {
        if (device && device->graphics == graphics)
        {
            slot = &device;
            break;
        }
    }
    for (auto& device : thread.devices)
    {
        if (!slot && !device)
            slot = &device;
    }
    if (!slot)
    {
        slot = &thread.devices[thread.next++ % ShadowThread::kDevices];
        shadowStats.NoteEviction();
    }
    if (!*slot)
        *slot = std::make_unique<ShadowRunning>();
    auto& entry = **slot;
    if (entry.graphics != graphics || entry.epoch != epoch)
    {
        entry.graphics     = graphics;
        entry.epoch        = epoch;
        entry.needKeyframe = true;
        entry.pending      = 0;
        entry.records = entry.compareTick = 0;
        entry.link.reset();
        entry.nextSeq = 0;
    }
    return entry;
}

// A torn read only makes this diagnostic's one comparison unreliable.
bool readShadowGuarded(const NativeDrawState& state, const std::uint8_t* base, std::uint32_t address, std::span<std::uint8_t> bytes)
{
    return state.config.readBlock == readKernelBlock ? readKernelBlockGuarded(address, bytes) : state.ReadBlock(base, address, bytes);
}

struct GuestRecordBuild
{
    bool          keyframe = false;
    ShadowRecord* record   = nullptr;
};

void buildRecordFromGuest(void* context, const void* source)
{
    const auto& build = *static_cast<const GuestRecordBuild*>(context);
    BuildShadowRecord(ShadowView(static_cast<const std::uint8_t*>(source), kShadowBytes), build.keyframe, *build.record);
}

// The index buffer pointer, G+0x3094, as the record holds it: the shadow's last bytes are
// always in the record's last segment.
static_assert(0x3094 >= kShadowRecordRegisterBegin && 0x3094 + 4 <= kShadowBytes);

std::uint32_t recordIndexBuffer(const ShadowRecord& record) noexcept
{
    return bigEndian32(record.storage.data() + record.used - (kShadowBytes - 0x3094));
}

void noteShadowWorker(NativeDrawState* state, const NativeDrawSubmission& submission, const std::uint8_t* base, ShadowRunning& entry)
{
    ShadowJob* job       = nullptr;
    bool       candidate = false;
    auto       start     = std::chrono::steady_clock::time_point{};
    bool       timed     = false;
    try
    {
        const auto graphics = submission.Graphics();
        candidate           = entry.records++ % kShadowTimingEvery == kShadowTimingEvery - 1;
        start               = candidate ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        job                 = state->shadow.pool.Acquire();
        if (!job)
        {
            shadowWorkerStats.NoteDropped();
            entry.needKeyframe = true;
            return;
        }
        if (!entry.link)
            entry.link = std::make_shared<ShadowLink>();
        const bool keyframe = entry.link->needKeyframe.exchange(false, std::memory_order_relaxed) || entry.needKeyframe;
        const auto verify   = state->config.shadowRecordVerify;
        const bool compare  = !keyframe && verify && (entry.compareTick + 1) % verify == 0;
        timed               = candidate && !keyframe && !compare;
        bool built;
        if (state->config.readBlock == readKernelBlock)
        {
            const auto* source = kernelBlockSource(graphics, kShadowBytes);
            if (compare)
            {
                built = source && CopyGuestGuarded(job->snapshot.data(), source, kShadowBytes);
                if (built)
                    BuildShadowRecord(job->snapshot, keyframe, job->record);
            }
            else
            {
                // Sized before the guard, so an allocation failure is not thrown through it.
                if (job->record.storage.size() < kShadowRecordCapacity)
                    job->record.storage.resize(kShadowRecordCapacity);
                GuestRecordBuild build{ keyframe, &job->record };
                built = source && GuestGuardedCall(&buildRecordFromGuest, &build, source);
            }
        }
        else
        {
            auto& copy = compare ? job->snapshot : entry.shadow;
            built      = state->ReadBlock(base, graphics, copy);
            if (built)
                BuildShadowRecord(copy, keyframe, job->record);
        }
        if (!built)
        {
            shadowStats.NoteUnreadable();
            entry.needKeyframe = true;
            state->shadow.pool.Release(job);
            return;
        }
        if (!keyframe && verify)
            ++entry.compareTick;
        job->link         = entry.link;
        job->thread       = shadowThreadNumber();
        job->epoch        = entry.epoch;
        job->graphics     = graphics;
        job->seq          = entry.nextSeq++;
        job->hook         = submission.hook;
        job->caller       = submission.caller;
        job->arguments    = { submission.arguments[0], submission.arguments[1], submission.arguments[2], submission.arguments[3], submission.arguments[4] };
        const auto buffer = recordIndexBuffer(job->record);
        job->hasHeader    = buffer && buffer <= 0xFFFFFFFFU - (kNativeDrawRepeatHeaderBytes - 1) && readShadowGuarded(*state, base, buffer, job->header);
        job->compare      = compare;
        shadowStats.NoteRecord(keyframe, job->record.used, job->record.selectedBytes);
        entry.needKeyframe = false;
    }
    catch (...)
    {
        shadowWorkerStats.NoteDropped();
        entry.needKeyframe = true;
        if (job)
            state->shadow.pool.Release(job);
        return;
    }
    auto& slot       = nativeDrawRepeatSlot;
    slot             = {};
    slot.wanted      = true;
    slot.owner       = job;
    active.shadowJob = job;
    job->timed       = timed;
    if (timed)
        job->guestBuildNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

// Before the draw's flush clears the dirty qwords and before Original or a consume can run; reads and records only.
void noteShadowRecordImpl(NativeDrawState* state, const NativeDrawSubmission& submission, const std::uint8_t* base)
{
    const auto graphics = submission.Graphics();
    if (!graphics || graphics > 0xFFFFFFFFU - (kShadowBytes - 1))
    {
        shadowStats.NoteUnreadable();
        return;
    }
    ShadowRunning* entry    = nullptr;
    bool           readable = false;
    try
    {
        entry = &shadowRunningFor(graphics, state->shadowEpoch.load(std::memory_order_relaxed));
        if (state->shadowWorkerOn)
        {
            noteShadowWorker(state, submission, base, *entry);
            return;
        }
        readable = readShadowGuarded(*state, base, graphics, entry->shadow);
    }
    catch (...)
    {
    }
    if (!entry)
    {
        if (state->shadowWorkerOn)
            shadowWorkerStats.NoteDropped();
        return;
    }
    if (!readable)
    {
        shadowStats.NoteUnreadable();
        entry->needKeyframe = true;
        return;
    }
    const auto  events   = entry->pending;
    const bool  keyframe = entry->needKeyframe;
    const auto  verify   = state->config.shadowRecordVerify;
    const bool  compare  = !keyframe && verify && ++entry->compareTick % verify == 0;
    ShadowCause cause;
    if (compare)
    {
        cause.afterClear   = (events & static_cast<std::uint8_t>(ShadowRecordEvent::Clear)) != 0;
        cause.afterResolve = (events & static_cast<std::uint8_t>(ShadowRecordEvent::Resolve)) != 0;
        for (const auto offset : kShadowCauseWords)
            cause.shaderChanged |= bigEndian32(entry->running.data() + offset) != bigEndian32(entry->shadow.data() + offset);
    }
    const bool timed = entry->records++ % kShadowTimingEvery == kShadowTimingEvery - 1;
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    try
    {
        BuildShadowRecord(entry->shadow, keyframe, entry->record);
    }
    catch (...)
    {
        entry->needKeyframe = true;
        return;
    }
    if (!ApplyShadowRecord(entry->record, entry->running))
    {
        shadowStats.NoteUnreadable();
        entry->needKeyframe = true;
        return;
    }
    if (timed)
        shadowStats.NoteCapture(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    shadowStats.NoteRecord(keyframe, entry->record.used, entry->record.selectedBytes);
    entry->pending      = 0;
    entry->needKeyframe = false;
    if (!compare)
        return;
    shadowStats.NoteVerified();
    ShadowMismatch mismatch;
    if (!CompareShadow(entry->running, entry->shadow, mismatch))
        return;
    shadowStats.NoteMismatch(mismatch, cause);
    if (takeShadowLogSlot())
    {
        try
        {
            std::string words;
            for (std::size_t i = 0; i < std::min<std::size_t>(mismatch.firstCount, 4); ++i)
                words += std::format("{}{:04X}:{:08X}/{:08X}", i ? " " : "", mismatch.first[i].offset, mismatch.first[i].running, mismatch.first[i].shadow);
            REXLOG_INFO("Native shadow record mismatch: thread={:X} lr={:08X} G={:08X} words={} first(offset:running/shadow)=[{}] dirty={:016X} {:016X} {:016X} {:016X} {:016X} cause={}",
                        std::hash<std::thread::id>{}(submission.thread),
                        submission.caller,
                        graphics,
                        mismatch.words,
                        words,
                        bigEndian64(entry->shadow.data()),
                        bigEndian64(entry->shadow.data() + 0x08),
                        bigEndian64(entry->shadow.data() + 0x10),
                        bigEndian64(entry->shadow.data() + 0x18),
                        bigEndian64(entry->shadow.data() + 0x20),
                        DescribeShadowCause(cause));
        }
        catch (...)
        {
        }
    }
    entry->running      = entry->shadow;
    entry->needKeyframe = true;
}

// A diagnostic never takes down a draw.
void noteShadowRecord(NativeDrawState* state, const NativeDrawSubmission& submission, const std::uint8_t* base) noexcept
{
    try
    {
        noteShadowRecordImpl(state, submission, base);
    }
    catch (...)
    {
    }
}

void countShadowEvents(NativeDrawState* state, bool counted) noexcept
{
    if (!state->config.shadowRecord || state->shadowCounted.exchange(counted, std::memory_order_relaxed) == counted)
        return;
    if (counted)
        nativeShadowRecordEvents.fetch_add(1, std::memory_order_relaxed);
    else
        nativeShadowRecordEvents.fetch_sub(1, std::memory_order_relaxed);
}

} // namespace

void NoteShadowRecordEventSlow(ShadowRecordEvent event) noexcept
{
    for (const auto& device : shadowThread.devices)
    {
        if (device)
            device->pending |= static_cast<std::uint8_t>(event);
    }
}

namespace
{

std::uint64_t nanosecondsSince(std::chrono::steady_clock::time_point start) noexcept
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

bool takePostRefusal() noexcept
{
    auto count = shadowPostRefusals.load(std::memory_order_relaxed);
    while (count)
    {
        if (shadowPostRefusals.compare_exchange_weak(count, count - 1, std::memory_order_relaxed))
            return true;
    }
    return false;
}

ShadowWorkerCopy& shadowCopyFor(ShadowWorkerCopies& set, const ShadowJob& job)
{
    ShadowWorkerCopy* found = nullptr;
    for (const auto& copy : set.copies)
    {
        if (copy && copy->thread == job.thread && copy->graphics == job.graphics)
        {
            found = copy.get();
            break;
        }
    }
    if (!found)
    {
        std::unique_ptr<ShadowWorkerCopy>* slot = nullptr;
        for (auto& copy : set.copies)
        {
            if (!slot && !copy)
                slot = &copy;
        }
        if (!slot)
        {
            slot = &set.copies[set.next++ % ShadowWorkerCopies::kCopies];
            shadowWorkerStats.NoteEviction();
        }
        if (!*slot)
            *slot = std::make_unique<ShadowWorkerCopy>();
        found           = slot->get();
        found->thread   = job.thread;
        found->graphics = job.graphics;
        found->epoch    = job.epoch;
        found->valid    = false;
        found->expected = 0;
    }
    else if (found->epoch != job.epoch)
    {
        found->epoch    = job.epoch;
        found->valid    = false;
        found->expected = 0;
    }
    return *found;
}

std::string firstKeyDifference(const NativeDrawRepeatAnswer& guest, const NativeDrawRepeatAnswer& worker)
{
    for (std::size_t i = 0; i < kNativeDrawRepeatLookupBytes; i += 4)
        if (std::memcmp(guest.lookup.data() + i, worker.lookup.data() + i, 4))
            return std::format("lookup[{}] {:08X}/{:08X}", i / 4, bigEndian32(guest.lookup.data() + i), bigEndian32(worker.lookup.data() + i));
    for (std::size_t i = 0; i < kNativeDrawRepeatHeaderBytes; i += 4)
        if (std::memcmp(guest.header.data() + i, worker.header.data() + i, 4))
            return std::format("header[{}] {:08X}/{:08X}", i / 4, bigEndian32(guest.header.data() + i), bigEndian32(worker.header.data() + i));
    return "none";
}

bool compareShadowJob(ShadowWorkerCopy& copy, const ShadowJob& job)
{
    shadowWorkerStats.NoteVerified();
    ShadowMismatch mismatch;
    if (!CompareShadow(copy.running, job.snapshot, mismatch))
        return false;
    shadowWorkerStats.NoteMismatch(mismatch);
    if (takeShadowLogSlot())
    {
        try
        {
            std::string words;
            for (std::size_t i = 0; i < std::min<std::size_t>(mismatch.firstCount, 4); ++i)
                words += std::format("{}{:04X}:{:08X}/{:08X}", i ? " " : "", mismatch.first[i].offset, mismatch.first[i].running, mismatch.first[i].shadow);
            REXLOG_INFO("Native shadow worker mismatch: thread={:X} lr={:08X} G={:08X} words={} first(offset:running/shadow)=[{}] dirty={:016X} {:016X} {:016X} {:016X} {:016X}",
                        job.thread,
                        job.caller,
                        job.graphics,
                        mismatch.words,
                        words,
                        bigEndian64(job.snapshot.data()),
                        bigEndian64(job.snapshot.data() + 0x08),
                        bigEndian64(job.snapshot.data() + 0x10),
                        bigEndian64(job.snapshot.data() + 0x18),
                        bigEndian64(job.snapshot.data() + 0x20));
        }
        catch (...)
        {
        }
    }
    copy.running = job.snapshot;
    return true;
}

// Serial zero is no entry; a serial at or above the guest's noted next one was filed after the guest's lookup.
ShadowEntry compareEntries(const NativeDrawRepeatAnswer& guest, const NativeDrawRepeatAnswer& worker)
{
    if (guest.serial)
    {
        switch (worker.held)
        {
            case NativeDrawRepeatHeld::Matches:
                return ShadowEntry::Same;
            case NativeDrawRepeatHeld::Differs:
                return ShadowEntry::Diff;
            default:
                return ShadowEntry::Moved;
        }
    }
    if (!worker.serial)
        return ShadowEntry::Same;
    if (worker.serial >= guest.nextSerial)
        return ShadowEntry::Moved;
    return worker.version == guest.version ? ShadowEntry::Diff : ShadowEntry::Moved;
}

void identifyShadowJob(const NativeDrawState& state, const ShadowWorkerCopy& copy, const ShadowJob& job)
{
    const auto& guest = job.answer;
    if (!job.hasHeader)
    {
        shadowWorkerStats.NoteNoHeader();
        return;
    }
    const NativeDrawRepeatQuery query{ job.hook, job.caller, job.arguments, copy.running, job.header, guest.cache, guest.serial };
    const auto                  worker  = state.config.shadowIdentify(query);
    const bool                  keySame = worker.HasHash() && worker.hash == guest.hash;
    auto                        entry   = ShadowEntry::Same;
    if (worker.outcome == NativeDrawRepeatOutcome::Busy)
        entry = ShadowEntry::Busy;
    else if (worker.outcome == NativeDrawRepeatOutcome::Unavailable)
        entry = ShadowEntry::Unavailable;
    else if (keySame)
        entry = compareEntries(guest, worker);
    shadowWorkerStats.NoteIdentified(keySame, entry);
    try
    {
        if (!keySame && takeLogSlot(shadowKeyLogged))
            REXLOG_INFO("Native shadow worker key_diff: thread={:X} lr={:08X} guest_hash={:016X} worker_hash={:016X} worker_outcome={} first_diff={}",
                        job.thread,
                        job.caller,
                        guest.hash,
                        worker.hash,
                        static_cast<unsigned>(worker.outcome),
                        firstKeyDifference(guest, worker));
        else if (keySame && entry == ShadowEntry::Diff && takeLogSlot(shadowEntryLogged))
            REXLOG_INFO("Native shadow worker entry_diff: thread={:X} lr={:08X} hash={:016X} guest_serial={} worker_serial={} held={} guest_next={} guest_version={} worker_version={}",
                        job.thread,
                        job.caller,
                        guest.hash,
                        guest.serial,
                        worker.serial,
                        static_cast<unsigned>(worker.held),
                        guest.nextSerial,
                        guest.version,
                        worker.version);
    }
    catch (...)
    {
    }
}

} // namespace

void NativeDrawState::FinishShadow(Pending& pending) noexcept
{
    auto* const job = std::exchange(pending.shadowJob, nullptr);
    if (!job)
        return;
    const bool timed    = job->timed;
    const auto start    = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool keyframe = job->record.keyframe;
    // Read before the post, after which the worker owns the job.
    const auto buildNs = job->guestBuildNanoseconds;
    if (auto& slot = nativeDrawRepeatSlot; slot.owner == job)
    {
        job->answer = slot.answer;
        slot        = {};
    }
    if (pending.submission.deferral)
        shadowWorkerStats.NoteDeferred();
    bool posted = false;
    try
    {
        // The worker owns the job once it is queued. A root concluded by a removal after the
        // withdrawal posts nothing, so the removal leaves no job outstanding.
        if (!removalHeld && !takePostRefusal())
            posted = sequencer->TryPostAux([this, job]
                                           {
                                               RunShadow(job);
                                           }) == DrawSequencer::PostResult::Posted;
    }
    catch (...)
    {
    }
    if (posted)
    {
        shadowWorkerStats.NotePosted(keyframe);
        if (timed)
            shadowWorkerStats.NoteGuestTime(buildNs, nanosecondsSince(start));
        return;
    }
    shadowWorkerStats.NoteDropped();
    job->link->needKeyframe.store(true, std::memory_order_relaxed);
    shadow.pool.Release(job);
}

void NativeDrawState::RunShadow(ShadowJob* job) noexcept
{
    try
    {
        auto&      copies = shadow.copies;
        const bool timed  = copies.tick++ % kShadowTimingEvery == kShadowTimingEvery - 1;
        const auto start  = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        auto&      copy   = shadowCopyFor(copies, *job);
        bool       usable = false;
        const bool gap    = copy.valid && job->seq != copy.expected;
        if (gap)
            shadowWorkerStats.NoteOutOfSequence();
        if (job->record.keyframe)
        {
            usable = ApplyShadowRecord(job->record, copy.running);
            if (!usable)
                job->link->needKeyframe.store(true, std::memory_order_relaxed);
        }
        else if (!copy.valid || gap || !ApplyShadowRecord(job->record, copy.running))
        {
            shadowWorkerStats.NoteSkipped();
            job->link->needKeyframe.store(true, std::memory_order_relaxed);
        }
        else
            usable = true;
        copy.valid    = usable;
        copy.expected = job->seq + 1;
        bool trusted  = usable;
        if (usable && job->compare && compareShadowJob(copy, *job))
        {
            job->link->needKeyframe.store(true, std::memory_order_relaxed);
            trusted = false;
        }
        if (config.shadowIdentify && job->answer.Keyed())
        {
            if (trusted)
                identifyShadowJob(*this, copy, *job);
            else
                shadowWorkerStats.NoteIdentifySkipped();
        }
        if (timed)
            shadowWorkerStats.NoteWorkerTime(nanosecondsSince(start));
    }
    catch (...)
    {
    }
    shadow.pool.Release(job);
}

std::uint32_t NativeDrawScope::EntryStack() const noexcept
{
    return context ? context->r1.u32 : 0;
}

std::uint32_t NativeDrawScope::EntryPcr() const noexcept
{
    return context ? context->r13.u32 : 0;
}

namespace
{

void initRoot(Pending& pending, NativeDrawState* state, NativeDrawHook hook, const PPCContext& ctx, const std::uint8_t* base) noexcept
{
    const auto stack           = ctx.r1.u32;
    pending                    = {};
    pending.owner              = state;
    pending.depth              = 1;
    pending.generation         = ++generations;
    pending.rootStack          = stack;
    pending.base               = base;
    pending.calls[slot(hook)]  = 1;
    auto& submission           = pending.submission;
    submission.hook            = hook;
    submission.caller          = static_cast<std::uint32_t>(ctx.lr);
    submission.thread          = std::this_thread::get_id();
    submission.stack           = stack;
    submission.arguments       = { ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32 };
    submission.nestingMismatch = orphanChild(hook, submission.caller);
}

} // namespace

NativeDrawToken BeginNativeDraw(NativeDrawHook hook, const PPCContext& ctx, const std::uint8_t* base) noexcept
{
    auto&      pending    = active;
    const int  exceptions = std::uncaught_exceptions();
    const auto stack      = ctx.r1.u32;
    if (pending.depth)
    {
        if (stack >= pending.rootStack)
            finishRoot(pending, pending.held ? RootEnd::Uncommitted : RootEnd::Unwound);
        else
        {
            pending.dirtyClear.Clear();
            ++pending.depth;
            ++pending.calls[slot(hook)];
            if (drawCensusEnabled.load(std::memory_order_relaxed)) [[unlikely]]
                drawCensusNested[slot(hook)].fetch_add(1, std::memory_order_relaxed);
            auto&      submission = pending.submission;
            const auto caller     = static_cast<std::uint32_t>(ctx.lr);
            if (++submission.nested == 1)
            {
                submission.child       = hook;
                submission.childCaller = caller;
            }
            const auto expected = expectedChild(submission.hook);
            if (!expected || submission.nested != 1 || pending.depth != 2 || expected->first != hook || expected->second != caller)
                submission.nestingMismatch = true;
            return { pending.generation, false, exceptions };
        }
    }
    if (!nativeDrawDispatcher.load(std::memory_order_relaxed))
        return {};
    // Pairs with the store and counter load in RemoveNativeDrawDispatcher.
    inFlight.fetch_add(1, std::memory_order_seq_cst);
    auto* dispatcher = nativeDrawDispatcher.load(std::memory_order_seq_cst);
    if (!dispatcher)
    {
        inFlight.fetch_sub(1, std::memory_order_release);
        return {};
    }
    auto* state = NativeDrawAccess::State(*dispatcher);
    drainOrphans(state);
    initRoot(pending, state, hook, ctx, base);
    DrawProfileBegin(slot(hook));
    auto&      submission = pending.submission;
    const auto graphics   = submission.Graphics();
    const auto read       = state->config.read;
    if (ShadowRaceProbeOn()) [[unlikely]]
        NoteShadowRaceDraw(graphics, ShadowRaceHook::Chain);
    NativeDrawDeviceView device;
    if (state->config.devicePin && read == readKernelWord)
    {
        proveDevicePin(state, graphics);
        device = pinnedDeviceView();
    }
#if REREVVED_DEVELOPER
    auto* const effectProbe = drawEffectProbe.load(std::memory_order_relaxed);
    if (effectProbe) [[unlikely]]
        effectProbe->NoteRoot();
#endif
    if (drawCensusEnabled.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto    h    = slot(hook);
        std::uint32_t word = 0;
        drawCensusRoots[h].fetch_add(1, std::memory_order_relaxed);
        if (graphics && graphics <= 0xFFFFFFFFU - kNativeDrawTilingFlagsOffset && readViewed(device, read, base, graphics + kNativeDrawTilingFlagsOffset, word))
            drawCensusTile[h][word >> 24].fetch_add(1, std::memory_order_relaxed);
        else
            drawCensusUnread[h].fetch_add(1, std::memory_order_relaxed);
    }
    {
        const NativeDrawPageScope pages;
        submission.stateRead = graphics && graphics <= 0xFFFFFFFFU - 0x319C && readViewed(device, read, base, graphics + 0x3198, submission.vertexShader) &&
                               readViewed(device, read, base, graphics + 0x3194, submission.pixelShader) &&
                               readViewed(device, read, base, graphics + 0x2E2C, submission.declaration);
        // Before any family or fast path can serve the draw, and so before its flush.
        if (state->hitDelta.producer.Enabled()) [[unlikely]]
            noteHitMasks(state, submission, base, device);
        if (state->config.shadowRecord) [[unlikely]]
            noteShadowRecord(state, submission, base);
    }
    // The lowerer flushes and zeroes the dirty groups before the commit, so
    // a held root keeps the shadow its draw state was set in.
    if (NativeDrawDefersToCommit(hook, submission.caller) && submission.stateRead && graphics <= 0xFFFFFFFFU - kShadowBytes)
    {
        try
        {
            auto shadow = std::make_shared<std::vector<std::uint8_t>>(kShadowBytes);
            if (state->ReadBlock(base, graphics, *shadow))
                submission.entryState = std::move(shadow);
        }
        catch (...)
        {
        }
    }
    nativeDrawThreadActive = true;
    DrawProfileMark(DrawProfileStage::Open);
    if (state->sequencer)
    {
        if (state->config.defer && !NativeDrawDefersToCommit(hook, submission.caller))
        {
            try
            {
                submission.deferral = state->config.defer(submission);
                if (submission.deferral)
                    submission.frame = state->frameNumber.load(std::memory_order_relaxed);
            }
            catch (...)
            {
                submission.deferral = nullptr;
            }
        }
        const bool mayHit = state->config.splitWorker && !state->config.defer &&
                            (hook == NativeDrawHook::IndexedBuffer ||
                             ((hook == NativeDrawHook::IndexedUp || hook == NativeDrawHook::NonindexedUp) && nativeDrawUiHitsPost.load(std::memory_order_relaxed)));
        if (!submission.deferral && !mayHit)
        {
            try
            {
                state->sequencer->Drain();
            }
            catch (...)
            {
            }
        }
    }
    DrawProfileMark(DrawProfileStage::Drain);
    if (state->config.began && !submission.deferral)
    {
        submission.frame = state->frameNumber.load(std::memory_order_relaxed);
        try
        {
            state->config.began(submission);
        }
        catch (...)
        {
        }
    }
    DrawProfileMark(DrawProfileStage::Began);
#if REREVVED_DEVELOPER
    // Last before Original: the sampled copy of G is taken after every observer above.
    if (effectProbe && hook == NativeDrawHook::IndexedBuffer) [[unlikely]]
        pending.effectProbe = effectProbe->BeginRoot({ read, state->config.readBlock }, base, graphics, inFlight);
#endif
    return { pending.generation, true, exceptions };
}

void EndNativeDraw(const NativeDrawToken& token, const PPCContext& ctx) noexcept
{
    auto& pending = active;
    if (!pending.depth || token.generation != pending.generation)
        return;
    const bool unwinding = std::uncaught_exceptions() > token.exceptions;
    if (!token.root)
    {
        if (--pending.depth == 1 && pending.submission.nested == 1)
            pending.submission.childResult = ctx.r3.u32;
        pending.unwound |= unwinding;
        return;
    }
    pending.dirtyClear.Clear();
    DrawProfileMark(DrawProfileStage::Consume);
    pending.submission.result = ctx.r3.u32;
    const bool unwound        = unwinding || pending.unwound;
#if REREVVED_DEVELOPER
    if (std::exchange(pending.effectProbe, false))
        if (auto* probe = drawEffectProbe.load(std::memory_order_relaxed))
        {
            if (unwound)
                probe->AbandonRoot();
            else
                probe->EndRoot({ pending.owner->config.read, pending.owner->config.readBlock }, pending.base, inFlight);
        }
#endif
    if (!unwound && NativeDrawDefersToCommit(pending.submission.hook, pending.submission.caller))
    {
        if (pending.submission.result)
        {
            finishRoot(pending, RootEnd::Discarded);
            return;
        }
        const auto graphics = pending.submission.Graphics();
        if (pending.owner && graphics <= 0xFFFFFFFFU - 0x3488)
            static_cast<void>(pending.owner->config.read(pending.base, graphics + 0x3484, pending.pendingEnd));
        // Without its exit node a held root could not be refused at thread
        // exit, so it is refused now instead.
        pending.spare = new (std::nothrow) Orphan;
        if (!pending.spare)
        {
            finishRoot(pending, RootEnd::Uncommitted);
            return;
        }
        pending.held = true;
        DrawProfileDrop();
        return;
    }
    finishRoot(pending, unwound ? RootEnd::Unwound : RootEnd::Complete);
}

NativeLaneOpen OpenNativeLaneRoot(const PPCContext& ctx, const std::uint8_t* base, NativeDrawToken& token, const void** lane) noexcept
{
    auto& pending = active;
    if (pending.depth || nativeDrawThreadActive)
        return NativeLaneOpen::Busy;
    if (!nativeDrawDispatcher.load(std::memory_order_relaxed))
        return NativeLaneOpen::Off;
    inFlight.fetch_add(1, std::memory_order_seq_cst);
    auto*      dispatcher = nativeDrawDispatcher.load(std::memory_order_seq_cst);
    const auto refuse     = [](NativeLaneOpen why)
    {
        inFlight.fetch_sub(1, std::memory_order_release);
        return why;
    };
    if (!dispatcher)
        return refuse(NativeLaneOpen::Off);
    auto*       state  = NativeDrawAccess::State(*dispatcher);
    const auto& config = state->config;
    if (!config.splitWorker || config.defer || !state->sequencer || !config.read || !config.write || !config.writable)
        return refuse(NativeLaneOpen::Off);
    // Read through the dispatcher this reference pins: its owner ends the parts only after the removal that waits for it.
    if (lane && !(*lane = state->lane.load(std::memory_order_acquire)))
        return refuse(NativeLaneOpen::Off);
    bool diagnostics = config.shadowRecord || config.dirtyClearBlockVerify;
#if REREVVED_DEVELOPER
    diagnostics = diagnostics || drawEffectProbe.load(std::memory_order_relaxed);
#endif
    if (diagnostics)
        return refuse(NativeLaneOpen::Diagnostics);
    if (orphanCount.load(std::memory_order_acquire))
        return refuse(NativeLaneOpen::Busy);
    initRoot(pending, state, NativeDrawHook::IndexedBuffer, ctx, base);
    DrawProfileBegin(kNativeDrawHookCount + 1);
    DrawProfileClassify(DrawProfileClass::Lane);
    laneCounts            = { true, 0, 0, devicePin.pin.hits };
    auto&      submission = pending.submission;
    const auto graphics   = submission.Graphics();
    const auto read       = config.read;
    if (ShadowRaceProbeOn()) [[unlikely]]
        NoteShadowRaceDraw(graphics, ShadowRaceHook::Lane);
    NativeDrawDeviceView device;
    if (config.devicePin && read == readKernelWord)
    {
        proveDevicePin(state, graphics);
        device = pinnedDeviceView();
    }
    if (drawCensusEnabled.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto    h    = slot(NativeDrawHook::IndexedBuffer);
        std::uint32_t word = 0;
        drawCensusRoots[h].fetch_add(1, std::memory_order_relaxed);
        if (graphics && graphics <= 0xFFFFFFFFU - kNativeDrawTilingFlagsOffset && readViewed(device, read, base, graphics + kNativeDrawTilingFlagsOffset, word))
            drawCensusTile[h][word >> 24].fetch_add(1, std::memory_order_relaxed);
        else
            drawCensusUnread[h].fetch_add(1, std::memory_order_relaxed);
    }
    {
        const NativeDrawPageScope pages;
        submission.stateRead = graphics && graphics <= 0xFFFFFFFFU - 0x319C && readViewed(device, read, base, graphics + 0x3198, submission.vertexShader) &&
                               readViewed(device, read, base, graphics + 0x3194, submission.pixelShader) &&
                               readViewed(device, read, base, graphics + 0x2E2C, submission.declaration);
        if (state->hitDelta.producer.Enabled()) [[unlikely]]
            noteHitMasks(state, submission, base, device);
    }
    submission.frame       = state->frameNumber.load(std::memory_order_relaxed);
    nativeDrawThreadActive = true;
    token                  = { pending.generation, true, std::uncaught_exceptions() };
    DrawProfileMark(DrawProfileStage::Open);
    return NativeLaneOpen::Opened;
}

const NativeDrawSubmission& NativeLaneSubmission() noexcept
{
    return active.submission;
}

void NoteNativeLaneTaken() noexcept
{
    DrawProfileMark(DrawProfileStage::Began);
    const auto counts = std::exchange(laneCounts, {});
    if (counts.pageHits)
        LeanAdd(pageProofHits, counts.pageHits);
    if (counts.pageQueries)
        LeanAdd(pageProofQueries, counts.pageQueries);
}

void AbortNativeLaneRoot(const NativeDrawToken& token) noexcept
{
    auto& pending = active;
    DrawProfileDrop();
    // The chain repeats what this root read: its proof counts and pin hits are not kept. The pin itself is.
    const auto spent   = std::exchange(laneCounts, {});
    devicePin.pin.hits = std::min(devicePin.pin.hits, spent.pinHits);
    pending            = {};
    generations        = token.generation - 1;
    flushDevicePinCounts();
    nativeDrawThreadActive = false;
    inFlight.fetch_sub(1, std::memory_order_release);
}

void ObserveNativeDrawCommit(const PPCContext& ctx, const std::uint8_t* base) noexcept
{
    auto& pending = active;
    if (pending.depth != 1 || !pending.held || !pending.owner)
        return;
    auto&      submission = pending.submission;
    const auto graphics   = submission.Graphics();
    if (ctx.r3.u32 != graphics || ctx.r1.u32 != pending.rootStack)
    {
        finishRoot(pending, RootEnd::Uncommitted);
        return;
    }
    const auto       read = pending.owner->config.read;
    NativeDrawCommit commit;
    commit.pendingEnd  = pending.pendingEnd;
    std::uint32_t slot = 0;
    commit.read        = graphics <= 0xFFFFFFFFU - 0x3498 && pending.rootStack <= 0xFFFFFFFFU - 88 &&
                         read(base, graphics + 0x3484, commit.commitEnd) && read(base, graphics + 0x3488, commit.vertexDest) &&
                         read(base, graphics + 0x348C, commit.indexDest) && read(base, graphics + 0x3490, commit.vertexDwords) &&
                         read(base, graphics + 0x3494, commit.indexDwords) && read(base, pending.rootStack + 84, slot) &&
                         read(base, slot, commit.vertexOut) && read(base, submission.arguments[7], commit.indexOut) &&
                         read(base, graphics + 0x3198, commit.vertexShader) && read(base, graphics + 0x3194, commit.pixelShader) &&
                         read(base, graphics + 0x2E2C, commit.declaration);
    submission.commit  = commit;
    finishRoot(pending, commit.read && commit.commitEnd != commit.pendingEnd ? RootEnd::Uncommitted : RootEnd::Complete);
}

bool InstallNativeDrawDispatcher(NativeDrawDispatcher& dispatcher) noexcept
{
    // A withdrawn dispatcher keeps `removing` until a removal drains its
    // orphans; installing another first would let its removal replace it.
    if (removalHeld)
        return false;
    std::unique_lock serial(removalMutex, std::defer_lock);
    try
    {
        if (!serial.try_lock() || removing.load(std::memory_order_seq_cst))
            return false;
    }
    catch (...)
    {
        return false;
    }
    const SceneInputMutation moved(SceneInputSource::Device);
    // Draws ran unobserved while no dispatcher was installed. The break comes before
    // publication so that no root of this dispatcher can stage a delta across them.
    if (auto& producer = NativeDrawAccess::State(dispatcher)->hitDelta.producer; producer.Enabled())
        producer.Break();
    if (auto* state = NativeDrawAccess::State(dispatcher); state->config.shadowRecord)
        state->shadowEpoch.store(++shadowEpochs, std::memory_order_relaxed);
    NativeDrawDispatcher* expected = nullptr;
    if (!nativeDrawDispatcher.compare_exchange_strong(expected, &dispatcher, std::memory_order_seq_cst))
        return false;
    countShadowEvents(NativeDrawAccess::State(dispatcher), true);
    dropDevicePins();
    return true;
}

namespace detail
{

void (*nativeDrawRemovalPause)() = nullptr;

} // namespace detail

namespace
{

bool hasOrphans(NativeDrawDispatcher* dispatcher) noexcept
{
    if (!dispatcher || !orphanCount.load(std::memory_order_acquire))
        return false;
    const auto* owner = NativeDrawAccess::State(*dispatcher);
    try
    {
        std::lock_guard lock(orphanMutex);
        for (const Orphan* node = orphanHead; node; node = node->next)
            if (node->owner == owner)
                return true;
        return false;
    }
    catch (...)
    {
        return true;
    }
}

// Holds an in-flight reference while requesting shutdown without the removal lock.
void requestStopOfInstalled() noexcept
{
    inFlight.fetch_add(1, std::memory_order_seq_cst);
    if (auto* installed = nativeDrawDispatcher.load(std::memory_order_seq_cst))
        installed->RequestHelperStop();
    inFlight.fetch_sub(1, std::memory_order_release);
}

void withdrawForDrain() noexcept
{
    if (auto pause = detail::nativeDrawRemovalPause)
        pause();
    const SceneInputMutation moved(SceneInputSource::Device);
    if (auto* removed = nativeDrawDispatcher.exchange(nullptr, std::memory_order_seq_cst))
    {
        removing.store(removed, std::memory_order_seq_cst);
        // Before any return of a removal, whatever it waits for: the prepare worker then ends by itself.
        removed->RequestHelperStop();
        countShadowEvents(NativeDrawAccess::State(*removed), false);
        dropDevicePins();
        if (auto& producer = NativeDrawAccess::State(*removed)->hitDelta.producer; producer.Enabled())
            producer.Break();
    }
}

} // namespace

bool RemoveNativeDrawDispatcher(std::chrono::milliseconds timeout)
{
    if (nativeDrawThreadActive)
    {
        std::unique_lock serial(removalMutex, std::defer_lock);
        if (!removalHeld && serial.try_lock())
            withdrawForDrain();
        else
            requestStopOfInstalled();
        return false;
    }
    const auto       deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock serial(removalMutex, std::defer_lock);
    if (!serial.try_lock_until(deadline))
    {
        requestStopOfInstalled();
        return false;
    }
    withdrawForDrain();
    while (inFlight.load(std::memory_order_seq_cst))
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::yield();
    }
    if (auto* removed = removing.load(std::memory_order_seq_cst); removed && !removed->DrainForRemoval(deadline))
        return false;
    if (std::chrono::steady_clock::now() >= deadline && hasOrphans(removing.load(std::memory_order_seq_cst)))
        return false;
    if (auto* removed = removing.exchange(nullptr, std::memory_order_seq_cst))
    {
        inFlight.fetch_add(1, std::memory_order_seq_cst);
        removalHeld = true;
        drainOrphans(NativeDrawAccess::State(*removed));
        removalHeld = false;
        inFlight.fetch_sub(1, std::memory_order_release);
    }
    return true;
}

NativeDrawRootView CurrentNativeDrawRoot() noexcept
{
    const auto& pending = active;
    if (pending.depth != 1 || !pending.owner)
        return {};
    auto&              chain = pending.owner->hitDelta;
    NativeDrawRootView root{ pending.owner->config.read, pending.base, pending.effectProbe, pending.owner->config.write, pending.owner->config.writable, chain.producer.Enabled() ? &chain : nullptr, pending.owner->config.dirtyClearBlock, {} };
    if (pending.owner->config.devicePin && pending.owner->config.read == readKernelWord)
        root.device = pinnedDeviceView();
    return root;
}

namespace
{

LeanCounter                dirtyClearBlocks, dirtyClearWords;
std::atomic<std::uint64_t> dirtyClearMismatches{ 0 };
std::atomic<std::uint64_t> dirtyClearProofs{ 0 };

constexpr std::uint32_t kDirtyClearBytes = 0x28;

bool dirtyClearRoot(const NativeDrawRootView& root) noexcept
{
    const auto& pending = active;
    return root.dirtyClearBlock && pending.depth == 1 && pending.owner && root.read == readKernelWord && root.write == writeKernelWord && root.writable == writableKernel;
}

} // namespace

bool ProveDirtyClearBlock(const NativeDrawRootView& root, std::uint32_t graphics) noexcept
{
    auto& pending = active;
    pending.dirtyClear.Clear();
    if (!dirtyClearRoot(root) || graphics < 0x10000 || graphics > 0xFFFFFFFFU - (kDirtyClearBytes - 1))
        return false;
    const auto every  = pending.owner->config.dirtyClearBlockVerify;
    const bool sample = every && dirtyClearProofs.fetch_add(1, std::memory_order_relaxed) % every == every - 1;
    auto*      kernel = rex::system::kernel_state();
    auto*      memory = kernel ? kernel->memory() : nullptr;
    if (!memory)
        return false;
    // One page only: a span over a heap boundary has no single host pointer.
    const bool proven = BlockHasAccess(graphics, kDirtyClearBytes, static_cast<unsigned>(rex::memory::PageAccess::kReadWrite), [memory](std::uint32_t low, std::uint32_t high) noexcept -> std::optional<std::uint8_t>
                                       {
                                           if (const auto access = provenAccess(low, high))
                                               return access;
                                           auto* heap = memory->LookupHeap(low);
                                           if (!heap || memory->LookupHeap(high) != heap)
                                               return std::nullopt;
                                           return static_cast<std::uint8_t>(heap->QueryRangeAccess(low, high));
                                       });
    if (!proven)
        return false;
    pending.dirtyClear.Note(graphics, sample);
    return true;
}

bool DirtyClearBlockVerifying() noexcept
{
    const auto& proof = active.dirtyClear;
    return proof.base && proof.verify;
}

void NoteDirtyClearBlockMismatch() noexcept
{
    dirtyClearMismatches.fetch_add(1, std::memory_order_relaxed);
    active.dirtyClear.Clear();
}

void DropDirtyClearBlock() noexcept
{
    active.dirtyClear.Clear();
}

bool ReplayDirtyClearBlock(const NativeDrawRootView& root, std::uint32_t graphics) noexcept
{
    if (!root.dirtyClearBlock)
        return false;
    bool  sample = false;
    auto* kernel = rex::system::kernel_state();
    auto* memory = kernel ? kernel->memory() : nullptr;
    // The proof is spent by this one root's replay and no other.
    if (!dirtyClearRoot(root) || !active.dirtyClear.Take(graphics, sample) || !memory || !writableKernel(root.base, graphics, kDirtyClearBytes))
    {
        LeanAdd(dirtyClearWords, 1);
        return false;
    }
    std::memset(memory->TranslateVirtual<std::uint8_t*>(graphics), 0, kDirtyClearBytes);
    LeanAdd(dirtyClearBlocks, 1);
    if (sample)
    {
        bool clean = true;
        for (std::uint32_t offset = 0; offset < kDirtyClearBytes; offset += 4)
        {
            std::uint32_t value = 0;
            clean &= root.read(root.base, graphics + offset, value) && !value;
        }
        if (!clean)
        {
            dirtyClearMismatches.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return true;
}

NativeDrawDirtyClearCounts SnapshotNativeDrawDirtyClearCounts() noexcept
{
    return { dirtyClearBlocks.Read(), dirtyClearWords.Read(), dirtyClearMismatches.load(std::memory_order_relaxed) };
}

NativeDrawDirtyClearCounts TakeNativeDrawDirtyClearCounts() noexcept
{
    static std::array<std::atomic<std::uint64_t>, 3> taken{};
    const auto                                       now = SnapshotNativeDrawDirtyClearCounts();
    return { now.blocks - taken[0].exchange(now.blocks, std::memory_order_relaxed),
             now.words - taken[1].exchange(now.words, std::memory_order_relaxed),
             now.mismatches - taken[2].exchange(now.mismatches, std::memory_order_relaxed) };
}

ShadowRecordCounts SnapshotNativeDrawShadowRecordCounts() noexcept
{
    return shadowStats.Snapshot();
}

ShadowWorkerCounts SnapshotNativeDrawShadowWorkerCounts() noexcept
{
    return shadowWorkerStats.Snapshot();
}

namespace detail
{

void RefuseShadowWorkerPostsForTest(std::uint32_t count) noexcept
{
    shadowPostRefusals.store(count, std::memory_order_relaxed);
}

void NoteDirtyClearProofForTest(std::uint32_t graphics, bool verify) noexcept
{
    active.dirtyClear.Note(graphics, verify);
}

bool DirtyClearProofLive() noexcept
{
    return active.dirtyClear.base != 0;
}

} // namespace detail

void NoteNativeDrawConsumedChild(const NativeDrawScope& scope) noexcept
{
    auto& pending = active;
    if (!pending.owner || scope.Generation() != pending.generation)
        return;
    auto&      submission = pending.submission;
    const auto expected   = expectedChild(submission.hook);
    if (!expected || submission.nested)
        return;
    ++pending.calls[slot(expected->first)];
    if (drawCensusEnabled.load(std::memory_order_relaxed)) [[unlikely]]
        drawCensusNested[slot(expected->first)].fetch_add(1, std::memory_order_relaxed);
    submission.nested      = 1;
    submission.child       = expected->first;
    submission.childCaller = expected->second;
}

void EnableNativeDrawCensus(bool enabled) noexcept
{
    drawCensusEnabled.store(enabled, std::memory_order_relaxed);
}

NativeDrawCensus TakeNativeDrawCensus() noexcept
{
    NativeDrawCensus census;
    for (std::size_t h = 0; h < kNativeDrawHookCount; ++h)
    {
        census.roots[h]  = drawCensusRoots[h].exchange(0, std::memory_order_relaxed);
        census.nested[h] = drawCensusNested[h].exchange(0, std::memory_order_relaxed);
        census.unread[h] = drawCensusUnread[h].exchange(0, std::memory_order_relaxed);
        for (std::size_t b = 0; b < 256; ++b)
            census.tile[h][b] = drawCensusTile[h][b].exchange(0, std::memory_order_relaxed);
    }
    return census;
}

std::string FormatNativeDrawCensus(const NativeDrawCensus& census)
{
    std::string fields;
    const auto  name = [](std::size_t h)
    {
        return NativeDrawHookName(static_cast<NativeDrawHook>(h));
    };
    for (std::size_t h = 0; h < kNativeDrawHookCount; ++h)
        fields += std::format(" draw_root_{}={}", name(h), census.roots[h]);
    for (std::size_t h = 0; h < kNativeDrawHookCount; ++h)
        if (census.nested[h])
            fields += std::format(" draw_nested_{}={}", name(h), census.nested[h]);
    for (std::size_t h = 0; h < kNativeDrawHookCount; ++h)
    {
        for (std::size_t b = 0; b < 256; ++b)
            if (census.tile[h][b])
                fields += std::format(" draw_tile_{}_{:02x}={}", name(h), b, census.tile[h][b]);
        if (census.unread[h])
            fields += std::format(" draw_tile_{}_unread={}", name(h), census.unread[h]);
    }
    return fields;
}

const char* NativeDrawHookName(NativeDrawHook hook) noexcept
{
    switch (hook)
    {
        case NativeDrawHook::IndexedBuffer:
            return "indexed_buffer";
        case NativeDrawHook::IndexedUp:
            return "indexed_up";
        case NativeDrawHook::NonindexedUp:
            return "nonindexed_up";
        case NativeDrawHook::IndexedUpLowerer:
            return "indexed_up_lowerer";
        case NativeDrawHook::NonindexedSink:
            return "nonindexed_sink";
        case NativeDrawHook::AutomaticIndex:
            return "automatic_index";
    }
    return "unknown";
}

const char* NativeDrawReasonName(NativeDrawReason reason) noexcept
{
    switch (reason)
    {
        case NativeDrawReason::NoNativeRoute:
            return "no_native_route";
        case NativeDrawReason::NestingMismatch:
            return "nesting_mismatch";
        case NativeDrawReason::AutomaticIndex:
            return "automatic_index";
        case NativeDrawReason::StateUnreadable:
            return "state_unreadable";
        case NativeDrawReason::DispatchFailure:
            return "dispatch_failure";
        case NativeDrawReason::UncommittedSinkDraw:
            return "uncommitted_sink_draw";
    }
    return "unknown";
}

void ResetNativeDrawDrainStats() noexcept
{
    resetDrainCounters();
}

NativeDrawDrainStats SnapshotNativeDrawDrainStats() noexcept
{
    NativeDrawDrainStats out;
    const auto           copy = [](auto& to, const auto& from)
    {
        for (std::size_t i = 0; i < to.size(); ++i)
            to[i] = from[i].load(std::memory_order_relaxed);
    };
    for (std::size_t i = 0; i < kNativeDrawDrainSiteCount; ++i)
    {
        const auto& from = drainCounters.sites[i];
        auto&       to   = out.sites[i];
        to.calls         = from.calls.load(std::memory_order_relaxed);
        to.jobsSum       = from.jobsSum.load(std::memory_order_relaxed);
        to.jobsMax       = from.jobsMax.load(std::memory_order_relaxed);
        copy(to.jobsAtEntry, from.jobsAtEntry);
        copy(to.workerState, from.workerState);
        copy(to.exits, from.exits);
        copy(to.waitNanoseconds, from.waitNanoseconds);
    }
    copy(out.jobs, drainCounters.jobs);
    copy(out.jobNanoseconds, drainCounters.jobNanoseconds);
    return out;
}

void DrainNativeDraws(NativeDrawDrainSite site) noexcept
{
    if (DrainCensusOn()) [[unlikely]]
    {
        if (site == NativeDrawDrainSite::Resolve || site == NativeDrawDrainSite::ResolveCopyHook)
            NoteDrainCensusResolve();
        else if (site == NativeDrawDrainSite::Clear)
            CountDrainCensusRecord(DrainCensusRecord::Clear);
    }
    if (!nativeDrawDispatcher.load(std::memory_order_relaxed))
        return;
    inFlight.fetch_add(1, std::memory_order_seq_cst);
    if (auto* dispatcher = nativeDrawDispatcher.load(std::memory_order_seq_cst))
    {
        try
        {
            dispatcher->Drain(site);
        }
        catch (...)
        {
        }
    }
    inFlight.fetch_sub(1, std::memory_order_release);
}

void SetNativeDrawPageProofHosts(bool on) noexcept
{
    pageProofHostsOn.store(on, std::memory_order_relaxed);
}

void SetNativeDrawUiHitsPost(bool on) noexcept
{
    nativeDrawUiHitsPost.store(on, std::memory_order_relaxed);
}

bool PostNativeDrawCheck(const std::function<void()>& job) noexcept
{
    if (!nativeDrawDispatcher.load(std::memory_order_relaxed))
        return false;
    inFlight.fetch_add(1, std::memory_order_seq_cst);
    bool posted = false;
    if (auto* dispatcher = nativeDrawDispatcher.load(std::memory_order_seq_cst))
    {
        try
        {
            auto* const state = NativeDrawAccess::State(*dispatcher);
            posted            = state->sequencer && state->sequencer->TryPostAux(job, false) == DrawSequencer::PostResult::Posted;
        }
        catch (...)
        {
        }
    }
    inFlight.fetch_sub(1, std::memory_order_release);
    return posted;
}

NativeDrawDispatcher::NativeDrawDispatcher(NativeDrawDispatchConfig config)
: state(std::make_unique<NativeDrawState>())
{
    state->config = std::move(config);
    if (state->config.sequenced || (state->config.splitWorker && !state->config.defer))
    {
        DrainHelpHooks help;
        const bool     workerOn = state->config.prepareWorker && !state->config.sequenced;
        if ((state->config.drainHelp || workerOn) && state->config.splitWorker && !state->config.defer && state->config.hitJoin && state->config.hitPrepare)
            help = { state->config.hitJoin, state->config.hitPrepare, state->config.drainHelp, workerOn, state->config.prepareWorkerStarted, state->config.prepareWorkerProbe };
        state->sequencer = std::make_unique<DrawSequencer>(state->config.sequencerCapacity, state->config.sequencerSpinMicroseconds, state->config.sequencerStarted, state->config.drainStats, state->config.drainCensus, std::move(help));
    }
    if (state->config.hitConstantDelta && state->config.splitWorker && !state->config.defer && state->sequencer)
        state->hitDelta.producer.Enable(state->config.hitConstantDeltaVerify);
    if (state->config.shadowRecord)
    {
        state->shadowWorkerOn = state->config.shadowWorker && state->sequencer;
        if (state->shadowWorkerOn)
            state->shadow.pool.Reserve();
    }
    if (!state->config.read)
    {
        state->config.read = readKernelWord;
        if (!state->config.readBlock)
            state->config.readBlock = readKernelBlock;
        if (!state->config.write && !state->config.writable)
        {
            state->config.write    = writeKernelWord;
            state->config.writable = writableKernel;
        }
    }
}

void SetNativeDrawHelperCreateFailForTest(bool fail) noexcept
{
    helperCreateFailForTest.store(fail, std::memory_order_relaxed);
}

void SetNativeDrawWorkerCreateFailForTest(bool fail) noexcept
{
    workerCreateFailForTest.store(fail, std::memory_order_relaxed);
}

void SetNativeDrawHelpIndexStartForTest(std::uint64_t start) noexcept
{
    helpIndexStartForTest.store(start, std::memory_order_relaxed);
}

NativeDrawDispatcher::~NativeDrawDispatcher()
{
    countShadowEvents(state.get(), false);
    if (state->sequencer)
        state->sequencer->Drain();
    // An orphan left by a removal that timed out cannot outlive its owner;
    // other dispatchers' nodes keep their place and order.
    auto* self = this;
    removing.compare_exchange_strong(self, nullptr, std::memory_order_seq_cst);
    Orphan* own = nullptr;
    try
    {
        std::lock_guard lock(orphanMutex);
        own = unlinkOrphans(state.get());
    }
    catch (...)
    {
    }
    while (own)
        delete std::exchange(own, own->next);
}

void NativeDrawDispatcher::SetLane(const void* parts) noexcept
{
    const SceneInputMutation moved(SceneInputSource::Device);
    state->lane.store(parts, std::memory_order_release);
}

NativeDrawFrameCounters NativeDrawDispatcher::CloseFrame()
{
    std::lock_guard lock(state->mutex);
    auto            closed = state->frame;
    state->frame           = {};
    state->frame.frame     = closed.frame + 1;
    state->totals.frame    = state->frame.frame;
    state->frameNumber.store(state->frame.frame, std::memory_order_relaxed);
    if (state->config.devicePin)
        dropDevicePins();
    if (state->hitDelta.producer.Enabled())
        state->hitDelta.producer.CloseFrame();
    return closed;
}

NativeDrawFrameCounters NativeDrawDispatcher::CurrentFrame() const
{
    std::lock_guard lock(state->mutex);
    return state->frame;
}

NativeDrawFrameCounters NativeDrawDispatcher::Totals() const
{
    std::lock_guard lock(state->mutex);
    return state->totals;
}

std::uint64_t NativeDrawDispatcher::NumberedThrough() const
{
    std::lock_guard lock(state->mutex);
    return state->sequence;
}

void NativeDrawDispatcher::Drain(NativeDrawDrainSite site)
{
    if (state->sequencer)
        state->sequencer->Drain(std::nullopt, site);
}

bool NativeDrawDispatcher::Drain(std::chrono::steady_clock::time_point deadline, NativeDrawDrainSite site)
{
    return !state->sequencer || state->sequencer->Drain(deadline, site);
}

void NativeDrawDispatcher::RequestHelperStop() noexcept
{
    if (state->sequencer)
        state->sequencer->RequestHelperStop();
}

bool NativeDrawDispatcher::DrainForRemoval(std::chrono::steady_clock::time_point deadline)
{
    return !state->sequencer || state->sequencer->DrainForRemoval(deadline);
}

NativeDrawSequencerStats NativeDrawDispatcher::Sequencer() const
{
    return state->sequencer ? state->sequencer->Stats() : NativeDrawSequencerStats{};
}

std::optional<NativeDrawFailure> NativeDrawDispatcher::Failure() const
{
    std::lock_guard lock(state->mutex);
    return state->failure;
}

NativeDrawPageScope::NativeDrawPageScope() noexcept
{
    auto& state = pageProofs;
    if (state.depth++ || !active.depth || !active.owner)
        return;
    auto* kernel = rex::system::kernel_state();
    state.memory = kernel ? kernel->memory() : nullptr;
    state.hosts  = state.memory && pageProofHostsOn.load(std::memory_order_relaxed);
    state.proofs.Clear();
}

NativeDrawPageScope::~NativeDrawPageScope()
{
    auto& state = pageProofs;
    if (--state.depth || !state.memory)
        return;
    state.memory = nullptr;
    state.hosts  = false;
    if (laneCounts.speculative)
    {
        laneCounts.pageHits += state.proofs.hits;
        laneCounts.pageQueries += state.proofs.queries;
    }
    else
    {
        LeanAdd(pageProofHits, state.proofs.hits);
        LeanAdd(pageProofQueries, state.proofs.queries);
    }
    state.proofs.hits = state.proofs.queries = 0;
}

NativeDrawPageProofCounts TakeNativeDrawPageProofCounts() noexcept
{
    static std::mutex     drain;
    const std::lock_guard lock(drain);
    return { pageProofHits.Drain(), pageProofQueries.Drain(), devicePinHits.Drain(), devicePinProofs.Drain() };
}

std::optional<std::span<const std::uint8_t>> ViewPinnedDeviceMemory(std::uint64_t address, std::uint64_t size) noexcept
{
    if (!size || address > 0xFFFFFFFFULL || size - 1 > 0xFFFFFFFFULL - address)
        return std::nullopt;
    const auto first = static_cast<std::uint32_t>(address);
    const auto last  = static_cast<std::uint32_t>(address + size - 1);
    const auto pin   = pinnedAccess(first, last);
    if (!pin || !(*pin & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
        return std::nullopt;
    return std::span<const std::uint8_t>(devicePin.memory->TranslateVirtual<const std::uint8_t*>(first), static_cast<std::size_t>(size));
}

} // namespace rerevved::gpu::guest_d3d
