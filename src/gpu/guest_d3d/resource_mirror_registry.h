#pragma once

#include "gpu/guest_d3d/guest_resource_read.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct GuestResourceRange
{
    std::uint32_t address = 0, size = 0;
};

// `words` are in the form a draw reads them (see GuestResourceRead), so a bind compares them directly.
struct GuestResourceRegistration
{
    GuestResourceKind                 kind   = GuestResourceKind::Texture;
    std::uint32_t                     header = 0;
    std::array<std::uint32_t, 6>      words{};
    std::array<GuestResourceRange, 2> ranges{};
};

enum class GuestMirrorEventType : std::uint8_t
{
    Register,
    Locked,
    Unlocked,
    Released,
    ReleasedAll,
    Freed,
    Written,
    Notice,
    Epoch,
    Prime,
    Bind,
};

struct GuestMirrorEvent
{
    GuestMirrorEventType                                            type     = GuestMirrorEventType::Register;
    std::uint64_t                                                   registry = 0, serial = 0;
    GuestResourceRegistration                                       registration;
    bool                                                            bound = false;
    std::uint32_t                                                   locks = 0;
    std::array<bool, 2>                                             resolved{};
    std::array<std::shared_ptr<const std::vector<std::uint8_t>>, 2> held;
    GuestResourceKind                                               kind   = GuestResourceKind::Texture;
    std::uint32_t                                                   header = 0, physical = 0, size = 0;
    std::uint64_t                                                   begin = 0, end = 0;
    bool                                                            resolve = false;
    std::uint8_t                                                    cause   = 0;
    GuestResourceRead                                               request;
    std::optional<GuestBytes>                                       result;
    std::uint8_t                                                    watch          = 0;
    bool                                                            refreshed      = false;
    std::uint32_t                                                   refreshAddress = 0, refreshSize = 0;
    GuestBytes                                                      refresh;
};

// Some callbacks hold the registry's lock. Never call back into a registry.
class GuestMirrorTap
{
public:
    virtual ~GuestMirrorTap()                                                      = default;
    virtual bool WantsPrime(std::uint64_t registry, std::uint64_t serial) noexcept = 0;
    virtual void Event(GuestMirrorEvent&& event) noexcept                          = 0;
};

extern std::atomic<GuestMirrorTap*> guestMirrorTap;
// Registry calls inside a GuestMirrorTapUse; a withdrawal waits for it to reach zero.
extern std::atomic<std::uint32_t> guestMirrorTapUsers;

// One registry call's hold on the tap of a developer build. An installed tap is pinned until the hold ends,
// so WithdrawGuestMirrorTap cannot return while a call that already chose the tap is still to reach it.
class GuestMirrorTapUse
{
public:
    GuestMirrorTapUse() noexcept
    {
#if REREVVED_DEVELOPER
        GuestMirrorTap* const seen = guestMirrorTap.load(std::memory_order_relaxed);
        if (!seen)
            return;
        guestMirrorTapUsers.fetch_add(1, std::memory_order_seq_cst);
        // Counted before this check, so a withdrawal that this check does not see waits for us.
        if (guestMirrorTap.load(std::memory_order_seq_cst) == seen)
            tap = seen;
        else
            Release();
#endif
    }

    ~GuestMirrorTapUse()
    {
        if (tap)
            Release();
    }

    GuestMirrorTapUse(const GuestMirrorTapUse&)            = delete;
    GuestMirrorTapUse& operator=(const GuestMirrorTapUse&) = delete;

    explicit operator bool() const noexcept
    {
        return tap != nullptr;
    }

    GuestMirrorTap* operator->() const noexcept
    {
        return tap;
    }

private:
    static void Release() noexcept
    {
        if (guestMirrorTapUsers.fetch_sub(1, std::memory_order_seq_cst) == 1)
            guestMirrorTapUsers.notify_all();
    }

    GuestMirrorTap* tap = nullptr;
};

// Withdraws `tap` if it is the installed one, then returns only once no registry call still
// holds it.
void WithdrawGuestMirrorTap(GuestMirrorTap* tap);

inline constexpr std::size_t kGuestTextureHeaderBytes = 0x34;
inline constexpr std::size_t kGuestBufferHeaderBytes  = 0x20;
inline constexpr std::size_t kGuestSurfaceHeaderBytes = 0x30;

