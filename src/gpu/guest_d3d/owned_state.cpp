#include "owned_state.h"

#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <mutex>

namespace rerevved::gpu::guest_d3d
{

namespace
{

std::uint32_t wordValue(const std::uint8_t* bytes, std::size_t word) noexcept
{
    return std::uint32_t{ bytes[word] } << 24 | std::uint32_t{ bytes[word + 1] } << 16 | std::uint32_t{ bytes[word + 2] } << 8 | std::uint32_t{ bytes[word + 3] };
}

std::string wordName(std::uint16_t offset, OwnedGroup group)
{
    const auto name = kOwnedGroupNames[static_cast<std::size_t>(group)];
    switch (group)
    {
        case OwnedGroup::Stream:
            return offset >= 0x30F0 ? std::format("{}_stride{}..{}", name, offset - 0x30F0, offset - 0x30F0 + 3) : std::format("{}{}", name, (offset - 0x30AC) / 4);
        case OwnedGroup::Texture:
            return std::format("{}{}", name, (offset - 0x3100) / 4);
        case OwnedGroup::RenderState:
            return std::format("{}_{:#x}", name, offset);
        default:
            return std::string(name);
    }
}

} // namespace

OwnedState::OwnedState()
{
    lastSite.fill(OwnedSite::Snapshot);
}

void OwnedState::NoteThread(std::uint32_t thread, bool compare) noexcept
{
    ThreadCount* held = nullptr;
    for (std::size_t i = 0; i < threadCount; ++i)
        if (threads[i].id == thread)
        {
            held = &threads[i];
            break;
        }
    if (!held && threadCount < threads.size())
    {
        held     = &threads[threadCount++];
        held->id = thread;
    }
    if (!held)
    {
        ++counts.threadOverflow;
        return;
    }
    ++(compare ? held->compares : held->refreshes);
}

void OwnedState::TakeCell(unsigned cell, const std::uint8_t* shadow, OwnedSite site) noexcept
{
    const auto def = OwnedCellDefOf(cell);
    for (unsigned i = 0; i < def.count; ++i)
    {
        const std::size_t begin = def.ranges[i].begin, end = begin + def.ranges[i].size;
        std::memcpy(copy.data() + begin, shadow + begin, def.ranges[i].size);
        for (auto byte = begin; byte < end; ++byte)
            lastSite[byte] = site;
    }
}

void OwnedState::TakeWord(std::size_t word, const std::uint8_t* shadow) noexcept
{
    std::memcpy(copy.data() + word, shadow + word, 4);
}

void OwnedState::Snapshot(std::uint32_t graphics, const std::uint8_t* shadow, OwnedSite site, std::uint32_t thread) noexcept
{
    if (valid && device != graphics)
        ++counts.deviceChanges;
    valid  = true;
    device = graphics;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
        TakeCell(cell, shadow, site);
    std::memcpy(gapCopy.data(), shadow + kOwnedGapOffset, gapCopy.size());
    ++counts.snapshots;
    ++counts.refreshes;
    ++counts.refreshBySite[static_cast<std::size_t>(site)];
    NoteThread(thread, false);
}

void OwnedState::Refresh(const std::uint8_t* shadow, OwnedMask mask, OwnedSite site, std::uint32_t thread) noexcept
{
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
        if (mask & OwnedCellBit(cell))
            TakeCell(cell, shadow, site);
    ++counts.refreshes;
    ++counts.refreshBySite[static_cast<std::size_t>(site)];
    NoteThread(thread, false);
}

void OwnedState::RefreshRange(const std::uint8_t* shadow, std::uint32_t offset, std::uint32_t size, OwnedSite site, std::uint32_t thread) noexcept
{
    for (std::size_t word = offset & ~3U; word < std::size_t(offset) + size && word < kShadowBytes; word += 4)
        if (OwnedWordOwned(word))
        {
            TakeWord(word, shadow);
            for (std::size_t i = 0; i < 4; ++i)
                lastSite[word + i] = site;
        }
    ++counts.refreshes;
    ++counts.refreshBySite[static_cast<std::size_t>(site)];
    NoteThread(thread, false);
}

OwnedForeignResult OwnedState::RefreshChanged(const std::uint8_t* shadow, const std::uint8_t* entry, OwnedMask declared, OwnedSite site, std::uint32_t thread) noexcept
{
    OwnedForeignResult                           result;
    std::size_t                                  at = 0;
    std::array<std::uint64_t, kShadowWords / 64> foreignWords{};
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        const auto def = OwnedCellDefOf(cell);
        for (unsigned r = 0; r < def.count; ++r)
        {
            const auto range = def.ranges[r];
            for (std::size_t i = 0; i < range.size; ++i)
            {
                const std::size_t byte = std::size_t(range.begin) + i;
                if (entry[at + i] == shadow[byte] || copy[byte] == shadow[byte])
                    continue;
                if (declared & OwnedCellBit(cell))
                {
                    copy[byte]     = shadow[byte];
                    lastSite[byte] = site;
                    continue;
                }
                const auto word = byte & ~std::size_t(3);
                auto&      seen = foreignWords[(word >> 2) / 64];
                const auto bit  = std::uint64_t(1) << ((word >> 2) % 64);
                if (seen & bit)
                    continue;
                seen |= bit;
                ++counts.scopeForeignChanges;
                ++result.words;
                AddPair(foreignPairs, counts.foreignPairOverflow, static_cast<std::uint16_t>(word), site);
                if (result.eventCount < result.events.size() && ReserveLog(foreignLogged, foreignLoggedCount, static_cast<std::uint16_t>(word), site))
                    result.events[result.eventCount++] = { static_cast<std::uint16_t>(word), site };
            }
            at += range.size;
        }
    }
    ++counts.refreshes;
    ++counts.refreshBySite[static_cast<std::size_t>(site)];
    NoteThread(thread, false);
    return result;
}

