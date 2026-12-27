#include "resource_mirror_registry.h"

#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/drain_census.h"
#include "gpu/guest_d3d/guest_resource_observers.h"
#include "gpu/guest_d3d/scene_input_epoch.h"

#include <rex/logging.h>

#include <algorithm>
#include <exception>
#include <format>
#include <memory>
#include <new>

namespace rerevved::gpu::guest_d3d
{
namespace
{

template <typename F>
struct ScopeExit
{
    F f;

    ~ScopeExit()
    {
        f();
    }
};

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

bool contains(const GuestResourceRange& range, std::uint64_t address, std::uint64_t size) noexcept
{
    return range.size && address >= range.address && address + size <= std::uint64_t(range.address) + range.size;
}

// Storage-defining fetch bits (dwords 0..5): type, pitch and tiling; format,
// endian, stacking and base; size; dimension, packed mips and mip base.
constexpr std::array<std::uint32_t, 6> kTextureStorageMask{ 0xFFC00003U, 0xFFFFF4FFU, 0xFFFFFFFFU, 0, 0, 0xFFFFFE00U };

std::mutex                          publishedMutex;
std::weak_ptr<GuestResourceMirrors> published;
// Moved under publishedMutex by each publication: a thread's copy of `published` taken at the current
// generation names the published registry without the lock.
std::atomic<std::uint64_t> publishedGeneration{ 1 };

struct PublishedCopy
{
    std::uint64_t                       generation = 0;
    std::weak_ptr<GuestResourceMirrors> mirrors;
};

thread_local PublishedCopy publishedCopy;

struct BindTrace
{
    GuestMirrorTapUse tap;
    GuestMirrorEvent  event;

    explicit BindTrace(const GuestResourceRead& request)
    {
        if (!tap)
            return;
        event.type          = GuestMirrorEventType::Bind;
        event.request       = request;
        event.request.hint  = nullptr;
        event.request.stamp = nullptr;
    }

    void Refreshed(std::uint32_t address, std::uint32_t size, const GuestBytes& bytes)
    {
        if (!tap)
            return;
        event.refreshed      = true;
        event.refreshAddress = address;
        event.refreshSize    = size;
        event.refresh        = bytes;
    }

    void Send(const std::optional<GuestBytes>& result)
    {
        if (!tap)
            return;
        event.result = result;
        tap->Event(std::move(event));
    }
};

} // namespace

std::atomic<bool>            guestResourceMirrorsEnabled{ false };
std::atomic<GuestMirrorTap*> guestMirrorTap{ nullptr };
std::atomic<std::uint32_t>   guestMirrorTapUsers{ 0 };

void WithdrawGuestMirrorTap(GuestMirrorTap* tap)
{
    guestMirrorTap.compare_exchange_strong(tap, nullptr, std::memory_order_seq_cst);
    for (auto users = guestMirrorTapUsers.load(std::memory_order_seq_cst); users != 0;
         users      = guestMirrorTapUsers.load(std::memory_order_seq_cst))
    {
        guestMirrorTapUsers.wait(users, std::memory_order_seq_cst);
    }
}

namespace
{

std::atomic<std::uint64_t>                                          shaderEpoch{ 1 };
std::array<std::atomic<std::uint64_t>, kGuestShaderEpochCauseCount> shaderEpochCauses{};
std::atomic<std::uint64_t>                                          shaderEpochSkips{ 0 };

} // namespace

std::uint64_t GuestShaderEpoch() noexcept
{
    return shaderEpoch.load(std::memory_order_acquire);
}

void AdvanceGuestShaderEpoch(GuestShaderEpochCause cause) noexcept
{
    NoteDrainCensusEvent(DrainCensusClass::Epoch);
    // The scene input epoch is in progress across the move of the shader epoch the lane's record checks read.
    const SceneInputMutation moved(SceneInputSource::Shader);
    shaderEpochCauses[std::size_t(cause)].fetch_add(1, std::memory_order_relaxed);
    shaderEpoch.fetch_add(1, std::memory_order_release);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type  = GuestMirrorEventType::Epoch;
        event.cause = std::uint8_t(cause);
        tap->Event(std::move(event));
    }
}

std::uint64_t GuestShaderEpochAdvances(GuestShaderEpochCause cause) noexcept
{
    return shaderEpochCauses[std::size_t(cause)].load(std::memory_order_relaxed);
}