// The guest's physical alias of a CPU address, as SetTexture, SetStreamSource
// and the index buffer draw convert one (0x8269AF10, 0x8268FB08).
constexpr std::uint32_t GuestPhysicalAddress(std::uint32_t address) noexcept
{
    return (address & 0x1FFFFFFFU) + (((address >> 20) + 512) & 0x1000U);
}

std::size_t GuestResourceHeaderBytes(GuestResourceKind kind) noexcept;
bool        GuestResourceWords(GuestResourceKind kind, std::span<const std::uint8_t> bytes, std::array<std::uint32_t, 6>& words) noexcept;

// Decode big-endian kind-sized header; short/surface(no own storage) returns
// false. Texture+0x1C..+0x30 merges as SetTexture; ranges prefer full fetch
// layout, then base-only, else none.
bool DescribeGuestResource(GuestResourceKind kind, std::uint32_t header, std::span<const std::uint8_t> bytes, GuestResourceRegistration& registration);

// Sampler and clamp bits are ignored.
bool GuestTextureStorageMatches(const std::array<std::uint32_t, 6>& fetch, const std::array<std::uint32_t, 6>& registered) noexcept;

bool GuestResourceWordsMatch(GuestResourceKind kind, const std::array<std::uint32_t, 6>& words, const std::array<std::uint32_t, 6>& registered) noexcept;

struct GuestResourceMirrorCounts
{
    std::uint64_t                                      hits = 0, fallbacks = 0, resolved = 0, uploads = 0, uploadBytes = 0;
    std::uint64_t                                      watchDirty = 0, bindRegistrations = 0, viewEvictions = 0, freeUnsized = 0;
    std::uint64_t                                      holdMisses  = 0;
    std::uint64_t                                      sharedReads = 0, shareVerified = 0, shareMismatches = 0;
    std::array<std::uint64_t, kGuestResourceKindCount> locks{};
};

std::string FormatGuestResourceMirrorCounts(const GuestResourceMirrorCounts& counts);

// Shared by the registry, each paired copy's deleter and the reporter, so reading them takes no registry
// lock and works after the registry is gone.
struct GuestResourceMirrorShareVerify
{
    struct Totals
    {
        std::uint64_t compared = 0, mismatched = 0, open = 0, skipped = 0;
    };

    // `open` first: a copy's last release counts its compare before it leaves `open`.
    Totals Snapshot() const noexcept;
    // Counts a compare. The first difference logs a warning when `mayLog`, or
    // leaves it to TakePendingWarning for a caller that holds a lock.
    void Check(const std::vector<std::uint8_t>& retained, const std::vector<std::uint8_t>& copy, std::uint32_t address, std::uint32_t size, bool mayLog) noexcept;
    void LogPendingWarning() noexcept;

    std::atomic<std::uint64_t> compared{ 0 }, mismatched{ 0 }, open{ 0 }, skipped{ 0 };
    std::atomic<std::uint64_t> windowCompared{ 0 }, windowMismatched{ 0 };
    std::atomic<std::uint32_t> firstAddress{ 0 }, firstSize{ 0 };
    std::atomic<bool>          pendingWarning{ false };
};

class GuestResourceMirrors
{
public:
    struct Config
    {
        // Unset, or false for a range, binds of it fall back.
        std::function<bool(std::uint32_t, std::uint32_t)> watch;
        // The assembler's read mirror rewrites a buffer in place only while no one else holds it, so a kept buffer
        // never changes.
        bool shareRead = false;
        // With shareRead off and N nonzero, the retained buffer lives as long as the copy and is compared on every
        // Nth cache hit, on eviction and on final release.
        std::uint32_t shareReadVerify = 0;
    };

    using RangeRead = std::function<GuestBytes(std::uint32_t, std::uint32_t)>;

    explicit GuestResourceMirrors(Config config);
    ~GuestResourceMirrors();
    GuestResourceMirrors(const GuestResourceMirrors&)            = delete;
    GuestResourceMirrors& operator=(const GuestResourceMirrors&) = delete;