void OwnedState::Invalidate(OwnedSite site, std::uint32_t thread) noexcept
{
    valid = false;
    ++counts.invalidations;
    ++counts.refreshes;
    ++counts.refreshBySite[static_cast<std::size_t>(site)];
    NoteThread(thread, false);
}

bool OwnedState::ReserveLog(std::array<std::uint32_t, kOwnedMaxLoggedPairs>& list, std::size_t& listCount, std::uint16_t offset, OwnedSite site) noexcept
{
    const std::uint32_t key = (std::uint32_t(offset) << 8) | static_cast<std::uint32_t>(site);
    for (std::size_t i = 0; i < listCount; ++i)
        if (list[i] == key)
            return false;
    if (listCount == list.size())
        return false;
    list[listCount++] = key;
    return true;
}

void OwnedState::AddPair(std::array<PairCount, kOwnedMaxPairs>& table, std::uint64_t& overflow, std::uint16_t offset, OwnedSite site) noexcept
{
    const std::size_t start = ((std::size_t(offset) >> 2) * 37 + static_cast<std::size_t>(site)) % table.size();
    for (std::size_t n = 0; n < table.size(); ++n)
    {
        auto& pair = table[(start + n) % table.size()];
        if (!pair.used)
        {
            pair = { offset, site, true, 1 };
            return;
        }
        if (pair.offset == offset && pair.site == site)
        {
            ++pair.count;
            return;
        }
    }
    ++overflow;
}

