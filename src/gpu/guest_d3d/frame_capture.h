#pragma once

#include "gpu/guest_d3d/frame_capture_format.h"
#include "gpu/guest_d3d/native_frame_assembler.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct FrameCaptureOptions
{
    std::filesystem::path     directory;
    std::uint32_t             frames = 4, sets = 3;
    std::uint32_t             minDraws = 1000;
    std::chrono::milliseconds spacing{ 30000 };
    // Total capture budget, including space reserved for the final set record.
    std::uint64_t                                    budgetBytes = std::uint64_t(2) << 30;
    std::function<void(bool)>                        bypass;
    std::vector<std::pair<std::string, std::string>> notes;
};

struct FrameCapturePairHash
{
    std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& value) const noexcept
    {
        return std::size_t(value.first * 0x9E3779B97F4A7C15ULL ^ value.second);
    }
};

struct FrameCaptureCounts
{
    std::uint32_t sets = 0, frames = 0;
    std::uint64_t draws = 0, blobs = 0, blobBytes = 0, bytes = 0;
    bool          exhausted = false;
    std::uint64_t hashNs = 0, hashedBytes = 0, blobWriteNs = 0, encodeNs = 0, eventWriteNs = 0, pushNs = 0;
    std::uint64_t buildNs = 0, innerNs = 0, digestNs = 0, noteNs = 0;
};

// One per process: it is the registry's tap.
class FrameCapture final : public GuestMirrorTap, public std::enable_shared_from_this<FrameCapture>
{
public:
    static std::shared_ptr<FrameCapture> Open(const FrameCaptureOptions& options, std::string& error);
    ~FrameCapture() override;
    FrameCapture(const FrameCapture&)            = delete;
    FrameCapture& operator=(const FrameCapture&) = delete;

    ReadMemory             WrapReads(ReadMemory read);
    NativeFrameDrawBuilder WrapBuild(NativeFrameDrawBuilder build);
    void                   Close();

    FrameCaptureCounts Counts() const;

    bool WantsPrime(std::uint64_t registry, std::uint64_t serial) noexcept override;
    void Event(GuestMirrorEvent&& event) noexcept override;

private:
    struct Queued
    {
        GuestMirrorEvent event;
        bool             drawThread = false;
    };

    using Item = std::variant<std::vector<std::uint8_t>, Queued>;

    explicit FrameCapture(FrameCaptureOptions options);

    bool                  Build(const NativeFrameDrawBuilder& inner, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail);
    void                  Boundary(const NativeDrawSubmission& submission);
    void                  BeginSet(std::uint64_t frame);
    void                  EndSet(std::uint8_t reason);
    void                  Push(frame_capture::Record type, const frame_capture::ByteWriter& payload);
    void                  Flush();
    void                  Encode(const Queued& queued, std::vector<std::uint8_t>& out);
    void                  NoteRead(frame_capture::Record type, std::uint64_t address, std::uint64_t size, bool physical, std::span<const std::uint8_t> bytes, const GuestBytes* held);
    void                  NoteResolved(const std::array<std::uint32_t, 6>& fetch, std::uint64_t operationMark, const std::optional<NativeResolvedTexture>& answer, NativeResolvedTextureMiss miss);
    frame_capture::BlobId Intern(std::span<const std::uint8_t> bytes, const GuestBytes* held, bool store);
    bool                  Reserve(std::size_t size);

    const FrameCaptureOptions             options;
    std::ofstream                         events, blobs;
    std::mutex                            mutex, fileMutex, blobMutex;
    std::vector<Item>                     queue;
    std::atomic<bool>                     recording{ false };
    std::atomic<bool>                     exhausted{ false };
    std::atomic<std::uint64_t>            bytesWritten{ 0 };
    std::atomic<std::uint64_t>            hashNs{ 0 }, hashedBytes{ 0 }, blobWriteNs{ 0 }, encodeNs{ 0 }, eventWriteNs{ 0 }, pushNs{ 0 };
    std::atomic<std::uint64_t>            buildNs{ 0 }, innerNs{ 0 }, digestNs{ 0 }, noteNs{ 0 };
    std::chrono::steady_clock::time_point opened;

    // Guest thread only.
    bool                                  frameSeen = false, inSet = false, closed = false;
    std::uint64_t                         currentFrame = 0, drawsInFrame = 0;
    std::uint32_t                         setsDone = 0, framesInSet = 0;
    bool                                  qualified = false;
    std::chrono::steady_clock::time_point qualifiedAt, lastSetEnd;
    bool                                  haveLastSetEnd = false;
    std::atomic<std::size_t>              drawThreadKey{ 0 };

    std::unordered_set<frame_capture::BlobId, frame_capture::BlobIdHash>                                                stored;
    std::unordered_map<const void*, std::pair<std::shared_ptr<const std::vector<std::uint8_t>>, frame_capture::BlobId>> identities;
    std::unordered_set<std::pair<std::uint64_t, std::uint64_t>, FrameCapturePairHash>                                   known;
    std::uint64_t                                                                                                       blobCount = 0, blobBytes = 0, drawCount = 0, frameCount = 0;
};

std::uint64_t NativeRecipeDigest(const NativeDrawReplayRecipe& recipe);

} // namespace rerevved::gpu::guest_d3d
