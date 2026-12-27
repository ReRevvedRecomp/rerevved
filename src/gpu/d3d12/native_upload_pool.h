#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <utility>

namespace rerevved::gpu
{

// Committed D3D12 buffers occupy whole 64 KiB placement units, so smaller
// classes would save no memory.
inline constexpr std::uint64_t kUploadPoolMinClassBytes     = 64ULL * 1024ULL;
inline constexpr std::uint64_t kUploadPoolIdleFrames        = 600;
inline constexpr std::size_t   kUploadPoolEvictionsPerFrame = 16;
inline constexpr std::uint64_t kUploadPoolReuseFactor       = 2;

std::uint64_t UploadPoolClassBytes(std::uint64_t bytes) noexcept;

struct UploadPoolStats
{
    std::uint64_t hits          = 0;
    std::uint64_t creations     = 0;
    std::uint64_t evictions     = 0;
    std::uint64_t failures      = 0;
    std::uint64_t liveBytes     = 0;
    std::uint64_t idleBytes     = 0;
    std::uint64_t pendingBytes  = 0;
    std::uint64_t peakLiveBytes = 0;
};

template <class Buffer>
class FencedUploadPool
{
    struct Entry
    {
        Buffer        buffer{};
        std::uint64_t bytes = 0;
        // Its element in byClass_, set when it goes idle; a multimap iterator stays valid until its
        // element is erased, and that happens only with this entry's idle_ node.
        std::multimap<std::uint64_t, std::uint64_t>::iterator classAt{};
        // The frame the buffer was last used in; a fence wait does not change it, so a late
        // reclaim does not restart its age.
        std::uint64_t frame = 0;
    };

public:
    using Factory = std::function<Buffer(std::uint64_t bytes)>;

    // Leases own buffers uniquely; the pool must outlive every lease.
    class Lease
    {
    public:
        Lease()                        = default;
        Lease(const Lease&)            = delete;
        Lease& operator=(const Lease&) = delete;

        Lease(Lease&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr))
        , entry_(std::exchange(other.entry_, Entry{}))
        , reused_(other.reused_)
        {
        }

        Lease& operator=(Lease&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                pool_   = std::exchange(other.pool_, nullptr);
                entry_  = std::exchange(other.entry_, Entry{});
                reused_ = other.reused_;
            }
            return *this;
        }

        ~Lease()
        {
            reset();
        }

        // Returns the buffer to the idle set; its GPU use must be complete.
        void reset() noexcept
        {
            if (auto* pool = std::exchange(pool_, nullptr))
                pool->keep(std::exchange(entry_, Entry{}), true);
        }

        // Hands the buffer to visit, which must not throw, and forgets it
        // without returning it, for a device loss that must not free
        // queue-visible storage.
        template <class Visit>
        void Detach(Visit&& visit) noexcept
        {
            static_assert(noexcept(visit(std::declval<Buffer&>())), "a detach visitor must not throw");
            if (auto* pool = std::exchange(pool_, nullptr))
            {
                visit(entry_.buffer);
                sub(pool->stats_.liveBytes, entry_.bytes);
                entry_ = Entry{};
            }
        }

        explicit operator bool() const noexcept
        {
            return pool_ != nullptr;
        }

        Buffer& buffer() noexcept
        {
            return entry_.buffer;
        }

        const Buffer& buffer() const noexcept
        {
            return entry_.buffer;
        }

        std::uint64_t bytes() const noexcept
        {
            return entry_.bytes;
        }

        bool reused() const noexcept
        {
            return reused_;
        }

    private:
        friend class FencedUploadPool;

        Lease(FencedUploadPool* pool, Entry&& entry, bool reused)
        : pool_(pool)
        , entry_(std::move(entry))
        , reused_(reused)
        {
        }

