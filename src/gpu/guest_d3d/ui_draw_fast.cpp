#include "ui_draw_fast.h"

#include "indexed_buffer_draw_inputs.h"
#include "native_draw_dispatch.h"
#include "native_draw_hit.h"
#include "native_draw_profile.h"
#include "scene_draw_adapter.h"
#include "shadow_reads.h"
#include "solid_draw_adapter.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include <rex/hash.h>

namespace rerevved::gpu::guest_d3d
{
namespace
{

constexpr std::size_t kStateBytes = 0x3500;
// Unmirrored reads are compared in full on every hit. A larger read that no mirror stamps leaves the draw to
// the families.
constexpr std::size_t kMaxReadBytes = 16 * 1024;
// A new shape that would pass kMaxShapes or kMaxEntries empties the table; a new way that would pass
// kMaxEntries replaces its shape's last way instead.
constexpr std::size_t kMaxShapes = 1024, kMaxEntries = 2048, kMaxSeen = 16384, kMaxPatience = 64;

constexpr std::uint8_t kSeenUi = 1, kSeenOther = 2;

constexpr std::size_t kConstantBegin = 0x780, kConstantEnd = 0x2580, kPlaneBegin = 0x2820, kPlaneEnd = 0x2830;

std::vector<std::uint8_t> constantBytes(std::span<const std::uint8_t> shadow)
{
    std::vector<std::uint8_t> bytes(shadow.begin() + kConstantBegin, shadow.begin() + kConstantEnd);
    bytes.insert(bytes.end(), shadow.begin() + kPlaneBegin, shadow.begin() + kPlaneEnd);
    return bytes;
}

bool constantsEqual(const std::vector<std::uint8_t>& held, std::span<const std::uint8_t> shadow) noexcept
{
    return std::memcmp(held.data(), shadow.data() + kConstantBegin, kConstantEnd - kConstantBegin) == 0 &&
           std::memcmp(held.data() + (kConstantEnd - kConstantBegin), shadow.data() + kPlaneBegin, kPlaneEnd - kPlaneBegin) == 0;
}

struct ReadGroup
{
    std::uint64_t address = 0, size = 0;
    std::uint32_t first = 0, count = 0;
};

constexpr unsigned kGroupBlockShift = 12;

bool inOneBlock(const GuestReadJournal::Read& read) noexcept
{
    return !read.physical && read.size && (read.address >> kGroupBlockShift) == ((read.address + read.size - 1) >> kGroupBlockShift);
}

// Only virtual reads inside the same 4 KiB block share a group: the pages a span touches are then the pages
// its reads touch, whatever the page size.
void groupReads(const GuestReadJournal& journal, std::vector<ReadGroup>& groups, std::vector<std::uint32_t>& members)
{
    const auto&       reads = journal.reads;
    std::vector<bool> taken(reads.size());
    for (std::size_t i = 0; i < reads.size(); ++i)
    {
        if (taken[i])
            continue;
        ReadGroup group{ reads[i].address, reads[i].size, static_cast<std::uint32_t>(members.size()), 1 };
        members.push_back(static_cast<std::uint32_t>(i));
        if (inOneBlock(reads[i]))
        {
            auto low = reads[i].address, high = reads[i].address + reads[i].size;
            for (std::size_t j = i + 1; j < reads.size(); ++j)
                if (!taken[j] && inOneBlock(reads[j]) && reads[j].address >> kGroupBlockShift == reads[i].address >> kGroupBlockShift)
                {
                    taken[j] = true;
                    members.push_back(static_cast<std::uint32_t>(j));
                    ++group.count;
                    low  = std::min(low, reads[j].address);
                    high = std::max(high, reads[j].address + reads[j].size);
                }
            group.address = low;
            group.size    = high - low;
        }
        groups.push_back(group);
    }
}

bool readHolds(std::span<const std::uint8_t> bytes, const GuestReadJournal::Read& read)
{
    if (bytes.size() != read.size)
        return false;
    if (read.compared.empty())
        return std::ranges::equal(bytes, read.bytes);
    return std::ranges::all_of(read.compared, [&](const auto& range)
                               {
                                   return std::equal(bytes.begin() + range.first, bytes.begin() + range.second, read.bytes.begin() + range.first);
                               });
}

// A span that cannot be viewed gives each read its own view, so no read passes that would not have, nor fails
// that would have passed. `views` counts the views asked.
bool groupedCurrent(const GuestReadJournal& journal, std::span<const ReadGroup> groups, std::span<const std::uint32_t> members, const GuestMemoryView& view, std::size_t& views)
{
    for (const auto& group : groups)
    {
        const auto in = members.subspan(group.first, group.count);
        if (in.size() > 1)
        {
            ++views;
            const auto span = view(group.address, group.size, false);
            if (span.size() == group.size)
            {
                for (const auto index : in)
                {
                    const auto& read = journal.reads[index];
                    if (!readHolds(span.subspan(read.address - group.address, read.size), read))
                        return false;
                }
                continue;
            }
        }
        for (const auto index : in)
        {
            const auto& read = journal.reads[index];
            ++views;
            if (!readHolds(view(read.address, read.size, read.physical), read))
                return false;
        }
    }
    return true;
}

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

bool uiShape(const NativeDrawSubmission& submission) noexcept
{
    return (submission.hook == NativeDrawHook::IndexedUp || submission.hook == NativeDrawHook::NonindexedUp) && !submission.deferral;
}

using Key = std::array<std::uint32_t, 11>;

Key keyOf(const NativeDrawSubmission& s) noexcept
{
    Key key{ std::uint32_t(s.hook), s.caller, s.stack };
    std::ranges::copy(s.arguments, key.begin() + 3);
    return key;
}

std::uint64_t hashOf(const Key& key) noexcept
{
    return XXH3_64bits(key.data(), sizeof(key));
}

struct Recorder
{
    GuestReadJournal                journal;
    std::vector<GuestResourceStamp> stamps;
    // Mirror queries that found nothing: a hit asks again and misses if the range has since been mirrored.
    std::vector<GuestResourceRead>         unmirrored;
    bool                                   unsound = false;
    std::shared_ptr<const UiStateRederive> rederive;
};

Recorder*& activeRecorder() noexcept
{
    thread_local Recorder* recorder = nullptr;
    return recorder;
}

std::mutex                     liveMutex;
std::weak_ptr<UiDrawFastTable> liveTable;

struct PendingPatch
{
    Key                    key{};
    std::size_t            claimer = 0;
    NativeDrawReplayRecipe draw;
    std::string            detail;
};

thread_local std::optional<PendingPatch> pendingPatch;

struct SplitCounters
{
    std::atomic<std::uint64_t> staged{ 0 }, verify{ 0 }, armed{ 0 }, mode{ 0 }, failed{ 0 }, compared{ 0 }, mismatched{ 0 }, checkFailed{ 0 }, words{ 0 }, wordMismatched{ 0 };
};

SplitCounters splitCounters;

void countSplit(std::atomic<std::uint64_t>& counter) noexcept
{
    counter.fetch_add(1, std::memory_order_relaxed);
}

bool stageSplitHit(const std::shared_ptr<const HitPlan>& plan, std::span<const std::uint8_t> shadow) noexcept
{
    try
    {
        auto& hit = StageNativeDrawHit();
        CaptureHit(plan, shadow, {}, hit.block);
        hit.delta = nullptr;
        PublishNativeDrawHit();
        detail::uiHitStaged = true;
        return true;
    }
    catch (...)
    {
        DiscardNativeDrawHit();
        countSplit(splitCounters.failed);
        return false;
    }
}

} // namespace

bool UiDrawRecording() noexcept
{
    return activeRecorder() != nullptr;
}

void OfferUiStateRederive(std::shared_ptr<const UiStateRederive> rederive) noexcept
{
    if (auto* recorder = activeRecorder())
        recorder->rederive = std::move(rederive);
}

struct UiHitCheck
{
    HitBlock               block;
    Key                    key{};
    NativeDrawReplayRecipe served;
    std::string            servedDetail;

