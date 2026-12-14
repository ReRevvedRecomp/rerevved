#include "native_draw_hit.h"

#include <atomic>
#include <format>
#include <mutex>

namespace rerevved::gpu::guest_d3d
{

namespace
{

constexpr std::size_t kPooledHits = 512;

struct HitPool
{
    std::mutex                                  mutex;
    std::vector<std::unique_ptr<NativeDrawHit>> free;
};

HitPool& pool()
{
    static HitPool value;
    return value;
}

constexpr std::size_t kStashedHits = 8;

thread_local std::vector<std::unique_ptr<NativeDrawHit>> stagedStash;

std::atomic<std::uint64_t>                                                          splitPosted{ 0 };
std::array<std::atomic<std::uint64_t>, std::size_t(NativeDrawSplitDecline::Count)>  splitInlined{};
std::array<std::atomic<std::uint64_t>, std::size_t(NativeDrawHitChainCount::Count)> chainCounts{};

std::atomic<bool> chainReported{ false };

std::array<std::atomic<std::uint64_t>, std::size_t(NativeDrawHitDirectCount::Count)> directCounts{};

std::atomic<bool> directReported{ false };

std::array<std::atomic<std::uint64_t>, std::size_t(NativeDrawHitLeanCount::Count)> leanCounts{};

std::atomic<bool>                                                                       leanReported{ false };
std::array<std::atomic<std::uint64_t>, std::size_t(NativeDrawPrepareAuditCount::Count)> prepareAuditCounts{};
std::atomic<bool>                                                                       prepareAuditReported{ false };

struct RootRecord
{
    const HitDeltaProducer* producer = nullptr;
    std::uint64_t           epoch    = 0;
};

thread_local RootRecord rootRecord;

} // namespace

void HitDeltaProducer::Enable(std::uint32_t verifyEvery) noexcept
{
    enabled        = true;
    verifyInterval = verifyEvery;
    chainReported.store(true, std::memory_order_relaxed);
}

bool HitDeltaProducer::followLocked(std::thread::id thread, std::uint32_t graphics, bool deviceKnown) noexcept
{
    bool same = true;
    if (!followed)
    {
        followed = true;
        owner    = thread;
    }
    else if (thread != owner)
        same = false;
    if (same && deviceKnown)
    {
        if (!deviceSet)
        {
            deviceSet = true;
            device    = graphics;
        }
        else if (graphics != device)
            same = false;
    }
    if (!same)
    {
        owner = thread;
        if (deviceKnown)
        {
            deviceSet = true;
            device    = graphics;
        }
        mixed = off = true;
        CountNativeDrawHitChain(NativeDrawHitChainCount::Break);
        ++epoch;
        valid   = false;
        pending = {};
    }
    return same;
}

void HitDeltaProducer::NoteRoot(std::thread::id thread, std::uint32_t graphics, const HitDeltaMasks* read) noexcept
{
    std::lock_guard lock(mutex);
    if (followLocked(thread, graphics, read != nullptr))
    {
        if (!read)
            breakLocked();
        else if (valid)
        {
            const auto masks = NormalizeHitDeltaMasks(*read);
            pending.vertex |= masks.vertex;
            pending.pixel |= masks.pixel;
        }
    }
    rootRecord = { this, epoch };
}

void HitDeltaProducer::Break() noexcept
{
    std::lock_guard lock(mutex);
    breakLocked();
}

void HitDeltaProducer::CloseFrame() noexcept
{
    std::lock_guard lock(mutex);
    off   = mixed;
    mixed = false;
    breakLocked();
}

void HitDeltaProducer::breakLocked() noexcept
{
    if (valid)
        CountNativeDrawHitChain(NativeDrawHitChainCount::Break);
    ++epoch;
    valid   = false;
    pending = {};
}

HitDeltaProducer::Stage HitDeltaProducer::Next(std::thread::id thread, std::uint32_t graphics, HitDeltaMasks captured) noexcept
{
    Stage           stage;
    std::lock_guard lock(mutex);
    followLocked(thread, graphics, graphics != 0);
    if (off)
    {
        CountNativeDrawHitChain(NativeDrawHitChainCount::Keyframe);
        return stage;
    }
    const bool fresh = rootRecord.producer == this && rootRecord.epoch == epoch;
    captured         = NormalizeHitDeltaMasks(captured);
    pending.vertex |= captured.vertex;
    pending.pixel |= captured.pixel;
    const auto groups  = HitDeltaGroups(pending);
    bool       wrapped = false;
    if (++seq == 0)
    {
        ++seq;
        wrapped = true;
    }
    stage.seq = seq;
    if (!wrapped && valid && fresh && groups <= kHitDeltaMaxGroups)
    {
        stage.masks = pending;
        stage.kind  = verifyInterval && ++eligible % verifyInterval == 0 ? HitConstantKind::Verify : HitConstantKind::Delta;
    }
    if (stage.kind == HitConstantKind::Delta)
    {
        CountNativeDrawHitChain(NativeDrawHitChainCount::Delta);
        CountNativeDrawHitChain(NativeDrawHitChainCount::DeltaGroup, groups);
    }
    else
        CountNativeDrawHitChain(NativeDrawHitChainCount::Keyframe);
    // A root begun before a Break cannot restart a chain that Break ended.
    valid   = fresh;
    pending = {};
    return stage;
}

void NoteNativeDrawHitDropped(const NativeDrawHit& hit) noexcept
{
    if (hit.delta && hit.block.seq)
        hit.delta->producer.Break();
}

bool NativeDrawHit::ReadGuestWord(std::uint32_t g, std::uint32_t address, std::uint32_t& word) noexcept
{
    if (address >= g && address - g <= 0x30A8)
        if (const auto index = HitGuestWordIndex(address - g); index < kHitGuestWordOffsets.size())
        {
            word = block.guestWords[index];
            return true;
        }
    if (begin.depthCaptured && begin.depthSurface)
    {
        for (std::size_t i = 0; i < kHitDepthWords.size(); ++i)
            if (address == begin.depthSurface + kHitDepthWords[i])
            {
                if (!begin.depthWords[i])
                    return false;
                word = *begin.depthWords[i];
                return true;
            }
    }
    if (!missed)
        missed = address;
    return false;
}

NativeDrawHit& StageNativeDrawHit()
{
    auto& slot = nativeDrawHitSlot;
    if (!slot.hit)
    {
        auto& stash = stagedStash;
        if (stash.empty())
        {
            stash.reserve(kStashedHits);
            auto&           shared = pool();
            std::lock_guard lock(shared.mutex);
            while (stash.size() < kStashedHits && !shared.free.empty())
            {
                stash.push_back(std::move(shared.free.back()));
                shared.free.pop_back();
            }
        }
        if (stash.empty())
            slot.hit = std::make_unique<NativeDrawHit>().release();
        else
        {
            slot.hit = stash.back().release();
            stash.pop_back();
        }
    }
    return *slot.hit;
}

std::unique_ptr<NativeDrawHit> TakeNativeDrawHit() noexcept
{
    auto& slot = nativeDrawHitSlot;
    if (!slot.set)
        return nullptr;
    slot.set = false;
    return std::unique_ptr<NativeDrawHit>(std::exchange(slot.hit, nullptr));
}

void DiscardNativeDrawHit() noexcept
{
    auto& slot = nativeDrawHitSlot;
    if (slot.set && slot.hit)
        NoteNativeDrawHitDropped(*slot.hit);
    slot.set = false;
    if (slot.hit)
        ReleaseNativeDrawHit(std::unique_ptr<NativeDrawHit>(std::exchange(slot.hit, nullptr)));
}

std::unique_ptr<NativeDrawHit> AcquireNativeDrawHit()
{
    auto& shared = pool();
    {
        std::lock_guard lock(shared.mutex);
        if (!shared.free.empty())
        {
            auto hit = std::move(shared.free.back());
            shared.free.pop_back();
            return hit;
        }
    }
    return std::make_unique<NativeDrawHit>();
}

void ReleaseNativeDrawHit(std::unique_ptr<NativeDrawHit> hit) noexcept
{
    if (!hit)
        return;
    hit->block.plan.reset();
    hit->block.kind = HitConstantKind::Full;
    hit->block.seq  = 0;
    hit->delta      = nullptr;
    hit->helpIndex  = 0;
    hit->submission = {};
    hit->begin      = {};
    hit->ledger     = {};
    hit->missed.reset();
    try
    {
        auto&           shared = pool();
        std::lock_guard lock(shared.mutex);
        if (shared.free.size() < kPooledHits)
            shared.free.push_back(std::move(hit));
    }
    catch (...)
    {
    }
}

const char* NativeDrawSplitDeclineName(NativeDrawSplitDecline reason) noexcept
{
    switch (reason)
    {
        case NativeDrawSplitDecline::Alias:
            return "alias";
        case NativeDrawSplitDecline::Verify:
            return "verify";
        case NativeDrawSplitDecline::Unexpressible:
            return "unexpressible";
        case NativeDrawSplitDecline::NoSequencer:
            return "no_sequencer";
        case NativeDrawSplitDecline::QueueFull:
            return "queue_full";
        case NativeDrawSplitDecline::PostFailed:
            return "post_failed";
        case NativeDrawSplitDecline::Shutdown:
            return "shutdown";
        case NativeDrawSplitDecline::Count:
            break;
    }
    return "unknown";
}

void CountNativeDrawSplitPosted() noexcept
{
    splitPosted.fetch_add(1, std::memory_order_relaxed);
}

void CountNativeDrawSplitInline(NativeDrawSplitDecline reason) noexcept
{
    splitInlined[std::size_t(reason)].fetch_add(1, std::memory_order_relaxed);
}

NativeDrawSplitCounters NativeDrawSplitSnapshot() noexcept
{
    NativeDrawSplitCounters out;
    out.posted = splitPosted.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < out.inlined.size(); ++i)
        out.inlined[i] = splitInlined[i].load(std::memory_order_relaxed);
    return out;
}