        FencedUploadPool* pool_ = nullptr;
        Entry             entry_;
        bool              reused_ = false;
    };

    explicit FencedUploadPool(Factory factory, std::uint64_t idleFrames = kUploadPoolIdleFrames)
    : factory_(std::move(factory))
    , idleFrames_(idleFrames)
    {
    }

    FencedUploadPool(const FencedUploadPool&)            = delete;
    FencedUploadPool& operator=(const FencedUploadPool&) = delete;

    Lease Acquire(std::uint64_t bytes, std::uint64_t completedFence)
    {
        Reclaim(completedFence);
        const auto size = UploadPoolClassBytes(bytes);
        if (!size)
            return {};
        if (const auto found = byClass_.lower_bound(size); found != byClass_.end() && found->first / kUploadPoolReuseFactor <= size)
        {
            const auto newest = std::prev(byClass_.upper_bound(found->first));
            auto       idle   = idle_.find(newest->second);
            auto       entry  = std::move(idle->second);
            // Its node goes next; a lease must not carry the link.
            entry.classAt = {};
            ageOrder_.erase({ entry.frame, idle->first });
            idle_.erase(idle);
            byClass_.erase(newest);
            sub(stats_.idleBytes, entry.bytes);
            add(stats_.hits, 1);
            return { this, std::move(entry), true };
        }
        Buffer buffer = factory_(size);
        if (!buffer && !idle_.empty())
        {
            // Idle memory may be what the device or the budget lacks.
            while (!idle_.empty())
                evictOldest(false);
            buffer = factory_(size);
        }
        if (!buffer)
        {
            add(stats_.failures, 1);
            return {};
        }
        add(stats_.creations, 1);
        add(stats_.liveBytes, size);
        if (const auto live = stats_.liveBytes.load(std::memory_order_relaxed); live > stats_.peakLiveBytes.load(std::memory_order_relaxed))
            stats_.peakLiveBytes.store(live, std::memory_order_relaxed);
        return { this, Entry{ std::move(buffer), size }, false };
    }

    // Hold through fenceValue; 0 means no pending GPU use. Foreign leases retire to their own pool. Allocation
    // failure preserves the lease.
    void Retire(Lease&& lease, std::uint64_t fenceValue)
    {
        auto* pool = lease.pool_;
        if (!pool)
            return;
        if (fenceValue == 0)
        {
            lease.reset();
            return;
        }
        const auto node    = pool->pending_.emplace(fenceValue, Entry{});
        node->second       = std::exchange(lease.entry_, Entry{});
        node->second.frame = pool->frame_;
        lease.pool_        = nullptr;
        add(pool->stats_.pendingBytes, node->second.bytes);
    }

    void Discard(Lease&& lease)
    {
        auto* pool = std::exchange(lease.pool_, nullptr);
        if (!pool)
            return;
        sub(pool->stats_.liveBytes, lease.entry_.bytes);
        lease.entry_ = Entry{};
    }

    void Reclaim(std::uint64_t completedFence)
    {
        while (!pending_.empty() && pending_.begin()->first <= completedFence)
        {
            auto entry = std::move(pending_.begin()->second);
            pending_.erase(pending_.begin());
            sub(stats_.pendingBytes, entry.bytes);
            keep(std::move(entry), false);
        }
    }

    bool NextFrame() noexcept
    {
        ++frame_;
        for (std::size_t destroyed = 0; !ageOrder_.empty() && frame_ - ageOrder_.begin()->first > idleFrames_; ++destroyed)
        {
            if (destroyed == kUploadPoolEvictionsPerFrame)
                return true;
            evictOldest(true);
        }
        return false;
    }

    void ReleaseIdle() noexcept
    {
        while (!idle_.empty())
            evictOldest(true);
    }

    template <class Visit>
    void DetachAll(Visit&& visit) noexcept
    {
        static_assert(noexcept(visit(std::declval<Buffer&>())), "a detach visitor must not throw");
        for (auto& [serial, entry] : idle_)
            visit(entry.buffer);
        for (auto& [fence, entry] : pending_)
            visit(entry.buffer);
        sub(stats_.liveBytes, stats_.idleBytes.load(std::memory_order_relaxed) + stats_.pendingBytes.load(std::memory_order_relaxed));
        idle_.clear();
        ageOrder_.clear();
        byClass_.clear();
        pending_.clear();
        stats_.idleBytes.store(0, std::memory_order_relaxed);
        stats_.pendingBytes.store(0, std::memory_order_relaxed);
    }

    template <class Visit>
    void ForEachHeld(Visit&& visit) const
    {
        for (const auto& [serial, entry] : idle_)
            visit(entry.buffer, entry.bytes);
        for (const auto& [fence, entry] : pending_)
            visit(entry.buffer, entry.bytes);
    }

    std::size_t HeldCount() const noexcept
    {
        return idle_.size() + pending_.size();
    }

    std::uint64_t BookkeepingBytes() const noexcept
    {
        constexpr std::uint64_t node = 4 * sizeof(void*);
        return idle_.size() * (sizeof(typename decltype(idle_)::value_type) + node) + byClass_.size() * (sizeof(typename decltype(byClass_)::value_type) + node) +
               pending_.size() * (sizeof(typename decltype(pending_)::value_type) + node) + ageOrder_.size() * (sizeof(typename decltype(ageOrder_)::value_type) + node);
    }

    UploadPoolStats Stats() const noexcept
    {
        const auto load = [](const std::atomic<std::uint64_t>& value)
        {
            return value.load(std::memory_order_relaxed);
        };
        return { load(stats_.hits), load(stats_.creations), load(stats_.evictions), load(stats_.failures), load(stats_.liveBytes), load(stats_.idleBytes), load(stats_.pendingBytes), load(stats_.peakLiveBytes) };
    }