void CountGuestShaderEpochSkip() noexcept
{
    shaderEpochSkips.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t GuestShaderEpochSkips() noexcept
{
    return shaderEpochSkips.load(std::memory_order_relaxed);
}

std::size_t GuestResourceHeaderBytes(GuestResourceKind kind) noexcept
{
    return kind == GuestResourceKind::Texture ? kGuestTextureHeaderBytes : kind == GuestResourceKind::Surface ? kGuestSurfaceHeaderBytes
                                                                                                              : kGuestBufferHeaderBytes;
}

bool GuestResourceWords(GuestResourceKind kind, std::span<const std::uint8_t> bytes, std::array<std::uint32_t, 6>& words) noexcept
{
    words = {};
    if (bytes.size() < GuestResourceHeaderBytes(kind))
        return false;
    switch (kind)
    {
        case GuestResourceKind::Texture:
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = word(bytes, 0x1C + i * 4);
            // 0x8269AF10 stores the base and mip base as physical aliases.
            words[1] = GuestPhysicalAddress(words[1]);
            words[5] = GuestPhysicalAddress(words[5] & ~0x1FFU) | (words[5] & 0x1FFU);
            return true;
        case GuestResourceKind::VertexBuffer:
            // +0x18 is the CPU address | 3, +0x1C the encoded fetch size word;
            // 0x8268FB08 binds them as the physical fetch pair.
            words = { GuestPhysicalAddress(word(bytes, 0x18)), word(bytes, 0x1C) };
            return true;
        case GuestResourceKind::IndexBuffer:
            // +0x18 is the CPU address of index zero, +0x1C the byte size.
            words = { word(bytes, 0x18), word(bytes, 0x1C), word(bytes, 0) };
            return true;
        case GuestResourceKind::Surface:
            return true;
    }
    return false;
}

bool DescribeGuestResource(GuestResourceKind kind, std::uint32_t header, std::span<const std::uint8_t> bytes, GuestResourceRegistration& registration)
{
    registration        = {};
    registration.kind   = kind;
    registration.header = header;
    if (!GuestResourceWords(kind, bytes, registration.words))
        return false;
    switch (kind)
    {
        case GuestResourceKind::Texture:
        {
            const auto&               fetch = registration.words;
            NativeTextureMemoryRanges ranges;
            NativeTextureMemoryRange  base;
            std::string               error;
            if (GetNativeTextureMemoryRanges(fetch, ranges, error))
                registration.ranges = { GuestResourceRange{ ranges.base.address, ranges.base.size }, GuestResourceRange{ ranges.mips.address, ranges.mips.size } };
            else if (GetNativeTextureMemoryRange(fetch, base, error))
                registration.ranges[0] = { base.address, base.size };
            return true;
        }
        case GuestResourceKind::VertexBuffer:
        {
            const auto [address, size] = std::pair{ registration.words[0], registration.words[1] };
            registration.ranges[0]     = { address & ~3U, ((size >> 2) & 0xFFFFFFU) * 4 };
            return true;
        }
        case GuestResourceKind::IndexBuffer:
            registration.ranges[0] = { GuestPhysicalAddress(registration.words[0]), registration.words[1] };
            return true;
        case GuestResourceKind::Surface:
            // A surface holds no storage of its own; its locks name its texture.
            return false;
    }
    return false;
}

bool GuestTextureStorageMatches(const std::array<std::uint32_t, 6>& fetch, const std::array<std::uint32_t, 6>& registered) noexcept
{
    for (std::size_t i = 0; i < fetch.size(); ++i)
        if ((fetch[i] ^ registered[i]) & kTextureStorageMask[i])
            return false;
    return true;
}

bool GuestResourceWordsMatch(GuestResourceKind kind, const std::array<std::uint32_t, 6>& words, const std::array<std::uint32_t, 6>& registered) noexcept
{
    return kind == GuestResourceKind::Texture ? GuestTextureStorageMatches(words, registered) : words == registered;
}

std::string FormatGuestResourceMirrorCounts(const GuestResourceMirrorCounts& counts)
{
    static constexpr std::array<const char*, kGuestResourceKindCount> kKinds{ "texture", "vertex_buffer", "index_buffer", "surface" };

    auto fields = std::format(" mirror_hits={} mirror_fallbacks={} mirror_uploads={} mirror_upload_mb={:.1f} mirror_resolved={} mirror_watch_dirty={} mirror_bind_registrations={} "
                              "mirror_view_evictions={}",
                              counts.hits,
                              counts.fallbacks,
                              counts.uploads,
                              double(counts.uploadBytes) / 1e6,
                              counts.resolved,
                              counts.watchDirty,
                              counts.bindRegistrations,
                              counts.viewEvictions);
    if (counts.freeUnsized)
        fields += std::format(" mirror_free_unsized={}", counts.freeUnsized);
    if (counts.holdMisses)
        fields += std::format(" mirror_hold_misses={}", counts.holdMisses);
    if (counts.sharedReads || counts.shareVerified)
        fields += std::format(" mirror_shared_reads={} mirror_share_verified={} mirror_share_mismatches={}", counts.sharedReads, counts.shareVerified, counts.shareMismatches);
    for (std::size_t kind = 0; kind < kKinds.size(); ++kind)
        if (counts.locks[kind])
            fields += std::format(" mirror_locks_{}={}", kKinds[kind], counts.locks[kind]);
    return fields;
}

GuestResourceMirrors::GuestResourceMirrors(Config config)
: config(std::move(config))
, token([]
        {
            static std::atomic<std::uint64_t> registries{ 0 };
            return registries.fetch_add(1, std::memory_order_relaxed) + 1;
        }())
{
    if (this->config.shareReadVerify && !this->config.shareRead)
        shareState = std::make_shared<GuestResourceMirrorShareVerify>();
}

GuestResourceMirrors::~GuestResourceMirrors()
{
    // Unregisters the write notice before the maps it reaches are destroyed.
    handle.reset();
}

void GuestResourceMirrors::touch(Range& range) noexcept
{
    if (range.stamp)
    {
        const SceneInputMutation moved(SceneInputSource::Mirror);
        range.stamp->fetch_add(1, std::memory_order_release);
    }
}

void GuestResourceMirrors::touchAll() noexcept
{
    for (auto& [serial, object] : objects)
        for (auto& range : object.ranges)
            touch(range);
}

void GuestResourceMirrors::Hold(std::shared_ptr<void> held)
{
    std::lock_guard lock(mutex);
    handle = std::move(held);
}

bool GuestResourceMirrors::Holds(GuestResourceKind kind, std::uint32_t header, const std::array<std::uint32_t, 6>& words) const
{
    // A thread's snapshot of a header stays exact until the header's epoch moves, and an object's registration
    // is never edited in place. The asked words are compared on every call, so asking different words of one
    // header never misses.
    struct Snapshot
    {
        std::uint64_t                token = 0, epoch = 0;
        std::uint32_t                header = 0;
        GuestResourceKind            kind   = GuestResourceKind::Texture;
        bool                         live   = false;
        std::array<std::uint32_t, 6> words{};
    };

    struct Set
    {
        std::array<Snapshot, kHoldCacheWays> way;
        std::uint8_t                         victim = 0;
    };

    thread_local const std::unique_ptr<Set[]> cache(new (std::nothrow) Set[kHoldBuckets]);

    const auto bucket = holdBucket(header);
    const auto epoch  = holdEpochs[bucket].load(std::memory_order_acquire);
    Set*       set    = cache.get() ? &cache[bucket] : nullptr;
    const auto answer = [&](const Snapshot& held)
    {
        return held.live && held.kind == kind && GuestResourceWordsMatch(kind, words, held.words);
    };
    if (set)
        for (const auto& held : set->way)
            if (held.token == token && held.epoch == epoch && held.header == header)
                return answer(held);

    std::lock_guard lock(mutex);
    holdMisses.fetch_add(1, std::memory_order_relaxed);
    Snapshot seen;
    seen.token  = token;
    seen.epoch  = holdEpochs[bucket].load(std::memory_order_relaxed);
    seen.header = header;
    if (const auto found = headers.find(header); found != headers.end())
    {
        const auto& object = objects.at(found->second);
        seen.live          = !object.released;
        seen.kind          = object.registration.kind;
        seen.words         = object.registration.words;
    }
    if (set)
    {
        Snapshot* slot = nullptr;
        for (auto& held : set->way)
            if (held.token == token && held.header == header)
                slot = &held;
        if (!slot)
            for (auto& held : set->way)
                if (held.token != token || held.epoch != seen.epoch)
                {
                    slot = &held;
                    break;
                }
        if (!slot)
        {
            slot        = &set->way[set->victim];
            set->victim = static_cast<std::uint8_t>((set->victim + 1) % kHoldCacheWays);
        }
        *slot = seen;
    }
    return answer(seen);
}

std::uint64_t GuestResourceMirrors::Register(const GuestResourceRegistration& registration, bool bound)
{
    const bool        sampled = DrainCensusOn();
    DrainCensusSample census;
    if (sampled) [[unlikely]]
        census = SampleDrainCensus();
    bool overlapping = false;
    if (bound)
        bindRegistrations.fetch_add(1, std::memory_order_relaxed);
    const ScopeExit warnAfter{ [this]
                               {
                                   logShareWarning();
                               } };
    Retired                                                          retired;
    const std::array<std::shared_ptr<std::atomic<std::uint64_t>>, 2> stamps{ std::make_shared<std::atomic<std::uint64_t>>(0), std::make_shared<std::atomic<std::uint64_t>>(0) };
    std::lock_guard                                                  lock(mutex);
    const SceneInputMutation                                         moved(SceneInputSource::Mirror);
    drain(retired);
    bumpHold(registration.header);
    memo.clear();
    ++findGeneration;
    // Overlap invalidates entries because the new registration can change bind selection.
    for (const auto& range : registration.ranges)
    {
        if (!range.size)
            continue;
        const auto first = range.address > longest ? range.address - longest : 0;
        for (auto it = addresses.lower_bound(first); it != addresses.end() && it->first < std::uint64_t(range.address) + range.size; ++it)
        {
            auto& other = objects.at(it->second.first).ranges[it->second.second];
            if (std::uint64_t(other.range.address) + other.range.size > range.address)
            {
                touch(other);
                overlapping = true;
            }
        }
    }
    // Locks opened before this registration, or on the live object it replaces, stay open until their
    // unlocks.
    std::uint32_t open = 0;
    if (const auto pending = pendingLocks.find(registration.header); pending != pendingLocks.end())
    {
        open = pending->second.locks;
        pendingLocks.erase(pending);
    }
    if (const auto found = headers.find(registration.header); found != headers.end())
    {
        if (const auto& replaced = objects.at(found->second); !replaced.released)
            open += replaced.locks;
        erase(found->second, retired);
        overlapping = true;
    }
    if (sampled) [[unlikely]]
        NoteDrainCensusRegister(census, overlapping);
    const auto serial            = ++serials;
    auto&      object            = objects[serial];
    object.registration          = registration;
    object.locks                 = open;
    headers[registration.header] = serial;
    for (std::size_t i = 0; i < object.ranges.size(); ++i)
    {
        object.ranges[i].range = registration.ranges[i];
        object.ranges[i].stamp = stamps[i];
        if (!registration.ranges[i].size)
            continue;
        addresses.emplace(registration.ranges[i].address, std::pair{ serial, int(i) });
        longest = std::max(longest, registration.ranges[i].size);
    }
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type         = GuestMirrorEventType::Register;
        event.registry     = token;
        event.serial       = serial;
        event.registration = registration;
        event.bound        = bound;
        event.locks        = open;
        tap->Event(std::move(event));
    }
    return serial;
}