void CountNativeDrawHitChain(NativeDrawHitChainCount which, std::uint64_t amount) noexcept
{
    chainCounts[std::size_t(which)].fetch_add(amount, std::memory_order_relaxed);
}

std::array<std::uint64_t, std::size_t(NativeDrawHitChainCount::Count)> NativeDrawHitChainSnapshot() noexcept
{
    std::array<std::uint64_t, std::size_t(NativeDrawHitChainCount::Count)> out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = chainCounts[i].load(std::memory_order_relaxed);
    return out;
}

void CountNativeDrawHitDirect(NativeDrawHitDirectCount which) noexcept
{
    directCounts[std::size_t(which)].fetch_add(1, std::memory_order_relaxed);
}

std::array<std::uint64_t, std::size_t(NativeDrawHitDirectCount::Count)> NativeDrawHitDirectSnapshot() noexcept
{
    std::array<std::uint64_t, std::size_t(NativeDrawHitDirectCount::Count)> out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = directCounts[i].load(std::memory_order_relaxed);
    return out;
}

void ReportNativeDrawHitDirect() noexcept
{
    directReported.store(true, std::memory_order_relaxed);
}

void CountNativeDrawHitLean(NativeDrawHitLeanCount which) noexcept
{
    leanCounts[std::size_t(which)].fetch_add(1, std::memory_order_relaxed);
}