OwnedCompareResult OwnedState::Compare(OwnedDrawKind kind, const std::uint8_t* shadow, std::uint32_t caller, std::uint32_t thread) noexcept
{
    OwnedCompareResult result;
    ++counts.compares;
    ++counts.comparesByKind[static_cast<std::size_t>(kind)];
    if (!counts.compareThread)
        counts.compareThread = thread;
    NoteThread(thread, true);
    if (std::memcmp(gapCopy.data(), shadow + kOwnedGapOffset, gapCopy.size()) != 0)
        ++counts.gapChanges;
    std::memcpy(gapCopy.data(), shadow + kOwnedGapOffset, gapCopy.size());
    bool same = true;
    for (std::size_t i = 0; i < kOwnedRuns.count && same; ++i)
    {
        const auto& run = kOwnedRuns.runs[i];
        same            = std::memcmp(copy.data() + run.begin, shadow + run.begin, run.size) == 0;
    }
    if (same)
        return result;
    ++counts.mismatchedCompares;
    for (std::size_t i = 0; i < kOwnedRuns.count; ++i)
        for (std::size_t word = kOwnedRuns.runs[i].begin; word < std::size_t(kOwnedRuns.runs[i].begin) + kOwnedRuns.runs[i].size; word += 4)
        {
            if (std::memcmp(copy.data() + word, shadow + word, 4) == 0)
                continue;
            const auto  group = static_cast<OwnedGroup>(kOwnedWordGroups[word >> 2]);
            std::size_t first = word;
            while (copy[first] == shadow[first])
                ++first;
            const auto site = lastSite[first];
            ++counts.mismatchedWords;
            ++counts.mismatchByGroup[static_cast<std::size_t>(group)];
            ++result.mismatchedWords;
            AddPair(pairs, counts.pairOverflow, static_cast<std::uint16_t>(word), site);
            if (result.eventCount < result.events.size() && ReserveLog(logged, loggedCount, static_cast<std::uint16_t>(word), site))
                result.events[result.eventCount++] = { static_cast<std::uint16_t>(word), group, site, wordValue(copy.data(), word), wordValue(shadow, word), caller };
            TakeWord(word, shadow);
            for (std::size_t i = 0; i < 4; ++i)
                lastSite[word + i] = OwnedSite::Resync;
        }
    ++counts.refreshBySite[static_cast<std::size_t>(OwnedSite::Resync)];
    return result;
}

void OwnedState::Pack(const std::uint8_t* shadow, std::uint8_t* out) noexcept
{
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        const auto def = OwnedCellDefOf(cell);
        for (unsigned i = 0; i < def.count; ++i)
        {
            std::memcpy(out, shadow + def.ranges[i].begin, def.ranges[i].size);
            out += def.ranges[i].size;
        }
    }
}

OwnedStateCounts OwnedState::Counts() const noexcept
{
    auto out    = counts;
    out.threads = static_cast<std::uint32_t>(threadCount);
    if (counts.compareThread)
        for (std::size_t i = 0; i < threadCount; ++i)
            if (threads[i].id != counts.compareThread)
            {
                out.crossThreadRefreshes += threads[i].refreshes;
                out.crossThreadCompares += threads[i].compares;
            }
    return out;
}

namespace
{

template <class Table>
std::vector<OwnedTopOffset> topPairs(const Table& table, std::size_t limit)
{
    std::vector<OwnedTopOffset> all;
    for (const auto& pair : table)
        if (pair.used)
            all.push_back({ pair.offset, pair.site, pair.count });
    std::ranges::sort(all, [](const OwnedTopOffset& a, const OwnedTopOffset& b)
                      {
                          return a.count != b.count ? a.count > b.count : (a.offset != b.offset ? a.offset < b.offset : a.site < b.site);
                      });
    if (all.size() > limit)
        all.resize(limit);
    return all;
}

} // namespace

std::vector<OwnedTopOffset> OwnedState::Top(std::size_t limit) const
{
    return topPairs(pairs, limit);
}

std::vector<OwnedTopOffset> OwnedState::ForeignTop(std::size_t limit) const
{
    return topPairs(foreignPairs, limit);
}