void GuestResourceMirrors::Restore(const GuestResourceRegistration& registration, std::uint32_t locks, const std::array<bool, 2>& resolved, const std::array<std::shared_ptr<const std::vector<std::uint8_t>>, 2>& kept)
{
    const ScopeExit warnAfter{ [this]
                               {
                                   logShareWarning();
                               } };
    Retired                                                          retired;
    const std::array<std::shared_ptr<std::atomic<std::uint64_t>>, 2> stamps{ std::make_shared<std::atomic<std::uint64_t>>(0), std::make_shared<std::atomic<std::uint64_t>>(0) };
    std::lock_guard                                                  lock(mutex);
    const SceneInputMutation                                         moved(SceneInputSource::Mirror);
    drain(retired);
    bumpHold(registration.header);
    memo.clear();
    ++findGeneration;
    if (const auto found = headers.find(registration.header); found != headers.end())
        erase(found->second, retired);
    pendingLocks.erase(registration.header);
    const auto serial            = ++serials;
    auto&      object            = objects[serial];
    object.registration          = registration;
    object.locks                 = locks;
    headers[registration.header] = serial;
    for (std::size_t i = 0; i < object.ranges.size(); ++i)
    {
        auto& range    = object.ranges[i];
        range.range    = registration.ranges[i];
        range.stamp    = stamps[i];
        range.resolved = resolved[i];
        if (!registration.ranges[i].size)
            continue;
        addresses.emplace(registration.ranges[i].address, std::pair{ serial, int(i) });
        longest = std::max(longest, registration.ranges[i].size);
        if (kept[i] && kept[i]->size() == registration.ranges[i].size)
        {
            range.bytes    = kept[i];
            range.captured = range.generation;
            held += range.bytes->size();
        }
    }
}

