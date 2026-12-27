#pragma once

#include "gpu/guest_d3d/frame_capture_format.h"
#include "gpu/guest_d3d/native_draw_profile.h"
#include "gpu/guest_d3d/native_frame_assembler.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct CapturedEvent
{
    GuestMirrorEvent                     event;
    std::array<frame_capture::BlobId, 2> held;
    frame_capture::BlobId                resultHash, refresh;
    bool                                 resultPresent = false;
    std::uint32_t                        resultSize    = 0;
};

struct CapturedItem
{
    enum class Kind : std::uint8_t
    {
        Read,
        View,
        Resolved,
        Bind,
        Event,
    };

    Kind                           kind    = Kind::Read;
    std::uint64_t                  address = 0, size = 0;
    bool                           physical = false, shared = false;
    frame_capture::BlobId          bytes;
    std::array<std::uint32_t, 6>   fetch{};
    std::uint64_t                  operationMark = 0;
    bool                           present       = false;
    NativeResolvedTextureMiss      miss          = NativeResolvedTextureMiss::Unmodeled;
    NativeResolvedTexture          answer;
    GuestResourceRead              request;
    bool                           resultPresent = false;
    std::uint32_t                  resultSize    = 0;
    frame_capture::BlobId          resultHash;
    std::uint8_t                   watch          = 0;
    bool                           refreshed      = false;
    std::uint32_t                  refreshAddress = 0, refreshSize = 0;
    std::shared_ptr<CapturedEvent> event;
};

struct CapturedOutcome
{
    std::uint8_t  result = 0; // 0 false, 1 built, 2 threw
    std::string   detail;
    std::uint64_t digest = 0;
};

struct CapturedDraw
{
    NativeDrawSubmission      submission;
    frame_capture::BlobId     entryState;
    std::vector<CapturedItem> items;
    CapturedOutcome           outcome;
};

struct CapturedStep
{
    bool                           draw  = false;
    std::size_t                    index = 0;
    std::shared_ptr<CapturedEvent> event;
};

struct CapturedFrame
{
    std::uint64_t             frame = 0;
    std::vector<CapturedStep> steps;
};

struct CapturedSet
{
    std::uint32_t index = 0;
    std::uint64_t frame = 0;
    // 0 frames recorded, 1 budget, 2 closed, 255 the file ended inside the set.
    std::uint8_t               endReason = 255;
    std::vector<CapturedFrame> frames;
    std::vector<CapturedDraw>  draws;
};

class CaptureFiles
{
public:
    static bool Load(const std::filesystem::path& directory, CaptureFiles& capture, std::string& error);

    std::shared_ptr<const std::vector<std::uint8_t>> Blob(const frame_capture::BlobId& id) const;

    std::map<std::string, std::string> header;
    std::vector<CapturedSet>           sets;
    std::uint64_t                      droppedBytes = 0, droppedDraws = 0;

private:
    std::unordered_map<frame_capture::BlobId, std::pair<std::uint64_t, std::uint32_t>, frame_capture::BlobIdHash>                  index;
    mutable std::ifstream                                                                                                          blobFile;
    mutable std::unordered_map<frame_capture::BlobId, std::shared_ptr<const std::vector<std::uint8_t>>, frame_capture::BlobIdHash> cache;
    mutable std::uint64_t                                                                                                          cached = 0;
};

// ReplayOptions::skipRepeatPrimes's record: each header's last applied Prime and the serial its object got, while no
// later registry call could have changed, released or displaced that object in a bind's selection.
class RepeatPrimes
{
public:
    void Changed(std::uint32_t header, std::uint64_t address, std::uint64_t size);
    void Bound(GuestResourceKind kind, std::uint32_t header, std::uint64_t address, std::uint64_t size);
    void Freed(std::uint64_t physical, std::uint64_t size);
    void Clear();
    void Applied(const void* event, const GuestResourceRegistration& registration, std::optional<std::uint64_t> serial);
    bool Skip(const void* event, std::uint32_t header, std::optional<std::uint64_t> live) const;

private:
    struct Primed
    {
        const void*                       event = nullptr;
        GuestResourceKind                 kind  = GuestResourceKind::Texture;
        std::array<GuestResourceRange, 2> ranges{};
        std::uint64_t                     serial = 0;
    };

    std::map<std::uint32_t, Primed> primed;
};

struct ReplayDrawSample
{
    std::uint32_t                                     set   = 0;
    std::size_t                                       frame = 0, draw = 0;
    DrawProfileClass                                  cls    = DrawProfileClass::Other;
    std::size_t                                       family = ~std::size_t(0);
    bool                                              built = false, same = true;
    std::uint64_t                                     nanoseconds = 0;
    std::array<std::uint64_t, kDrawProfileStageCount> stages{};
};

