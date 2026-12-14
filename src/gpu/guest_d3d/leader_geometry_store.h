#pragma once

#include "gpu/d3d12/native_gameplay_draw.h"

#include <array>
#include <cfenv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::size_t kLeaderGeometryStoreEntries = 256;
inline constexpr std::size_t kCompanionsPerKey           = 4;

// The decode of an 8-bit normalized attribute and of a 32-bit integer attribute converts integers to float and
// divides at the time of the draw, and the SSE rounding control bits of MXCSR (bits 13 and 14) decide how those
// round. Nothing else of the thread's floating-point state reaches a decoded byte.
inline std::uint32_t FloatRoundingMode() noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    return _mm_getcsr() & 0x6000U;
#else
    return static_cast<std::uint32_t>(std::fegetround());
#endif
}

// XXH3 is not a cryptographic hash: 2^-128 is the chance of two different strings of one length sharing a
// digest only for an ideal hash, and nothing here proves XXH3 reaches it. The store keeps copies of the bytes and
// compares them, so that a digest alone need not stand for them.
struct LeaderDigest
{
    std::uint64_t low = 0, high = 0;

    friend bool operator==(const LeaderDigest&, const LeaderDigest&) noexcept = default;
};

using LeaderBuffer = std::shared_ptr<const std::vector<std::uint8_t>>;

LeaderDigest LeaderBytesDigest(const LeaderBuffer& buffer, std::span<const std::uint8_t> bytes, std::uint64_t& hashed) noexcept;

struct LeaderGeometryQuery
{
    std::array<std::uint32_t, 10>                  controls{};
    std::span<const NativeGameplayVertexAttribute> attributes;
    std::uint32_t                                  rounding = 0;
    std::span<const std::uint8_t>                  indexBytes, stream;
    LeaderBuffer                                   indexBuffer, streamBuffer;
};

enum class LeaderDrop : std::uint8_t
{
    Replaced,
    KeyLimit,
    Limit,
    Bound,
    Disabled,
};
inline constexpr std::size_t                                 kLeaderDropReasons = 5;
inline constexpr std::array<const char*, kLeaderDropReasons> kLeaderDropNames{ "replaced", "key_limit", "limit", "bound", "disabled" };

struct LeaderGeometryCounters
{
    std::uint64_t                                 lookups = 0, reuses = 0, mismatches = 0, bytesHashed = 0, bytesCompared = 0, inserts = 0, evictions = 0, returned = 0;
    std::uint64_t                                 attached = 0, dropped = 0, keyResets = 0;
    std::array<std::uint64_t, kLeaderDropReasons> droppedBy{};
    std::uint64_t                                 entries = 0, bytes = 0, companions = 0, companionBytes = 0;
};

struct LeaderKeyState
{
    bool       present = false, seen = false, unrecorded = false;
    LeaderDrop last = LeaderDrop::Replaced;
};

struct LeaderRetained
{
    const void* identity = nullptr;
    std::size_t bytes    = 0;
};

class LeaderCompanion
{
public:
    explicit LeaderCompanion(std::uint64_t key) noexcept
    : key(key)
    {
    }

    virtual ~LeaderCompanion() = default;

    // Counted by the store and never limited. Constant for the companion's life.
    virtual std::size_t Bytes() const noexcept = 0;

    // The store counts each identity once while any companion keeps it, so a texture or record that many
    // companions share is counted once. Constant for the companion's life; may throw before the companion is kept.
    virtual void Retained(std::vector<LeaderRetained>& retained) const
    {
        retained.clear();
    }

    virtual bool Replaces(const LeaderCompanion& kept) const noexcept = 0;

    const std::uint64_t key;
};

struct LeaderContentTrace
{
    std::size_t equalIndex = 0, streamShort = 0, indexBytes = 0, streamDigest = 0, streamBytes = 0;
    std::size_t index = 0, stream = 0, entryIndex = 0, entryReach = 0;
};

class LeaderGeometryStore
{
public:
    explicit LeaderGeometryStore(std::size_t entryLimit = kLeaderGeometryStoreEntries) noexcept
    : entryLimit(entryLimit)
    {
    }