GuestMirrorEvent GuestResourceMirrors::primeOf(std::uint64_t serial, const Object& object) const
{
    GuestMirrorEvent event;
    event.type         = GuestMirrorEventType::Prime;
    event.registry     = token;
    event.serial       = serial;
    event.registration = object.registration;
    event.locks        = object.locks;
    for (std::size_t i = 0; i < object.ranges.size(); ++i)
    {
        const auto& range = object.ranges[i];
        event.resolved[i] = range.resolved;
        if (range.bytes && range.captured == range.generation)
            event.held[i] = range.bytes;
    }
    return event;
}

GuestResourceMirrorShareVerify::Totals GuestResourceMirrorShareVerify::Snapshot() const noexcept
{
    Totals totals;
    totals.open       = open.load(std::memory_order_acquire);
    totals.compared   = compared.load(std::memory_order_relaxed);
    totals.mismatched = mismatched.load(std::memory_order_relaxed);
    totals.skipped    = skipped.load(std::memory_order_relaxed);
    return totals;
}

void GuestResourceMirrorShareVerify::Check(const std::vector<std::uint8_t>& retained, const std::vector<std::uint8_t>& copy, std::uint32_t address, std::uint32_t size, bool mayLog) noexcept
{
    compared.fetch_add(1, std::memory_order_relaxed);
    windowCompared.fetch_add(1, std::memory_order_relaxed);
    if (retained == copy)
        return;
    windowMismatched.fetch_add(1, std::memory_order_relaxed);
    if (mismatched.fetch_add(1, std::memory_order_relaxed) != 0)
        return;
    firstAddress.store(address, std::memory_order_relaxed);
    firstSize.store(size, std::memory_order_relaxed);
    pendingWarning.store(true, std::memory_order_release);
    if (mayLog)
        LogPendingWarning();
}

void GuestResourceMirrorShareVerify::LogPendingWarning() noexcept
{
    if (pendingWarning.exchange(false, std::memory_order_acquire))
        REXLOG_WARN("Native resource mirror share read: a retained read buffer differed from its copy, first at {:08X} size {}",
                    firstAddress.load(std::memory_order_relaxed),
                    firstSize.load(std::memory_order_relaxed));
}

// A verify copy's deleter: it keeps the retained buffer the copy came from for as long as the copy lives, and
// compares the two once more at its last release, where the registry holds no lock.
struct GuestResourceMirrors::SharePair
{
    std::shared_ptr<const std::vector<std::uint8_t>> retained;
    std::shared_ptr<GuestResourceMirrorShareVerify>  counters;
    std::uint32_t                                    address = 0, size = 0;
    bool                                             counted = false;
    std::uint64_t                                    hits    = 0;

    SharePair(std::shared_ptr<const std::vector<std::uint8_t>> retained, std::shared_ptr<GuestResourceMirrorShareVerify> counters, std::uint32_t address, std::uint32_t size) noexcept
    : retained(std::move(retained))
    , counters(std::move(counters))
    , address(address)
    , size(size)
    {
    }

    void check(const std::vector<std::uint8_t>& copy, bool mayLog) noexcept
    {
        counters->Check(*retained, copy, address, size, mayLog);
    }

    void operator()(const std::vector<std::uint8_t>* copy) noexcept
    {
        if (counted)
        {
            check(*copy, true);
            counters->open.fetch_sub(1, std::memory_order_release);
        }
        delete copy;
    }
};

void GuestResourceMirrors::logShareWarning() const noexcept
{
    if (shareState)
        shareState->LogPendingWarning();
}

std::shared_ptr<GuestResourceMirrorShareVerify> GuestResourceMirrors::ShareVerifyCounters() const noexcept
{
    return shareState;
}

void GuestResourceMirrors::drop(Range& range, Retired& retired) noexcept
{
    if (shareState && range.bytes)
        if (auto* const pair = std::get_deleter<SharePair>(range.bytes))
            pair->check(*range.bytes, false);
    if (range.bytes)
        held -= range.bytes->size();
    retired.push_back(std::move(range.bytes));
    for (auto& view : range.views)
    {
        held -= view.size;
        retired.push_back(std::move(view.bytes));
    }
    range.views.clear();
}

void GuestResourceMirrors::erase(std::uint64_t serial, Retired& retired)
{
    const auto found = objects.find(serial);
    if (found == objects.end())
        return;
    auto&                    object = found->second;
    const SceneInputMutation moved(SceneInputSource::Mirror);
    bumpHold(object.registration.header);
    for (std::size_t i = 0; i < object.ranges.size(); ++i)
    {
        auto& range = object.ranges[i];
        touch(range);
        drop(range, retired);
        if (!range.range.size)
            continue;
        const auto [first, last] = addresses.equal_range(range.range.address);
        for (auto it = first; it != last; ++it)
            if (it->second == std::pair{ serial, int(i) })
            {
                addresses.erase(it);
                break;
            }
    }
    if (const auto header = headers.find(object.registration.header); header != headers.end() && header->second == serial)
        headers.erase(header);
    objects.erase(found);
}

