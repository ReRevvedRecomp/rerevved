#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace rerevved::gpu
{

// Hand over only objects whose destruction touches no GPU object and needs no order against GPU work: the
// destructors run at a time the queue picks, on its thread. After Stop returns, Release refuses.
class NativePlumeReleaseQueue final
{
public:
    NativePlumeReleaseQueue() = default;

    ~NativePlumeReleaseQueue()
    {
        Stop();
    }

    NativePlumeReleaseQueue(const NativePlumeReleaseQueue&)            = delete;
    NativePlumeReleaseQueue& operator=(const NativePlumeReleaseQueue&) = delete;

    // onThread runs first on the new thread. A failed start leaves an existing worker unchanged. Release refuses
    // while `limit` objects are queued or being destroyed, so the memory the queue holds stays bounded.
    bool Start(std::function<void()> onThread = {}, std::size_t limit = 64)
    {
        std::lock_guard lock(mutex_);
        if (running_ || thread_.joinable())
            return false;
        try
        {
            limit_   = limit;
            stop_    = false;
            running_ = true;
            thread_  = std::thread(&NativePlumeReleaseQueue::Run, this, std::move(onThread));
        }
        catch (...)
        {
            running_ = false;
            return false;
        }
        return true;
    }

    // On true the caller keeps a moved-from object and `after` runs on the destroying thread once it is destroyed.
    // On false the object stays with the caller, who destroys it, and `after` never runs.
    template <typename T>
    bool Release(T& object, std::function<void()> after = {}) noexcept
    {
        std::unique_ptr<Holder<T>> held;
        try
        {
            if (!running_.load(std::memory_order_acquire))
                return false;
            held        = std::make_unique<Holder<T>>(std::move(object));
            held->after = std::move(after);
            {
                std::lock_guard lock(mutex_);
                if (running_ && queue_.size() + inFlight_ < limit_)
                {
                    queue_.push_back(std::move(held));
                    held = nullptr;
                }
            }
            if (!held)
            {
                wake_.notify_one();
                return true;
            }
        }
        catch (...)
        {
        }
        if (held)
        {
            held->after = nullptr;
            object      = std::move(*held->value);
        }
        return false;
    }

    void Stop() noexcept
    {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
            thread_.join();
    }

    // Read together under the queue's lock.
    struct State
    {
        bool          running = false;
        std::size_t   queued = 0, destroying = 0;
        std::uint64_t destroyed = 0;
    };

    std::thread::native_handle_type NativeHandle() noexcept
    {
        std::lock_guard lock(mutex_);
        return thread_.joinable() ? thread_.native_handle() : std::thread::native_handle_type{};
    }

    State Snapshot() const noexcept
    {
        std::lock_guard lock(mutex_);
        return { running_.load(std::memory_order_relaxed), queue_.size(), inFlight_, destroyed_ };
    }

private:
    struct Base
    {
        virtual ~Base() = default;
    };

    template <typename T>
    struct Holder final : Base
    {
        explicit Holder(T&& moved)
        : value(std::move(moved))
        {
        }

        // The object goes before `after` runs, so a bytes charge is released only once they are freed.
        ~Holder() override
        {
            value.reset();
            if (after)
            {
                try
                {
                    after();
                }
                catch (...)
                {
                }
            }
        }

        std::optional<T>      value;
        std::function<void()> after;
    };

    void Run(std::function<void()> onThread)
    {
        if (onThread)
        {
            try
            {
                onThread();
            }
            catch (...)
            {
            }
        }
        std::deque<std::unique_ptr<Base>> batch;
        for (;;)
        {
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this]
                           {
                               return stop_ || !queue_.empty();
                           });
                if (queue_.empty())
                {
                    running_ = false;
                    return;
                }
                batch.swap(queue_);
                inFlight_ = batch.size();
            }
            // Each object leaves the count as it is destroyed, so a batch being destroyed still counts against the limit.
            while (!batch.empty())
            {
                batch.pop_front();
                std::lock_guard lock(mutex_);
                ++destroyed_;
                --inFlight_;
            }
        }
    }

    mutable std::mutex                mutex_;
    std::condition_variable           wake_;
    std::deque<std::unique_ptr<Base>> queue_;
    std::atomic<bool>                 running_{ false };
    bool                              stop_      = false;
    std::size_t                       limit_     = 64;
    std::size_t                       inFlight_  = 0;
    std::uint64_t                     destroyed_ = 0;
    std::thread                       thread_;
};

} // namespace rerevved::gpu
