#include "gpu/guest_d3d/owned_state.h"
#include "gpu/guest_d3d/owned_state_hooks.h"

#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <random>
#include <thread>

using namespace rerevved::gpu::guest_d3d;

namespace
{

using Shadow = std::array<std::uint8_t, kShadowBytes>;

Shadow pattern(std::uint32_t seed)
{
    Shadow       bytes;
    std::mt19937 random(seed);
    for (auto& byte : bytes)
        byte = static_cast<std::uint8_t>(random());
    return bytes;
}

constexpr std::uint32_t kDevice = 0x40001000;

OwnedMask stage(unsigned index)
{
    return OwnedCellBit(kCellTexture + index);
}

using Entry = std::array<std::uint8_t, kOwnedPackedBytes>;

Entry entryOf(const Shadow& shadow)
{
    Entry entry{};
    OwnedState::Pack(shadow.data(), entry.data());
    return entry;
}

Shadow fakeDevice;

bool fakeReader(std::uint32_t, const OwnedRange* ranges, std::size_t count, std::uint8_t* shadow) noexcept
{
    for (std::size_t i = 0; i < count; ++i)
        std::memcpy(shadow + ranges[i].begin, fakeDevice.data() + ranges[i].begin, ranges[i].size);
    return true;
}

// Starts the process-wide state on the fake device with the copy taken.
void startProcess(std::uint32_t seed)
{
    fakeDevice = pattern(seed);
    OwnedStateResetForTest();
    SetOwnedStateCompare(true, &fakeReader);
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::IndexedBuffer, kDevice, 0));
    OwnedStateRootLeave();
}

std::uint64_t compareWords()
{
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::IndexedBuffer, kDevice, 0));
    OwnedStateRootLeave();
    return SnapshotOwnedStateCounts().mismatchedWords;
}

void nestScopes(int depth)
{
    const OwnedWriteScope scope(OwnedSite::Clear, kDevice, 0, kOwnedAllCells);
    if (depth)
        nestScopes(depth - 1);
}

} // namespace

TEST_CASE("owned cells claim distinct bytes and leave the known gap out", "[ctest][owned-state][timeout-60]")
{
    std::array<std::uint8_t, kShadowBytes> claims{};
    std::size_t                            total = 0;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        const auto def = OwnedCellDefOf(cell);
        for (unsigned i = 0; i < def.count; ++i)
            for (std::size_t at = def.ranges[i].begin; at < std::size_t(def.ranges[i].begin) + def.ranges[i].size; ++at)
            {
                ++claims[at];
                ++total;
            }
    }
    for (const auto claim : claims)
        REQUIRE(claim <= 1);
    REQUIRE(total == kOwnedPackedBytes);
    REQUIRE(kOwnedRuns.bytes == kOwnedPackedBytes);
    REQUIRE(kOwnedRuns.overlaps == 0);
    REQUIRE(claims[kOwnedGapOffset] == 0);
    REQUIRE_FALSE(OwnedWordOwned(kOwnedGapOffset));
    REQUIRE(OwnedWordOwned(0x2894));
    REQUIRE(OwnedWordOwned(0x289C));
}

TEST_CASE("a snapshot compares clean and a changed word is counted once per word", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(1);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    REQUIRE(state.Valid());
    REQUIRE(state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0x82000000, 1).mismatchedWords == 0);

    shadow[0x3168] ^= 0x01;
    shadow[0x3169] ^= 0x01;
    const auto result = state.Compare(OwnedDrawKind::IndexedUp, shadow.data(), 0x82001234, 1);
    REQUIRE(result.mismatchedWords == 1);
    REQUIRE(result.eventCount == 1);
    REQUIRE(result.events[0].offset == 0x3168);
    REQUIRE(result.events[0].site == OwnedSite::Snapshot);
    REQUIRE(result.events[0].caller == 0x82001234);

    const auto counts = state.Counts();
    REQUIRE(counts.compares == 2);
    REQUIRE(counts.comparesByKind[static_cast<std::size_t>(OwnedDrawKind::IndexedUp)] == 1);
    REQUIRE(counts.mismatchedCompares == 1);
    REQUIRE(counts.mismatchByGroup[static_cast<std::size_t>(OwnedGroup::Viewport)] == 1);

    // The word was resynchronised, under its own site: the same shadow now compares clean.
    REQUIRE(state.LastSiteAt(0x3168) == OwnedSite::Resync);
    REQUIRE(state.Compare(OwnedDrawKind::IndexedUp, shadow.data(), 0x82001234, 1).mismatchedWords == 0);
}