private:
    struct Counters
    {
        std::atomic<std::uint64_t> hits{ 0 }, creations{ 0 }, evictions{ 0 }, failures{ 0 };
        std::atomic<std::uint64_t> liveBytes{ 0 }, idleBytes{ 0 }, pendingBytes{ 0 }, peakLiveBytes{ 0 };
    };

    static void add(std::atomic<std::uint64_t>& value, std::uint64_t delta) noexcept
    {
        value.store(value.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
    }

    static void sub(std::atomic<std::uint64_t>& value, std::uint64_t delta) noexcept
    {
        value.store(value.load(std::memory_order_relaxed) - delta, std::memory_order_relaxed);
    }

    // Bookkeeping that cannot allocate releases the buffer instead.
    // `used` stamps the entry with the current frame: a lease handed back was just used, while a
    // retirement the fence released keeps the frame of its last use.
    void keep(Entry&& entry, bool used) noexcept
    {
        const auto bytes = entry.bytes;
        if (used)
            entry.frame = frame_;
        try
        {
            const auto serial = serial_ + 1;
            const auto index  = byClass_.emplace(bytes, serial);
            const auto frame  = entry.frame;
            try
            {
                idle_.emplace(serial, std::move(entry)).first->second.classAt = index;
            }
            catch (...)
            {
                byClass_.erase(index);
                throw;
            }
            try
            {
                ageOrder_.emplace(frame, serial);
            }
            catch (...)
            {
                idle_.erase(serial);
                byClass_.erase(index);
                throw;
            }
            serial_ = serial;
            add(stats_.idleBytes, bytes);
            return;
        }
        catch (...)
        {
        }
        sub(stats_.liveBytes, bytes);
        entry = Entry{};
    }

    void evictOldest(bool counted) noexcept
    {
        const auto oldest = idle_.find(ageOrder_.begin()->second);
        const auto bytes  = oldest->second.bytes;
        ageOrder_.erase(ageOrder_.begin());
        byClass_.erase(oldest->second.classAt);
        idle_.erase(oldest);
        sub(stats_.idleBytes, bytes);
        sub(stats_.liveBytes, bytes);
        if (counted)
            add(stats_.evictions, 1);
    }

    Factory                                           factory_;
    std::uint64_t                                     idleFrames_ = kUploadPoolIdleFrames;
    std::uint64_t                                     frame_      = 0;
    std::uint64_t                                     serial_     = 0;
    std::map<std::uint64_t, Entry>                    idle_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> ageOrder_;
    std::multimap<std::uint64_t, std::uint64_t>       byClass_;
    std::multimap<std::uint64_t, Entry>               pending_;
    Counters                                          stats_;
};

} // namespace rerevved::gpu