void GuestResourceMirrors::release(std::uint64_t serial, Object& object)
{
    if (object.released)
        return;
    const SceneInputMutation moved(SceneInputSource::Mirror);
    object.released = true;
    bumpHold(object.registration.header);
    releasedQueue.push_back(serial);
    for (auto& range : object.ranges)
        touch(range);
    // Locks still open move to the pending set, where their unlocks go and a successor with this header inherits
    // them until a free over this object's storage ends them.
    if (object.locks)
    {
        try
        {
            auto& pending = pendingLocks[object.registration.header];
            pending.locks += object.locks;
            pending.inherited += object.locks;
            pending.ranges = object.registration.ranges;
        }
        catch (const std::exception&)
        {
            degraded = true;
            touchAll();
            if (DrainCensusOn()) [[unlikely]]
                RetireDrainCensusLocks(object.locks);
        }
        object.locks = 0;
    }
}

void GuestResourceMirrors::drain(Retired& retired)
{
    // Buffers a frame in flight shares stay alive in its recipes until the
    // producer retires that frame by fence; the entry itself goes now.
    for (const auto serial : releasedQueue)
        if (const auto found = objects.find(serial); found != objects.end() && found->second.released)
            erase(serial, retired);
    releasedQueue.clear();
}

void GuestResourceMirrors::dirty(Object& object) noexcept
{
    for (auto& range : object.ranges)
    {
        ++range.generation;
        touch(range);
    }
}

void GuestResourceMirrors::Locked(GuestResourceKind kind, std::uint32_t header) noexcept
{
    lockCounts[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    if (!header)
        return;
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type   = GuestMirrorEventType::Locked;
        event.kind   = kind;
        event.header = header;
        tap->Event(std::move(event));
    }
    if (const auto found = headers.find(header); found != headers.end() && !objects.at(found->second).released)
    {
        auto& object = objects.at(found->second);
        ++object.locks;
        dirty(object);
        if (DrainCensusOn()) [[unlikely]]
            NoteDrainCensusLocked(header);
        return;
    }
    // One that cannot be recorded makes every bind fall back.
    try
    {
        ++pendingLocks[header].locks;
        if (DrainCensusOn()) [[unlikely]]
            NoteDrainCensusLocked(header);
    }
    catch (const std::exception&)
    {
        degraded = true;
        touchAll();
    }
}

void GuestResourceMirrors::Unlocked(std::uint32_t header) noexcept
{
    if (!header)
        return;
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type   = GuestMirrorEventType::Unlocked;
        event.header = header;
        tap->Event(std::move(event));
    }
    if (const auto found = headers.find(header); found != headers.end() && !objects.at(found->second).released)
    {
        auto& object = objects.at(found->second);
        if (DrainCensusOn()) [[unlikely]]
            NoteDrainCensusUnlocked(header, object.locks != 0);
        object.locks -= object.locks ? 1 : 0;
        dirty(object);
        return;
    }
    if (const auto pending = pendingLocks.find(header); pending != pendingLocks.end())
    {
        // An unlock closes an inherited lock first, so a free ends only locks
        // that are certainly inherited; the worst case is an extra fallback.
        auto& locks = pending->second;
        if (DrainCensusOn()) [[unlikely]]
            NoteDrainCensusUnlocked(header, locks.locks != 0);
        locks.locks -= locks.locks ? 1 : 0;
        locks.inherited -= locks.inherited ? 1 : 0;
        if (!locks.locks)
            pendingLocks.erase(pending);
    }
}

void GuestResourceMirrors::Freed(std::uint32_t physical, std::uint32_t size) noexcept
{
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type     = GuestMirrorEventType::Freed;
        event.physical = physical;
        event.size     = size;
        tap->Event(std::move(event));
    }
    std::uint32_t begin = physical;
    std::uint64_t end   = std::uint64_t(physical) + size;
    if (!size)
    {
        // No heap extent: the base page or, when longer, the largest
        // registered range starting in it.
        freeUnsized.fetch_add(1, std::memory_order_relaxed);
        begin = physical & ~0xFFFU;
        end   = std::uint64_t(begin) + 0x1000;
        for (auto it = addresses.lower_bound(begin); it != addresses.end() && it->first < std::uint64_t(begin) + 0x1000; ++it)
            end = std::max(end, std::uint64_t(it->first) + objects.at(it->second.first).ranges[it->second.second].range.size);
    }
    const auto first = begin > longest ? begin - longest : 0;
    for (auto it = addresses.lower_bound(first); it != addresses.end() && it->first < end; ++it)
    {
        auto&       object = objects.at(it->second.first);
        const auto& range  = object.ranges[it->second.second].range;
        if (std::uint64_t(range.address) + range.size > begin)
            release(it->second.first, object);
    }
    // Locks a released object held end with its storage; locks opened before
    // any registration stay.
    for (auto it = pendingLocks.begin(); it != pendingLocks.end();)
    {
        auto& locks = it->second;
        if (locks.inherited && std::ranges::any_of(locks.ranges,
                                                   [&](const GuestResourceRange& range)
                                                   {
                                                       return range.size && range.address < end && std::uint64_t(range.address) + range.size > begin;
                                                   }))
        {
            if (DrainCensusOn()) [[unlikely]]
                RetireDrainCensusLocks(locks.inherited);
            locks.locks -= locks.inherited;
            locks.inherited = 0;
        }
        it = locks.locks ? std::next(it) : pendingLocks.erase(it);
    }
}