namespace
{

struct Process
{
    std::mutex                             mutex;
    OwnedState                             state;
    OwnedShadowReader                      reader = nullptr;
    std::array<std::uint8_t, kShadowBytes> scratch{};
};

Process& process()
{
    static Process held;
    return held;
}

std::atomic<std::uint32_t> openScopes{ 0 };
std::atomic<std::uint64_t> scopeSeq{ 0 };

// The thread's open scopes. Its destructor runs at thread exit, also after ExitThread skipped the scope
// destructors, and gives back what they left in the process count.
struct LocalScopes
{
    std::uint32_t open  = 0;
    std::uint64_t bumps = 0;

    ~LocalScopes()
    {
        if (open)
        {
            openScopes.fetch_sub(open, std::memory_order_acq_rel);
            scopeSeq.fetch_add(1, std::memory_order_acq_rel);
        }
    }
};

thread_local LocalScopes   localScopes;
thread_local std::uint32_t rootDepth = 0;

std::atomic<std::uint64_t> mirrorCompares{ 0 }, mirrorMismatchedWords{ 0 }, mirrorOverlapCompares{ 0 }, mirrorForeign{ 0 };

OwnedScopeToken probeScopes() noexcept
{
    OwnedScopeToken token;
    token.seq         = scopeSeq.load(std::memory_order_acquire);
    token.own         = localScopes.bumps;
    token.otherActive = openScopes.load(std::memory_order_acquire) - localScopes.open;
    return token;
}

// Small ids by order of first use; the first thread to compare is the one the cross-thread counts measure against.
std::uint32_t threadId() noexcept
{
    static std::atomic<std::uint32_t> next{ 0 };
    thread_local std::uint32_t        id = 0;
    if (!id)
        id = next.fetch_add(1, std::memory_order_relaxed) + 1;
    return id;
}

bool plausibleDevice(std::uint32_t graphics) noexcept
{
    return graphics >= 0x10000 && graphics <= 0xFFFFFFFFU - kShadowBytes;
}

// Caller holds the process mutex.
bool readRanges(Process& held, std::uint32_t graphics, const OwnedRange* ranges, std::size_t count) noexcept
{
    if (!held.reader || !plausibleDevice(graphics))
        return false;
    return held.reader(graphics, ranges, count, held.scratch.data());
}

bool readCells(Process& held, std::uint32_t graphics, OwnedMask mask) noexcept
{
    std::array<OwnedRange, kOwnedCellCount * 2 + 1> ranges{};
    std::size_t                                     count = 0;
    if (mask == kOwnedAllCells)
    {
        for (std::size_t i = 0; i < kOwnedRuns.count; ++i)
            ranges[count++] = kOwnedRuns.runs[i];
        ranges[count++] = { kOwnedGapOffset, 4 };
        return readRanges(held, graphics, ranges.data(), count);
    }
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
        if (mask & OwnedCellBit(cell))
        {
            const auto def = OwnedCellDefOf(cell);
            for (unsigned i = 0; i < def.count; ++i)
                ranges[count++] = def.ranges[i];
        }
    return readRanges(held, graphics, ranges.data(), count);
}

bool knownDevice(const Process& held, std::uint32_t graphics) noexcept
{
    return held.state.Valid() && held.state.Device() == graphics;
}

void logEvents(OwnedDrawKind kind, const OwnedCompareResult& result)
{
    for (std::uint32_t i = 0; i < result.eventCount; ++i)
    {
        const auto& e = result.events[i];
        REXLOG_WARN("Native owned state: mismatch kind={} offset={:#06x} word={} last_site={} before={:08X} after={:08X} caller={:08X}", kOwnedDrawKindNames[static_cast<std::size_t>(kind)], e.offset, wordName(e.offset, e.group), kOwnedSiteNames[static_cast<std::size_t>(e.site)], e.before, e.after, e.caller);
    }
}

// Reads under the held mutex. `overlap` is set when a write scope of another thread was open at any point of
// the read, so the words may be half written.
bool readChecked(Process& held, std::uint32_t graphics, OwnedMask mask, bool& overlap) noexcept
{
    const auto probe = probeScopes();
    const bool ok    = readCells(held, graphics, mask);
    overlap          = OwnedStateScopeOverlapped(probe);
    return ok;
}

void logForeign(OwnedSite site, const OwnedForeignResult& result)
{
    for (std::uint32_t i = 0; i < result.eventCount; ++i)
        REXLOG_WARN("Native owned state: scope_foreign site={} offset={:#06x}", kOwnedSiteNames[static_cast<std::size_t>(site)], result.events[i].offset);
}

void compareGuest(OwnedDrawKind kind, std::uint32_t graphics, std::uint32_t caller) noexcept
{
    auto&              held   = process();
    const auto         thread = threadId();
    OwnedCompareResult result;
    {
        const std::lock_guard lock(held.mutex);
        bool                  overlap = false;
        if (!readChecked(held, graphics, kOwnedAllCells, overlap))
        {
            held.state.NoteUnreadable();
            return;
        }
        if (overlap)
        {
            held.state.NoteOverlapCompare();
            mirrorOverlapCompares.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!knownDevice(held, graphics))
            held.state.Snapshot(graphics, held.scratch.data(), OwnedSite::Snapshot, thread);
        result = held.state.Compare(kind, held.scratch.data(), caller, thread);
        mirrorCompares.fetch_add(1, std::memory_order_relaxed);
        mirrorMismatchedWords.fetch_add(result.mismatchedWords, std::memory_order_relaxed);
    }
    logEvents(kind, result);
}

} // namespace

