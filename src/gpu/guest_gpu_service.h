#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <rex/system/interfaces/video_delegate.h>
#include <rex/system/xtypes.h>

#include "gpu/completion/completion_ledger.h"

namespace rex
{

class Runtime;

}

namespace rerevved::gpu
{

// Read without waiting. It neither parks threads nor checks that they parked, so more work may follow.
struct ExitSnapshot
{
    enum class Result : uint8_t
    {
        Unparked,
        Busy,   // a lock was not free at once, so nothing was read
        Skipped // no native session, video service, ledger or running completion worker
    };

    Result                        result = Result::Skipped;
    completion::LedgerOutstanding outstanding;
    // -1 when the build does not count hook depths.
    int64_t     hookDepthTotal  = -1;
    bool        hookDepthStable = false;
    const char* reason          = "";
};

const char* ExitSnapshotResultName(ExitSnapshot::Result result);

std::string FormatExitDrainReceipt(const ExitSnapshot& snapshot);

inline constexpr uint32_t kMaxVblankCatchUp = 4;

inline constexpr std::chrono::milliseconds kVblankJoinTimeout{ 1000 };

// Never extends past the window-close drain deadline.
inline std::chrono::milliseconds VblankJoinTimeout(std::chrono::steady_clock::time_point now,
                                                   std::chrono::steady_clock::time_point closeDeadline)
{
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(closeDeadline - now);
    return std::clamp(remaining, std::chrono::milliseconds::zero(), kVblankJoinTimeout);
}

struct VblankStep
{
    uint32_t due           = 0;
    uint64_t lastFrameTime = 0;
};

// Emit at most kMaxVblankCatchUp intervals per pass, then resynchronize to `now` when still behind.
VblankStep AdvanceVblank(uint64_t now, uint64_t lastFrameTime, uint64_t intervalTicks);

struct CompletionDebt
{
    uint32_t                   ringPointer              = 0;
    uint32_t                   ringSizeLog2             = 0;
    uint32_t                   writebackPointer         = 0;
    uint32_t                   writePointer             = 0;
    uint32_t                   readPointer              = 0;
    bool                       readPointerReadable      = false;
    uint64_t                   writePointerPublications = 0;
    uint64_t                   swapCount                = 0;
    uint64_t                   vblankCount              = 0;
    uint32_t                   ringGeneration           = 0;
    uint32_t                   writebackGeneration      = 0;
    bool                       configurationFrozen      = false;
    std::optional<uint32_t>    completedFence;
    completion::LedgerSnapshot ledger;
};

// An unreadable word counts as no progress. Reset starts a new writeback generation.
class CompletionDebtMonitor
{
public:
    using Clock = std::chrono::steady_clock;

    explicit CompletionDebtMonitor(Clock::duration threshold);

    bool Observe(Clock::time_point       now,
                 uint64_t                writePointerPublications,
                 uint32_t                writePointer,
                 std::optional<uint32_t> writebackWord);
    bool Reported() const;
    void Reset();

private:
    Clock::duration         threshold;
    Clock::time_point       pendingSince{};
    std::optional<uint32_t> pendingWriteback;
    bool                    pending  = false;
    bool                    reported = false;
};

inline CompletionDebtMonitor::CompletionDebtMonitor(Clock::duration threshold)
: threshold(threshold)
{
}

inline bool CompletionDebtMonitor::Observe(Clock::time_point       now,
                                           uint64_t                writePointerPublications,
                                           uint32_t                writePointer,
                                           std::optional<uint32_t> writebackWord)
{
    if (reported)
    {
        return false;
    }
    if (writePointerPublications == 0 || writebackWord == writePointer)
    {
        pending = false;
        return false;
    }
    if (!pending)
    {
        pending          = true;
        pendingSince     = now;
        pendingWriteback = writebackWord;
        return false;
    }
    if (writebackWord)
    {
        if (pendingWriteback && *pendingWriteback != *writebackWord)
        {
            pendingSince     = now;
            pendingWriteback = writebackWord;
            return false;
        }
        pendingWriteback = writebackWord;
    }
    if (now - pendingSince < threshold)
    {
        return false;
    }
    reported = true;
    return true;
}

inline bool CompletionDebtMonitor::Reported() const
{
    return reported;
}

inline void CompletionDebtMonitor::Reset()
{
    pending  = false;
    reported = false;
    pendingWriteback.reset();
}

struct SwapEpoch
{
    uint64_t                sequence            = 0;
    uint64_t                vblankCount         = 0;
    uint32_t                reservation         = 0;
    uint32_t                frontbufferPhysical = 0;
    std::array<uint32_t, 6> fetch{};
    uint32_t                textureFormat    = 0;
    uint32_t                width            = 0;
    uint32_t                height           = 0;
    uint32_t                writePointer     = 0;
    bool                    sizeMatchesFetch = true;
    bool                    partial          = false;
};

class GuestVideoServices final : public rex::system::IDetachedVideoDelegate
{
public:
    static constexpr size_t kMaxSwapEpochs = 64;