    // A closed store finds and keeps nothing; the check is made under the store's lock, so no insert follows the
    // close.
    void Enable(bool enabled);

    bool Find(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found);
    // The copies proved equal, found or not, are handed to the next Find of the same retained buffers on this
    // thread, which then compares none of them again.
    bool FindContent(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found, std::uint64_t& hashed, std::uint64_t& compared, LeaderContentTrace* trace = nullptr);
    void Insert(const LeaderGeometryQuery& query, const NativeGameplayDecodedGeometry& geometry);

    void           SetCompanions(bool enabled);
    bool           Attach(std::shared_ptr<const LeaderCompanion> companion);
    bool           HasCompanion(std::uint64_t key) const;
    LeaderKeyState KeyState(std::uint64_t key) const;
    void           FindCompanions(std::uint64_t key, std::vector<std::shared_ptr<const LeaderCompanion>>& found) const;
    // Calls `visit` for each companion kept, with the store's lock held, so `visit` must not call the store.
    void Visit(const std::function<void(const LeaderCompanion&)>& visit) const;
    void Use(const std::shared_ptr<const LeaderCompanion>& companion);
    void DropCompanions();

    LeaderGeometryCounters Take();

private:
    struct Entry
    {
        std::array<std::uint32_t, 10>                  controls{};
        std::vector<NativeGameplayVertexAttribute>     attributes;
        std::uint32_t                                  rounding = 0;
        LeaderDigest                                   indexDigest, streamDigest;
        std::size_t                                    reach = 0;
        LeaderBuffer                                   indexBytes;
        LeaderBuffer                                   stream;
        std::shared_ptr<const NativeDrawReplayIndices> indices;
        LeaderBuffer                                   vertices;
        std::size_t                                    bytes = 0;
        std::uint64_t                                  used  = 0;
    };

    struct Kept
    {
        std::shared_ptr<const LeaderCompanion> companion;
        std::vector<LeaderRetained>            retained;
        std::uint64_t                          used = 0;
    };

    struct Share
    {
        std::size_t bytes = 0, refs = 0;
    };

    struct Ghost
    {
        std::uint64_t key = 0;
        LeaderDigest  index, stream;
        std::size_t   reach = 0;
    };

    struct KeyRecord
    {
        LeaderDrop last = LeaderDrop::Replaced;
    };

    static constexpr std::size_t kGhosts     = 1024;
    static constexpr std::size_t kKeyHistory = 16384;

    using Map = std::unordered_multimap<std::uint64_t, Entry>;

    static bool SameDescriptor(const Entry& entry, const LeaderGeometryQuery& query);
    bool        Lookup(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found, bool quiet, std::uint64_t& hashed, std::uint64_t& compared, LeaderContentTrace* trace);
    void        Erase(Map::iterator at);
    void        ForgetCompanion(std::vector<Kept>& list, std::size_t at, LeaderDrop why);
    void        DropAll(LeaderDrop why);
    void        DropOldest(LeaderDrop why);
    void        Trim();

    mutable std::mutex                                   mutex;
    std::size_t                                          entryLimit;
    bool                                                 open = true;
    Map                                                  entries;
    std::size_t                                          heldBytes      = 0;
    bool                                                 companions     = false;
    std::size_t                                          companionBytes = 0, companionCount = 0;
    std::unordered_map<std::uint64_t, std::vector<Kept>> kept;
    std::unordered_map<const void*, Share>               shares;
    std::unordered_map<std::uint64_t, KeyRecord>         history;
    bool                                                 historyReset = false;
    // Names this store to the proofs of lookups on a thread, which an address would not: another store may be
    // made where this one was.
    const std::uint64_t  id = nextId();
    static std::uint64_t nextId() noexcept;
    // Changes whenever an entry is removed or the companions are turned on or off, so that what a lookup proved
    // of an entry's copies is not taken for another's.
    std::uint64_t          epoch = 0;
    std::uint64_t          clock = 0;
    std::vector<Ghost>     ghosts;
    std::size_t            nextGhost = 0;
    LeaderGeometryCounters counters;
};

} // namespace rerevved::gpu::guest_d3d