std::array<std::uint64_t, std::size_t(NativeDrawHitLeanCount::Count)> NativeDrawHitLeanSnapshot() noexcept
{
    std::array<std::uint64_t, std::size_t(NativeDrawHitLeanCount::Count)> out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = leanCounts[i].load(std::memory_order_relaxed);
    return out;
}

void ReportNativeDrawHitLean() noexcept
{
    leanReported.store(true, std::memory_order_relaxed);
}

void CountNativeDrawPrepareAudit(NativeDrawPrepareAuditCount which) noexcept
{
    prepareAuditCounts[std::size_t(which)].fetch_add(1, std::memory_order_relaxed);
}

std::array<std::uint64_t, std::size_t(NativeDrawPrepareAuditCount::Count)> NativeDrawPrepareAuditSnapshot() noexcept
{
    std::array<std::uint64_t, std::size_t(NativeDrawPrepareAuditCount::Count)> out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = prepareAuditCounts[i].load(std::memory_order_relaxed);
    return out;
}

void ReportNativeDrawPrepareAudit() noexcept
{
    prepareAuditReported.store(true, std::memory_order_relaxed);
}

const NativeDrawReplayPrepared* HitPrepared::Publish(std::unique_ptr<const NativeDrawReplayPrepared> made) const noexcept
{
    const NativeDrawReplayPrepared* expected = nullptr;
    if (made && held_.compare_exchange_strong(expected, made.get(), std::memory_order_acq_rel, std::memory_order_acquire))
    {
        if (made->usable)
            CountNativeDrawHitLean(NativeDrawHitLeanCount::Prepared);
        return made.release();
    }
    return expected;
}

