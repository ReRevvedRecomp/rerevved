#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace rerevved::gpu
{

// An idle resource nobody took for this many frames is released: ten seconds at 60 frames per second.
inline constexpr std::uint64_t kPoolIdleFrames = 600;

// The most idle resources one pool destroys at a frame tick; an older backlog goes on at the next ticks, oldest first,
// so a tick stays well under a millisecond.
inline constexpr std::size_t kPoolEvictionsPerFrame = 16;

struct ResourcePoolStats
{
    std::uint64_t hits             = 0;
    std::uint64_t misses           = 0;
    std::uint64_t returns          = 0;
    std::uint64_t evictions        = 0;
    std::uint64_t idleBytes        = 0;
    std::uint64_t pendingBytes     = 0;
    std::uint64_t peakHeldBytes    = 0;
    std::uint64_t evictedBytes     = 0;
    std::uint64_t pendingMisses    = 0;
    std::uint64_t ageEvictions     = 0;
    std::uint64_t releaseEvictions = 0;
};

inline constexpr std::uint64_t kPoolReportMisses = 128;
inline constexpr std::uint64_t kPoolReportLimit  = 64;

template <class Key, class Resource>
class FencedResourcePool
{
    using ByKey = std::multimap<Key, std::uint64_t>;

    struct Entry
    {
        Key           key{};
        Resource      resource{};
        std::uint64_t bytes = 0;
        // The frame the resource was last used in: set when it is returned, kept through the
        // fence wait, so a late reclaim does not restart its age.
        std::uint64_t frame = 0;
        // Its element in byKey_, set when it goes idle. A multimap iterator stays valid until its
        // element is erased, and that happens only with this entry's idle_ node.
        typename ByKey::iterator keyAt{};
    };

public:
    struct Taken
    {
        Resource      resource{};
        std::uint64_t bytes = 0;

        explicit operator bool() const noexcept
        {
            return bool(resource);
        }
    };

    explicit FencedResourcePool(std::uint64_t idleFrames = kPoolIdleFrames)
    : idleFrames_(idleFrames)
    {
    }

    FencedResourcePool(const FencedResourcePool&)            = delete;
    FencedResourcePool& operator=(const FencedResourcePool&) = delete;

    Taken Take(const Key& key, std::uint64_t completedFence) noexcept
    {
        Reclaim(completedFence);
        auto* const record       = recordOf(key);
        const auto [first, last] = byKey_.equal_range(key);
        if (first == last)
        {
            const bool pending = std::any_of(pending_.begin(), pending_.end(), [&](const auto& retired)
                                             {
                                                 return retired.second.key == key;
                                             });
            add(stats_.misses, 1);
            if (pending)
                add(stats_.pendingMisses, 1);
            if (record)
                ++(pending ? record->pendingMisses : record->absentMisses);
            ++missesSinceReport_;
            return {};
        }
        if (record)
            ++record->hits;
        const auto newest = std::prev(last);
        auto       idle   = idle_.find(newest->second);
        Taken      taken{ std::move(idle->second.resource), idle->second.bytes };
        idle->second.keyAt = {};
        ageOrder_.erase({ idle->second.frame, idle->first });
        idle_.erase(idle);
        byKey_.erase(newest);
        sub(stats_.idleBytes, taken.bytes);
        add(stats_.hits, 1);
        return taken;
    }

    // Hold through fenceValue(0=no GPU use); caller promises no later
    // recorded/submitted use. Idle returns always succeed, releasing
    // OOM storage. Failed pending return keeps caller resource, false.
    bool Return(const Key& key, Resource&& resource, std::uint64_t bytes, std::uint64_t fenceValue) noexcept
    {
        if (!resource)
            return true;
        if (fenceValue == 0)
        {
            add(stats_.returns, 1);
            countReturn(key);
            keep(Entry{ key, std::move(resource), bytes, frame_ });
            return true;
        }
        try
        {
            // The node exists before the resource moves into it.
            const auto node       = pending_.emplace(fenceValue, Entry{ key, Resource{}, bytes, frame_ });
            node->second.resource = std::move(resource);
        }
        catch (...)
        {
            return false;
        }
        add(stats_.returns, 1);
        countReturn(key);
        add(stats_.pendingBytes, bytes);
        notePeak();
        return true;
    }

    void Reclaim(std::uint64_t completedFence) noexcept
    {
        while (!pending_.empty() && pending_.begin()->first <= completedFence)
        {
            auto entry = std::move(pending_.begin()->second);
            pending_.erase(pending_.begin());
            sub(stats_.pendingBytes, entry.bytes);
            keep(std::move(entry));
        }
    }

    bool NextFrame() noexcept
    {
        ++frame_;
        for (std::size_t destroyed = 0; !ageOrder_.empty() && frame_ - ageOrder_.begin()->first > idleFrames_; ++destroyed)
        {
            if (destroyed == kPoolEvictionsPerFrame)
                return true;
            evictOldest(stats_.ageEvictions);
        }
        return false;
    }

    void ReleaseIdle() noexcept
    {
        while (!idle_.empty())
            evictOldest(stats_.releaseEvictions);
    }

    void ReleaseAll() noexcept
    {
        ReleaseIdle();
        pending_.clear();
        stats_.pendingBytes.store(0, std::memory_order_relaxed);
    }

    template <class Visit>
    void DetachAll(Visit&& visit) noexcept
    {
        static_assert(noexcept(visit(std::declval<Resource&>())), "a detach visitor must not throw");
        for (auto& [serial, entry] : idle_)
            visit(entry.resource);
        for (auto& [fence, entry] : pending_)
            visit(entry.resource);
        idle_.clear();
        ageOrder_.clear();
        byKey_.clear();
        pending_.clear();
        stats_.idleBytes.store(0, std::memory_order_relaxed);
        stats_.pendingBytes.store(0, std::memory_order_relaxed);
    }

    template <class Visit>
    void ForEachHeld(Visit&& visit) const
    {
        for (const auto& [serial, entry] : idle_)
            visit(entry.resource, entry.bytes);
        for (const auto& [fence, entry] : pending_)
            visit(entry.resource, entry.bytes);
    }

    std::size_t HeldCount() const noexcept
    {
        return idle_.size() + pending_.size();
    }

    std::uint64_t BookkeepingBytes() const noexcept
    {
        constexpr std::uint64_t node = 4 * sizeof(void*);
        return idle_.size() * (sizeof(typename decltype(idle_)::value_type) + node) + byKey_.size() * (sizeof(typename decltype(byKey_)::value_type) + node) +
               pending_.size() * (sizeof(typename decltype(pending_)::value_type) + node) + ageOrder_.size() * (sizeof(typename decltype(ageOrder_)::value_type) + node);
    }

    ResourcePoolStats Stats() const noexcept
    {
        const auto load = [](const std::atomic<std::uint64_t>& value)
        {
            return value.load(std::memory_order_relaxed);
        };
        return { load(stats_.hits), load(stats_.misses), load(stats_.returns), load(stats_.evictions), load(stats_.idleBytes), load(stats_.pendingBytes), load(stats_.peakHeldBytes), load(stats_.evictedBytes), load(stats_.pendingMisses), load(stats_.ageEvictions), load(stats_.releaseEvictions) };
    }

    std::uint64_t TakeIdlePeakBytes() noexcept
    {
        return idlePeakBytes_.exchange(0, std::memory_order_relaxed);
    }

    bool ReportDue() noexcept
    {
        if (missesSinceReport_ < kPoolReportMisses || reports_ >= kPoolReportLimit)
            return false;
        missesSinceReport_ = 0;
        ++reports_;
        return true;
    }

    std::string Report(std::size_t maxKeys = 12) const noexcept
    {
        try
        {
            std::array<std::uint64_t, kTrackedKeys> idleCount{}, idleBytes{};
            for (const auto& [serial, entry] : idle_)
                for (std::size_t index = 0; index < trackedKeys_; ++index)
                    if (records_[index].key == entry.key)
                    {
                        ++idleCount[index];
                        idleBytes[index] += entry.bytes;
                        break;
                    }
            const auto score = [&](std::size_t index)
            {
                const auto& record = records_[index];
                return record.pendingMisses + record.absentMisses + record.evictions + idleCount[index];
            };
            const auto stats = Stats();
            const auto mb    = [](std::uint64_t bytes)
            {
                const auto tenths = (bytes * 10 + 524288) / 1048576;
                return std::to_string(tenths / 10) + '.' + std::to_string(tenths % 10);
            };
            std::string                    line = "cap_mib=0 idle_frames=" + std::to_string(idleFrames_) + " hits=" + std::to_string(stats.hits) + " misses=" + std::to_string(stats.misses) +
                                                  " pending_misses=" + std::to_string(stats.pendingMisses) + " absent_misses=" + std::to_string(stats.misses - stats.pendingMisses) +
                                                  " returns=" + std::to_string(stats.returns) + " evictions=" + std::to_string(stats.evictions) + " idle_mb=" + mb(stats.idleBytes) +
                                                  " pending_mb=" + mb(stats.pendingBytes) + " keys=" + std::to_string(trackedKeys_) + " untracked_events=" + std::to_string(untrackedEvents_);
            std::array<bool, kTrackedKeys> listed{};
            for (std::size_t slot = 0; slot < maxKeys; ++slot)
            {
                std::size_t best = trackedKeys_;
                for (std::size_t index = 0; index < trackedKeys_; ++index)
                    if (!listed[index] && score(index) && (best == trackedKeys_ || score(index) > score(best)))
                        best = index;
                if (best == trackedKeys_)
                    break;
                listed[best]       = true;
                const auto& record = records_[best];
                line += " k_";
                appendKeyText(line, record.key, best);
                line += '=' + std::to_string(record.hits) + '/' + std::to_string(record.pendingMisses) + '/' + std::to_string(record.absentMisses) + '/' +
                        std::to_string(record.returns) + '/' + std::to_string(record.evictions) + '/' + std::to_string(idleCount[best]) + '/' + mb(idleBytes[best]);
            }
            return line;
        }
        catch (...)
        {
            return {};
        }
    }

private:
    struct Counters
    {
        std::atomic<std::uint64_t> hits{ 0 }, misses{ 0 }, returns{ 0 }, evictions{ 0 };
        std::atomic<std::uint64_t> idleBytes{ 0 }, pendingBytes{ 0 }, peakHeldBytes{ 0 }, evictedBytes{ 0 };
        std::atomic<std::uint64_t> pendingMisses{ 0 }, ageEvictions{ 0 }, releaseEvictions{ 0 };
    };

    struct KeyRecord
    {
        Key           key{};
        std::uint64_t hits = 0, pendingMisses = 0, absentMisses = 0, returns = 0, evictions = 0;
    };

    static constexpr std::size_t kTrackedKeys = 64;

    KeyRecord* recordOf(const Key& key) noexcept
    {
        for (std::size_t index = 0; index < trackedKeys_; ++index)
            if (records_[index].key == key)
                return &records_[index];
        if (trackedKeys_ == kTrackedKeys)
        {
            ++untrackedEvents_;
            return nullptr;
        }
        records_[trackedKeys_].key = key;
        return &records_[trackedKeys_++];
    }

    void countReturn(const Key& key) noexcept
    {
        if (auto* record = recordOf(key))
            ++record->returns;
    }

    static void appendKeyText(std::string& line, const Key& key, std::size_t slot)
    {
        if constexpr (requires { key.width; key.height; key.samples; key.format; key.flags; })
        {
            constexpr char digits[] = "0123456789abcdef";
            std::string    flags;
            for (auto value = static_cast<std::uint64_t>(key.flags); flags.empty() || value; value >>= 4)
                flags.insert(flags.begin(), digits[value & 15]);
            line += std::to_string(key.width) + 'x' + std::to_string(key.height) + 'x' + std::to_string(key.samples) + "_f" + std::to_string(key.format) + "_g" + flags;
            if constexpr (requires { key.castable; })
                if (key.castable)
                    line += "_c";
            // D3D12_RESOURCE_DIMENSION_TEXTURE2D is 3.
            if constexpr (requires { key.dimension; })
                if (key.dimension != 3)
                    line += "_d" + std::to_string(key.dimension);
            if constexpr (requires { key.layout; })
                if (key.layout != 0)
                    line += "_l" + std::to_string(key.layout);
            if constexpr (requires { key.quality; })
                if (key.quality != 0)
                    line += "_q" + std::to_string(key.quality);
            if constexpr (requires { key.mipLevels; })
                if (key.mipLevels != 1)
                    line += "_m" + std::to_string(key.mipLevels);
            if constexpr (requires { key.depthOrArraySize; })
                if (key.depthOrArraySize != 1)
                    line += "_a" + std::to_string(key.depthOrArraySize);
        }
        else if constexpr (std::is_integral_v<Key>)
            line += std::to_string(key);
        else
            line += "slot" + std::to_string(slot);
    }

    // Single writer: the owning thread.
    static void add(std::atomic<std::uint64_t>& value, std::uint64_t delta) noexcept
    {
        value.store(value.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
    }

    static void sub(std::atomic<std::uint64_t>& value, std::uint64_t delta) noexcept
    {
        value.store(value.load(std::memory_order_relaxed) - delta, std::memory_order_relaxed);
    }

    void notePeak() noexcept
    {
        const auto held = stats_.idleBytes.load(std::memory_order_relaxed) + stats_.pendingBytes.load(std::memory_order_relaxed);
        if (held > stats_.peakHeldBytes.load(std::memory_order_relaxed))
            stats_.peakHeldBytes.store(held, std::memory_order_relaxed);
    }

    // Bookkeeping that cannot allocate releases the resource instead.
    void keep(Entry&& entry) noexcept
    {
        const auto bytes = entry.bytes;
        try
        {
            const auto serial = serial_ + 1;
            const auto index  = byKey_.emplace(entry.key, serial);
            const auto frame  = entry.frame;
            try
            {
                idle_.emplace(serial, std::move(entry)).first->second.keyAt = index;
            }
            catch (...)
            {
                byKey_.erase(index);
                throw;
            }
            try
            {
                ageOrder_.emplace(frame, serial);
            }
            catch (...)
            {
                idle_.erase(serial);
                byKey_.erase(index);
                throw;
            }
            serial_ = serial;
            add(stats_.idleBytes, bytes);
            // Compare-exchange keeps a concurrent reset from being overwritten.
            const auto idle = stats_.idleBytes.load(std::memory_order_relaxed);
            for (auto peak = idlePeakBytes_.load(std::memory_order_relaxed); idle > peak && !idlePeakBytes_.compare_exchange_weak(peak, idle, std::memory_order_relaxed);)
            {
            }
            notePeak();
        }
        catch (...)
        {
        }
    }

    void evictOldest(std::atomic<std::uint64_t>& cause) noexcept
    {
        const auto oldest = idle_.find(ageOrder_.begin()->second);
        const auto bytes  = oldest->second.bytes;
        ageOrder_.erase(ageOrder_.begin());
        if (auto* record = recordOf(oldest->second.key))
            ++record->evictions;
        byKey_.erase(oldest->second.keyAt);
        idle_.erase(oldest);
        sub(stats_.idleBytes, bytes);
        add(cause, 1);
        add(stats_.evictions, 1);
        add(stats_.evictedBytes, bytes);
    }

    std::uint64_t idleFrames_ = kPoolIdleFrames;
    std::uint64_t frame_      = 0;
    std::uint64_t serial_     = 0;
    // Idle resources by return order, and their keys; ageOrder_ lists them by last use, oldest first.
    std::map<std::uint64_t, Entry>                    idle_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> ageOrder_;
    ByKey                                             byKey_;
    std::multimap<std::uint64_t, Entry>               pending_;
    Counters                                          stats_;
    std::atomic<std::uint64_t>                        idlePeakBytes_{ 0 };
    std::array<KeyRecord, kTrackedKeys>               records_{};
    std::size_t                                       trackedKeys_     = 0;
    std::uint64_t                                     untrackedEvents_ = 0, missesSinceReport_ = 0, reports_ = 0;
};

// Cross-thread releases are posted to the pool owner, which drains them under a
// fence covering work recorded before the drain.
template <class Key, class Resource>
class ResourceReturnQueue
{
    struct Entry
    {
        Key           key{};
        Resource      resource{};
        std::uint64_t bytes = 0;
    };

public:
    ResourceReturnQueue()                                      = default;
    ResourceReturnQueue(const ResourceReturnQueue&)            = delete;
    ResourceReturnQueue& operator=(const ResourceReturnQueue&) = delete;

    // Any thread. Queues resource for the next drain. A closed queue, or
    // bookkeeping that cannot allocate, refuses it: false leaves resource
    // with the caller, which releases it as before.
    bool Post(const Key& key, Resource& resource, std::uint64_t bytes) noexcept
    {
        if (!resource)
            return true;
        std::lock_guard lock(mutex_);
        if (closed_)
            return false;
        try
        {
            entries_.push_back(Entry{ key, Resource{}, bytes });
        }
        catch (...)
        {
            return false;
        }
        entries_.back().resource = std::move(resource);
        bytes_ += bytes;
        return true;
    }

    // Owner thread. Returns each queued resource that admit accepts to pool
    // at fenceValue and releases the rest, outside the lock. Returns how many
    // the pool accepted.
    template <class Admit>
    std::size_t Drain(FencedResourcePool<Key, Resource>& pool, std::uint64_t fenceValue, Admit&& admit) noexcept
    {
        static_assert(noexcept(admit(std::declval<Resource&>())), "an admit check must not throw");
        std::vector<Entry> drained;
        {
            std::lock_guard lock(mutex_);
            drained.swap(entries_);
            bytes_ = 0;
        }
        std::size_t pooled = 0;
        for (auto& entry : drained)
            if (admit(entry.resource) && pool.Return(entry.key, std::move(entry.resource), entry.bytes, fenceValue))
                ++pooled;
        return pooled;
    }

    void Close() noexcept
    {
        std::vector<Entry> released;
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            released.swap(entries_);
            bytes_ = 0;
        }
    }

    // Refuses later posts and forgets queued resources without releasing
    // them, for a device loss. visit must not throw.
    template <class Visit>
    void DetachAll(Visit&& visit) noexcept
    {
        static_assert(noexcept(visit(std::declval<Resource&>())), "a detach visitor must not throw");
        std::lock_guard lock(mutex_);
        closed_ = true;
        for (auto& entry : entries_)
            visit(entry.resource);
        entries_.clear();
        bytes_ = 0;
    }

    // Visits every queued resource and its size, under the lock; visit must
    // not post to this queue.
    template <class Visit>
    void ForEachQueued(Visit&& visit) const
    {
        std::lock_guard lock(mutex_);
        for (const auto& entry : entries_)
            visit(entry.resource, entry.bytes);
    }

    std::size_t QueuedCount() const noexcept
    {
        std::lock_guard lock(mutex_);
        return entries_.size();
    }

    std::uint64_t QueuedBytes() const noexcept
    {
        std::lock_guard lock(mutex_);
        return bytes_;
    }

    std::uint64_t BookkeepingBytes() const noexcept
    {
        std::lock_guard lock(mutex_);
        return entries_.capacity() * sizeof(Entry);
    }

private:
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::uint64_t      bytes_  = 0;
    bool               closed_ = false;
};

inline constexpr std::array<std::uint64_t, 7> kPoolMissGapBounds  = { 0, 1, 3, 7, 15, 31, 63 };
inline constexpr std::size_t                  kPoolMissGapBuckets = kPoolMissGapBounds.size() + 2;

template <class Key, std::size_t Capacity = 256>
class PoolMissLog
{
public:
    struct Entry
    {
        Key                                            key{};
        std::uint64_t                                  lastReturn = 0, misses = 0;
        bool                                           returned = false;
        std::array<std::uint64_t, kPoolMissGapBuckets> gaps{};
    };

    void Returned(const Key& key, std::uint64_t epoch) noexcept
    {
        std::lock_guard lock(mutex_);
        if (auto* entry = find(key))
        {
            entry->lastReturn = epoch;
            entry->returned   = true;
        }
    }

    void Missed(const Key& key, std::uint64_t epoch) noexcept
    {
        std::lock_guard lock(mutex_);
        auto*           entry = find(key);
        if (!entry)
        {
            ++untracked_;
            return;
        }
        ++entry->misses;
        std::size_t bucket = kPoolMissGapBuckets - 1;
        if (entry->returned)
        {
            const auto gap = epoch - entry->lastReturn;
            bucket         = kPoolMissGapBounds.size();
            for (std::size_t index = 0; index < kPoolMissGapBounds.size(); ++index)
                if (gap <= kPoolMissGapBounds[index])
                {
                    bucket = index;
                    break;
                }
        }
        ++entry->gaps[bucket];
    }

    template <std::size_t N>
    void Top(std::array<Entry, N>& top, std::uint64_t& untracked) const noexcept
    {
        std::lock_guard lock(mutex_);
        top       = {};
        untracked = untracked_;
        std::array<bool, Capacity> taken{};
        for (auto& slot : top)
        {
            std::size_t best = used_;
            for (std::size_t index = 0; index < used_; ++index)
                if (!taken[index] && entries_[index].misses && (best == used_ || entries_[index].misses > entries_[best].misses))
                    best = index;
            if (best == used_)
                break;
            taken[best] = true;
            slot        = entries_[best];
        }
    }

private:
    Entry* find(const Key& key) noexcept
    {
        for (std::size_t index = 0; index < used_; ++index)
            if (entries_[index].key == key)
                return &entries_[index];
        if (used_ == Capacity)
            return nullptr;
        entries_[used_].key = key;
        return &entries_[used_++];
    }

    mutable std::mutex          mutex_;
    std::array<Entry, Capacity> entries_{};
    std::size_t                 used_      = 0;
    std::uint64_t               untracked_ = 0;
};

} // namespace rerevved::gpu
