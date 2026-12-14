#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace rerevved::gpu
{

// The sampling thread takes no lock and allocates nothing while the target is suspended, because
// the target can hold the heap or loader lock.
class ThreadPcSampler
{
public:
    ThreadPcSampler();
    ~ThreadPcSampler();
    ThreadPcSampler(const ThreadPcSampler&)            = delete;
    ThreadPcSampler& operator=(const ThreadPcSampler&) = delete;

    void Retarget(std::uint32_t thread) noexcept;
    void Stop();
    void EndWindow(bool keep);
    // Samples marked after `lastMark` stay for the next window, which judges them.
    void EndWindow(bool keep, std::span<const std::uint64_t> marks, std::uint64_t lastMark);

    // `mark` must outlive the sampler. Call before sampling starts; later calls are ignored.
    void EnableMarks(const std::atomic<std::uint64_t>& mark);
    bool WriteTimeline(const std::filesystem::path& path);
    bool Write(const std::filesystem::path& path);

    // Call before sampling starts; later calls are ignored. Zero leaves stacks off.
    void EnableStacks(std::size_t maxFrames);
    bool WriteStacks(const std::filesystem::path& path);

    // `tag` must be a constant-initialized thread_local atomic byte of the module this code is linked
    // into. The sampler reads it from the target's thread-local block while the target is suspended.
    void EnableTag(const std::atomic<std::uint8_t>& tag, std::vector<std::string> names);

    class BuildScope
    {
    public:
        explicit BuildScope(ThreadPcSampler* sampler) noexcept
        : sampler_(sampler)
        {
            if (sampler_)
                sampler_->buildDepth_.fetch_add(1, std::memory_order_relaxed);
        }

        ~BuildScope()
        {
            if (sampler_)
                sampler_->buildDepth_.fetch_sub(1, std::memory_order_relaxed);
        }

        BuildScope(const BuildScope&)            = delete;
        BuildScope& operator=(const BuildScope&) = delete;

    private:
        ThreadPcSampler* sampler_;
    };

private:
    static constexpr std::size_t kRingSize          = 1 << 15;
    static constexpr std::size_t kStackRingSize     = 1 << 13;
    static constexpr std::size_t kMaxFrames         = 48;
    static constexpr std::size_t kStackCopyBytes    = 32 * 1024;
    static constexpr std::size_t kStackCopyPad      = 64 * 1024;
    static constexpr std::size_t kMaxDistinctStacks = 200000;
    static constexpr std::size_t kMaxTimelineRows   = std::size_t(1) << 17;

    struct TimelineRow
    {
        std::uint64_t                     mark = 0, ns = 0, sample = 0;
        const std::vector<std::uint64_t>* stack = nullptr;
    };

    std::size_t                       ringCap() const noexcept;
    void                              walkStack(const void* context, std::size_t copied, bool full, std::uint64_t* slot) noexcept;
    const std::vector<std::uint64_t>* tallyStack(const std::uint64_t* slot);
    void                              drainMarked(bool keep, std::span<const std::uint64_t> marks, std::uint64_t lastMark);
    void                              run() noexcept;

    static constexpr std::size_t kNoTag = ~std::size_t{ 0 };

    std::atomic<std::size_t>                            tagOffset_{ kNoTag };
    std::vector<std::string>                            tagNames_;
    std::atomic<std::uint32_t>                          target_{ 0 };
    std::atomic<int>                                    buildDepth_{ 0 };
    std::atomic<bool>                                   stopping_{ false };
    std::atomic<std::uint64_t>                          head_{ 0 };
    std::atomic<std::uint64_t>                          dropped_{ 0 };
    std::atomic<std::uint64_t>                          tail_{ 0 };
    std::unique_ptr<std::uint64_t[]>                    ring_;
    std::map<std::uint64_t, std::uint64_t>              tally_;
    std::uint64_t                                       kept_ = 0, discarded_ = 0;
    std::atomic<std::size_t>                            maxFrames_{ 0 };
    std::unique_ptr<std::uint64_t[]>                    stackRing_;
    std::unique_ptr<std::uint8_t[]>                     stackCopy_;
    std::map<std::vector<std::uint64_t>, std::uint64_t> stackTally_;
    std::uint64_t                                       stacksKept_ = 0, stacksDropped_ = 0, stacksTruncated_ = 0;
    std::atomic<const std::atomic<std::uint64_t>*>      mark_{ nullptr };
    std::unique_ptr<std::uint64_t[]>                    markRing_, timeRing_;
    std::vector<TimelineRow>                            timeline_;
    std::uint64_t                                       timelineDropped_ = 0;
    std::thread                                         sampler_;
};

} // namespace rerevved::gpu