HitPrepared::~HitPrepared()
{
    const auto* const held = held_.load(std::memory_order_relaxed);
    if (!held)
        return;
    if (held->usable)
        CountNativeDrawHitLean(NativeDrawHitLeanCount::Dropped);
    delete held;
}

namespace
{

// A prefetch of a plain address cannot fault and changes no state. Locality 1 is the L2 hint (prefetcht2): the
// staged lines of several hits would crowd out L1.
inline void prefetchLine(const void* address) noexcept
{
    __builtin_prefetch(address, 0, 1);
}

std::size_t prefetchRange(std::uintptr_t at, std::size_t bytes, std::size_t& budget) noexcept
{
    if (!at || !bytes)
        return 0;
    constexpr std::uintptr_t kLine  = 64;
    const auto               first  = at & ~(kLine - 1);
    const auto               end    = at + bytes;
    std::size_t              issued = 0;
    for (auto address = first; address < end && budget; address += kLine, --budget, ++issued)
        prefetchLine(reinterpret_cast<const void*>(address));
    return issued;
}

std::size_t prefetchRange(const void* at, std::size_t bytes, std::size_t& budget) noexcept
{
    return prefetchRange(reinterpret_cast<std::uintptr_t>(at), bytes, budget);
}

constexpr std::size_t kHintBytesBefore = 16;

template <typename T>
std::size_t prefetchObject(const T* object, std::size_t& budget) noexcept
{
    if (!object)
        return 0;
    return prefetchRange(reinterpret_cast<std::uintptr_t>(object) - kHintBytesBefore, sizeof(T) + kHintBytesBefore, budget);
}

} // namespace