TEST_CASE("a refresh of one word does not hide a mismatch of its neighbour", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(2);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);

    shadow[0x3100] ^= 0xFF; // stage 0: written by the hooked setter
    shadow[0x3104] ^= 0x10; // stage 1: written by a path nobody hooked
    state.Refresh(shadow.data(), stage(0), OwnedSite::SetTexture, 1);
    REQUIRE(state.LastSiteAt(0x3100) == OwnedSite::SetTexture);
    REQUIRE(state.LastSiteAt(0x3104) == OwnedSite::Snapshot);

    const auto result = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(result.mismatchedWords == 1);
    REQUIRE(result.events[0].offset == 0x3104);
    REQUIRE(result.events[0].site == OwnedSite::Snapshot);

    // The word-range refresh takes the same single word.
    shadow[0x3108] ^= 0x01;
    shadow[0x310C] ^= 0x01;
    state.RefreshRange(shadow.data(), 0x3108, 4, OwnedSite::SetTexture, 1);
    const auto second = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(second.mismatchedWords == 1);
    REQUIRE(second.events[0].offset == 0x310C);
}

TEST_CASE("a scope takes declared changes only and counts a change outside them", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(3);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);

    shadow[0x30A0] ^= 0x01; // a target word written earlier by an unhooked path
    const auto      entry    = entryOf(shadow);
    const OwnedMask declared = OwnedCellBit(kCellTargets) | kOwnedRegisterCells;
    shadow[0x3098] ^= 0x01; // the call writes one target slot
    shadow[0x2884] ^= 0x01; // and one register
    shadow[0x3168] ^= 0x01; // and something outside the declared cells
    const auto result = state.RefreshChanged(shadow.data(), entry.data(), declared, OwnedSite::SetRenderTarget, 1);
    REQUIRE(result.words == 1);
    REQUIRE(result.eventCount == 1);
    REQUIRE(result.events[0].offset == 0x3168);
    REQUIRE(result.events[0].site == OwnedSite::SetRenderTarget);
    REQUIRE(state.Counts().scopeForeignChanges == 1);
    REQUIRE(state.ForeignTop(4).size() == 1);
    REQUIRE(state.LastSiteAt(0x3098) == OwnedSite::SetRenderTarget);
    REQUIRE(state.LastSiteAt(0x2884) == OwnedSite::SetRenderTarget);

    // The foreign word and the earlier missed write both still count at the next compare.
    const auto compare = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(compare.mismatchedWords == 2);
    REQUIRE(compare.events[0].offset == 0x30A0);
    REQUIRE(compare.events[1].offset == 0x3168);
}

TEST_CASE("a reset that changed nothing takes nothing", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(4);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    shadow[0x3104] ^= 0x01; // a missed write before the reset
    const auto entry  = entryOf(shadow);
    const auto result = state.RefreshChanged(shadow.data(), entry.data(), kOwnedAllCells, OwnedSite::DeviceReset, 1);
    REQUIRE(result.words == 0);
    REQUIRE(state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1).mismatchedWords == 1);
}

TEST_CASE("an outer scope keeps the inner writer's site", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(5);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    const auto outerEntry = entryOf(shadow);
    shadow[0x2884] ^= 0x01;
    shadow[0x3168] ^= 0x01;
    // The inner hooked setter ran inside the outer call and took the register.
    state.RefreshChanged(shadow.data(), outerEntry.data(), kOwnedRegisterCells, OwnedSite::RenderState, 1);
    REQUIRE(state.LastSiteAt(0x2884) == OwnedSite::RenderState);
    // The outer call declares everything: it takes the viewport and leaves the register site alone.
    state.RefreshChanged(shadow.data(), outerEntry.data(), kOwnedAllCells, OwnedSite::Clear, 1);
    REQUIRE(state.LastSiteAt(0x2884) == OwnedSite::RenderState);
    REQUIRE(state.LastSiteAt(0x3168) == OwnedSite::Clear);
}