    void Run() noexcept
    {
        enum class Outcome
        {
            Same,
            Differ,
            Failed,
        } outcome = Outcome::Failed;
        try
        {
            if (const auto perturb = detail::uiHitSplitPerturb.load(std::memory_order_relaxed); perturb == 2)
                throw std::runtime_error("ui hit check test throw");
            else if (perturb == 1)
                served.vertexConstants.at(1) ^= 0x5A;
            if (detail::uiHitSplitDirect.load(std::memory_order_relaxed))
            {
                std::shared_ptr<const NativeDrawReplayAdmission> admitted, inlined;
                std::shared_ptr<const NativeDrawReplayRecipe>    refused;
                std::string                                      admitDetail, error;
                bool                                             leaned = false;
                const bool                                       ok     = AdmitHitLean(block, admitDetail, nullptr, admitted, refused, error, leaned);
                if (ok && (admitted || refused))
                {
                    const auto& made       = admitted ? admitted->Recipe() : *refused;
                    const bool  sameRecipe = !NativeRecipeDifference(made, served);
                    static_cast<void>(TryAdmitNativeDrawReplayRecipe(served, inlined, error));
                    outcome = admitDetail == servedDetail && sameRecipe && bool(admitted) == bool(inlined) &&
                                      (!admitted || !NativeDrawReplayAdmissionDifference(*admitted, *inlined))
                                  ? Outcome::Same
                                  : Outcome::Differ;
                }
            }
            else
            {
                NativeDrawReplayRecipe split;
                std::string            splitDetail;
                FinishHit(block, split, splitDetail);
                outcome = splitDetail == servedDetail && !NativeRecipeDifference(split, served) ? Outcome::Same : Outcome::Differ;
            }
        }
        catch (...)
        {
            outcome = Outcome::Failed;
        }
        countSplit(splitCounters.compared);
        if (outcome == Outcome::Differ)
            countSplit(splitCounters.mismatched);
        else if (outcome == Outcome::Failed)
            countSplit(splitCounters.checkFailed);
    }
};

namespace
{

thread_local std::shared_ptr<UiHitCheck> pendingCheck;

void captureCheck(const std::shared_ptr<const HitPlan>& plan, std::span<const std::uint8_t> shadow, const NativeDrawSubmission& submission) noexcept
{
    try
    {
        auto check = std::make_shared<UiHitCheck>();
        CaptureHit(plan, shadow, {}, check->block);
        check->key   = keyOf(submission);
        pendingCheck = std::move(check);
    }
    catch (...)
    {
        pendingCheck.reset();
        countSplit(splitCounters.failed);
    }
}

bool splitLookup(UiHitSplitMode mode, const std::shared_ptr<const HitPlan>& plan, std::span<const std::uint8_t> shadow, bool verifying, bool armed, const NativeDrawSubmission& submission) noexcept
{
    if (mode == UiHitSplitMode::Compare)
    {
        if (!armed && plan)
            captureCheck(plan, shadow, submission);
        return false;
    }
    if (verifying)
        countSplit(splitCounters.verify);
    else if (armed)
        countSplit(splitCounters.armed);
    else if (CurrentNativeDrawHitMode() != NativeDrawHitMode::On)
        countSplit(splitCounters.mode);
    else if (!plan)
        countSplit(splitCounters.failed);
    else if (stageSplitHit(plan, shadow))
        return true;
    DrainNativeDrawHits();
    return false;
}

} // namespace

void DropUiHitCheck() noexcept
{
    pendingCheck.reset();
}

std::shared_ptr<UiHitCheck> TakeUiHitCheck(const NativeDrawSubmission& submission) noexcept
{
    auto check = std::move(pendingCheck);
    if (check && check->key != keyOf(submission))
        check.reset();
    return check;
}

const HitBlock& UiHitCheckBlock(const UiHitCheck& check) noexcept
{
    return check.block;
}

void PostUiHitCheck(std::shared_ptr<UiHitCheck> check, const NativeDrawReplayRecipe& served, const std::string& detail) noexcept
{
    if (!check)
        return;
    bool posted = false;
    try
    {
        check->served       = served;
        check->servedDetail = detail;
        posted              = PostNativeDrawCheck(std::function<void()>([check]
                                                                        {
                                                               check->Run();
                                                                        }));
    }
    catch (...)
    {
        countSplit(splitCounters.checkFailed);
        return;
    }
    if (!posted)
        check->Run();
}

void NoteUiHitCapture(bool handedOff) noexcept
{
    detail::uiHitStaged = false;
    countSplit(handedOff ? splitCounters.staged : splitCounters.failed);
}

void NoteUiHitWordCheck(bool same) noexcept
{
    countSplit(splitCounters.words);
    if (!same)
        countSplit(splitCounters.wordMismatched);
}

UiHitSplitCounts TakeUiHitSplitCounts() noexcept
{
    const auto take = [](std::atomic<std::uint64_t>& counter)
    {
        return counter.exchange(0, std::memory_order_relaxed);
    };
    auto& c = splitCounters;
    return { take(c.staged), take(c.verify), take(c.armed), take(c.mode), take(c.failed), take(c.compared), take(c.mismatched), take(c.checkFailed), take(c.words), take(c.wordMismatched) };
}

std::string FormatUiHitSplitCounts(const UiHitSplitCounts& counts)
{
    return std::format(" ui_split_staged={} ui_split_inline={}/{}/{}/{} ui_split_compared={} ui_split_mismatch={} ui_split_check_failed={} ui_split_words={} ui_split_word_mismatch={}", counts.staged, counts.verify, counts.armed, counts.mode, counts.failed, counts.compared, counts.mismatched, counts.checkFailed, counts.words, counts.wordMismatched);
}

ShadowReadSet UiDrawShadowReads(std::uint32_t textureMask)
{
    auto set = UiDrawShadowReads();
    for (std::size_t slot = 0; slot < 16; ++slot)
        if (textureMask >> slot & 1U)
            set.MarkBytes(0x480 + slot * 24, 24);
    return set;
}

const ShadowReadSet& UiDrawShadowReads()
{
    static const ShadowReadSet reads = []
    {
        ShadowReadSet set;
        MarkGuestDrawRegisterReads(set, kFoldedShadowWords);
        for (const std::size_t offset : { 0x3198, 0x3194, 0x2E2C, 0x3094, 0x2ABC, 0x1780 })
            set.MarkWord(offset);
        set.MarkBytes(0x3168, 24);
        return set;
    }();
    return reads;
}

struct UiDrawFastTable::Impl
{
    struct Entry
    {
        std::size_t               claimer = 0;
        std::string               detail;
        NativeDrawReplayRecipe    recipe;
        ShadowWords               words;
        std::vector<std::uint8_t> constants;
        // The recipe's vertex and pixel constant files when `splitFiles`: they are not in `recipe`, so a hit copies
        // them once, from here, or writes them fresh from the shadow, and never both.
        std::vector<std::uint8_t>                        vertexFile, pixelFile;
        bool                                             splitFiles = false;
        std::shared_ptr<const NativeDrawReplayAdmission> admitted;
        std::vector<std::uint8_t>                        admittedConstants;
        GuestReadJournal                                 journal;
        std::vector<ReadGroup>                           groups;
        std::vector<std::uint32_t>                       members;
        std::vector<GuestResourceStamp>                  stamps;
        std::vector<GuestResourceRead>                   unmirrored;
        bool                                             everHit = false;
        std::shared_ptr<const HitPlan>                   plan;
        std::shared_ptr<const UiStateRederive>           rederive;
        ShadowWords                                      fixed;
    };