    // A host draw failure the completion worker polled. A fatal one fails the ledger in census mode too.
    struct DrawFailure
    {
        std::string detail;
        bool        fatal = false;
    };

    struct Options
    {
        CompletionDebtMonitor::Clock::duration debtThreshold = std::chrono::seconds(2);
        // Called at most once per writeback generation on the vblank thread, outside service locks.
        std::function<void(const CompletionDebt&)>  reportDebt;
        guest_d3d::NativeDrawMode                   drawMode              = guest_d3d::NativeDrawMode::Strict;
        completion::IDrawCompletion*                draws                 = nullptr;
        bool                                        reservedDrawSlot      = false;
        bool                                        ledgerBeginContention = false;
        bool                                        ledgerPumpIdleSkip    = false;
        std::function<std::optional<DrawFailure>()> pollDrawFailure;
        // Called once for the ledger's session failure, outside service locks.
        std::function<void(const completion::LedgerFailure&)> reportFailure;
        // Runs on VdSwap before ledger->Swap. An in-flight call may outlive StopProducers; the app keeps the
        // dispatcher and assembler alive until OnShutdown after the guest exits.
        std::function<std::optional<std::string>(const rex::system::DetachedVideoSwap&)> assembleSwap;
    };

    GuestVideoServices();
    ~GuestVideoServices() override;

    GuestVideoServices(const GuestVideoServices&)            = delete;
    GuestVideoServices& operator=(const GuestVideoServices&) = delete;

    // Call after Runtime::Setup and before the guest module launches.
    rex::X_STATUS Start(rex::Runtime& runtime, Options options);
    ExitSnapshot  TakeExitSnapshot() const;
    void          BeginCompletionClose();
    // The bounded close, in order; none of these closes the ledger or the completion source. With
    // `endOnImagesOnly` the wait also ends, returning false and setting `*imagesOnly`, when only held
    // images are owed; use it only once no guest can admit work.
    bool WaitForOutstandingEmpty(std::chrono::steady_clock::time_point deadline, bool endOnImagesOnly, bool* imagesOnly);
    // Irreversible. True only when every interrupt and MMIO callback that began has returned by the deadline.
    bool FenceAdmission(std::chrono::steady_clock::time_point deadline);

    struct HostJoin
    {
        bool completion = false;
        bool vblank     = false;
    };

    // Each flag is true only once its native thread has ended.
    HostJoin JoinHostThreads(std::chrono::steady_clock::time_point deadline);
    // Takes the service mutex, then try-locks the ledger; empty when the ledger is absent or busy.
    std::optional<completion::LedgerOutstanding> TryOutstanding() const;
    // No ledger write starts after the close. False when a thread did not exit in time; MMIO stays bound.
    bool StopProducers(std::chrono::milliseconds timeout);
    // Takes only try-locks and never touches guest state; says so when a lock is busy.
    void LogLedgerNotClosed() const noexcept;
    bool Shutdown(std::chrono::milliseconds timeout = kVblankJoinTimeout);

    void SetInterruptCallback(uint32_t callback, uint32_t userData) override;
    void InitializeRingBuffer(uint32_t ptr, uint32_t sizeLog2) override;
    void EnableReadPointerWriteBack(uint32_t ptr, uint32_t blockSizeLog2) override;
    void OnSwap(const rex::system::DetachedVideoSwap& swap) override;

    uint64_t               VblankCount() const;
    uint32_t               InterruptCallback() const;
    uint32_t               LastWritePointer() const;
    uint64_t               WritePointerPublications() const;
    bool                   ConfigurationFrozen() const;
    uint32_t               RingGeneration() const;
    uint32_t               WritebackGeneration() const;
    uint32_t               WritebackPointer() const;
    uint64_t               SwapCount() const;
    uint64_t               SwapSizeMismatches() const;
    std::vector<SwapEpoch> SwapEpochs() const;
    bool                   ProducersRunning() const;
    bool                   CompletionDebtReported() const;
    uint64_t               CallbackInterrupts() const;
    bool                   CallbackInterruptPending() const;
    // Null before Start. Draw observers hold their own reference.
    std::shared_ptr<completion::CompletionLedger> Ledger() const;
    // Valid after the service is gone.
    std::function<void()> CompletionWakeHook() const;

    struct State;

private:
    std::shared_ptr<State> state;
};

// Never throws and never waits.
void LogExitSnapshotOnce(const GuestVideoServices* services) noexcept;

} // namespace rerevved::gpu