TEST_CASE("an outer scope does not replace the site of another byte of the same word", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(8);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    const auto outerEntry = entryOf(shadow);
    shadow[0x30F0] ^= 0x01; // stream 0 stride
    state.RefreshChanged(shadow.data(), outerEntry.data(), OwnedCellBit(kCellStream), OwnedSite::SetStreamSource, 1);
    shadow[0x30F1] ^= 0x01; // stream 1 stride, the same word
    state.RefreshChanged(shadow.data(), outerEntry.data(), kOwnedAllCells, OwnedSite::Clear, 1);
    REQUIRE(state.LastSiteAt(0x30F0) == OwnedSite::SetStreamSource);
    REQUIRE(state.LastSiteAt(0x30F1) == OwnedSite::Clear);
}

TEST_CASE("interleaved foreign stream changes count the shared stride word once", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(9);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    const auto entry = entryOf(shadow);
    shadow[0x30F0] ^= 0x01; // stream 0 stride
    shadow[0x30B0] ^= 0x01; // stream 1 pointer
    shadow[0x30F1] ^= 0x01; // stream 1 stride, the word of stream 0's
    const auto result = state.RefreshChanged(shadow.data(), entry.data(), kOwnedRegisterCells, OwnedSite::Clear, 1);
    REQUIRE(result.words == 2);
    REQUIRE(state.Counts().scopeForeignChanges == 2);
}

TEST_CASE("stream stride bytes that share a word count once", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(6);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    shadow[0x30F0] ^= 0x01;
    shadow[0x30F1] ^= 0x01;
    const auto result = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(result.mismatchedWords == 1);
    const auto counts = state.Counts();
    REQUIRE(counts.mismatchedWords == 1);
    REQUIRE(counts.mismatchByGroup[static_cast<std::size_t>(OwnedGroup::Stream)] == 1);
}

TEST_CASE("pairs are counted by offset and site and a log slot is taken only when emitted", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(7);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);

    // Five words differ at once: four events fit, the fifth keeps its log slot for later.
    for (unsigned i = 0; i < 5; ++i)
        shadow[0x3100 + 4 * i] ^= 0x01;
    const auto first = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(first.mismatchedWords == 5);
    REQUIRE(first.eventCount == kOwnedMaxEvents);
    shadow[0x3110] ^= 0x01;
    const auto second = state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    REQUIRE(second.mismatchedWords == 1);
    REQUIRE(second.eventCount == 1);
    REQUIRE(second.events[0].offset == 0x3110);
    REQUIRE(second.events[0].site == OwnedSite::Resync);

    // The same offset under three sites is three pairs: snapshot, resync and a setter.
    shadow[0x3104] ^= 0x01;
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    state.Refresh(shadow.data(), stage(1), OwnedSite::SetTexture, 1);
    shadow[0x3104] ^= 0x01;
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    std::size_t pairsAt3104 = 0;
    for (const auto& top : state.Top(32))
        if (top.offset == 0x3104)
            ++pairsAt3104;
    REQUIRE(pairsAt3104 == 3);
}

TEST_CASE("the known-gap word is tallied and never a mismatch", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(8);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    shadow[kOwnedGapOffset] ^= 0x01;
    REQUIRE(state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1).mismatchedWords == 0);
    REQUIRE(state.Counts().gapChanges == 1);
    REQUIRE(state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1).mismatchedWords == 0);
    REQUIRE(state.Counts().gapChanges == 1);
}

TEST_CASE("an invalidated copy is taken again by the next snapshot", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(9);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    state.Invalidate(OwnedSite::DeviceRelease, 1);
    REQUIRE_FALSE(state.Valid());
    shadow = pattern(10);
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    REQUIRE(state.Valid());
    REQUIRE(state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1).mismatchedWords == 0);
}