    struct Shape
    {
        Key                                 key{};
        std::vector<std::unique_ptr<Entry>> ways;
        unsigned                            strikes = 0, patience = 1;
    };

    explicit Impl(const ReadMemory& source)
    : base(source)
    {
    }

    ReadMemory                                                             base;
    mutable std::mutex                                                     mutex;
    std::unordered_map<std::uint64_t, std::vector<std::unique_ptr<Shape>>> entries;
    std::unordered_map<std::uint64_t, std::uint8_t>                        seen;
    std::size_t                                                            entryCount = 0, shapeCount = 0;
    std::vector<std::uint64_t>                                             composition;
    bool                                                                   bound       = false;
    std::uint64_t                                                          sinceVerify = 0;
    UiDrawFastCounters                                                     counters;
    std::unordered_map<std::uint64_t, UiDrawFastCounters::Caller>          callers;
    std::vector<std::uint64_t>                                             wordDiff;
    std::vector<std::uint8_t>                                              taken;
    std::vector<std::uint8_t>                                              patchState;

    static std::unique_ptr<Entry> Derived(const Entry& source, const NativeDrawReplayRecipe& draw, const std::string& detail, std::span<const std::uint8_t> state)
    {
        auto entry     = std::make_unique<Entry>();
        entry->claimer = source.claimer;
        entry->detail  = detail;
        entry->recipe  = draw;
        entry->words   = ShadowWords::Capture(UiDrawShadowReads(draw.textureMask), state);
        auto refreshed = entry->recipe;
        RefreshNativeRecipeConstants(state, refreshed);
        if (NativeRecipeDifference(refreshed, entry->recipe))
            return nullptr;
        entry->constants = constantBytes(state);
        auto& recipe     = entry->recipe;
        if (recipe.vertexConstants.size() == kNativeConstantFileBytes && recipe.pixelConstants.size() == kNativeConstantFileBytes)
        {
            entry->vertexFile = std::move(recipe.vertexConstants);
            entry->pixelFile  = std::move(recipe.pixelConstants);
            recipe.vertexConstants.clear();
            recipe.pixelConstants.clear();
            entry->splitFiles = true;
        }
        entry->journal    = source.journal;
        entry->groups     = source.groups;
        entry->members    = source.members;
        entry->stamps     = source.stamps;
        entry->unmirrored = source.unmirrored;
        entry->rederive   = source.rederive;
        entry->fixed      = source.fixed;
        if (UiHitSplitReported())
        {
            auto plan    = std::make_shared<HitPlan>();
            plan->native = std::make_shared<const NativeDrawReplayRecipe>(entry->recipe);
            plan->detail = entry->detail;
            entry->plan  = std::move(plan);
        }
        return entry;
    }