bool PrefetchQueuedHit(const HitBlock& block, HitPrefetchStage stage) noexcept
{
    std::size_t issued = 0;
    switch (stage)
    {
        case HitPrefetchStage::Block:
        {
            std::size_t budget = kHitPrefetchBlockLines;
            issued             = prefetchRange(&block, sizeof(HitBlock), budget);
            break;
        }
        case HitPrefetchStage::Plan:
        {
            std::size_t budget = kHitPrefetchPlanLines;
            issued             = prefetchObject(block.plan.get(), budget);
            break;
        }
        case HitPrefetchStage::Objects:
        {
            // The plan is kept alive by the block and is immutable but for the publication of its parts, which
            // the acquire load covers.
            const HitPlan* const plan = block.plan.get();
            if (!plan)
                break;
            std::size_t budget = kHitPrefetchObjectLines;
            issued += prefetchRange(plan->detail.data(), plan->detail.size() + 1, budget);
            issued += prefetchRange(plan->resolved.data(), plan->resolved.size() * sizeof(plan->resolved[0]), budget);
            issued += prefetchRange(plan->vertexRegisters.data(), plan->vertexRegisters.size() * sizeof(plan->vertexRegisters[0]), budget);
            issued += prefetchRange(plan->pixelRegisters.data(), plan->pixelRegisters.size() * sizeof(plan->pixelRegisters[0]), budget);
            issued += prefetchObject(plan->native.get(), budget);
            if (const auto* const prepared = plan->prepared.Get())
                issued += prefetchRange(prepared, sizeof(*prepared), budget);
            break;
        }
        case HitPrefetchStage::Members:
        {
            const HitPlan* const plan = block.plan.get();
            if (!plan || !plan->native)
                break;
            const NativeDrawReplayRecipe& recipe = *plan->native;
            std::size_t                   budget = kHitPrefetchMemberLines;
            issued += prefetchRange(recipe.samplers.data(), recipe.samplers.size() * sizeof(recipe.samplers[0]), budget);
            issued += prefetchRange(recipe.sharedConstants.data(), recipe.sharedConstants.size(), budget);
            issued += prefetchObject(recipe.sharedVertexData.get(), budget);
            issued += prefetchObject(recipe.sharedIndices.get(), budget);
            issued += prefetchObject(recipe.sharedVertexShaderDxil.get(), budget);
            issued += prefetchObject(recipe.sharedPixelShaderDxil.get(), budget);
            if (const auto* const prepared = plan->prepared.Get())
                issued += prefetchRange(prepared->bindings.data(), prepared->bindings.size() * sizeof(prepared->bindings[0]), budget);
            break;
        }
        default:
            break;
    }
    return issued != 0;
}

std::string FormatNativeDrawSplit(const NativeDrawSequencerStats& sequencer)
{
    const auto  split = NativeDrawSplitSnapshot();
    std::string text  = std::format(" split_posted={} split_inline=", split.posted);
    for (std::size_t i = 0; i < split.inlined.size(); ++i)
        text += std::format("{}{}:{}", i ? "," : "", NativeDrawSplitDeclineName(NativeDrawSplitDecline(i)), split.inlined[i]);
    text += std::format(" drain_calls={} busy_drains={} drained_jobs={} max_queue={} wakes={} spin_takes={} spin_sleeps={} drain_polls={} drain_sleeps={}", sequencer.drainCalls, sequencer.drains, sequencer.drainedJobs, sequencer.maxDepth, sequencer.wakes, sequencer.spinTakes, sequencer.spinSleeps, sequencer.drainPolls, sequencer.drainSleeps);
    if (chainReported.load(std::memory_order_relaxed))
    {
        const auto chain = NativeDrawHitChainSnapshot();
        text += std::format(" hit_keyframes={} hit_deltas={} hit_delta_groups={} hit_delta_verified={} hit_delta_mismatch={} hit_chain_breaks={} hit_seq_errors={}",
                            chain[std::size_t(NativeDrawHitChainCount::Keyframe)],
                            chain[std::size_t(NativeDrawHitChainCount::Delta)],
                            chain[std::size_t(NativeDrawHitChainCount::DeltaGroup)],
                            chain[std::size_t(NativeDrawHitChainCount::Verified)],
                            chain[std::size_t(NativeDrawHitChainCount::Mismatch)],
                            chain[std::size_t(NativeDrawHitChainCount::Break)],
                            chain[std::size_t(NativeDrawHitChainCount::SeqError)]);
    }
    if (directReported.load(std::memory_order_relaxed))
    {
        const auto direct = NativeDrawHitDirectSnapshot();
        text += std::format(" hit_direct_admits={} hit_direct_verified={} hit_direct_mismatch={}", direct[std::size_t(NativeDrawHitDirectCount::Admit)], direct[std::size_t(NativeDrawHitDirectCount::Verified)], direct[std::size_t(NativeDrawHitDirectCount::Mismatch)]);
    }
    if (leanReported.load(std::memory_order_relaxed))
    {
        const auto lean = NativeDrawHitLeanSnapshot();
        text += std::format(" lean_admit_hits={} lean_admit_prepared={} lean_admit_dropped={}", lean[std::size_t(NativeDrawHitLeanCount::Hit)], lean[std::size_t(NativeDrawHitLeanCount::Prepared)], lean[std::size_t(NativeDrawHitLeanCount::Dropped)]);
    }
    text += std::format(" prefetch_jobs={} prefetch_batches={}", sequencer.prefetchJobs, sequencer.prefetchBatches);
    if (sequencer.helpOn)
        text += std::format(" drain_help_drains={} drain_help_jobs={} drain_help_worker_ahead={} drain_help_worker_waits={} drain_help_ns={}", sequencer.helpDrains, sequencer.helpJobs, sequencer.helpWorkerAhead, sequencer.helpWorkerWaits, sequencer.helpNanoseconds);
    if (sequencer.prepareOn)
        text += std::format(" prepare_worker_jobs={} prepare_worker_steals={} prepare_worker_wakes={} prepare_worker_spin_ns={} prepare_worker_join_waits={} prepare_worker_idle_claims={}", sequencer.prepareJobs, sequencer.prepareSteals, sequencer.prepareWakes, sequencer.prepareSpinNanoseconds, sequencer.prepareJoinWaits, sequencer.prepareIdleClaims);
    if (prepareAuditReported.load(std::memory_order_relaxed))
    {
        const auto audit = NativeDrawPrepareAuditSnapshot();
        text += std::format(" prepare_audited={} prepare_mismatch={}", audit[std::size_t(NativeDrawPrepareAuditCount::Audited)], audit[std::size_t(NativeDrawPrepareAuditCount::Mismatch)]);
    }
    return text;
}