    // The returned serial is never zero.
    std::uint64_t Register(const GuestResourceRegistration& registration, bool bound = false);
    void          Restore(const GuestResourceRegistration& registration, std::uint32_t locks, const std::array<bool, 2>& resolved, const std::array<std::shared_ptr<const std::vector<std::uint8_t>>, 2>& held);
    bool          Holds(GuestResourceKind kind, std::uint32_t header, const std::array<std::uint32_t, 6>& words) const;
    // The lock core opens (0x82697CA0) or closes (0x82697F38) a lock; `kind` is the locked object's, before a
    // level names its texture.
    void Locked(GuestResourceKind kind, std::uint32_t header) noexcept;
    void Unlocked(std::uint32_t header) noexcept;
    void Released(std::uint32_t header) noexcept;
    void ReleasedAll() noexcept;
    // With size 0, extent is its page or the largest longer registered range starting within that page; count
    // this unsized-free fallback.
    void Freed(std::uint32_t physical, std::uint32_t size = 0) noexcept;
    // With `resolve`, a resolve image writes it: the range stays on the bytes path from then on.
    void Written(std::uint64_t begin, std::uint64_t end, bool resolve = false) noexcept;
    // The SDK's physical memory invalidation callback, with the registry as
    // its context; permits unwatching only the pages it names.
    static std::pair<std::uint32_t, std::uint32_t> WriteNotice(void* context, std::uint32_t physical, std::uint32_t length, bool exact) noexcept;

    // Takes no lock while it calls `watch` or `read`.
    std::optional<GuestBytes> Bind(const GuestResourceRead& request, const RangeRead& read);

    GuestResourceMirrorCounts    TakeCounts() noexcept;
    std::size_t                  Objects() const;
    std::size_t                  Entries() const;
    std::size_t                  HeldBytes() const;
    void                         SeamHeldBytes(std::size_t bytes);
    std::optional<std::uint64_t> SerialOf(std::uint32_t header) const;

    // The compare's counters; null unless shareReadVerify is on and shareRead off.
    std::shared_ptr<GuestResourceMirrorShareVerify> ShareVerifyCounters() const noexcept;

    // Keeps a handle until destruction, which drops it before anything else,
    // such as the write notice registration that names this registry.
    void Hold(std::shared_ptr<void> handle);

private:
    static constexpr std::size_t kMaxObjectViews = 8;

    using Retired = std::vector<std::shared_ptr<const std::vector<std::uint8_t>>>;

    struct View
    {
        std::uint32_t                                    offset = 0, size = 0;
        std::uint64_t                                    order = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
    };

    struct Range
    {
        GuestResourceRange                               range;
        std::uint64_t                                    generation = 1, captured = 0;
        bool                                             resolved = false;
        std::shared_ptr<std::atomic<std::uint64_t>>      stamp;
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        // Copies are counted in the held bytes, never limited; each object keeps at most kMaxObjectViews sub-range
        // copies. Copy lifetime is independent of registry release while frames share it.
        std::vector<View> views;
    };

    struct Object
    {
        GuestResourceRegistration registration;
        std::array<Range, 2>      ranges;
        std::uint32_t             locks     = 0;
        std::uint64_t             viewOrder = 0;
        bool                      released  = false;
    };

    struct Found
    {
        std::uint64_t serial = 0;
        std::size_t   range  = 0;
    };

    struct FindKey
    {
        GuestResourceKind            kind    = GuestResourceKind::Texture;
        std::uint32_t                address = 0, size = 0, header = 0;
        std::array<std::uint32_t, 6> words{};
        bool                         operator==(const FindKey&) const = default;
    };

    struct FindKeyHash
    {
        std::size_t operator()(const FindKey& key) const noexcept;
    };

    std::optional<Found> find(const GuestResourceRead& request) const;
    std::optional<Found> hinted(const GuestResourceRead& request) const;
    std::optional<Found> scan(const GuestResourceRead& request) const;
    void                 drop(Range& range, Retired& retired) noexcept;
    void                 erase(std::uint64_t serial, Retired& retired);
    void                 release(std::uint64_t serial, Object& object);
    void                 drain(Retired& retired);
    void                 dirty(Object& object) noexcept;
    static void          touch(Range& range) noexcept;
    void                 touchAll() noexcept;
    // `exact`: the SDK callback's flag, clear only for a guest store fault.
    void             written(std::uint64_t begin, std::uint64_t end, bool resolve, bool notice, bool exact = false) noexcept;
    GuestBytes       view(Object& object, Range& range, const GuestResourceRead& request, Retired& retired);
    GuestMirrorEvent primeOf(std::uint64_t serial, const Object& object) const;