    UiDrawFastCounters::Caller* Caller(const NativeDrawSubmission& submission)
    {
        const auto id    = std::uint64_t(submission.hook) << 32 | submission.caller;
        auto       found = callers.find(id);
        if (found == callers.end())
        {
            if (callers.size() >= 128)
                return nullptr;
            found = callers.emplace(id, UiDrawFastCounters::Caller{ NativeDrawHookName(submission.hook), submission.caller, 0, 0 }).first;
        }
        return &found->second;
    }

    Shape* Find(std::uint64_t hash, const Key& key) const
    {
        const auto bucket = entries.find(hash);
        if (bucket == entries.end())
            return nullptr;
        for (const auto& shape : bucket->second)
            if (shape->key == key)
                return shape.get();
        return nullptr;
    }

    void Family(std::size_t index)
    {
        if (counters.families.size() <= index)
            counters.families.resize(index + 1);
    }

    void Remember(std::uint64_t hash, std::uint8_t state)
    {
        if (seen.size() >= kMaxSeen && !seen.contains(hash))
            seen.clear();
        seen[hash] = state;
    }
};

struct UiDrawFastTable::Recording::State
{
    Recorder recorder;
    bool     replace = false;

    State()
    {
        activeRecorder() = &recorder;
    }

    ~State()
    {
        activeRecorder() = nullptr;
    }
};

UiDrawFastTable::Recording::Recording() noexcept = default;
UiDrawFastTable::Recording::~Recording()         = default;

UiDrawFastTable::Recording::operator bool() const noexcept
{
    return bool(state);
}

UiDrawFastTable::UiDrawFastTable(const ReadMemory& base)
: impl(std::make_unique<Impl>(base))
{
}

UiDrawFastTable::~UiDrawFastTable() = default;

ReadMemory UiDrawFastTable::Read() const
{
    ReadMemory wrapped                     = impl->base;
    static_cast<GuestMemoryRead&>(wrapped) = [inner = static_cast<const GuestMemoryRead&>(impl->base)](std::uint64_t address, std::uint64_t size, bool physical)
    {
        auto bytes = inner(address, size, physical);
        if (auto* recorder = activeRecorder())
        {
            if (bytes.size() > kMaxReadBytes)
                recorder->unsound = true;
            else
                recorder->journal.reads.push_back({ address, size, physical, std::vector<std::uint8_t>(bytes.begin(), bytes.end()) });
        }
        return bytes;
    };
    // A view the families' memos check against returns nothing while a draw is recorded, so
    // every read they depend on goes through the reader above.
    if (impl->base.view)
        wrapped.view = [inner = impl->base.view](std::uint64_t address, std::uint64_t size, bool physical)
        {
            return activeRecorder() ? std::span<const std::uint8_t>{} : inner(address, size, physical);
        };
    if (impl->base.mirroredResource)
        wrapped.mirroredResource = [inner = impl->base.mirroredResource](const GuestResourceRead& request) -> std::optional<GuestBytes>
        {
            auto* recorder = activeRecorder();
            if (!recorder)
                return inner(request);
            GuestResourceStamp stamp;
            auto               asked = request;
            auto* const        slot  = request.stamp ? request.stamp : &stamp;
            asked.stamp              = slot;
            auto bytes               = inner(asked);
            if (bytes)
            {
                if (slot->counter)
                    recorder->stamps.push_back(*slot);
                else
                    recorder->unsound = true;
            }
            else
            {
                auto missed  = request;
                missed.hint  = nullptr;
                missed.stamp = nullptr;
                recorder->unmirrored.push_back(missed);
            }
            return bytes;
        };
    if (impl->base.resolvedTexture)
        wrapped.resolvedTexture = [inner = impl->base.resolvedTexture](const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark, NativeResolvedTextureMiss& miss)
        {
            if (auto* recorder = activeRecorder())
                recorder->unsound = true;
            return inner(fetch, mark, miss);
        };
    return wrapped;
}

UiDrawFastTable::Serve UiDrawFastTable::Lookup(const NativeDrawSubmission& submission, std::size_t prefix, NativeDrawReplayRecipe& draw, std::string& detail, std::size_t& claimer, Recording& recording) const
{
    if (!prefix || !uiShape(submission) || !UiDrawFastEnabled())
        return Serve::Miss;
    const auto      key  = keyOf(submission);
    const auto      hash = hashOf(key);
    auto&           self = *impl;
    std::lock_guard lock(self.mutex);
    auto&           counters = self.counters;
    ++counters.lookups;
    auto* const caller = self.Caller(submission);
    if (caller)
        ++caller->lookups;
    auto* const shape  = self.Find(hash, key);
    const auto  served = [&](const Impl::Entry& way)
    {
        return way.claimer < prefix;
    };
    if (!shape || !std::ranges::any_of(shape->ways, [&](const auto& way)
                                       {
                                           return served(*way);
                                       }))
    {
        DrawProfileClassify(DrawProfileClass::UiNew);
        ++counters.noEntry;
        const auto found = self.seen.find(hash);
        if (found == self.seen.end())
        {
            ++counters.noEntryFirst;
            self.Remember(hash, kSeenOther);
        }
        else
        {
            ++counters.noEntryKnown;
            if (found->second == kSeenUi && self.base.view && !activeRecorder())
                recording.state = std::make_unique<Recording::State>();
        }
        return Serve::Miss;
    }
    const auto& view   = self.base.view;
    const auto  shadow = view ? view(submission.arguments[0], kStateBytes, false) : std::span<const std::uint8_t>{};
    if (shadow.size() != kStateBytes)
    {
        DrawProfileClassify(DrawProfileClass::UiOther);
        ++counters.ineligible;
        return Serve::Miss;
    }
    DrawProfileMark(DrawProfileStage::Lookup);
    enum class Failed : std::uint8_t
    {
        State,
        Reads,
        Stamp,
    };
    std::optional<Failed> farthest;
    std::size_t           hitWay = shape->ways.size(), hitViews = 0;
    const Impl::Entry*    firstServed = nullptr;
    const bool            grouped     = UiDrawFastGroupReadsEnabled();
    for (std::size_t way = 0; way < shape->ways.size() && hitWay == shape->ways.size(); ++way)
    {
        auto& candidate = *shape->ways[way];
        if (!served(candidate))
            continue;
        if (!firstServed)
            firstServed = &candidate;
        const auto fail = [&](Failed what)
        {
            farthest = farthest ? std::max(*farthest, what) : what;
        };
        const bool wordsHold = candidate.words.Matches(shadow);
        DrawProfileMark(DrawProfileStage::Words);
        if (!wordsHold)
        {
            fail(Failed::State);
            continue;
        }
        std::size_t views = 0;
        const bool  reads = grouped ? groupedCurrent(candidate.journal, candidate.groups, candidate.members, view, views) : candidate.journal.Current(view);
        if (!grouped)
            views = candidate.journal.reads.size();
        const bool stamps = reads && std::ranges::all_of(candidate.stamps, [](const GuestResourceStamp& stamp)
                                                         {
                                                             return stamp.Current();
                                                         }) &&
                            !std::ranges::any_of(candidate.unmirrored, [&](const auto& request)
                                                 {
                                                     return bool(self.base.mirroredResource(request));
                                                 });
        DrawProfileMark(DrawProfileStage::Journal);
        if (!stamps)
        {
            fail(reads ? Failed::Stamp : Failed::Reads);
            continue;
        }
        hitWay   = way;
        hitViews = views;
    }
    if (hitWay == shape->ways.size())
    {
        if (CurrentUiStatePatchMode() != UiStatePatchMode::Off) [[unlikely]]
        {
            pendingPatch.reset();
            if (*farthest == Failed::State && !uiHitSlot.armed && !activeRecorder())
            {
                const auto source = std::ranges::find_if(shape->ways, [&](const auto& way)
                                                         {
                                                             return served(*way) && way->rederive;
                                                         });
                const auto holds  = [&](const Impl::Entry& way)
                {
                    std::size_t views = 0;
                    const bool  reads = grouped ? groupedCurrent(way.journal, way.groups, way.members, view, views) : way.journal.Current(view);
                    return reads && std::ranges::all_of(way.stamps, [](const GuestResourceStamp& stamp)
                                                        {
                                                            return stamp.Current();
                                                        }) &&
                           !std::ranges::any_of(way.unmirrored, [&](const auto& request)
                                                {
                                                    return bool(self.base.mirroredResource(request));
                                                });
                };
                // The shadow is guest memory another thread may write: the fixed words are checked on the copy the rederive
                // builds from and the entry is filed from, and again on the live words after the reads.
                auto& state = self.patchState;
                if (source != shape->ways.end())
                    state.assign(shadow.begin(), shadow.end());
                if (source != shape->ways.end() && (*source)->fixed.Matches(state) && holds(**source) && (*source)->fixed.Matches(shadow))
                {
                    DrawProfileMark(DrawProfileStage::Journal);
                    const auto&            way = **source;
                    NativeDrawReplayRecipe patched;
                    std::string            patchedDetail;
                    bool                   built = false;
                    try
                    {
                        built = way.rederive->Build(state, patched, patchedDetail);
                    }
                    catch (...)
                    {
                        built = false;
                    }
                    DrawProfileMark(DrawProfileStage::Build);
                    if (!built)
                        ++counters.patchRefused;
                    else if (CurrentUiStatePatchMode() == UiStatePatchMode::Compare)
                        pendingPatch = PendingPatch{ key, way.claimer, std::move(patched), std::move(patchedDetail) };
                    else
                    {
                        DrawProfileClassify(DrawProfileClass::UiState);
                        ++counters.patchServed;
                        if (UiDrawFastClassifyEnabled())
                        {
                            self.wordDiff.resize(kShadowWords);
                            firstServed->words.CountDifferences(shadow, self.wordDiff.data());
                        }
                        const auto patchedClaimer = way.claimer;
                        if (++shape->strikes > shape->patience)
                        {
                            shape->strikes = 0;
                            if (auto entry = Impl::Derived(way, patched, patchedDetail, state))
                            {
                                if (shape->ways.size() >= kUiDrawFastWays || self.entryCount >= kMaxEntries)
                                {
                                    if (!shape->ways.back()->everHit)
                                        shape->patience = std::min<unsigned>(shape->patience * 2, kMaxPatience);
                                    shape->ways.pop_back();
                                    --self.entryCount;
                                    ++counters.replaced;
                                }
                                shape->ways.insert(shape->ways.begin(), std::move(entry));
                                ++self.entryCount;
                                ++counters.admitted;
                                ++counters.patchFiled;
                            }
                        }
                        DrawProfileMark(DrawProfileStage::File);
                        draw    = std::move(patched);
                        detail  = std::move(patchedDetail);
                        claimer = patchedClaimer;
                        if (CurrentUiHitSplitMode() == UiHitSplitMode::Split)
                            DrainNativeDrawHits();
                        if (const auto interval = UiDrawFastVerifyInterval(); interval && ++self.sinceVerify >= interval)
                        {
                            self.sinceVerify = 0;
                            return Serve::HitVerify;
                        }
                        return Serve::Patched;
                    }
                }
            }
        }
        if (++shape->strikes > shape->patience && !activeRecorder())
        {
            shape->strikes           = 0;
            recording.state          = std::make_unique<Recording::State>();
            recording.state->replace = true;
        }
        if (*farthest == Failed::State && UiDrawFastClassifyEnabled())
        {
            self.wordDiff.resize(kShadowWords);
            firstServed->words.CountDifferences(shadow, self.wordDiff.data());
        }
        switch (*farthest)
        {
            case Failed::State:
                DrawProfileClassify(DrawProfileClass::UiState);
                ++counters.state;
                break;
            case Failed::Reads:
                DrawProfileClassify(DrawProfileClass::UiReads);
                ++counters.reads;
                break;
            case Failed::Stamp:
                DrawProfileClassify(DrawProfileClass::UiStamp);
                ++counters.stamp;
                break;
        }
        return Serve::Miss;
    }
    ++counters.wayHits[hitWay];
    counters.journalReads += shape->ways[hitWay]->journal.reads.size();
    counters.journalViews += hitViews;
    if (hitWay)
        std::rotate(shape->ways.begin(), shape->ways.begin() + hitWay, shape->ways.begin() + hitWay + 1);
    auto* const entry = shape->ways.front().get();

    // A hit that makes an admission reads its constant words once, into `taken`; everything it derives comes from
    // that copy.
    const auto interval  = UiDrawFastVerifyInterval();
    const bool verifying = interval && self.sinceVerify + 1 >= interval;
    const bool armed     = uiHitSlot.armed;
    const bool handOff   = armed && !verifying;
    const auto hitServed = [&]
    {
        detail  = entry->detail;
        claimer = entry->claimer;
        DrawProfileMark(DrawProfileStage::Copy);
        if (!entry->everHit)
        {
            entry->everHit  = true;
            shape->patience = 1;
        }
        ++counters.hits;
        if (caller)
            ++caller->hits;
        self.Family(claimer);
        ++counters.families[claimer].hits;
        if (interval && ++self.sinceVerify >= interval)
        {
            self.sinceVerify = 0;
            return Serve::HitVerify;
        }
        return Serve::Hit;
    };
    if (const auto mode = CurrentUiHitSplitMode(); mode != UiHitSplitMode::Off) [[unlikely]]
        if (splitLookup(mode, entry->plan, shadow, verifying, armed, submission))
            return hitServed();
    try
    {
        if (armed && entry->admitted && constantsEqual(entry->admittedConstants, shadow))
        {
            if (handOff)
            {
                uiHitSlot.admission = entry->admitted;
                ++counters.admissionReused;
            }
            else
                draw = entry->admitted->Recipe();
        }
        else
        {
            std::span<const std::uint8_t> state = shadow;
            if (handOff)
            {
                auto& taken = self.taken;
                taken.resize(kStateBytes);
                std::memcpy(taken.data() + kConstantBegin, shadow.data() + kConstantBegin, kConstantEnd - kConstantBegin);
                std::memcpy(taken.data() + kPlaneBegin, shadow.data() + kPlaneBegin, kPlaneEnd - kPlaneBegin);
                state = taken;
                RunUiHitTakenHook();
            }
            draw                 = entry->recipe;
            const bool unchanged = constantsEqual(entry->constants, state);
            if (entry->splitFiles && unchanged)
            {
                draw.vertexConstants = TakeNativeConstantFile();
                draw.pixelConstants  = TakeNativeConstantFile();
                std::memcpy(draw.vertexConstants.data(), entry->vertexFile.data(), kNativeConstantFileBytes);
                std::memcpy(draw.pixelConstants.data(), entry->pixelFile.data(), kNativeConstantFileBytes);
            }
            else if (!unchanged)
                RefreshNativeRecipeConstants(state, draw);
            if (handOff)
            {
                std::shared_ptr<const NativeDrawReplayAdmission> admission;
                std::string                                      refusal;
                if (TryAdmitNativeDrawReplayRecipe(draw, admission, refusal, true))
                {
                    entry->admittedConstants = constantBytes(state);
                    entry->admitted          = admission;
                    uiHitSlot.admission      = std::move(admission);
                    std::destroy_at(&draw);
                    std::construct_at(&draw);
                    ++counters.admissionBuilt;
                }
                else
                    ++counters.admissionRefused;
            }
        }
    }
    catch (...)
    {
        draw = {};
        uiHitSlot.admission.reset();
        throw;
    }
    return hitServed();
}

void UiDrawFastTable::Finish(Recording& recording, const NativeDrawSubmission& submission, std::size_t prefix, bool built, std::optional<std::size_t> claimer, const NativeDrawReplayRecipe& draw, const std::string& detail) const
{
    if (!prefix || !uiShape(submission) || !UiDrawFastEnabled())
        return;
    const auto key     = keyOf(submission);
    const auto hash    = hashOf(key);
    const bool claimed = built && claimer && *claimer < prefix;
    auto&      self    = *impl;
    // Taken out of the recording before the lock, so its scope ends first.
    std::unique_ptr<Recording::State> state = std::move(recording.state);
    std::unique_ptr<Impl::Entry>      entry;
    const bool                        wasRecording = state != nullptr, replacing = state && state->replace;
    std::optional<std::string>        patchCause;
    if (pendingPatch) [[unlikely]]
    {
        auto pending = std::move(*pendingPatch);
        pendingPatch.reset();
        if (pending.key == key)
        {
            patchCause.emplace();
            if (!built || !claimer || *claimer != pending.claimer)
                *patchCause = "the families did not build the draw, or another family did";
            else if (const auto* difference = NativeRecipeDifference(pending.draw, draw))
                *patchCause = std::string("recipe ") + difference;
            else if (pending.detail != detail)
                *patchCause = "detail";
        }
    }
    if (state)
    {
        auto&      recorder = state->recorder;
        auto       reads    = std::move(recorder.journal.reads);
        const auto isState  = [&](const GuestReadJournal::Read& read)
        {
            return !read.physical && read.address == submission.arguments[0] && read.size == kStateBytes;
        };
        const auto first = std::ranges::find_if(reads, isState);
        bool       ok    = claimed && !recorder.unsound && first != reads.end() && first->bytes.size() == kStateBytes;
        if (ok)
        {
            const auto shadow = std::span<const std::uint8_t>(first->bytes);
            entry             = std::make_unique<Impl::Entry>();
            entry->claimer    = *claimer;
            entry->detail     = detail;
            entry->recipe     = draw;
            entry->words      = ShadowWords::Capture(UiDrawShadowReads(draw.textureMask), shadow);
            entry->stamps     = std::move(recorder.stamps);
            entry->unmirrored = std::move(recorder.unmirrored);
            if (recorder.rederive)
            {
                entry->fixed    = ShadowWords::Capture(recorder.rederive->Fixed(), shadow);
                entry->rederive = std::move(recorder.rederive);
            }
            // A read at a pointer argument is geometry. It must not lie in the device shadow or in a shader object
            // header whose reads are compared in part, where it could not be told from them.
            const std::uint64_t device = submission.arguments[0];
            const std::uint64_t objects[2][2]{ { word(shadow, 0x3198), 912 }, { word(shadow, 0x3194), 68 } };
            const auto          overlaps = [](const GuestReadJournal::Read& read, std::uint64_t address, std::uint64_t size)
            {
                return !read.physical && read.address < address + size && read.address + read.size > address;
            };
            const auto geometry = [&](const GuestReadJournal::Read& read)
            {
                return !read.physical && std::find(submission.arguments.begin() + 1, submission.arguments.end(), read.address) != submission.arguments.end();
            };
            for (auto& read : reads)
            {
                if (read.bytes.size() != read.size)
                {
                    ok = false;
                    break;
                }
                if (geometry(read) && (overlaps(read, device, kStateBytes) || overlaps(read, objects[0][0], objects[0][1]) || overlaps(read, objects[1][0], objects[1][1])))
                {
                    ok = false;
                    break;
                }
                if (!isState(read) && overlaps(read, device, kStateBytes))
                {
                    ok = false;
                    break;
                }
                if (isState(read))
                {
                    ok = ok && std::ranges::equal(read.bytes, shadow);
                    continue;
                }
                const auto same = std::ranges::find_if(entry->journal.reads, [&](const GuestReadJournal::Read& kept)
                                                       {
                                                           return kept.address == read.address && kept.size == read.size && kept.physical == read.physical;
                                                       });
                if (same != entry->journal.reads.end())
                    ok = ok && same->bytes == read.bytes;
                else
                    entry->journal.reads.push_back(std::move(read));
            }
            if (ok)
            {
                auto refreshed = entry->recipe;
                RefreshNativeRecipeConstants(shadow, refreshed);
                ok               = !NativeRecipeDifference(refreshed, entry->recipe);
                entry->constants = constantBytes(shadow);
                auto& recipe     = entry->recipe;
                if (ok && recipe.vertexConstants.size() == kNativeConstantFileBytes && recipe.pixelConstants.size() == kNativeConstantFileBytes)
                {
                    entry->vertexFile = std::move(recipe.vertexConstants);
                    entry->pixelFile  = std::move(recipe.pixelConstants);
                    recipe.vertexConstants.clear();
                    recipe.pixelConstants.clear();
                    entry->splitFiles = true;
                }
            }
            if (ok)
            {
                const auto vertexObject = word(shadow, 0x3198), pixelObject = word(shadow, 0x3194);
                auto&      kept   = entry->journal.reads;
                const auto header = [&](const GuestReadJournal::Read& read)
                {
                    return !read.physical && ((read.address == vertexObject && read.size == 912) || (read.address == pixelObject && read.size == 68));
                };
                const auto inside = [&](const GuestReadJournal::Read& inner, const GuestReadJournal::Read& outer)
                {
                    return &inner != &outer && inner.physical == outer.physical && !header(outer) && inner.address >= outer.address && inner.address + inner.size <= outer.address + outer.size &&
                           std::equal(inner.bytes.begin(), inner.bytes.end(), outer.bytes.begin() + (inner.address - outer.address));
                };
                std::vector<GuestReadJournal::Read> survivors;
                for (const auto& read : kept)
                    if (!std::ranges::any_of(kept, [&](const GuestReadJournal::Read& other)
                                             {
                                                 return inside(read, other);
                                             }))
                        survivors.push_back(read);
                kept = std::move(survivors);
                NarrowShaderObjectReads(entry->journal, vertexObject, pixelObject);
                groupReads(entry->journal, entry->groups, entry->members);
                // The plan's recipe is a copy, immutable, so a hit served inline still copies `recipe` as without it.
                if (UiHitSplitReported())
                {
                    auto plan    = std::make_shared<HitPlan>();
                    plan->native = std::make_shared<const NativeDrawReplayRecipe>(entry->recipe);
                    plan->detail = entry->detail;
                    entry->plan  = std::move(plan);
                }
            }
        }
        if (!ok)
            entry.reset();
    }
    state.reset();

    std::lock_guard lock(self.mutex);
    const bool      recorded = wasRecording;
    if (patchCause) [[unlikely]]
    {
        ++self.counters.patchCompared;
        if (!patchCause->empty())
        {
            ++self.counters.patchMismatch;
            auto cause = std::format("state patch {} from {:#010x}: {}", NativeDrawHookName(submission.hook), submission.caller, *patchCause);
            if (self.counters.causes.size() < 32 && std::ranges::find(self.counters.causes, cause) == self.counters.causes.end())
                self.counters.causes.push_back(std::move(cause));
        }
    }
    self.Remember(hash, claimed && (entry || !recorded) ? kSeenUi : kSeenOther);
    if (claimed)
    {
        self.Family(*claimer);
        ++self.counters.families[*claimer].misses;
    }
    if (!entry)
    {
        if (claimed && wasRecording)
            ++self.counters.refused;
        if (replacing)
            if (auto* held = self.Find(hash, key))
            {
                held->patience = std::min<unsigned>(held->patience * 2, kMaxPatience);
                held->strikes  = 0;
            }
        return;
    }
    auto* shape = self.Find(hash, key);
    if (!shape && (self.shapeCount >= kMaxShapes || self.entryCount >= kMaxEntries))
    {
        self.entries.clear();
        self.entryCount = self.shapeCount = 0;
        ++self.counters.clears;
    }
    if (!shape)
    {
        // The shape joins the table with its first way, so one that could not be allocated leaves no empty shape,
        // which would take entries past the cap.
        auto fresh = std::make_unique<Impl::Shape>();
        fresh->key = key;
        fresh->ways.push_back(std::move(entry));
        self.entries[hash].push_back(std::move(fresh));
        ++self.shapeCount;
        ++self.entryCount;
        ++self.counters.admitted;
        return;
    }
    if (shape->ways.size() >= kUiDrawFastWays || self.entryCount >= kMaxEntries)
    {
        if (!shape->ways.back()->everHit)
            shape->patience = std::min<unsigned>(shape->patience * 2, kMaxPatience);
        shape->ways.pop_back();
        --self.entryCount;
        ++self.counters.replaced;
    }
    shape->strikes = 0;
    shape->ways.insert(shape->ways.begin(), std::move(entry));
    ++self.entryCount;
    ++self.counters.admitted;
}

void UiDrawFastTable::Judge(std::size_t claimer, const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool ok, const NativeDrawSubmission& submission) const
{
    std::string cause;
    if (!ok)
        cause = "the families refused or did not build the draw";
    else if (const auto* difference = NativeRecipeDifference(served, built))
        cause = std::string("recipe ") + difference;
    else if (servedDetail != builtDetail)
        cause = "detail";
    std::lock_guard lock(impl->mutex);
    auto&           counters = impl->counters;
    ++counters.verified;
    if (cause.empty())
        return;
    ++counters.mismatches;
    impl->Family(claimer);
    cause = std::format("{} {} from {:#010x}: {}", counters.families[claimer].name, NativeDrawHookName(submission.hook), submission.caller, cause);
    if (counters.causes.size() < 32 && std::ranges::find(counters.causes, cause) == counters.causes.end())
        counters.causes.push_back(std::move(cause));
}

void UiDrawFastTable::NameFamily(std::size_t index, std::string_view name) const
{
    std::lock_guard lock(impl->mutex);
    impl->Family(index);
    impl->counters.families[index].name = name;
}

void UiDrawFastTable::Bind(const std::vector<std::uint64_t>& families) const
{
    std::lock_guard lock(impl->mutex);
    if (impl->bound && impl->composition != families)
    {
        impl->entries.clear();
        impl->seen.clear();
        impl->entryCount = impl->shapeCount = 0;
    }
    impl->composition = families;
    impl->bound       = true;
}

UiDrawFastCounters UiDrawFastTable::Counters(bool reset) const
{
    std::lock_guard lock(impl->mutex);
    auto            counters = impl->counters;
    counters.entries         = impl->entryCount;
    counters.shapes          = impl->shapeCount;
    std::vector<std::pair<std::uint64_t, std::size_t>> ranked;
    for (std::size_t word = 0; word < impl->wordDiff.size(); ++word)
        if (impl->wordDiff[word])
            ranked.emplace_back(impl->wordDiff[word], word);
    std::ranges::sort(ranked, [](const auto& a, const auto& b)
                      {
                          return a.first != b.first ? a.first > b.first : a.second < b.second;
                      });
    constexpr std::size_t kShownWords = 24;
    for (std::size_t i = 0; i < ranked.size() && i < kShownWords; ++i)
        counters.stateWords += std::format("{}{:#x}:{}", i ? " " : "", ranked[i].second * 4, ranked[i].first);
    if (ranked.size() > kShownWords)
    {
        std::uint64_t total = 0;
        for (const auto& [count, word] : ranked)
            total += count;
        counters.stateWords += std::format(" (+{} more words; {} words, {} differences in all)", ranked.size() - kShownWords, ranked.size(), total);
    }
    for (const auto& [id, caller] : impl->callers)
        counters.callers.push_back(caller);
    std::ranges::sort(counters.callers, [](const auto& a, const auto& b)
                      {
                          return a.lookups > b.lookups;
                      });
    if (counters.callers.size() > 12)
        counters.callers.resize(12);
    if (reset)
    {
        impl->callers.clear();
        impl->wordDiff.clear();
        auto fresh = UiDrawFastCounters{};
        for (const auto& family : counters.families)
            fresh.families.push_back({ family.name, 0, 0 });
        impl->counters = std::move(fresh);
    }
    return counters;
}

std::shared_ptr<UiDrawFastTable> MakeUiDrawFastTable(const ReadMemory& base)
{
    auto            table = std::make_shared<UiDrawFastTable>(base);
    std::lock_guard lock(liveMutex);
    liveTable = table;
    return table;
}

namespace
{

struct UiFamily : UiDrawFastFamilyInfo
{
    NativeDrawFamily inner;