std::string FormatNativeDrawDrainStats(const NativeDrawDrainStats& stats)
{
    static constexpr std::array<const char*, kNativeDrawDrainSiteCount> kSites{ "resolve", "resolve_copy", "clear", "device_acquire", "inline_build", "draw_hit_inline", "swap", "other" };
    static constexpr std::array<const char*, 5>                         kBins{ "0", "1_3", "4_9", "10_29", "30p" };
    static constexpr std::array<const char*, 3>                         kStates{ "run", "poll", "sleep" };
    static constexpr std::array<const char*, 4>                         kExits{ "entry", "spin", "locked", "wait" };
    static constexpr std::array<const char*, 3>                         kClasses{ "hit", "ended", "other" };
    std::string                                                         text;
    for (std::size_t i = 0; i < stats.sites.size(); ++i)
    {
        const auto& site = stats.sites[i];
        if (!site.calls)
            continue;
        const auto* name = kSites[i];
        text += std::format(" drain_{}_calls={} drain_{}_jobs_sum={} drain_{}_jobs_max={}", name, site.calls, name, site.jobsSum, name, site.jobsMax);
        for (std::size_t bin = 0; bin < kBins.size(); ++bin)
            text += std::format(" drain_{}_jobs_{}={}", name, kBins[bin], site.jobsAtEntry[bin]);
        for (std::size_t state = 0; state < kStates.size(); ++state)
            text += std::format(" drain_{}_worker_{}={}", name, kStates[state], site.workerState[state]);
        for (std::size_t exit = 0; exit < kExits.size(); ++exit)
            text += std::format(" drain_{}_{}_n={} drain_{}_{}_ns={}", name, kExits[exit], site.exits[exit], name, kExits[exit], site.waitNanoseconds[exit]);
    }
    for (std::size_t cls = 0; cls < kClasses.size(); ++cls)
        text += std::format(" drain_job_{}_n={} drain_job_{}_ns={}", kClasses[cls], stats.jobs[cls], kClasses[cls], stats.jobNanoseconds[cls]);
    return text;
}

} // namespace rerevved::gpu::guest_d3d