void GuestResourceMirrors::Released(std::uint32_t header) noexcept
{
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type   = GuestMirrorEventType::Released;
        event.header = header;
        tap->Event(std::move(event));
    }
    if (const auto found = headers.find(header); found != headers.end())
        release(found->second, objects.at(found->second));
}

void GuestResourceMirrors::ReleasedAll() noexcept
{
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type = GuestMirrorEventType::ReleasedAll;
        tap->Event(std::move(event));
    }
    for (auto& [serial, object] : objects)
        release(serial, object);
    pendingLocks.clear();
    if (DrainCensusOn()) [[unlikely]]
        ClearDrainCensusLocks();
    degraded = false;
}

void GuestResourceMirrors::Written(std::uint64_t begin, std::uint64_t end, bool resolve) noexcept
{
    written(begin, end, resolve, false);
}

void GuestResourceMirrors::written(std::uint64_t begin, std::uint64_t end, bool resolve, bool notice, bool exact) noexcept
{
    if (begin >= end)
        return;
    std::lock_guard lock(mutex);
    if (const GuestMirrorTapUse tap; tap)
    {
        GuestMirrorEvent event;
        event.type    = notice ? GuestMirrorEventType::Notice : GuestMirrorEventType::Written;
        event.begin   = begin;
        event.end     = end;
        event.resolve = resolve;
        tap->Event(std::move(event));
    }
    const auto first = std::min<std::uint64_t>(begin - std::min<std::uint64_t>(begin, longest), UINT32_MAX);
    bool       hit   = false;
    for (auto it = addresses.lower_bound(std::uint32_t(first)); it != addresses.end() && it->first < end; ++it)
    {
        auto& range = objects.at(it->second.first).ranges[it->second.second];
        if (std::uint64_t(range.range.address) + range.range.size <= begin)
            continue;
        if (notice && !hit && DrainCensusOn()) [[unlikely]]
            NoteDrainCensusNotice(exact);
        hit = true;
        // Guest writes reach the watch only outside the lock windows that
        // already dirtied the range.
        if (notice && range.bytes && range.captured == range.generation)
            watchDirty.fetch_add(1, std::memory_order_relaxed);
        ++range.generation;
        range.resolved |= resolve;
        touch(range);
    }
}

std::pair<std::uint32_t, std::uint32_t> GuestResourceMirrors::WriteNotice(void* context, std::uint32_t physical, std::uint32_t length, bool exact) noexcept
{
    static_cast<GuestResourceMirrors*>(context)->written(physical, std::uint64_t(physical) + length, false, true, exact);
    return { physical, length };
}

std::size_t GuestResourceMirrors::FindKeyHash::operator()(const FindKey& key) const noexcept
{
    std::uint64_t hash = (std::uint64_t(key.address) << 32 | key.size) ^ (std::uint64_t(key.kind) << 60);
    const auto    mix  = [&](std::uint64_t value)
    {
        hash = (hash ^ value) * 0x9E3779B97F4A7C15ULL;
        hash ^= hash >> 29;
    };
    mix(key.header);
    for (const auto value : key.words)
        mix(value);
    return std::size_t(hash);
}

std::optional<GuestResourceMirrors::Found> GuestResourceMirrors::find(const GuestResourceRead& request) const
{
    const FindKey key{ request.kind, request.address, request.size, request.header, request.words };
    if (const auto cached = memo.find(key); cached != memo.end())
    {
        if (!cached->second || (objects.contains(cached->second->serial) && !objects.at(cached->second->serial).released))
            return cached->second;
    }
    const auto result = scan(request);
    if (memo.size() >= kMaxMemo)
        memo.clear();
    memo.insert_or_assign(key, result);
    return result;
}

std::optional<GuestResourceMirrors::Found> GuestResourceMirrors::hinted(const GuestResourceRead& request) const
{
    auto&      hint = *request.hint;
    const bool same = hint.registry == token && hint.generation == findGeneration && hint.kind == request.kind && hint.address == request.address && hint.size == request.size &&
                      hint.header == request.header && hint.words == request.words;
    if (same && !hint.found)
        return std::nullopt;
    if (same)
        if (const auto object = objects.find(hint.serial); object != objects.end() && !object->second.released)
            return Found{ hint.serial, hint.range };
    const auto result = find(request);
    hint              = { token, findGeneration, result ? result->serial : 0, result ? result->range : 0, result.has_value(), request.kind, request.address, request.size, request.header, request.words };
    return result;
}

std::optional<GuestResourceMirrors::Found> GuestResourceMirrors::scan(const GuestResourceRead& request) const
{
    if (request.kind == GuestResourceKind::IndexBuffer && request.header)
    {
        const auto found = headers.find(request.header);
        if (found == headers.end())
            return std::nullopt;
        const auto& object = objects.at(found->second);
        const auto& words  = object.registration.words;
        if (object.released || object.registration.kind != GuestResourceKind::IndexBuffer || words[0] != request.words[0] || words[1] != request.words[1] ||
            !contains(object.ranges[0].range, request.address, request.size))
            return std::nullopt;
        return Found{ found->second, 0 };
    }
    std::optional<Found> best;
    const auto           first = request.address > longest ? request.address - longest : 0;
    for (auto it = addresses.lower_bound(first); it != addresses.end() && it->first <= request.address; ++it)
    {
        const auto [serial, index] = it->second;
        const auto& object         = objects.at(serial);
        const auto& range          = object.ranges[index].range;
        if (object.released || object.registration.kind != request.kind || !contains(range, request.address, request.size))
            continue;
        if (request.kind == GuestResourceKind::VertexBuffer)
        {
            // 0x8268FB08 offsets the base and shortens the size by the same
            // bytes, so a stream ends where its buffer does.
            if ((request.words[0] & 3) != 3 || std::uint64_t(request.address) + request.size != std::uint64_t(range.address) + range.size)
                continue;
        }
        else if (request.kind == GuestResourceKind::Texture && !GuestTextureStorageMatches(request.words, object.registration.words))
            continue;
        if (!best || serial > best->serial)
            best = Found{ serial, std::size_t(index) };
    }
    return best;
}