    NativeDrawFamilyResult operator()(const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail) const
    {
        return inner(submission, draw, detail);
    }
};

} // namespace

NativeDrawFamily MakeUiDrawFastFamily(std::shared_ptr<UiDrawFastTable> table, NativeDrawFamily inner, std::string_view name)
{
    UiFamily family;
    family.table = std::move(table);
    family.name  = std::string(name);
    static std::atomic<std::uint64_t> next{ 1 };
    family.id    = next.fetch_add(1, std::memory_order_relaxed);
    family.inner = std::move(inner);
    return family;
}

const UiDrawFastFamilyInfo* UiDrawFastFamilyOf(const NativeDrawFamily& family) noexcept
{
    return family.target<UiFamily>();
}

UiDrawFastCounters UiDrawFastCountersSnapshot(bool reset)
{
    std::shared_ptr<UiDrawFastTable> table;
    {
        std::lock_guard lock(liveMutex);
        table = liveTable.lock();
    }
    return table ? table->Counters(reset) : UiDrawFastCounters{};
}

std::string UiDrawFastCounters::Format() const
{
    auto text = std::format("lookups={} hits={} no_entry={} state={} reads={} stamp={} ineligible={} admitted={} refused={} entries={} verified={} mismatches={}", lookups, hits, noEntry, state, reads, stamp, ineligible, admitted, refused, entries, verified, mismatches);
    text += std::format(" shapes={} replaced={} clears={} no_entry_first={} no_entry_known={} journal_reads={} journal_views={} admission_reused={} admission_built={} admission_refused={} way_hits=", shapes, replaced, clears, noEntryFirst, noEntryKnown, journalReads, journalViews, admissionReused, admissionBuilt, admissionRefused);
    for (std::size_t way = 0; way < wayHits.size(); ++way)
        text += std::format("{}{}", way ? "/" : "", wayHits[way]);
    if (CurrentUiStatePatchMode() != UiStatePatchMode::Off)
        text += std::format(" patch_served={} patch_refused={} patch_filed={} patch_compared={} patch_mismatch={}", patchServed, patchRefused, patchFiled, patchCompared, patchMismatch);
    for (const auto& family : families)
        if (!family.name.empty())
            text += std::format(" {}={}/{}", family.name, family.hits, family.hits + family.misses);
    for (const auto& caller : callers)
        text += std::format(" {}@{:08X}={}/{}", caller.hook, caller.caller, caller.hits, caller.lookups);
    return text;
}

} // namespace rerevved::gpu::guest_d3d