struct ReplayOptions
{
    std::string                                                            name;
    std::function<NativeFrameDrawBuilder(const ReadMemory&, std::string&)> compose;
    bool                                                                   memo = true, fast = true, classify = false, keepFirstMiss = false;
    bool                                                                   attribute = false;
    bool                                                                   stages    = false;
    // Touches each prepared view at 64-byte intervals before timing the draw, so the replay's copies are not cold.
    bool                                         warmShadow = false;
    std::uint32_t                                memoVerify = 0, fastVerify = 0;
    std::function<void(const ReplayDrawSample&)> sample;
    bool                                         profile = false;
    // Replays only these sets; empty selects every set except an unfinished one with no draws.
    std::vector<std::uint32_t> sets;
    // After a set's frames, replays its frames from this position once more through the same composition, tables
    // and registry. The repeated frames follow in ReplaySet::frames and in the samples' frame positions.
    std::size_t againFrom = SIZE_MAX;
    // In the frames replayed again, skips a Prime whose object the earlier pass registered and no later call could
    // have changed: in the game a Prime is the capture's record of an object it first saw at a bind, so the repeat
    // keeps the object and its stamps as the game would.
    bool                                                                                                                     skipRepeatPrimes = false;
    std::function<ReadMemory(ReadMemory)>                                                                                    wrapReads;
    std::function<NativeFrameDrawBuilder(NativeFrameDrawBuilder)>                                                            wrapBuild;
    std::function<void(std::uint64_t frame, std::size_t family, const NativeDrawSubmission&, const NativeDrawReplayRecipe&)> observe;
};

struct ReplayErrors
{
    std::uint64_t            read = 0, view = 0, resolved = 0, bind = 0, refresh = 0, sliced = 0;
    std::uint64_t            bindPresence = 0, bindSize = 0, bindBytes = 0;
    std::vector<std::string> examples;

    std::uint64_t Total() const
    {
        return read + view + resolved + bind + refresh + bindPresence + bindSize + bindBytes;
    }
};

struct ReplayFrame
{
    std::uint64_t                                                  frame = 0;
    std::uint64_t                                                  draws = 0, built = 0, nanoseconds = 0;
    std::uint64_t                                                  mismatches = 0;
    SceneDrawFastCounters                                          fast;
    SceneDrawMemoCounters                                          memo;
    UiDrawFastCounters                                             ui;
    SceneDrawFastAudit                                             audit;
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> classes;
    SceneDrawFastStages                                            stages;
};

struct ReplaySet
{
    std::uint32_t            index     = 0;
    std::uint64_t            frame     = 0;
    std::uint8_t             endReason = 0;
    std::vector<ReplayFrame> frames;
    ReplayErrors             errors;
    std::string              keyWords;
    std::uint64_t            repeatPrimesSkipped = 0, repeatPrimesApplied = 0;
};

struct ReplayResult
{
    std::string              name;
    std::vector<ReplaySet>   sets;
    std::vector<std::string> failures;
};

// Replays the selected sets through `options.compose`, each with a registry, shader read cache and composition
// of its own, answering each read from the draw's own journal. Memo and fast table options are the
// process-wide ones, set from `options`.
ReplayResult ReplayFrameCapture(const CaptureFiles& capture, const ReplayOptions& options);

struct ReplayFrameWorkload
{
    std::uint32_t                                     set          = 0;
    std::size_t                                       frame        = 0;
    std::uint64_t                                     captureFrame = 0, draws = 0, built = 0;
    std::array<std::uint64_t, kDrawProfileClassCount> classes{};
    std::uint64_t                                     fastLookups = 0, fastHits = 0, uiLookups = 0, uiHits = 0;
};

std::vector<ReplayFrameWorkload> ReplayWorkload(const ReplayResult& result, const std::vector<ReplayDrawSample>& samples);
std::string                      FormatReplayWorkload(const std::vector<ReplayFrameWorkload>& workload);
// Requires at least one row and all expected fields in each nonempty line.
bool ParseReplayWorkload(const std::string& text, std::vector<ReplayFrameWorkload>& workload);
// Empty when the two workloads match from each set's frame `fromFrame` on, keyed by set and frame; otherwise up to 24
// differing frames and the number remaining. A count may move by up to `tolerance` draws in a frame (the scene memo
// keys retained buffers by address); draw totals must be equal.
std::string DiffReplayWorkload(const std::vector<ReplayFrameWorkload>& expected, const std::vector<ReplayFrameWorkload>& actual, std::size_t fromFrame, std::uint64_t tolerance = 0);
// Empty when the replay composed and built every draw; otherwise replay errors, capture mismatches and
// verified hits that differ from a fresh build.
std::string CheckReplayClean(const ReplayResult& result);

std::string FormatReplay(const CaptureFiles& capture, const ReplayResult& result);

} // namespace rerevved::gpu::guest_d3d