    Config                                                      config;
    mutable std::mutex                                          mutex;
    std::map<std::uint64_t, Object>                             objects;
    std::unordered_map<std::uint32_t, std::uint64_t>            headers;
    std::multimap<std::uint32_t, std::pair<std::uint64_t, int>> addresses;
    std::uint32_t                                               longest = 0;
    std::uint64_t                                               serials = 0;
    std::size_t                                                 held    = 0;
    // Released object stops binding at once; queue erases next
    // registration/bind without scanning. In-flight shared buffers live through
    // frame fence retirement. Re-registering a header replaces object.
    std::vector<std::uint64_t> releasedQueue;
    // find results by bind. An object's registration never changes, so a
    // result holds until a registration may add a newer match (Register clears
    // the memo) or its object is released (checked at each hit).
    static constexpr std::size_t                                           kMaxMemo = 8192;
    mutable std::unordered_map<FindKey, std::optional<Found>, FindKeyHash> memo;
    // Advances whenever the memo is cleared for validity, so a bind hint of
    // an earlier generation is looked up again. A hint names its registry by
    // `token`, unique for the process, since a reader's hints outlive one.
    std::uint64_t       findGeneration = 1;
    const std::uint64_t token;
    // Holds answers are kept per header: the answer for a header changes only with an operation on that header's
    // object, so each header hashes to one of these counters and only that counter advances, under the mutex, with
    // each such change. Headers that share a counter only invalidate each other's cached answers.
    static constexpr std::size_t kHoldBuckets   = 1024;
    static constexpr std::size_t kHoldCacheWays = 2;

    static std::size_t holdBucket(std::uint32_t header) noexcept
    {
        return (header * 2654435761U) >> 22;
    }

    void bumpHold(std::uint32_t header) noexcept
    {
        holdEpochs[holdBucket(header)].fetch_add(1, std::memory_order_release);
    }

    std::array<std::atomic<std::uint64_t>, kHoldBuckets> holdEpochs{};
    mutable std::atomic<std::uint64_t>                   holdMisses{ 0 };

    struct PendingLock
    {
        std::uint32_t                     locks = 0, inherited = 0;
        std::array<GuestResourceRange, 2> ranges{};
    };

    // If lock bookkeeping fails, degraded makes every bind fall back until device release.
    std::unordered_map<std::uint32_t, PendingLock> pendingLocks;
    bool                                           degraded = false;
    std::shared_ptr<void>                          handle;

    std::atomic<std::uint64_t> hits{ 0 }, fallbacks{ 0 }, resolvedReads{ 0 }, uploads{ 0 }, uploadBytes{ 0 };
    std::atomic<std::uint64_t> watchDirty{ 0 }, bindRegistrations{ 0 }, viewEvictions{ 0 }, freeUnsized{ 0 };
    std::atomic<std::uint64_t> sharedReads{ 0 };
    struct SharePair;
    std::shared_ptr<GuestResourceMirrorShareVerify>                 shareState;
    void                                                            logShareWarning() const noexcept;
    std::array<std::atomic<std::uint64_t>, kGuestResourceKindCount> lockCounts{};
};

extern std::atomic<bool> guestResourceMirrorsEnabled;
// Publishes `mirrors` to the hooks for as long as it lives; null withdraws it.
void PublishGuestResourceMirrors(const std::shared_ptr<GuestResourceMirrors>& mirrors);
// A live thread-local copy at the current generation avoids the publication mutex.
std::shared_ptr<GuestResourceMirrors> PublishedGuestResourceMirrors();
std::shared_ptr<GuestResourceMirrors> PublishedGuestResourceMirrorsLocked();

enum class GuestShaderEpochCause : std::uint8_t
{
    CreatePixelShader,
    CreateVertexShader,
    CreateVertexDeclaration,
    ReleaseOther,
    Other,
    Count
};

inline constexpr std::size_t kGuestShaderEpochCauseCount = std::size_t(GuestShaderEpochCause::Count);

// Advances when a shader or vertex declaration object may have been created or
// released, so a reader that proved their bytes earlier proves them again.
std::uint64_t GuestShaderEpoch() noexcept;
void          AdvanceGuestShaderEpoch(GuestShaderEpochCause cause = GuestShaderEpochCause::Other) noexcept;
std::uint64_t GuestShaderEpochAdvances(GuestShaderEpochCause cause) noexcept;
void          CountGuestShaderEpochSkip() noexcept;
std::uint64_t GuestShaderEpochSkips() noexcept;

} // namespace rerevved::gpu::guest_d3d