GuestBytes GuestResourceMirrors::view(Object& object, Range& range, const GuestResourceRead& request, Retired& retired)
{
    const auto offset = request.address - range.range.address;
    if (offset == 0 && request.size == range.range.size)
        return GuestBytes::Shared(range.bytes);
    for (const auto& view : range.views)
        if (view.offset == offset && view.size == request.size)
            return GuestBytes::Shared(view.bytes);
    // A sub-range, such as an index range or an offset stream, keeps its own
    // copy so later binds share one buffer. The object's oldest view goes when
    // it holds kMaxObjectViews.
    const auto evictOldest = [&]
    {
        Range*      owner  = nullptr;
        std::size_t oldest = 0;
        for (auto& candidate : object.ranges)
            for (std::size_t i = 0; i < candidate.views.size(); ++i)
                if (!owner || candidate.views[i].order < owner->views[oldest].order)
                {
                    owner  = &candidate;
                    oldest = i;
                }
        if (!owner)
            return false;
        held -= owner->views[oldest].size;
        retired.push_back(std::move(owner->views[oldest].bytes));
        owner->views.erase(owner->views.begin() + std::ptrdiff_t(oldest));
        viewEvictions.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    if (object.ranges[0].views.size() + object.ranges[1].views.size() >= kMaxObjectViews)
        evictOldest();
    auto bytes = std::make_shared<const std::vector<std::uint8_t>>(range.bytes->begin() + offset, range.bytes->begin() + offset + request.size);
    held += request.size;
    range.views.push_back(View{ offset, request.size, ++object.viewOrder, bytes });
    return GuestBytes::Shared(std::move(bytes));
}

std::optional<GuestBytes> GuestResourceMirrors::Bind(const GuestResourceRead& request, const RangeRead& read)
{
    if (request.stamp)
        *request.stamp = {};
    BindTrace trace(request);
    if (!request.size)
    {
        trace.Send(std::nullopt);
        return std::nullopt;
    }
    const ScopeExit warnAfter{ [this]
                               {
                                   logShareWarning();
                               } };
    Retired            retired;
    Found              found;
    GuestResourceRange range;
    std::uint64_t      generation = 0;
    // The stamp as it stood when the range was selected: a change after that,
    // such as an overlapping registration, is never folded into the capture's.
    std::uint64_t selected = 0;
    {
        std::lock_guard lock(mutex);
        drain(retired);
        const auto bound = degraded ? std::nullopt : request.hint ? hinted(request)
                                                                  : find(request);
        if (!bound)
        {
            fallbacks.fetch_add(1, std::memory_order_relaxed);
            trace.Send(std::nullopt);
            return std::nullopt;
        }
        found        = *bound;
        auto& object = objects.at(found.serial);
        auto& entry  = object.ranges[found.range];
        if (trace.tap && trace.tap->WantsPrime(token, found.serial))
            trace.tap->Event(primeOf(found.serial, object));
        if (object.locks)
        {
            fallbacks.fetch_add(1, std::memory_order_relaxed);
            trace.Send(std::nullopt);
            return std::nullopt;
        }
        if (entry.resolved)
        {
            resolvedReads.fetch_add(1, std::memory_order_relaxed);
            trace.Send(std::nullopt);
            return std::nullopt;
        }
        if (entry.bytes && entry.captured == entry.generation)
        {
            hits.fetch_add(1, std::memory_order_relaxed);
            if (shareState)
                if (auto* const pair = std::get_deleter<SharePair>(entry.bytes); pair && ++pair->hits % config.shareReadVerify == 0)
                    pair->check(*entry.bytes, false);
            auto bytes = view(object, entry, request, retired);
            if (request.stamp)
                *request.stamp = { entry.stamp, entry.stamp->load(std::memory_order_relaxed) };
            trace.Send(bytes);
            return bytes;
        }
        range      = entry.range;
        generation = entry.generation;
        selected   = entry.stamp->load(std::memory_order_relaxed);
    }
    // Armed before the read, so a write after it is reported and one before
    // it is in the bytes read.
    if (!config.watch || !config.watch(range.address, range.size))
    {
        fallbacks.fetch_add(1, std::memory_order_relaxed);
        trace.event.watch = 2;
        trace.Send(std::nullopt);
        return std::nullopt;
    }
    trace.event.watch = 1;
    auto bytes        = read(range.address, range.size);
    trace.Refreshed(range.address, range.size, bytes);
    if (bytes.size() != range.size)
    {
        fallbacks.fetch_add(1, std::memory_order_relaxed);
        trace.Send(std::nullopt);
        return std::nullopt;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> retained;
    if (bytes.IsShared() && (config.shareRead || shareState))
        retained = bytes.Buffer();
    const bool                                       share = config.shareRead && retained;
    std::shared_ptr<const std::vector<std::uint8_t>> captured;
    if (share)
        captured = retained;
    else if (retained)
    {
        captured = std::shared_ptr<const std::vector<std::uint8_t>>(new std::vector<std::uint8_t>(std::move(bytes)), SharePair(retained, shareState, range.address, range.size));
        // Counted once the copy exists, so a throw above leaves nothing to undo.
        shareState->open.fetch_add(1, std::memory_order_relaxed);
        std::get_deleter<SharePair>(captured)->counted = true;
    }
    else
    {
        if (shareState)
            shareState->skipped.fetch_add(1, std::memory_order_relaxed);
        captured = std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>(std::move(bytes)));
    }
    {
        std::lock_guard lock(mutex);
        const auto      object = objects.find(found.serial);
        if (object != objects.end() && !object->second.released && !object->second.locks)
        {
            auto& entry = object->second.ranges[found.range];
            // A stamp that moved was retired by an event the read may not show, so the bytes serve this bind alone.
            if (entry.generation == generation && entry.stamp->load(std::memory_order_relaxed) == selected && !entry.resolved)
            {
                drop(entry, retired);
                entry.bytes = captured;
                held += range.size;
                entry.captured = generation;
                if (share)
                    sharedReads.fetch_add(1, std::memory_order_relaxed);
                uploads.fetch_add(1, std::memory_order_relaxed);
                uploadBytes.fetch_add(range.size, std::memory_order_relaxed);
                hits.fetch_add(1, std::memory_order_relaxed);
                auto served = view(object->second, entry, request, retired);
                if (request.stamp)
                    *request.stamp = { entry.stamp, selected };
                trace.Send(served);
                return served;
            }
        }
    }
    fallbacks.fetch_add(1, std::memory_order_relaxed);
    const auto offset = request.address - range.address;
    GuestBytes fallback(std::vector<std::uint8_t>(captured->begin() + offset, captured->begin() + offset + request.size));
    trace.Send(fallback);
    return fallback;
}

GuestResourceMirrorCounts GuestResourceMirrors::TakeCounts() noexcept
{
    GuestResourceMirrorCounts counts;
    counts.hits              = hits.exchange(0, std::memory_order_relaxed);
    counts.fallbacks         = fallbacks.exchange(0, std::memory_order_relaxed);
    counts.resolved          = resolvedReads.exchange(0, std::memory_order_relaxed);
    counts.uploads           = uploads.exchange(0, std::memory_order_relaxed);
    counts.uploadBytes       = uploadBytes.exchange(0, std::memory_order_relaxed);
    counts.watchDirty        = watchDirty.exchange(0, std::memory_order_relaxed);
    counts.bindRegistrations = bindRegistrations.exchange(0, std::memory_order_relaxed);
    counts.viewEvictions     = viewEvictions.exchange(0, std::memory_order_relaxed);
    counts.freeUnsized       = freeUnsized.exchange(0, std::memory_order_relaxed);
    counts.holdMisses        = holdMisses.exchange(0, std::memory_order_relaxed);
    if (config.shareRead)
        counts.sharedReads = sharedReads.exchange(0, std::memory_order_relaxed);
    if (shareState)
    {
        counts.shareVerified   = shareState->windowCompared.exchange(0, std::memory_order_relaxed);
        counts.shareMismatches = shareState->windowMismatched.exchange(0, std::memory_order_relaxed);
        logShareWarning();
    }
    for (std::size_t kind = 0; kind < counts.locks.size(); ++kind)
        counts.locks[kind] = lockCounts[kind].exchange(0, std::memory_order_relaxed);
    return counts;
}

std::size_t GuestResourceMirrors::Objects() const
{
    std::lock_guard lock(mutex);
    return std::size_t(std::ranges::count_if(objects, [](const auto& item)
                                             {
                                                 return !item.second.released;
                                             }));
}

std::size_t GuestResourceMirrors::Entries() const
{
    std::lock_guard lock(mutex);
    return objects.size();
}

std::size_t GuestResourceMirrors::HeldBytes() const
{
    std::lock_guard lock(mutex);
    return held;
}

void GuestResourceMirrors::SeamHeldBytes(std::size_t bytes)
{
    std::lock_guard lock(mutex);
    held += bytes;
}

std::optional<std::uint64_t> GuestResourceMirrors::SerialOf(std::uint32_t header) const
{
    std::lock_guard lock(mutex);
    if (const auto found = headers.find(header); found != headers.end())
        if (const auto object = objects.find(found->second); object != objects.end() && !object->second.released)
            return found->second;
    return std::nullopt;
}

void PublishGuestResourceMirrors(const std::shared_ptr<GuestResourceMirrors>& mirrors)
{
    std::lock_guard          lock(publishedMutex);
    const SceneInputMutation moved(SceneInputSource::Device);
    published = mirrors;
    publishedGeneration.fetch_add(1, std::memory_order_release);
    guestResourceMirrorsEnabled.store(mirrors != nullptr, std::memory_order_relaxed);
    SetGuestResourceObserver(kGuestResourceMirrors, mirrors != nullptr);
}

static std::shared_ptr<GuestResourceMirrors> readPublished(PublishedCopy* copy)
{
    std::lock_guard lock(publishedMutex);
    auto            mirrors = published.lock();
    if (!mirrors)
    {
        guestResourceMirrorsEnabled.store(false, std::memory_order_relaxed);
        SetGuestResourceObserver(kGuestResourceMirrors, false);
    }
    if (copy)
    {
        copy->generation = publishedGeneration.load(std::memory_order_relaxed);
        copy->mirrors    = published;
    }
    return mirrors;
}

std::shared_ptr<GuestResourceMirrors> PublishedGuestResourceMirrorsLocked()
{
    return readPublished(nullptr);
}

std::shared_ptr<GuestResourceMirrors> PublishedGuestResourceMirrors()
{
    auto& copy = publishedCopy;
    if (copy.generation == publishedGeneration.load(std::memory_order_acquire))
        if (auto mirrors = copy.mirrors.lock())
            return mirrors;
    return readPublished(&copy);
}

} // namespace rerevved::gpu::guest_d3d
