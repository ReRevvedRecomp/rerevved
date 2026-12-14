#include "leader_geometry_store.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <unordered_set>

#include <rex/hash.h>

namespace rerevved::gpu::guest_d3d
{
namespace
{

constexpr std::size_t kMaxAttributes = 16;

constexpr std::uint64_t kMix = 0x9E3779B97F4A7C15ULL;

bool sameAttribute(const NativeGameplayVertexAttribute& x, const NativeGameplayVertexAttribute& y) noexcept
{
    return x.fetchConstant == y.fetchConstant && x.strideBytes == y.strideBytes && x.offsetBytes == y.offsetBytes && x.format == y.format && x.isSigned == y.isSigned && x.normalized == y.normalized;
}

bool sameBytes(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept
{
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

std::uint64_t descriptorHash(const LeaderGeometryQuery& query) noexcept
{
    std::array<std::uint64_t, 10 + 2 + kMaxAttributes * 5> words;
    std::size_t                                            count = 0;
    for (const auto value : query.controls)
        words[count++] = value;
    words[count++] = query.rounding;
    words[count++] = query.attributes.size();
    for (const auto& attribute : query.attributes)
        for (const std::uint64_t value : { std::uint64_t(attribute.fetchConstant), std::uint64_t(attribute.strideBytes), std::uint64_t(std::uint32_t(attribute.offsetBytes)), std::uint64_t(attribute.format), std::uint64_t(attribute.isSigned) << 1 | attribute.normalized })
            words[count++] = value;
    return XXH3_64bits(words.data(), count * sizeof(words[0]));
}

std::uint64_t bucketKey(std::uint64_t descriptor, const LeaderDigest& index) noexcept
{
    return descriptor * kMix ^ index.low;
}

LeaderDigest digestOf(std::span<const std::uint8_t> bytes) noexcept
{
    const auto hash = XXH3_128bits(bytes.data(), bytes.size());
    return { hash.low64, hash.high64 };
}

struct MemoSlot
{
    LeaderBuffer buffer;
    std::size_t  size = 0;
    LeaderDigest digest;
};

constexpr std::size_t kMemoSlots = 8;

// What the last lookup on this thread proved of an entry's copies: they equal the bytes of these retained
// buffers, which are immutable. Valid for the store and removal epoch it was made under; it holds the buffers
// so that no other takes their addresses.
struct Proof
{
    std::uint64_t                    store = 0;
    std::uint64_t                    epoch = 0;
    LeaderBuffer                     indexBuffer, streamBuffer;
    std::size_t                      indexSize = 0;
    const std::vector<std::uint8_t>* index     = nullptr;
    const std::vector<std::uint8_t>* stream    = nullptr;
};

Proof& proofSlot() noexcept
{
    thread_local Proof proof;
    return proof;
}

using Proved = std::pair<const std::vector<std::uint8_t>*, const std::vector<std::uint8_t>*>;

Proved provedFor(std::uint64_t store, std::uint64_t epoch, const LeaderBuffer& indexBuffer, std::span<const std::uint8_t> indexBytes, const LeaderBuffer& streamBuffer, std::span<const std::uint8_t> stream) noexcept
{
    const auto& proof = proofSlot();
    Proved      proved{ nullptr, nullptr };
    if (proof.store != store || proof.epoch != epoch)
        return proved;
    if (indexBuffer && indexBuffer == proof.indexBuffer && indexBytes.data() == indexBuffer->data() && indexBytes.size() == proof.indexSize)
        proved.first = proof.index;
    if (streamBuffer && streamBuffer == proof.streamBuffer && stream.data() == streamBuffer->data())
        proved.second = proof.stream;
    return proved;
}

void proveFor(std::uint64_t store, std::uint64_t epoch, const LeaderBuffer& indexBuffer, std::span<const std::uint8_t> indexBytes, const LeaderBuffer& streamBuffer, std::span<const std::uint8_t> stream, Proved proved) noexcept
{
    if (!indexBuffer || !streamBuffer || indexBytes.data() != indexBuffer->data() || stream.data() != streamBuffer->data())
        return;
    auto& proof = proofSlot();
    proof       = { store, epoch, indexBuffer, streamBuffer, indexBytes.size(), proved.first, proved.second };
}

void releaseStaleProof(std::uint64_t store, std::uint64_t epoch, bool live) noexcept
{
    auto& proof = proofSlot();
    if (proof.store == store && (!live || proof.epoch != epoch))
        proof = {};
}

} // namespace

LeaderDigest LeaderBytesDigest(const LeaderBuffer& buffer, std::span<const std::uint8_t> bytes, std::uint64_t& hashed) noexcept
{
    if (!buffer || bytes.empty() || bytes.data() != buffer->data() || bytes.size() > buffer->size())
    {
        hashed += bytes.size();
        return digestOf(bytes);
    }
    thread_local std::array<MemoSlot, kMemoSlots> memo;
    thread_local std::size_t                      next = 0;
    for (const auto& slot : memo)
        if (slot.buffer == buffer && slot.size == bytes.size())
            return slot.digest;
    const auto digest = digestOf(bytes);
    hashed += bytes.size();
    // A slot keeps the buffer alive, so no other buffer can take its address while the slot holds it.
    memo[next] = { buffer, bytes.size(), digest };
    next       = (next + 1) % kMemoSlots;
    return digest;
}

bool LeaderGeometryStore::SameDescriptor(const Entry& entry, const LeaderGeometryQuery& query)
{
    return entry.controls == query.controls && entry.rounding == query.rounding && std::ranges::equal(entry.attributes, query.attributes, sameAttribute);
}

void LeaderGeometryStore::Enable(bool enabled)
{
    std::lock_guard lock(mutex);
    open = enabled;
    entries.clear();
    ghosts.clear();
    nextGhost      = 0;
    heldBytes      = 0;
    counters       = {};
    companionBytes = 0;
    companionCount = 0;
    kept.clear();
    shares.clear();
    history.clear();
    historyReset = false;
    ++epoch;
}

std::uint64_t LeaderGeometryStore::nextId() noexcept
{
    static std::atomic<std::uint64_t> last{ 0 };
    return ++last;
}

bool LeaderGeometryStore::Find(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found)
{
    std::uint64_t hashed = 0, compared = 0;
    return Lookup(query, found, false, hashed, compared, nullptr);
}

bool LeaderGeometryStore::FindContent(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found, std::uint64_t& hashed, std::uint64_t& compared, LeaderContentTrace* trace)
{
    return Lookup(query, found, true, hashed, compared, trace);
}

bool LeaderGeometryStore::Lookup(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& found, bool quiet, std::uint64_t& hashedOut, std::uint64_t& comparedOut, LeaderContentTrace* trace)
{
    if (trace)
        *trace = { .index = query.indexBytes.size(), .stream = query.stream.size() };
    if (query.attributes.size() > kMaxAttributes)
        return false;
    std::uint64_t   hashed     = 0;
    const auto      descriptor = descriptorHash(query);
    const auto      index      = LeaderBytesDigest(query.indexBuffer, query.indexBytes, hashed);
    const auto      key        = bucketKey(descriptor, index);
    std::lock_guard lock(mutex);
    if (!open)
        return false;
    LeaderGeometryCounters quietCounts;
    auto&                  tally = quiet ? quietCounts : counters;
    ++tally.lookups;
    tally.bytesHashed += hashed;
    const auto [first, last] = entries.equal_range(key);
    releaseStaleProof(id, epoch, companions);
    auto [proven, provenStream] = companions ? provedFor(id, epoch, query.indexBuffer, query.indexBytes, query.streamBuffer, query.stream) : Proved{};
    std::size_t  digestedReach  = 0;
    LeaderDigest prefix;
    bool         digested = false;
    const auto   prefixOf = [&](std::size_t reach)
    {
        if (!digested || digestedReach != reach)
        {
            prefix        = LeaderBytesDigest(query.streamBuffer, query.stream.first(reach), tally.bytesHashed);
            digestedReach = reach;
            digested      = true;
        }
        return prefix;
    };
    const auto note = [&](std::size_t& count, const Entry& entry)
    {
        if (!count++ && !trace->entryReach)
        {
            trace->entryIndex = entry.indexBytes ? entry.indexBytes->size() : 0;
            trace->entryReach = entry.reach;
        }
    };
    const auto finish = [&](bool hit)
    {
        if (quiet)
        {
            hashedOut += quietCounts.bytesHashed;
            comparedOut += quietCounts.bytesCompared;
            if (companions && (proven || provenStream))
                proveFor(id, epoch, query.indexBuffer, query.indexBytes, query.streamBuffer, query.stream, { proven, provenStream });
        }
        return hit;
    };
    for (auto it = first; it != last; ++it)
    {
        auto& entry = it->second;
        if (!SameDescriptor(entry, query) || entry.indexDigest != index)
            continue;
        if (trace)
            ++trace->equalIndex;
        if (entry.indexBytes.get() != proven)
        {
            tally.bytesCompared += entry.indexBytes->size();
            if (!sameBytes(*entry.indexBytes, query.indexBytes))
            {
                ++counters.mismatches;
                if (trace)
                    note(trace->indexBytes, entry);
                continue;
            }
            proven = entry.indexBytes.get();
        }
        if (query.stream.size() < entry.reach)
        {
            if (trace)
                note(trace->streamShort, entry);
            continue;
        }
        if (entry.streamDigest != prefixOf(entry.reach))
        {
            if (trace)
                note(trace->streamDigest, entry);
            continue;
        }
        if (entry.stream.get() != provenStream)
        {
            tally.bytesCompared += entry.reach;
            if (!sameBytes(*entry.stream, query.stream.first(entry.reach)))
            {
                ++counters.mismatches;
                if (trace)
                    note(trace->streamBytes, entry);
                continue;
            }
            provenStream = entry.stream.get();
        }
        entry.used = ++clock;
        found      = { entry.indices, entry.vertices };
        ++tally.reuses;
        return finish(true);
    }
    for (const auto& ghost : ghosts)
        if (ghost.key == key && ghost.index == index && query.stream.size() >= ghost.reach && ghost.stream == prefixOf(ghost.reach))
        {
            ++tally.returned;
            break;
        }
    return finish(false);
}

void LeaderGeometryStore::Insert(const LeaderGeometryQuery& query, const NativeGameplayDecodedGeometry& geometry)
{
    if (!geometry.indices || !geometry.vertices || query.attributes.empty() || query.attributes.size() > kMaxAttributes)
        return;
    std::uint64_t stride = 0;
    for (const auto& attribute : query.attributes)
        stride = std::max<std::uint64_t>(stride, attribute.strideBytes);
    const auto reachBytes = (std::uint64_t(geometry.indices->Maximum()) + 1) * stride;
    if (!reachBytes || reachBytes > query.stream.size())
        return;
    const auto    reach  = static_cast<std::size_t>(reachBytes);
    const auto    bytes  = (sizeof(Entry) - sizeof(LeaderBuffer) + sizeof(std::vector<std::uint8_t>)) + query.attributes.size() * sizeof(NativeGameplayVertexAttribute) + query.indexBytes.size() + reach + geometry.vertices->size() + geometry.indices->Values().size() * sizeof(std::uint32_t);
    std::uint64_t hashed = 0;

    struct Credit
    {
        std::mutex&          mutex;
        decltype(counters)&  counters;
        const std::uint64_t& hashed;

        ~Credit()
        {
            std::lock_guard lock(mutex);
            counters.bytesHashed += hashed;
        }
    } credit{ mutex, counters, hashed };

    const auto index      = LeaderBytesDigest(query.indexBuffer, query.indexBytes, hashed);
    const auto key        = bucketKey(descriptorHash(query), index);
    const auto streamHash = LeaderBytesDigest(query.streamBuffer, query.stream.first(reach), hashed);

    Entry entry;
    entry.controls = query.controls;
    entry.attributes.assign(query.attributes.begin(), query.attributes.end());
    entry.rounding     = query.rounding;
    entry.indexDigest  = index;
    entry.streamDigest = streamHash;
    entry.reach        = reach;
    entry.indexBytes   = std::make_shared<const std::vector<std::uint8_t>>(query.indexBytes.begin(), query.indexBytes.end());
    entry.stream       = std::make_shared<const std::vector<std::uint8_t>>(query.stream.begin(), query.stream.begin() + std::ptrdiff_t(reach));
    entry.indices      = geometry.indices;
    entry.vertices     = geometry.vertices;
    entry.bytes        = bytes;

    std::lock_guard lock(mutex);
    if (!open)
        return;
    const auto [first, last] = entries.equal_range(key);
    for (auto it = first; it != last; ++it)
    {
        auto& held = it->second;
        if (!SameDescriptor(held, query) || held.indexDigest != index)
            continue;
        if (!sameBytes(*held.indexBytes, query.indexBytes))
            continue;
        entry.indexBytes = held.indexBytes;
        if (held.reach == reach && held.streamDigest == streamHash && sameBytes(*held.stream, *entry.stream))
        {
            held.used = ++clock;
            return;
        }
    }
    if (companions)
    {
        bool sharedIndex = false, sharedStream = false;
        for (const auto& [bucket, other] : entries)
        {
            if (!sharedIndex && other.indexDigest == index && sameBytes(*other.indexBytes, query.indexBytes))
            {
                entry.indexBytes = other.indexBytes;
                sharedIndex      = true;
            }
            if (!sharedStream && other.reach == reach && other.streamDigest == streamHash && sameBytes(*other.stream, *entry.stream))
            {
                entry.stream = other.stream;
                sharedStream = true;
            }
            if (sharedIndex && sharedStream)
                break;
        }
    }
    entry.used = clock + 1;
    entries.emplace(key, std::move(entry));
    ++clock;
    heldBytes += bytes;
    ++counters.inserts;
    Trim();
}

void LeaderGeometryStore::Erase(Map::iterator at)
{
    heldBytes -= at->second.bytes;
    entries.erase(at);
    ++epoch;
}

void LeaderGeometryStore::ForgetCompanion(std::vector<Kept>& list, std::size_t at, LeaderDrop why)
{
    const auto& held = list[at];
    const auto  size = held.companion->Bytes();
    if (list.size() == 1)
        if (const auto record = history.find(held.companion->key); record != history.end())
            record->second.last = why;
    for (const auto& retained : held.retained)
        if (const auto share = shares.find(retained.identity); share != shares.end() && --share->second.refs == 0)
        {
            heldBytes -= share->second.bytes;
            companionBytes -= share->second.bytes;
            shares.erase(share);
        }
    heldBytes -= size;
    companionBytes -= size;
    --companionCount;
    ++counters.dropped;
    ++counters.droppedBy[std::size_t(why)];
    list.erase(list.begin() + std::ptrdiff_t(at));
}

void LeaderGeometryStore::DropAll(LeaderDrop why)
{
    for (auto it = kept.begin(); it != kept.end();)
    {
        while (!it->second.empty())
            ForgetCompanion(it->second, it->second.size() - 1, why);
        it = kept.erase(it);
    }
    ++epoch;
}

void LeaderGeometryStore::DropOldest(LeaderDrop why)
{
    auto*       oldest = &*kept.begin();
    std::size_t at     = 0;
    for (auto& item : kept)
        for (std::size_t i = 0; i < item.second.size(); ++i)
            if (item.second[i].used < oldest->second[at].used)
            {
                oldest = &item;
                at     = i;
            }
    const auto key = oldest->first;
    ForgetCompanion(oldest->second, at, why);
    if (oldest->second.empty())
        kept.erase(key);
}

void LeaderGeometryStore::Trim()
{
    while (entries.size() > entryLimit)
    {
        const auto oldest = std::ranges::min_element(entries, [](const auto& a, const auto& b)
                                                     {
                                                         return a.second.used < b.second.used;
                                                     });
        try
        {
            const Ghost ghost{ oldest->first, oldest->second.indexDigest, oldest->second.streamDigest, oldest->second.reach };
            if (ghosts.size() < kGhosts)
                ghosts.push_back(ghost);
            else
                ghosts[nextGhost] = ghost;
            nextGhost = (nextGhost + 1) % kGhosts;
        }
        catch (...)
        {
        }
        Erase(oldest);
        ++counters.evictions;
    }
}

void LeaderGeometryStore::SetCompanions(bool enabled)
{
    std::lock_guard lock(mutex);
    companions = enabled;
    if (!enabled)
        DropAll(LeaderDrop::Disabled);
    ++epoch;
}

bool LeaderGeometryStore::Attach(std::shared_ptr<const LeaderCompanion> companion)
{
    if (!companion)
        return false;
    const auto                  size = companion->Bytes();
    std::vector<LeaderRetained> retained;
    companion->Retained(retained);
    std::lock_guard lock(mutex);
    if (!open || !companions)
        return false;
    // What can throw is done first: after these the store changes without allocating.
    auto& list = kept[companion->key];
    try
    {
        list.reserve(kCompanionsPerKey + 1);
        for (const auto& item : retained)
            shares.try_emplace(item.identity, Share{ item.bytes, 0 });
        if (history.size() >= kKeyHistory)
        {
            history.clear();
            historyReset = true;
            ++counters.keyResets;
        }
        history.try_emplace(companion->key);
    }
    catch (...)
    {
        if (list.empty())
            kept.erase(companion->key);
        for (const auto& item : retained)
            if (const auto share = shares.find(item.identity); share != shares.end() && share->second.refs == 0)
                shares.erase(share);
        throw;
    }
    // This companion is charged before those it replaces are removed, so a payload both retain is never released
    // and charged again.
    for (const auto& item : retained)
        if (auto& share = shares[item.identity]; share.refs++ == 0)
        {
            heldBytes += share.bytes;
            companionBytes += share.bytes;
        }
    heldBytes += size;
    companionBytes += size;
    ++companionCount;
    ++counters.attached;
    for (std::size_t i = list.size(); i-- > 0;)
        if (companion->Replaces(*list[i].companion))
            ForgetCompanion(list, i, LeaderDrop::Replaced);
    while (list.size() >= kCompanionsPerKey)
        ForgetCompanion(list, 0, LeaderDrop::KeyLimit);
    list.push_back({ std::move(companion), std::move(retained), ++clock });
    while (companionCount > entryLimit)
        DropOldest(LeaderDrop::Limit);
    return true;
}

bool LeaderGeometryStore::HasCompanion(std::uint64_t key) const
{
    std::lock_guard lock(mutex);
    return open && companions && kept.contains(key);
}

LeaderKeyState LeaderGeometryStore::KeyState(std::uint64_t key) const
{
    std::lock_guard lock(mutex);
    LeaderKeyState  state;
    state.present = kept.contains(key);
    if (const auto record = history.find(key); record != history.end())
    {
        state.seen = true;
        state.last = record->second.last;
    }
    state.unrecorded = !state.seen && historyReset;
    return state;
}

void LeaderGeometryStore::FindCompanions(std::uint64_t key, std::vector<std::shared_ptr<const LeaderCompanion>>& found) const
{
    found.clear();
    std::lock_guard lock(mutex);
    if (!open || !companions)
        return;
    if (const auto held = kept.find(key); held != kept.end())
        for (const auto& item : held->second)
            found.push_back(item.companion);
}

void LeaderGeometryStore::Visit(const std::function<void(const LeaderCompanion&)>& visit) const
{
    std::lock_guard lock(mutex);
    for (const auto& [key, list] : kept)
        for (const auto& item : list)
            visit(*item.companion);
}

void LeaderGeometryStore::Use(const std::shared_ptr<const LeaderCompanion>& companion)
{
    if (!companion)
        return;
    std::lock_guard lock(mutex);
    if (const auto held = kept.find(companion->key); held != kept.end())
        for (auto& item : held->second)
            if (item.companion == companion)
            {
                item.used = ++clock;
                return;
            }
}

void LeaderGeometryStore::DropCompanions()
{
    std::lock_guard lock(mutex);
    DropAll(LeaderDrop::Disabled);
}

LeaderGeometryCounters LeaderGeometryStore::Take()
{
    std::lock_guard lock(mutex);
    auto            taken = counters;
    taken.entries         = entries.size();
    taken.bytes           = heldBytes;
    taken.companionBytes  = companionBytes;
    taken.companions      = companionCount;
    counters              = {};
    return taken;
}

} // namespace rerevved::gpu::guest_d3d