TEST_CASE("refreshes and compares from other threads are counted", "[ctest][owned-state][timeout-60]")
{
    auto       shadow = pattern(11);
    OwnedState state;
    state.Snapshot(kDevice, shadow.data(), OwnedSite::Snapshot, 1);
    state.Refresh(shadow.data(), OwnedCellBit(kCellTargets), OwnedSite::SetRenderTarget, 2);
    state.Refresh(shadow.data(), OwnedCellBit(kCellTargets), OwnedSite::SetRenderTarget, 2);
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 1);
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 2);
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 2);
    state.Compare(OwnedDrawKind::IndexedBuffer, shadow.data(), 0, 3);
    const auto counts = state.Counts();
    REQUIRE(counts.threads == 3);
    REQUIRE(counts.compareThread == 1);
    REQUIRE(counts.refreshes == 3);
    REQUIRE(counts.crossThreadRefreshes == 2);
    REQUIRE(counts.crossThreadCompares == 3);
}

TEST_CASE("paths are counted", "[ctest][owned-state][timeout-60]")
{
    OwnedState state;
    state.NotePath(OwnedPath::ClearConsumed);
    state.NotePath(OwnedPath::ClearConsumed);
    state.NotePath(OwnedPath::ClearOriginal);
    REQUIRE(state.Counts().paths[static_cast<std::size_t>(OwnedPath::ClearConsumed)] == 2);
    REQUIRE(state.Counts().paths[static_cast<std::size_t>(OwnedPath::ClearOriginal)] == 1);
}

TEST_CASE("a compare that meets another thread's open write scope is dropped and counted", "[ctest][owned-state][timeout-60]")
{
    startProcess(12);
    auto counts = SnapshotOwnedStateCounts();
    REQUIRE(counts.compares == 1);
    REQUIRE(counts.overlapCompares == 0);

    std::atomic<bool> open{ false }, release{ false };
    std::thread       writer(
        [&]
        {
            const auto token = OwnedStateScopeEnter();
            (void)token;
            open.store(true);
            while (!release.load())
                std::this_thread::yield();
            OwnedStateScopeLeave();
        });
    while (!open.load())
        std::this_thread::yield();

    fakeDevice[0x3100] ^= 0x01; // a write the open scope would refresh
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::IndexedBuffer, kDevice, 0x82000000));
    OwnedStateRootLeave();
    counts = SnapshotOwnedStateCounts();
    REQUIRE(counts.compares == 1);
    REQUIRE(counts.overlapCompares == 1);
    REQUIRE(counts.mismatchedWords == 0);

    release.store(true);
    writer.join();
    // Nothing is open now: the same compare counts and sees the word.
    REQUIRE(compareWords() == 1);
    REQUIRE(SnapshotOwnedStateCounts().compares == 2);

    // A scope of this thread is not an overlap, and a nested root does not compare again.
    const auto token = OwnedStateScopeEnter();
    REQUIRE_FALSE(OwnedStateScopeOverlapped(token));
    OwnedStateScopeLeave();
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::IndexedBuffer, kDevice, 0));
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::Lowerer, kDevice, 0));
    OwnedStateRootLeave();
    OwnedStateRootLeave();
    REQUIRE(SnapshotOwnedStateCounts().compares == 3);

    SetOwnedStateCompare(false, nullptr);
    OwnedStateResetForTest();
}

TEST_CASE("a thread that ends inside a scope does not poison later compares", "[ctest][owned-state][timeout-60]")
{
    startProcess(13);
    std::thread leaver(
        []
        {
            const auto token = OwnedStateScopeEnter(); // the scope destructor never runs, as after ExitThread
            (void)token;
        });
    leaver.join();
    REQUIRE(SnapshotOwnedStateCounts().overlapCompares == 0);
    REQUIRE(OwnedStateRootEnter(OwnedDrawKind::IndexedBuffer, kDevice, 0));
    OwnedStateRootLeave();
    const auto counts = SnapshotOwnedStateCounts();
    REQUIRE(counts.compares == 2);
    REQUIRE(counts.overlapCompares == 0);
    SetOwnedStateCompare(false, nullptr);
    OwnedStateResetForTest();
}

