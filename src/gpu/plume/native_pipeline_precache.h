#pragma once

#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/d3d12/native_graphics_pipeline_desc.h"
#include "gpu/plume/native_plume_frame_resources.h"

#include <plume_render_interface.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rerevved::gpu
{

inline constexpr const char*   kNativePipelineKeyFileName        = "native-pipeline-keys.bin";
inline constexpr const char*   kNativeShippedPipelineKeyFileName = "pipeline-keys.bin";
inline constexpr std::uint32_t kNativePipelineKeyFileFormat      = 1;
// Bumped whenever AppendNativeGuestPipelineStateKey, the stream thread's lookup key, NativePlumePipelineKey,
// MakeNativeGuestPipelineDesc or the description state encoding change.
inline constexpr std::uint32_t kNativePipelineKeyLayoutVersion = 1;
// Larger files are treated as damaged rather than read into memory.
inline constexpr std::uint64_t kMaxNativePipelineKeyFileBytes = 64ULL * 1024 * 1024;
inline constexpr std::size_t   kMaxNativePipelineKeyEntries   = 16384;

// The DXIL SHA-256 of a pack variant names it in every format of a dual pack; any other payload is named by the
// SHA-256 of its bytes.
using NativeShaderIdentity = std::array<std::uint8_t, 32>;

struct NativePipelineKeyEntry
{
    std::uint32_t        order     = 0;
    std::uint8_t         kind      = 0;
    bool                 depthOnly = false;
    NativeShaderIdentity vertex{}, pixel{};
    // A payload that is no pack variant travels inline in the format it was bound in and resolves on that format only.
    plume::RenderShaderFormat inlineFormat = plume::RenderShaderFormat::UNKNOWN;
    std::vector<std::uint8_t> vertexBytes, pixelBytes;
    std::vector<std::uint8_t> lookupState, descState;
    // Serialized session count; merging keeps the first entry's value.
    std::uint16_t sessions = 1;
};

struct NativePipelineKeyFileIdentity
{
    std::array<std::uint8_t, 32> packDigest{};
    std::uint32_t                layoutVersion = kNativePipelineKeyLayoutVersion;
};

bool NativePipelineKeyFileIdentityOf(std::string_view packDigestHex, NativePipelineKeyFileIdentity& identity);

enum class NativePipelineKeyFileCheck
{
    Valid,
    Corrupt,
    Mismatched,
};

std::vector<std::uint8_t> EncodeNativePipelineKeyFile(const NativePipelineKeyFileIdentity& identity, std::span<const NativePipelineKeyEntry> entries);
// Structural damage rejects the file. A sound entry with out-of-range values, inconsistent shader stages or invalid
// inline SPIR-V is dropped and counted in rejected; entries past kMaxNativePipelineKeyEntries count in overCap.
NativePipelineKeyFileCheck DecodeNativePipelineKeyFile(std::span<const std::uint8_t> file, const NativePipelineKeyFileIdentity& expected, std::vector<NativePipelineKeyEntry>& entries, std::string& detail, std::size_t* rejected = nullptr, std::size_t* overCap = nullptr);

enum class NativePipelineKeyFileLoad
{
    Loaded,
    Missing,
    // Damaged or mismatched; ignored and left in place. A recorded one is replaced at the next save.
    Rejected,
    Unreadable,
};

struct NativePipelineKeyFileLoadResult
{
    NativePipelineKeyFileLoad           status          = NativePipelineKeyFileLoad::Missing;
    std::size_t                         rejectedEntries = 0, overCapEntries = 0;
    std::vector<NativePipelineKeyEntry> entries;
    std::string                         detail;
};

// Reads through one open handle; never removes the file.
NativePipelineKeyFileLoadResult LoadNativePipelineKeyFile(const std::filesystem::path& file, const NativePipelineKeyFileIdentity& expected);

// Serializes writers of one key file by a named mutex on its absolute path. Another spelling of the path gets
// another mutex, so such writers can lose each other's new keys but never corrupt the file.
class NativePipelineKeyFileLock
{
public:
    NativePipelineKeyFileLock(const std::filesystem::path& file, std::chrono::milliseconds wait);
    ~NativePipelineKeyFileLock();
    NativePipelineKeyFileLock(const NativePipelineKeyFileLock&)            = delete;
    NativePipelineKeyFileLock& operator=(const NativePipelineKeyFileLock&) = delete;

    bool Held() const noexcept
    {
        return held_;
    }

private:
    void* handle_ = nullptr;
    bool  held_   = false;
};

// On rename failure the old file stands and the temporary is removed if possible.
bool SaveNativePipelineKeyFile(const std::filesystem::path& file, const NativePipelineKeyFileIdentity& identity, std::span<const NativePipelineKeyEntry> entries, std::string& error);

// The lock wait a closing session gives its save: at most a second, and at most half of what
// is left before its deadline, so the rest of the close keeps the other half.
inline std::chrono::milliseconds NativePipelineKeySaveWait(std::chrono::steady_clock::time_point deadline, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
{
    const auto left = deadline > now ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) : std::chrono::milliseconds(0);
    return std::min(left / 2, std::chrono::milliseconds(1000));
}

enum class NativePipelineDescStateCheck
{
    Valid,
    Malformed,
    OutOfRange,
};

// Decode leaves the shader spans empty.
void                         AppendNativePipelineDescState(std::vector<std::uint8_t>& out, const NativeGraphicsPipelineDesc& desc);
NativePipelineDescStateCheck DecodeNativePipelineDescState(std::span<const std::uint8_t> bytes, NativeGraphicsPipelineDesc& desc);

// The executor keys every draw with it, so it stays inline.
inline void AppendNativePipelineLookupState(std::vector<std::uint8_t>& state, const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount)
{
    AppendNativeGuestPipelineStateKey(state, recipe, textureCount);
    state.push_back(recipe.depthOnly ? 1 : 0);
}

NativeGraphicsPipelineDesc NativePipelineGuestDesc(const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount);

// The stream thread's pipeline lookup key: the vertex run, the pixel run (empty for a
// depth-only draw) each after its u64 size, then the state.
std::vector<std::uint8_t> NativePipelineLookupKey(std::span<const std::uint8_t> vertex, std::span<const std::uint8_t> pixel, std::span<const std::uint8_t> state);
bool                      SplitNativePipelineLookupKey(std::span<const std::uint8_t> key, std::span<const std::uint8_t>& vertex, std::span<const std::uint8_t>& pixel, std::span<const std::uint8_t>& state);

// Immutable once built.
class NativePipelineShaderIndex
{
public:
    NativePipelineShaderIndex() = default;
    explicit NativePipelineShaderIndex(const NativeCorpusPack& pack);

    bool                                             Identify(std::span<const std::uint8_t> bytes, NativeShaderIdentity& identity) const;
    std::shared_ptr<const std::vector<std::uint8_t>> Resolve(const NativeShaderIdentity& identity) const;

private:
    std::unordered_map<const void*, NativeShaderIdentity>                            byData_;
    std::map<NativeShaderIdentity, NativeShaderIdentity>                             byDigest_;
    std::map<NativeShaderIdentity, std::shared_ptr<const std::vector<std::uint8_t>>> artifacts_;
};

bool NativePipelineKeyEntryOf(const NativeDrawReplayRecipe& recipe, const NativePipelineShaderIndex& index, plume::RenderShaderFormat format, NativePipelineKeyEntry& entry);

std::vector<NativePipelineKeyEntry> MergeNativePipelineKeyEntries(std::span<const NativePipelineKeyEntry> shipped, std::span<const NativePipelineKeyEntry> recorded);

struct NativePipelinePrecacheOptions
{
    bool          build   = false;
    bool          record  = false;
    std::uint32_t threads = 2;
    // The format the device's shaders are in; inline payloads of another format are skipped.
    plume::RenderShaderFormat        shaderFormat              = plume::RenderShaderFormat::DXIL;
    std::uint64_t                    shaderBytesPreloadForTest = 0;
    std::uint32_t                    threadStartLimitForTest   = UINT32_MAX;
    std::function<void(std::size_t)> midBuildForTest;
};

std::uint32_t NativePipelinePrecacheThreads(std::uint32_t requested, std::uint32_t hardware);

struct NativePipelinePrecacheStats
{
    std::uint64_t entries = 0, unresolved = 0, skipped = 0;
    std::uint64_t shaderBytes = 0;
    std::uint64_t created = 0, refusals = 0, failures = 0, buildNs = 0;
    std::uint64_t wallNs   = 0;
    bool          finished = false;
    std::uint64_t adopted = 0, duplicates = 0, waits = 0, waitNs = 0, taken = 0, unknown = 0, mismatches = 0;
    std::uint64_t recorded = 0;
};

// Only the stream thread may touch the frame resources (Start, Drain and the NativePlumePipelineSource calls).
// The pool creates shader objects and pipelines on the device and passes finished ones back through a locked
// list for the stream thread to adopt.
class NativePipelinePrecache final : public NativePlumePipelineSource
{
public:
    using Options  = NativePipelinePrecacheOptions;
    using LayoutOf = std::function<const plume::RenderPipelineLayout*(std::uint32_t)>;

    NativePipelinePrecache(const Options& options, NativePipelineShaderIndex index, const NativePipelineKeyFileIdentity& identity, std::vector<NativePipelineKeyEntry> shipped, std::vector<NativePipelineKeyEntry> recorded);
    ~NativePipelinePrecache() override;

    NativePipelinePrecache(const NativePipelinePrecache&)            = delete;
    NativePipelinePrecache& operator=(const NativePipelinePrecache&) = delete;

    void Start(plume::RenderDevice& device, const LayoutOf& layoutOf);
    void Stop();
    void Drain(const std::function<bool(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& pipeline)>& adopt);

    bool Take(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& out) override;
    void Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t ns) override;
    void Mismatched(std::span<const std::uint8_t> key) override;

    // False if stopped or timed out before every queued entry finished.
    bool                        WaitFinished(std::chrono::steady_clock::time_point deadline);
    NativePipelinePrecacheStats Stats() const;

    const Options& GetOptions() const noexcept
    {
        return options_;
    }

    std::vector<NativePipelineKeyEntry> RecordedEntries() const;
    // Merges under the file's lock. The file is a cache: if the lock times out, the file is unreadable or cannot be
    // replaced, the save gives up and an unreadable cache is left untouched.
    bool SaveRecorded(const std::filesystem::path& file, std::string& error, std::chrono::milliseconds lockWait = std::chrono::seconds(1)) const;

private:
    enum class State
    {
        Queued,
        Building,
        Done,
        // Handed to the stream thread, built by it, or never built: the pool is finished with it.
        Closed,
    };

    struct Item
    {
        std::vector<std::uint8_t>                        lookupState;
        std::shared_ptr<const std::vector<std::uint8_t>> vertex, pixel;
        NativeGraphicsPipelineDesc                       desc;
        std::uint32_t                                    textureCount = 0;
        State                                            state        = State::Queued;
        int                                              worker       = -1;
        bool                                             boosted      = false;
        NativePlumePrecachedPipeline                     result;
    };

    void Work(std::size_t worker);
    void Boost(std::size_t worker, bool raise);

    Options                       options_;
    NativePipelineShaderIndex     index_;
    NativePipelineKeyFileIdentity identity_;

    mutable std::mutex      mutex_;
    std::condition_variable done_;
    std::vector<Item>       items_;
    // Items by the SHA-256 of their lookup key, so no entry holds a copy of its shaders.
    std::unordered_map<std::string, std::size_t>                byKey_;
    std::map<std::uint32_t, const plume::RenderPipelineLayout*> layouts_;
    std::size_t                                                 cursor_ = 0, open_ = 0;
    std::deque<std::size_t>                                     finished_;
    std::vector<std::thread>                                    threads_;
    plume::RenderDevice*                                        device_  = nullptr;
    bool                                                        started_ = false, stopping_ = false;
    std::chrono::steady_clock::time_point                       startedAt_{};
    NativePipelinePrecacheStats                                 stats_;
    bool                                                        mismatchLogged_ = false;

    std::vector<NativePipelineKeyEntry> recorded_;
    std::unordered_set<std::string>     recordedKeys_;
};

// Notes builds made before a precache attaches, so recording covers the stream from its first frame. It holds no
// pipeline and asks nothing.
class NativePipelineBuildLog final : public NativePlumePipelineSource
{
public:
    bool Take(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& out) override;
    void Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t ns) override;
    void Mismatched(std::span<const std::uint8_t> key) override;
    // Replays the valid notes to precache.Built in order, then discards all notes.
    void Replay(NativePipelinePrecache& precache);

    std::size_t Size() const noexcept
    {
        return notes_.size();
    }

private:
    struct Note
    {
        std::vector<std::uint8_t> key, descState;
        std::uint64_t             ns = 0;
    };

    std::vector<Note> notes_;
};

} // namespace rerevved::gpu