std::atomic<bool> ownedStateEnabled{ false };

void SetOwnedStateCompare(bool enabled, OwnedShadowReader reader) noexcept
{
    if (enabled)
    {
        auto& held = process();
        {
            const std::lock_guard lock(held.mutex);
            held.reader = reader;
        }
    }
    ownedStateEnabled.store(enabled && reader, std::memory_order_release);
}

OwnedScopeToken OwnedStateScopeEnter() noexcept
{
    ++localScopes.open;
    ++localScopes.bumps;
    openScopes.fetch_add(1, std::memory_order_acq_rel);
    scopeSeq.fetch_add(1, std::memory_order_acq_rel);
    return probeScopes();
}

bool OwnedStateScopeOverlapped(const OwnedScopeToken& token) noexcept
{
    const auto seq = scopeSeq.load(std::memory_order_acquire);
    return token.otherActive != 0 || (seq - token.seq) != (localScopes.bumps - token.own);
}

void OwnedStateScopeLeave() noexcept
{
    ++localScopes.bumps;
    if (localScopes.open)
    {
        --localScopes.open;
        openScopes.fetch_sub(1, std::memory_order_acq_rel);
    }
    scopeSeq.fetch_add(1, std::memory_order_acq_rel);
}

void OwnedStateRefresh(std::uint32_t graphics, OwnedSite site, OwnedMask mask, bool overlapped) noexcept
{
    if (!OwnedStateEnabled())
        return;
    auto&                 held   = process();
    const auto            thread = threadId();
    const std::lock_guard lock(held.mutex);
    const bool            known       = knownDevice(held, graphics);
    bool                  readOverlap = false;
    if (!readChecked(held, graphics, known ? mask : kOwnedAllCells, readOverlap))
    {
        held.state.NoteUnreadable();
        return;
    }
    if (overlapped || readOverlap)
        held.state.NoteOverlapRefresh();
    if (known)
        held.state.Refresh(held.scratch.data(), mask, site, thread);
    else
        held.state.Snapshot(graphics, held.scratch.data(), OwnedSite::Snapshot, thread);
}