TEST_CASE("a host store refreshes its word only after it succeeded", "[ctest][owned-state][timeout-60]")
{
    startProcess(14);
    // A store that failed changed nothing the copy may take: the earlier missed write still counts.
    fakeDevice[0x2920] ^= 0x01;
    REQUIRE_FALSE(OwnedStoreWord(true, kDevice, kDevice + 0x2920, OwnedSite::ReplayDirtyStores, []
                                 {
                                     return false;
                                 }));
    REQUIRE(compareWords() == 1);

    // A store that succeeded is read back.
    REQUIRE(OwnedStoreWord(true, kDevice, kDevice + 0x2924, OwnedSite::ReplayDirtyStores, []
                           {
                               fakeDevice[0x2924] ^= 0x01;
                               return true;
                           }));
    REQUIRE(compareWords() == 1);
    const auto counts = SnapshotOwnedStateCounts();
    REQUIRE(counts.refreshBySite[static_cast<std::size_t>(OwnedSite::ReplayDirtyStores)] == 1);

    // With the option off the store runs and nothing is read.
    REQUIRE(OwnedStoreWord(false, kDevice, kDevice + 0x2928, OwnedSite::ReplayDirtyStores, []
                           {
                               return true;
                           }));
    REQUIRE(SnapshotOwnedStateCounts().refreshBySite[static_cast<std::size_t>(OwnedSite::ReplayDirtyStores)] == 1);
    SetOwnedStateCompare(false, nullptr);
    OwnedStateResetForTest();
}

TEST_CASE("a scope whose call unwinds by an exception refreshes nothing", "[ctest][owned-state][timeout-60]")
{
    startProcess(15);
    try
    {
        const OwnedWriteScope scope(OwnedSite::SetTexture, kDevice, stage(0), 0);
        fakeDevice[0x3100] ^= 0x01; // the word a prior missed write left different
        throw 1;
    }
    catch (int)
    {
    }
    REQUIRE(SnapshotOwnedStateCounts().refreshBySite[static_cast<std::size_t>(OwnedSite::SetTexture)] == 0);
    REQUIRE(compareWords() == 1);

    {
        const OwnedWriteScope scope(OwnedSite::SetTexture, kDevice, stage(1), 0);
        fakeDevice[0x3104] ^= 0x01;
    }
    REQUIRE(SnapshotOwnedStateCounts().refreshBySite[static_cast<std::size_t>(OwnedSite::SetTexture)] == 1);
    REQUIRE(compareWords() == 1);
    SetOwnedStateCompare(false, nullptr);
    OwnedStateResetForTest();
}

TEST_CASE("a scope that finds no room in the entry arena is counted", "[ctest][owned-state][timeout-60]")
{
    startProcess(16);
    nestScopes(static_cast<int>(kOwnedArenaBytes / kOwnedPackedBytes) + 3);
    REQUIRE(SnapshotOwnedStateCounts().scopeArenaExhausted >= 3);
    REQUIRE(ownedEntryArena.top == 0);
    SetOwnedStateCompare(false, nullptr);
    OwnedStateResetForTest();
}

TEST_CASE("writer table names the hooked setters and their written words", "[ctest][owned-state][timeout-60]")
{
    constexpr auto texture = FindOwnedWriter(0x8269AF10);
    static_assert(texture.has_value());
    REQUIRE(texture->site == OwnedSite::SetTexture);
    REQUIRE(texture->dynamic == OwnedDynamic::TextureStage);
    constexpr auto target = FindOwnedWriter(0x82690B08);
    static_assert(target.has_value());
    REQUIRE(target->full == 0);
    REQUIRE((target->diff & OwnedCellBit(kCellTargets)) != 0);
    REQUIRE((target->diff & OwnedCellBit(kCellViewport)) == 0);
    constexpr auto clear = FindOwnedWriter(0x826A2970);
    constexpr auto inner = FindOwnedWriter(0x826A2A98);
    static_assert(clear.has_value() && inner.has_value());
    REQUIRE(clear->site != inner->site);
    constexpr auto reset = FindOwnedWriter(0x8268CE90);
    static_assert(reset.has_value());
    REQUIRE(reset->kind == OwnedWriterKind::Scope);
    REQUIRE(reset->full == 0);
    REQUIRE(reset->diff == kOwnedAllCells);
    constexpr auto unrelated = FindOwnedWriter(0x82000000);
    static_assert(!unrelated.has_value());
}