void OwnedStateRefreshRange(std::uint32_t graphics, OwnedSite site, std::uint32_t offset, std::uint32_t size, bool overlapped) noexcept
{
    if (!OwnedStateEnabled() || !size || offset >= kShadowBytes)
        return;
    bool owned = false;
    for (std::size_t word = offset & ~3U; word < std::size_t(offset) + size && !owned; word += 4)
        owned = OwnedWordOwned(word);
    if (!owned)
        return;
    auto&                 held   = process();
    const auto            thread = threadId();
    const std::lock_guard lock(held.mutex);
    if (!knownDevice(held, graphics))
    {
        bool seedOverlap = false;
        if (!readChecked(held, graphics, kOwnedAllCells, seedOverlap))
        {
            held.state.NoteUnreadable();
            return;
        }
        if (overlapped || seedOverlap)
            held.state.NoteOverlapRefresh();
        held.state.Snapshot(graphics, held.scratch.data(), OwnedSite::Snapshot, thread);
        return;
    }
    const std::uint32_t begin = offset & ~3U, end = std::min<std::uint32_t>((offset + size + 3) & ~3U, static_cast<std::uint32_t>(kShadowBytes));
    const OwnedRange    range{ static_cast<std::uint16_t>(begin), static_cast<std::uint16_t>(end - begin) };
    const auto          probe       = probeScopes();
    const bool          ok          = readRanges(held, graphics, &range, 1);
    const bool          readOverlap = OwnedStateScopeOverlapped(probe);
    if (!ok)
    {
        held.state.NoteUnreadable();
        return;
    }
    if (overlapped || readOverlap)
        held.state.NoteOverlapRefresh();
    held.state.RefreshRange(held.scratch.data(), offset, size, site, thread);
}

bool OwnedStateGather(std::uint32_t graphics, std::uint8_t* packed) noexcept
{
    if (!OwnedStateEnabled())
        return false;
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    if (!readCells(held, graphics, kOwnedAllCells))
    {
        held.state.NoteUnreadable();
        return false;
    }
    OwnedState::Pack(held.scratch.data(), packed);
    return true;
}

void OwnedStateRefreshChanged(std::uint32_t graphics, OwnedSite site, OwnedMask declared, const std::uint8_t* entry, bool overlapped) noexcept
{
    if (!OwnedStateEnabled() || !entry)
        return;
    auto&              held   = process();
    const auto         thread = threadId();
    OwnedForeignResult result;
    {
        const std::lock_guard lock(held.mutex);
        const bool            known       = knownDevice(held, graphics);
        bool                  readOverlap = false;
        if (!readChecked(held, graphics, kOwnedAllCells, readOverlap))
        {
            held.state.NoteUnreadable();
            return;
        }
        if (overlapped || readOverlap)
            held.state.NoteOverlapRefresh();
        if (!known)
        {
            held.state.Snapshot(graphics, held.scratch.data(), OwnedSite::Snapshot, thread);
            return;
        }
        result = held.state.RefreshChanged(held.scratch.data(), entry, declared, site, thread);
        mirrorForeign.fetch_add(result.words, std::memory_order_relaxed);
    }
    logForeign(site, result);
}

void OwnedStateRelease(std::uint32_t graphics, OwnedSite site) noexcept
{
    if (!OwnedStateEnabled())
        return;
    auto&                 held   = process();
    const auto            thread = threadId();
    const std::lock_guard lock(held.mutex);
    if (knownDevice(held, graphics))
        held.state.Invalidate(site, thread);
}

void OwnedStateNoteArenaExhausted() noexcept
{
    if (!OwnedStateEnabled())
        return;
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    held.state.NoteArenaExhausted();
}

bool OwnedStateRootEnter(OwnedDrawKind kind, std::uint32_t graphics, std::uint32_t caller) noexcept
{
    if (!OwnedStateEnabled())
        return false;
    if (rootDepth++ == 0)
        compareGuest(kind, graphics, caller);
    return true;
}

void OwnedStateRootLeave() noexcept
{
    if (rootDepth)
        --rootDepth;
}

void OwnedStateNotePath(OwnedPath path) noexcept
{
    if (!OwnedStateEnabled())
        return;
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    held.state.NotePath(path);
}

void OwnedStateResetForTest() noexcept
{
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    held.state = OwnedState();
    mirrorCompares.store(0);
    mirrorMismatchedWords.store(0);
    mirrorOverlapCompares.store(0);
    mirrorForeign.store(0);
}

OwnedStateCounts SnapshotOwnedStateCounts() noexcept
{
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    return held.state.Counts();
}

std::string FormatOwnedState(const OwnedStateCounts& counts, const std::vector<OwnedTopOffset>& top, const std::vector<OwnedTopOffset>& foreign)
{
    std::string out = std::format(" compares={} mismatched_compares={} mismatched_words={}", counts.compares, counts.mismatchedCompares, counts.mismatchedWords);
    for (std::size_t i = 0; i < kOwnedDrawKindCount; ++i)
        out += std::format(" compares_{}={}", kOwnedDrawKindNames[i], counts.comparesByKind[i]);
    for (std::size_t i = 0; i < kOwnedGroupCount; ++i)
        if (counts.mismatchByGroup[i])
            out += std::format(" mismatch_{}={}", kOwnedGroupNames[i], counts.mismatchByGroup[i]);
    const auto list = [&out](const char* label, const std::vector<OwnedTopOffset>& entries)
    {
        if (entries.empty())
            return;
        out += label;
        for (std::size_t i = 0; i < entries.size(); ++i)
            out += std::format("{}{:#06x}@{}x{}", i ? "," : "", entries[i].offset, kOwnedSiteNames[static_cast<std::size_t>(entries[i].site)], entries[i].count);
    };
    list(" top_offsets=", top);
    out += std::format(" scope_foreign_changes={} scope_arena_exhausted={}", counts.scopeForeignChanges, counts.scopeArenaExhausted);
    list(" scope_foreign_top=", foreign);
    out += std::format(" known_gap_0x2898_changes={} overlap_compares={} overlap_refreshes={} pair_overflow={} foreign_pair_overflow={}", counts.gapChanges, counts.overlapCompares, counts.overlapRefreshes, counts.pairOverflow, counts.foreignPairOverflow);
    out += std::format(" refreshes={} snapshots={} device_changes={} invalidations={} unreadable={}", counts.refreshes, counts.snapshots, counts.deviceChanges, counts.invalidations, counts.unreadable);
    for (std::size_t i = 0; i < kOwnedSiteCount; ++i)
        if (counts.refreshBySite[i])
            out += std::format(" site_{}={}", kOwnedSiteNames[i], counts.refreshBySite[i]);
    for (std::size_t i = 0; i < kOwnedPathCount; ++i)
        if (counts.paths[i])
            out += std::format(" path_{}={}", kOwnedPathNames[i], counts.paths[i]);
    out += std::format(" threads={} compare_thread={} cross_thread_refreshes={} cross_thread_compares={} thread_overflow={}", counts.threads, counts.compareThread, counts.crossThreadRefreshes, counts.crossThreadCompares, counts.threadOverflow);
    return out;
}

std::string FormatOwnedState()
{
    auto&                 held = process();
    const std::lock_guard lock(held.mutex);
    return FormatOwnedState(held.state.Counts(), held.state.Top(8), held.state.ForeignTop(8));
}

std::string FormatOwnedStateBounded(bool* busy)
{
    auto&            held = process();
    std::unique_lock lock(held.mutex, std::try_to_lock);
    if (lock.owns_lock())
    {
        *busy = false;
        return FormatOwnedState(held.state.Counts(), held.state.Top(8), held.state.ForeignTop(8));
    }
    *busy = true;
    return std::format(" compares={} mismatched_words={} overlap_compares={} scope_foreign_changes={}", mirrorCompares.load(std::memory_order_relaxed), mirrorMismatchedWords.load(std::memory_order_relaxed), mirrorOverlapCompares.load(std::memory_order_relaxed), mirrorForeign.load(std::memory_order_relaxed));
}

} // namespace rerevved::gpu::guest_d3d
