#include "leader_draw_adapter.h"

#include "gpu/d3d12/native_texture_upload.h"
#include "scene_draw_adapter.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>

namespace rerevved::gpu::guest_d3d
{
namespace
{

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("leader_input_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) |
           (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

std::vector<std::uint32_t> microcode(std::span<const std::uint8_t> bytes)
{
    require(!bytes.empty() && bytes.size() % 4 == 0, "leader_microcode_extent");
    std::vector<std::uint32_t> words;
    for (std::size_t i = 0; i < bytes.size(); i += 4)
        words.push_back(word(bytes, i));
    return words;
}

bool inStage(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& registers, bool pixel)
{
    const auto first = kShaderLiteralRegisterBase + (pixel ? kShaderLiteralPixelFirst * 4 : 0);
    return std::ranges::all_of(registers, [&](const auto& entry)
                               {
                                   return entry.first >= first && entry.first < first + 1024;
                               });
}

using ProfileClock = std::chrono::steady_clock;

std::uint64_t nanosecondsSince(ProfileClock::time_point start) noexcept
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ProfileClock::now() - start).count());
}

struct BuildProfile
{
    std::atomic<bool>                                              enabled{ false };
    std::atomic<std::uint64_t>                                     readSequence{ 0 }, buildSequence{ 0 };
    std::atomic<std::uint64_t>                                     reads{ 0 }, readsAccepted{ 0 }, builds{ 0 }, built{ 0 }, probesDropped{ 0 };
    std::atomic<std::uint64_t>                                     indexBytes{ 0 }, vertexBytes{ 0 }, codeBytes{ 0 }, textureBytes{ 0 };
    std::atomic<std::uint64_t>                                     hashedBytes{ 0 }, sameAddress{ 0 }, recurred{ 0 }, changed{ 0 }, unseen{ 0 };
    std::atomic<std::uint64_t>                                     samples{ 0 }, readSamples{ 0 }, readerNanoseconds{ 0 }, probeNanoseconds{ 0 };
    std::array<std::atomic<std::uint64_t>, kLeaderBuildStageCount> stageNanoseconds{};
    std::atomic<std::uint64_t>                                     indexNanoseconds{ 0 }, vertexNanoseconds{ 0 }, indices{ 0 }, vertices{ 0 }, decodedBytes{ 0 };
    std::atomic<std::uint64_t>                                     reuseSamples{ 0 }, reuseNanoseconds{ 0 }, freshSamples{ 0 }, freshNanoseconds{ 0 };
    std::mutex                                                     probeMutex;
    std::unordered_map<std::uint32_t, std::uint64_t>               lastAtAddress;
    std::unordered_set<std::uint64_t>                              recent;
};

BuildProfile profile;

std::atomic<bool>   contentReuse{ false };
thread_local bool   contentPaused = false;
LeaderGeometryStore geometryStore;

NativeGameplayDecodedGeometry copyGeometry(const NativeDrawReplayRecipe& draw) noexcept
{
    try
    {
        if (draw.sharedIndices || draw.sharedVertexData || draw.indices.empty() || draw.vertexData.empty())
            return {};
        return { std::make_shared<const NativeDrawReplayIndices>(draw.indices), std::make_shared<const std::vector<std::uint8_t>>(draw.vertexData) };
    }
    catch (...)
    {
        return {};
    }
}

bool findGeometry(const LeaderGeometryQuery& query, NativeGameplayDecodedGeometry& geometry) noexcept
{
    try
    {
        return geometryStore.Find(query, geometry);
    }
    catch (...)
    {
        geometry = {};
        return false;
    }
}

void keepGeometry(const LeaderGeometryQuery& query, const NativeGameplayDecodedGeometry& geometry) noexcept
{
    try
    {
        geometryStore.Insert(query, geometry);
    }
    catch (...)
    {
    }
}

constexpr std::size_t kProbeLimit = 4096;

void probeContentUnchecked(const IndexedBufferDrawInputs& inputs)
{
    const auto                          start   = ProfileClock::now();
    const auto                          indices = indexBytes(inputs);
    const std::span<const std::uint8_t> stream  = inputs.streamBytes[0];
    const auto                          address = inputs.streamFetches[0][0] & ~3U;
    const auto                          content = XXH3_64bits_withSeed(stream.data(), stream.size(), XXH3_64bits(indices.data(), indices.size()));
    {
        std::lock_guard lock(profile.probeMutex);
        if (profile.lastAtAddress.size() >= kProbeLimit || profile.recent.size() >= kProbeLimit)
        {
            profile.lastAtAddress.clear();
            profile.recent.clear();
        }
        const auto found = profile.lastAtAddress.find(address);
        if (found != profile.lastAtAddress.end() && found->second == content)
            profile.sameAddress.fetch_add(1, std::memory_order_relaxed);
        else if (profile.recent.contains(content))
            profile.recurred.fetch_add(1, std::memory_order_relaxed);
        else if (found != profile.lastAtAddress.end())
            profile.changed.fetch_add(1, std::memory_order_relaxed);
        else
            profile.unseen.fetch_add(1, std::memory_order_relaxed);
        profile.lastAtAddress[address] = content;
        profile.recent.insert(content);
    }
    profile.hashedBytes.fetch_add(indices.size() + stream.size(), std::memory_order_relaxed);
    profile.probeNanoseconds.fetch_add(nanosecondsSince(start), std::memory_order_relaxed);
}

void probeContent(const IndexedBufferDrawInputs& inputs) noexcept
{
    try
    {
        probeContentUnchecked(inputs);
    }
    catch (...)
    {
        profile.probesDropped.fetch_add(1, std::memory_order_relaxed);
    }
}

class StageClock
{
public:
    StageClock() = default;

    explicit StageClock(std::array<std::uint64_t, kLeaderBuildStageCount>* sums) noexcept
    : sums(sums)
    {
        if (sums)
            last = ProfileClock::now();
    }

    void Mark(LeaderBuildStage stage) noexcept
    {
        if (!sums)
            return;
        (*sums)[static_cast<std::size_t>(stage)] += nanosecondsSince(last);
        last = ProfileClock::now();
    }

    void Skip() noexcept
    {
        if (sums)
            last = ProfileClock::now();
    }

private:
    std::array<std::uint64_t, kLeaderBuildStageCount>* sums = nullptr;
    ProfileClock::time_point                           last;
};

class DecodeSink
{
public:
    DecodeSink(NativeGameplayDecodeTiming* sink, bool on) noexcept
    : on(on)
    {
        if (on)
            SetNativeGameplayDecodeTiming(sink);
    }

    ~DecodeSink()
    {
        if (on)
            SetNativeGameplayDecodeTiming(nullptr);
    }

    DecodeSink(const DecodeSink&)            = delete;
    DecodeSink& operator=(const DecodeSink&) = delete;

private:
    bool on;
};

} // namespace

void SetLeaderContentReuse(bool enabled)
{
    if (contentReuse.exchange(enabled, std::memory_order_relaxed) == enabled)
        return;
    geometryStore.Enable(enabled);
}

LeaderContentPause::LeaderContentPause() noexcept
: earlier(contentPaused)
{
    contentPaused = true;
}

LeaderContentPause::~LeaderContentPause()
{
    contentPaused = earlier;
}

bool LeaderContentReuse() noexcept
{
    return contentReuse.load(std::memory_order_relaxed);
}

LeaderGeometryStore& LeaderContentStore() noexcept
{
    return geometryStore;
}

bool AttachLeaderCompanion(std::shared_ptr<const LeaderCompanion> kept) noexcept
{
    try
    {
        return geometryStore.Attach(std::move(kept));
    }
    catch (...)
    {
        return false;
    }
}

void SetLeaderBuildProfile(bool enabled) noexcept
{
    if (enabled)
    {
        std::lock_guard lock(profile.probeMutex);
        profile.lastAtAddress.clear();
        profile.recent.clear();
    }
    profile.enabled.store(enabled, std::memory_order_relaxed);
}

LeaderBuildCounts TakeLeaderBuildCounts() noexcept
{
    const auto take = [](std::atomic<std::uint64_t>& value)
    {
        return value.exchange(0, std::memory_order_relaxed);
    };
    LeaderBuildCounts counts;
    counts.reads             = take(profile.reads);
    counts.readsAccepted     = take(profile.readsAccepted);
    counts.builds            = take(profile.builds);
    counts.built             = take(profile.built);
    counts.probesDropped     = take(profile.probesDropped);
    counts.indexBytes        = take(profile.indexBytes);
    counts.vertexBytes       = take(profile.vertexBytes);
    counts.codeBytes         = take(profile.codeBytes);
    counts.textureBytes      = take(profile.textureBytes);
    counts.hashedBytes       = take(profile.hashedBytes);
    counts.sameAddress       = take(profile.sameAddress);
    counts.recurred          = take(profile.recurred);
    counts.changed           = take(profile.changed);
    counts.unseen            = take(profile.unseen);
    counts.samples           = take(profile.samples);
    counts.readSamples       = take(profile.readSamples);
    counts.readerNanoseconds = take(profile.readerNanoseconds);
    counts.probeNanoseconds  = take(profile.probeNanoseconds);
    for (std::size_t i = 0; i < kLeaderBuildStageCount; ++i)
        counts.stageNanoseconds[i] = take(profile.stageNanoseconds[i]);
    counts.indexNanoseconds  = take(profile.indexNanoseconds);
    counts.vertexNanoseconds = take(profile.vertexNanoseconds);
    counts.indices           = take(profile.indices);
    counts.vertices          = take(profile.vertices);
    counts.decodedBytes      = take(profile.decodedBytes);
    counts.reuseSamples      = take(profile.reuseSamples);
    counts.reuseNanoseconds  = take(profile.reuseNanoseconds);
    counts.freshSamples      = take(profile.freshSamples);
    counts.freshNanoseconds  = take(profile.freshNanoseconds);
    counts.contentReuse      = LeaderContentReuse();
    counts.geometry          = geometryStore.Take();
    return counts;
}

namespace
{

std::string formatContentReuse(const LeaderBuildCounts& counts)
{
    const auto average = [](std::uint64_t total, std::uint64_t count)
    {
        return count ? double(total) / double(count) : 0.0;
    };
    const auto& geometry = counts.geometry;
    std::string companions;
    if (SceneCorpusLeaderRebind())
    {
        companions = std::format(" store_companions={} store_companion_kb={:.1f} companion_attached={} companion_dropped={}", geometry.companions, double(geometry.companionBytes) / 1e3, geometry.attached, geometry.dropped);
        for (std::size_t i = 0; i < geometry.droppedBy.size(); ++i)
            companions += std::format(" companion_dropped_{}={}", kLeaderDropNames[i], geometry.droppedBy[i]);
        companions += std::format(" companion_key_resets={}", geometry.keyResets);
    }
    return std::format(" reuse_lookups={} reuses={} reuse_mismatches={} reuse_returned={} reuse_hashed_kb={:.1f} reuse_compared_kb={:.1f} store_entries={} store_kb={:.1f} store_inserts={} store_evicted={}{} reuse_samples={} reuse_us={:.1f} fresh_samples={} fresh_us={:.1f}",
                       geometry.lookups,
                       geometry.reuses,
                       geometry.mismatches,
                       geometry.returned,
                       double(geometry.bytesHashed) / 1e3,
                       double(geometry.bytesCompared) / 1e3,
                       geometry.entries,
                       double(geometry.bytes) / 1e3,
                       geometry.inserts,
                       geometry.evictions,
                       companions,
                       counts.reuseSamples,
                       average(counts.reuseNanoseconds, counts.reuseSamples) / 1e3,
                       counts.freshSamples,
                       average(counts.freshNanoseconds, counts.freshSamples) / 1e3);
}

} // namespace

std::string FormatLeaderBuildCounts(const LeaderBuildCounts& counts)
{
    if (!counts.reads && !counts.builds)
        return counts.contentReuse && (counts.geometry.lookups || counts.geometry.entries) ? formatContentReuse(counts) : std::string{};
    constexpr std::array<std::string_view, kLeaderBuildStageCount> kNames{ "admit", "fold", "identity", "select", "state", "textures", "recipe", "offer" };
    const auto                                                     average = [](std::uint64_t total, std::uint64_t count)
    {
        return count ? double(total) / double(count) : 0.0;
    };
    auto text = std::format(" reads={} accepted={} builds={} built={} index_kb={:.1f} stream_kb={:.1f} code_kb={:.1f} texture_kb={:.1f} hashed_kb={:.1f} content_same={} content_recurred={} content_changed={} content_unseen={} probe_dropped={}",
                            counts.reads,
                            counts.readsAccepted,
                            counts.builds,
                            counts.built,
                            average(counts.indexBytes, counts.built) / 1e3,
                            average(counts.vertexBytes, counts.built) / 1e3,
                            average(counts.codeBytes, counts.built) / 1e3,
                            average(counts.textureBytes, counts.built) / 1e3,
                            average(counts.hashedBytes, counts.built) / 1e3,
                            counts.sameAddress,
                            counts.recurred,
                            counts.changed,
                            counts.unseen,
                            counts.probesDropped);
    text += std::format(" read_samples={} reader_us={:.1f} samples={}", counts.readSamples, average(counts.readerNanoseconds, counts.readSamples) / 1e3, counts.samples);
    for (std::size_t i = 0; i < kLeaderBuildStageCount; ++i)
        text += std::format(" {}_us={:.1f}", kNames[i], average(counts.stageNanoseconds[i], counts.samples) / 1e3);
    text += std::format(" index_decode_us={:.1f} vertex_decode_us={:.1f} indices={:.0f} vertices={:.0f} decoded_kb={:.1f} probe_us={:.1f}", average(counts.indexNanoseconds, counts.samples) / 1e3, average(counts.vertexNanoseconds, counts.samples) / 1e3, average(counts.indices, counts.samples), average(counts.vertices, counts.samples), average(counts.decodedBytes, counts.samples) / 1e3, average(counts.probeNanoseconds, counts.built) / 1e3);
    if (counts.contentReuse)
        text += formatContentReuse(counts);
    return text;
}

void RequireZPrepassAsOneDraw(const IndexedBufferDrawInputs& inputs, std::string_view family)
{
    const auto code = std::format("{}_conditional_or_recorded_shader", family);
    if (inputs.state.size() != 0x3500)
        throw std::runtime_error(code);
    // Bytes 0x2ABC and 0x2ABE share the word at 0x2ABC.
    if (inputs.shadowReads)
        inputs.shadowReads->MarkWord(0x2ABC);
    if (!(inputs.state[0x2ABC] & 0x40))
    {
        if (inputs.state[0x2ABE] & 0x40)
            throw std::runtime_error(code);
        return;
    }
    // G+0x2ABE bit 6 selects an alternate depth-only VS for the Z bins; the flush sets it from the bound VS's header
    // word +872 bit 0x20 after entry.
    if ((inputs.state[0x2ABE] & 0x40) || (word(inputs.vertexHeader, 872) & 0x20))
        throw std::runtime_error(code + ": zpass depth-only variant");
    if (inputs.shadowReads)
    {
        inputs.shadowReads->MarkWord(0x2934);
        inputs.shadowReads->MarkWord(0x2938);
    }
    const auto depth = word(inputs.state, 0x2934), blend = word(inputs.state, 0x2938), func = (depth >> 4) & 7;
    const bool writes = (depth & 7) == 6;
    if ((!writes && (depth & 7) != 2) || !(func == 3 || func == 7))
        throw std::runtime_error(std::format("{}: zpass depth {:#x}", code, depth));
    if (writes && blend != 0x00010001)
        throw std::runtime_error(std::format("{}: zpass blend {:#x}", code, blend));
}

namespace
{

// The live caches and the presented frames so far, under `mutex`; a cache's own mutex nests inside it.
struct LeaderCacheRegistry
{
    std::mutex                       mutex;
    std::vector<LeaderTextureCache*> caches;
    std::atomic<std::uint64_t>       frame{ 0 };
};

LeaderCacheRegistry& leaderCaches()
{
    static LeaderCacheRegistry registry;
    return registry;
}

} // namespace

LeaderTextureCache::LeaderTextureCache(std::uint64_t idleFrames)
: idle(idleFrames)
{
    auto&           registry = leaderCaches();
    std::lock_guard lock(registry.mutex);
    registry.caches.push_back(this);
}

LeaderTextureCache::~LeaderTextureCache()
{
    auto&           registry = leaderCaches();
    std::lock_guard lock(registry.mutex);
    std::erase(registry.caches, this);
}

void LeaderTextureCache::TickAll()
{
    auto&           registry = leaderCaches();
    std::lock_guard lock(registry.mutex);
    const auto      frame = registry.frame.fetch_add(1, std::memory_order_relaxed) + 1;
    for (auto* cache : registry.caches)
        cache->Sweep(frame);
}

void LeaderTextureCache::Sweep(std::uint64_t frame)
{
    std::lock_guard lock(mutex);
    for (std::size_t pops = 0; pops < kSweepPops && !entries.empty() && frame - entries.front().used >= idle; ++pops)
    {
        const auto oldest = entries.begin();
        index.erase({ oldest->key, oldest->serial });
        entries.erase(oldest);
    }
}

bool LeaderTextureCache::Decode(const std::array<std::uint32_t, 6>& words, const GuestBytes& base, const GuestBytes& mips, NativeDrawReplayTexture& texture, std::string& error)
{
    std::lock_guard lock(mutex);
    // Sampled under the lock, so the order's stamps never go backward.
    const auto clock = leaderCaches().frame.load(std::memory_order_relaxed);
    const auto same  = [](const GuestBytes& kept, const GuestBytes& read)
    {
        return kept.SharesBuffer(read) || kept == read;
    };
    const auto key   = XXH3_64bits(words.data(), sizeof(words));
    const auto first = index.lower_bound({ key, 0 });
    for (auto found = first; found != index.end() && found->first.first == key; ++found)
        if (auto& entry = *found->second; entry.fetch == words && same(entry.base, base) && same(entry.mips, mips))
        {
            entry.used = clock;
            entries.splice(entries.end(), entries, found->second);
            // Equal bytes in another retained buffer, as after the read mirror refreshed the range: keep the newer one so
            // its next read shares. Move-assigned, so a copied read's buffer is freed, not kept beside it.
            if (base.IsShared() && !entry.base.SharesBuffer(base))
                entry.base = GuestBytes(base);
            if (mips.IsShared() && !entry.mips.SharesBuffer(mips))
                entry.mips = GuestBytes(mips);
            texture = entry.decoded;
            return true;
        }
    Entry entry;
    if (!DecodeNativeTextureVersioned(words, base, mips, entry.decoded, error))
        return false;
    entry.fetch  = words;
    entry.key    = key;
    entry.base   = base;
    entry.mips   = mips;
    entry.used   = clock;
    texture      = entry.decoded;
    entry.serial = ++nextSerial;
    // The index first, the order second; the index is undone if the order cannot grow.
    const auto at = index.emplace(std::pair{ key, entry.serial }, Entries::iterator{}).first;
    try
    {
        entries.push_back(std::move(entry));
    }
    catch (...)
    {
        index.erase(at);
        throw;
    }
    at->second = std::prev(entries.end());
    return true;
}

std::size_t LeaderTextureCache::Retained()
{
    std::lock_guard lock(mutex);
    return entries.size();
}

std::size_t LeaderTextureCache::Indexed()
{
    std::lock_guard lock(mutex);
    return index.size();
}

void LeaderTextureCache::SeamKeepEntry()
{
    std::lock_guard lock(mutex);
    const auto      frame = leaderCaches().frame.load(std::memory_order_relaxed);
    Entry           entry;
    entry.fetch   = { std::uint32_t(entries.size() + 1) };
    entry.key     = XXH3_64bits(entry.fetch.data(), sizeof(entry.fetch));
    entry.used    = frame;
    entry.serial  = ++nextSerial;
    const auto at = index.emplace(std::pair{ entry.key, entry.serial }, Entries::iterator{}).first;
    try
    {
        entries.push_back(std::move(entry));
    }
    catch (...)
    {
        index.erase(at);
        throw;
    }
    at->second = std::prev(entries.end());
}

const LeaderDrawShader* LeaderDrawCatalog::Find(std::string_view pixelWordDigest) const
{
    const auto found = std::ranges::find_if(entries, [&](const LeaderDrawShader& entry)
                                            {
                                                return entry.shader.pixelGuestWordDigest == pixelWordDigest;
                                            });
    return found == entries.end() ? nullptr : &*found;
}

std::vector<IndexedBufferPixelShader> LeaderPixelShaders(const LeaderDrawCatalog& catalog)
{
    std::vector<IndexedBufferPixelShader> shaders;
    for (const auto& entry : catalog.entries)
        shaders.push_back({ entry.shader.pixelGuestWordDigest, static_cast<std::uint32_t>(entry.shader.textureFetchSlots.size()) });
    return shaders;
}

bool LoadLeaderDrawCatalog(const std::filesystem::path& directory, LeaderDrawCatalog& catalog, std::string& error)
{
    catalog = {};
    error.clear();
    std::vector<NativeGameplayShaderInterface> shaders;
    if (!LoadNativeGameplayShaders(directory, shaders, error))
        return false;
    return AdmitLeaderDrawShaders(std::move(shaders), kLeaderDrawCaller, catalog, error);
}

bool AdmitLeaderDrawShaders(std::vector<NativeGameplayShaderInterface> shaders, std::uint32_t caller, LeaderDrawCatalog& catalog, std::string& error)
{
    catalog        = {};
    catalog.caller = caller;
    error.clear();
    try
    {
        for (auto& shader : shaders)
        {
            for (std::uint32_t i = 0; i < shader.textureFetchSlots.size(); ++i)
                require(shader.textureFetchSlots[i] == i, "leader_catalog_textures");
            require(shader.alphaTestEnabled && shader.alphaTestCompare == 4 && !shader.screenSpacePosition && shader.colorTargetFormat == 0 && shader.colorExpBias == 0,
                    "leader_catalog_interface");
            require(shader.colorTargetCount == 1, "leader_catalog_color_targets");
            const auto& attributes = shader.vertexAttributes;
            require(!attributes.empty(), "leader_catalog_layout");
            LeaderDrawShader entry;
            entry.stride = attributes[0].strideBytes;
            require(entry.stride && entry.stride % 4 == 0 && entry.stride / 4 <= 0xFF, "leader_catalog_layout");
            for (const auto& attribute : attributes)
            {
                const bool          bytes = attribute.format == 6;
                const std::uint32_t size  = attribute.format == 57 ? 12U : (attribute.format == 37 ? 8U : (bytes ? 4U : 0U));
                require(size && attribute.fetchConstant == 95 && attribute.strideBytes == entry.stride && attribute.offsetBytes >= 0 && attribute.offsetBytes % 4 == 0 &&
                            std::uint32_t(attribute.offsetBytes) + size <= entry.stride && attribute.isSigned == !bytes && attribute.normalized == bytes,
                        "leader_catalog_layout");
                entry.attributeOffsets.push_back(std::uint32_t(attribute.offsetBytes));
            }
            require(!catalog.Find(shader.pixelGuestWordDigest), "leader_catalog_duplicate_pixel");
            entry.shader = std::move(shader);
            catalog.entries.push_back(std::move(entry));
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        catalog = {};
        error   = exception.what();
        return false;
    }
}

bool DecodeLeaderSampler(const std::array<std::uint32_t, 6>& words, NativeDrawReplayTextureDimension dimension, NativeDrawReplaySampler& sampler, std::string& error, std::int32_t anisotropicOverride)
{
    sampler         = {};
    namespace xenos = rex::graphics::xenos;
    xenos::xe_gpu_texture_fetch_t fetch{};
    static_assert(sizeof(fetch) == sizeof(words));
    std::memcpy(&fetch, words.data(), sizeof(fetch));
    const auto refuse = [&](const char* code)
    {
        sampler = {};
        error   = code;
        return false;
    };
    const auto expected = dimension == NativeDrawReplayTextureDimension::TextureCube ? xenos::DataDimension::kCube : xenos::DataDimension::k2DOrStacked;
    if (fetch.type != xenos::FetchConstantType::kTexture || fetch.dimension != expected || fetch.stacked)
        return refuse("leader_sampler_dimension");
    if (static_cast<unsigned>(fetch.mag_filter) > 1 || static_cast<unsigned>(fetch.min_filter) > 1)
        return refuse("leader_sampler_filter");
    if (static_cast<unsigned>(fetch.mip_filter) > static_cast<unsigned>(xenos::TextureFilter::kBaseMap))
        return refuse("leader_sampler_mip_filter");
    if (static_cast<unsigned>(fetch.aniso_filter))
        return refuse("leader_sampler_anisotropy");
    if (fetch.lod_bias)
        return refuse("leader_sampler_lod_bias");
    if (fetch.grad_exp_adjust_h || fetch.grad_exp_adjust_v)
        return refuse("leader_sampler_gradient_adjust");
    if (fetch.border_size)
        return refuse("leader_sampler_border_size");
    if (fetch.nearest_clamp_policy)
        return refuse("leader_sampler_nearest_clamp_policy");
    for (const auto clamp : { fetch.clamp_x, fetch.clamp_y })
        if (static_cast<unsigned>(clamp) > static_cast<unsigned>(xenos::ClampMode::kMirrorClampToEdge))
            return refuse("leader_sampler_clamp_mode");
    if (fetch.mip_min_level)
        return refuse("leader_sampler_min_level");
    constexpr std::array<std::uint32_t, 4> addressModes{ 1, 2, 3, 5 };
    sampler.address   = { addressModes[static_cast<unsigned>(fetch.clamp_x)], addressModes[static_cast<unsigned>(fetch.clamp_y)], 3 };
    sampler.magLinear = fetch.mag_filter == xenos::TextureFilter::kLinear;
    sampler.minLinear = fetch.min_filter == xenos::TextureFilter::kLinear;
    sampler.mipLinear = fetch.mip_filter == xenos::TextureFilter::kLinear;
    sampler.maxLod    = fetch.mip_filter == xenos::TextureFilter::kBaseMap ? 0.0F : std::numeric_limits<float>::max();
    // The SDK texture cache forces anisotropic_override on mipped fetches with
    // linear min and mag filters and a point or linear mip filter.
    std::uint32_t minLevel = 0, maxLevel = 0;
    rex::graphics::texture_util::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr, &minLevel, &maxLevel);
    if (anisotropicOverride > 0 && anisotropicOverride <= 5 && maxLevel > minLevel && sampler.magLinear && sampler.minLinear &&
        fetch.mip_filter != xenos::TextureFilter::kBaseMap)
    {
        sampler.anisotropy = static_cast<std::uint8_t>(anisotropicOverride);
        sampler.mipLinear  = true;
    }
    return true;
}

bool BuildLeaderDrawRecipe(const IndexedBufferDrawInputs& inputs, const LeaderDrawCatalog& catalog, LeaderDrawRecipe& recipe, std::string& error, LeaderTextureCache* cache)
{
    recipe = {};
    error.clear();
    if (inputs.pixelCode.empty() || inputs.pixelCode.size() % 4)
        return false;
    const auto* entry = catalog.Find(IndexedBufferMicrocodeWordDigest(inputs.pixelCode));
    if (!entry)
        return false;
    const auto& shader   = entry->shader;
    const auto& textures = shader.textureDimensions;
    try
    {
        require(inputs.inputsComplete && inputs.textureFetches.size() == textures.size() && inputs.textureBaseBytes.size() == textures.size() &&
                    inputs.textureMipBytes.size() == textures.size(),
                "leader_inputs_incomplete");
        require(inputs.arguments.caller == catalog.caller && inputs.primitive == 4 && !inputs.baseVertex && inputs.indexCount && inputs.indexCount % 3 == 0 &&
                    inputs.indexFormat == 0 && inputs.indexEndian == 1 && indexBytes(inputs).size() == std::uint64_t(inputs.indexCount) * 2,
                "leader_unsupported_draw_tuple");
        RequireZPrepassAsOneDraw(inputs, "leader");
        require(word(inputs.vertexMetadata, 28) == entry->attributeOffsets.size(), "leader_fetch_count");
        require(inputs.streams == std::vector<std::uint32_t>{ 0 } && inputs.streamFetches.size() == 1 && inputs.streamBytes.size() == 1 &&
                    inputs.arguments.stride == entry->stride,
                "leader_stream_form");
        require(inStage(inputs.vertexLiteralRegisters, false) && inStage(inputs.pixelLiteralRegisters, true), "leader_literal_stage");

        recipe.patchedVertexCode = inputs.vertexCode;
        if (!FoldSolidShaderMetadata(inputs, recipe.patchedVertexCode, recipe.effectiveState, error))
            return false;
        SolidDrawInputs linked = inputs;
        linked.vertexCode      = recipe.patchedVertexCode;
        if (!PatchVertexFetch(linked, entry->attributeOffsets, recipe.patchedVertexCode, error))
            return false;
        require(IndexedBufferMicrocodeWordDigest(recipe.patchedVertexCode) == shader.vertexGuestWordDigest, "leader_patched_vs_identity");
        const auto layout = MatchShaderFetches(recipe.patchedVertexCode, inputs.pixelCode, shader);
        require(layout != ShaderFetchMatch::VertexLayout, "leader_vertex_fetch_layout");
        require(layout != ShaderFetchMatch::TextureLayout, "leader_texture_fetch_layout");

        auto                                                         registers = GuestDrawRegisters(recipe.effectiveState);
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 3> program{ { { 0x2180, shader.shaderProgram }, { 0x2181, shader.shaderContext }, { 0x2182, shader.shaderInterpolators } } };
        for (const auto& pinned : { std::span<const std::pair<std::uint32_t, std::uint32_t>>(kLeaderFixedState), std::span<const std::pair<std::uint32_t, std::uint32_t>>(program) })
            for (const auto [index, value] : pinned)
                if (registers[index] != value)
                {
                    error = std::format("leader_fixed_state {:#x}: {:#x}", index, registers[index]);
                    return false;
                }
        if (std::ranges::none_of(kLeaderTargetForms,
                                 [&](const LeaderTargetForm& form)
                                 {
                                     return registers[0x2082] == form.scissorBottomRight && registers[0x2111] == form.viewportYScale && registers[0x2112] == form.viewportYOffset;
                                 }))
        {
            error = std::format("leader_target_form: {:#x} {:#x} {:#x}", registers[0x2082], registers[0x2111], registers[0x2112]);
            return false;
        }
        for (const auto& [index, forms, code] : { std::tuple{ 0x2200U, std::span<const std::uint32_t>(kLeaderDepthControls), "leader_depth_control" },
                                                  std::tuple{ 0x2201U, std::span<const std::uint32_t>(kLeaderBlendControls), "leader_blend_control" },
                                                  std::tuple{ 0x2205U, std::span<const std::uint32_t>(kLeaderRasterControls), "leader_raster_control" } })
            if (std::ranges::find(forms, registers[index]) == forms.end())
            {
                error = std::format("{}: {:#x}", code, registers[index]);
                return false;
            }
        for (const auto* literals : { &inputs.vertexLiteralRegisters, &inputs.pixelLiteralRegisters })
            for (const auto [index, value] : *literals)
                registers[index] = value;

        recipe.textures.resize(textures.size());
        recipe.samplers.resize(textures.size());
        std::vector<NativeGameplayTextureBinding> bindings;
        for (std::uint32_t slot = 0; slot < textures.size(); ++slot)
        {
            const auto& fetch = inputs.textureFetches[slot];
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(inputs.state, 0x480 + slot * 24 + i * 4) == fetch[i], "leader_texture_fetch_mismatch");
            if (!DecodeLeaderSampler(fetch, textures[slot], recipe.samplers[slot], error, kLeaderAnisotropicOverride))
                return false;
            const auto& base = inputs.textureBaseBytes[slot];
            const auto& mips = inputs.textureMipBytes[slot];
            std::string textureError;
            if (slot < inputs.textureResolved.size() && inputs.textureResolved[slot])
                recipe.textures[slot] = BindNativeResolvedTexture(*inputs.textureResolved[slot]);
            else if (!(cache ? cache->Decode(fetch, base, mips, recipe.textures[slot], textureError)
                             : DecodeNativeTextureVersioned(fetch, base, mips, recipe.textures[slot], textureError)))
            {
                error = "leader_texture_decode: " + textureError;
                return false;
            }
            require(recipe.textures[slot].dimension == textures[slot], "leader_texture_dimension");
            bindings.push_back({ slot, &recipe.textures[slot], &recipe.samplers[slot] });
        }

        const auto& stream = inputs.streamFetches[0];
        registers[0x48BE]  = stream[0];
        registers[0x48BF]  = stream[1];
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        const auto                                         vs = microcode(recipe.patchedVertexCode), ps = microcode(inputs.pixelCode);
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = 0;
        NativeGameplayDrawTarget target;
        target.fullViewportTarget = true;
        target.width              = 1280;
        target.height             = 720;
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(recipe.effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "leader_viewport_shadow_scale_mismatch");
        if (!BuildNativeGameplayDrawRecipe(view, shader, target, recipe.native, error))
        {
            error = "leader_recipe_rejected: " + error;
            return false;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool BuildLeaderDraw(const IndexedBufferDrawInputs& inputs, const LeaderDrawCatalog& catalog, NativeDrawReplayRecipe& draw, std::string& detail, LeaderTextureCache* cache)
{
    detail.clear();
    if (!inputs.sceneCandidate)
        return false;
    LeaderDrawRecipe recipe;
    if (!BuildLeaderDrawRecipe(inputs, catalog, recipe, detail, cache))
    {
        if (detail.empty())
            detail = "leader_recipe_rejected";
        return false;
    }
    draw = std::move(recipe.native);
    return true;
}

NativeDrawFamily MakeLeaderDrawFamily(ReadMemory read, std::shared_ptr<const LeaderDrawCatalog> catalog)
{
    auto cache = std::make_shared<LeaderTextureCache>();
    // The reader's digest views borrow from the catalog it holds.
    const auto form = catalog->caller == kSceneMeshDrawCaller ? IndexedBufferForm::SceneLeader : IndexedBufferForm::Leader;
    return MakeReaderDrawFamily<IndexedBufferDrawInputs>([read = std::move(read), catalog, form, shaders = LeaderPixelShaders(*catalog)](const NativeDrawSubmission& submission, IndexedBufferDrawInputs& inputs, std::string& detail)
                                                         {
                                                             return ReadIndexedBufferDrawInputs(submission, read, shaders, inputs, detail, form);
                                                         },
                                                         [catalog, cache](const IndexedBufferDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
                                                         {
                                                             return BuildLeaderDraw(inputs, *catalog, draw, detail, cache.get());
                                                         });
}

namespace
{

bool leaderAttribute(const NativeGameplayVertexAttribute& attribute, std::uint32_t stride)
{
    const bool          bytes = attribute.format == 6;
    const std::uint32_t size  = attribute.format == 57 ? 12U : (attribute.format == 37 ? 8U : (bytes ? 4U : 0U));
    return size && attribute.fetchConstant == 95 && attribute.strideBytes == stride && attribute.offsetBytes >= 0 && attribute.offsetBytes % 4 == 0 &&
           std::uint32_t(attribute.offsetBytes) + size <= stride && attribute.isSigned == !bytes && attribute.normalized == bytes;
}

std::uint32_t leaderTextureCount(const NativeCorpusStage& stage)
{
    return static_cast<std::uint32_t>(stage.requirements.textures.size());
}

bool leaderListed(const NativeCorpusFamily& family, const NativeCorpusStage& stage)
{
    return std::ranges::find(family.stages, stage.id) != family.stages.end();
}

std::vector<std::uint32_t> leaderAdmittedOffsets(const SolidDrawInputs& inputs)
{
    std::vector<std::uint32_t> offsets;
    for (const auto offset : DeclaredFetchOffsets(inputs))
        if (offset % 4 == 0)
            offsets.push_back(offset);
    return offsets;
}

} // namespace

std::vector<IndexedBufferPixelShader> LeaderCorpusPixelShaders(const NativeCorpusPack& pack, const NativeCorpusFamily& family)
{
    std::vector<IndexedBufferPixelShader> shaders;
    for (const auto& id : family.stages)
        if (const auto* stage = pack.FindStage(id); stage && stage->pixel)
            shaders.push_back({ stage->wordDigest, leaderTextureCount(*stage) });
    return shaders;
}

bool AdmitLeaderCorpusFamily(const NativeCorpusPack& pack, std::span<const std::string_view> required, std::string& summary, std::string& error)
{
    const auto fail = [&](std::string_view what, std::string_view detail = {})
    {
        error = std::format("leader_family_{}", what);
        if (!detail.empty())
            error += std::format(": {}", detail);
        return false;
    };
    const auto* manifest = pack.FindFamily("leader");
    if (!manifest)
        return fail("missing");
    if (manifest->contract != kLeaderFamilyContract)
        return fail("contract", manifest->contract);
    std::size_t pixels = 0;
    for (const auto& id : manifest->stages)
    {
        const auto* stage = pack.FindStage(id);
        if (!stage)
            return fail("stage", id);
        const auto& requirements = stage->requirements;
        if (!stage->pixel)
        {
            if (!requirements.textures.empty() || requirements.vertexTextureFetch)
                return fail("texture_slot", id);
            if (requirements.fetchSites.empty() || std::ranges::none_of(stage->variants, [](const NativeCorpusVariant& variant)
                                                                        {
                                                                            return !variant.screenSpacePosition && !variant.userClipPlane;
                                                                        }))
                return fail("vertex_variant", id);
            continue;
        }
        ++pixels;
        bool slots = requirements.volumeTextureSlots.empty();
        for (std::size_t i = 0; slots && i < requirements.textures.size(); ++i)
            slots = requirements.textures[i].slot == i;
        if (!slots)
            return fail("texture_slot", id);
        bool        ambiguous = false;
        const auto* found     = pack.FindPixelStage(stage->wordDigest, &ambiguous);
        if (ambiguous || found != stage)
            return fail("pixel_ambiguous", stage->wordDigest.substr(0, 16));
        if (!NativeCorpusExportsBoundTargets(*stage, 1))
            return fail("color_targets", id);
        if (!requirements.alphaTestApplicable || std::ranges::find(requirements.supportedAlphaFunctions, 4U) == requirements.supportedAlphaFunctions.end())
            return fail("alpha_function", id);
    }
    if (!pixels)
        return fail("pixel", "no pixel stage");
    for (const auto digest : required)
    {
        bool        ambiguous = false;
        const auto* stage     = pack.FindPixelStage(digest, &ambiguous);
        if (!stage || ambiguous || !leaderListed(*manifest, *stage))
            return fail("pixel", digest.substr(0, 16));
    }
    for (const auto& id : manifest->stages)
    {
        const auto* stage = pack.FindStage(id);
        if (!stage->pixel)
            continue;
        std::size_t pairs = 0;
        for (const auto& pair : manifest->pairs)
        {
            if (pair.pixel != stage->id)
                continue;
            const auto* vertex = pack.FindStage(pair.vertex);
            if (!vertex || vertex->pixel || !leaderListed(*manifest, *vertex))
                return fail("pairs", stage->wordDigest.substr(0, 16));
            if (const auto gap = NativeCorpusPairVariantGap(*vertex, *stage, false); !gap.empty())
                return fail(gap, vertex->id);
            ++pairs;
        }
        if (!pairs)
            return fail("pairs", stage->wordDigest.substr(0, 16));
    }
    summary = std::format("({} pixel stages, {} pairs)", pixels, manifest->pairs.size());
    return true;
}

bool BuildLeaderCorpusDraw(const IndexedBufferDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& error, LeaderTextureCache* cache)
{
    error.clear();
    if (!inputs.sceneCandidate || inputs.pixelCode.empty() || inputs.pixelCode.size() % 4)
        return false;
    bool        ambiguous = false;
    const auto* pixel     = pack.FindPixelStage(IndexedBufferMicrocodeWordDigest(inputs.pixelCode), &ambiguous);
    if (ambiguous)
    {
        error = "corpus_pixel_ambiguous";
        return false;
    }
    if (!pixel || !leaderListed(family, *pixel))
        return false;
    const bool profiled = profile.enabled.load(std::memory_order_relaxed) && inputs.arguments.caller == kLeaderDrawCaller;
    const bool sampled  = profiled && profile.buildSequence.fetch_add(1, std::memory_order_relaxed) % kLeaderBuildSampleEvery == 0;
    if (profiled)
        profile.builds.fetch_add(1, std::memory_order_relaxed);
    std::array<std::uint64_t, kLeaderBuildStageCount> sums{};
    StageClock                                        clock(sampled ? &sums : nullptr);
    NativeGameplayDecodeTiming                        decode;
    const DecodeSink                                  decodeSink(&decode, sampled);
    try
    {
        const auto textures = leaderTextureCount(*pixel);
        require(inputs.inputsComplete && inputs.textureFetches.size() == textures && inputs.textureBaseBytes.size() == textures && inputs.textureMipBytes.size() == textures,
                "leader_inputs_incomplete");
        require((inputs.arguments.caller == kLeaderDrawCaller || inputs.arguments.caller == kSceneMeshDrawCaller) && inputs.primitive == 4 && !inputs.baseVertex && inputs.indexCount &&
                    inputs.indexCount % 3 == 0 && inputs.indexFormat == 0 && inputs.indexEndian == 1 && indexBytes(inputs).size() == std::uint64_t(inputs.indexCount) * 2,
                "leader_unsupported_draw_tuple");
        RequireZPrepassAsOneDraw(inputs, "leader");
        const auto fetchCount = word(inputs.vertexMetadata, 28);
        const auto pairsOf    = std::ranges::count_if(family.pairs, [&](const NativeCorpusFamilyPair& pair)
                                                      {
                                                       return pair.pixel == pixel->id;
                                                      });
        require(!pairsOf || std::ranges::any_of(family.pairs,
                                                [&](const NativeCorpusFamilyPair& pair)
                                                {
                                                    const auto* vertex = pack.FindStage(pair.vertex);
                                                    return pair.pixel == pixel->id && vertex && vertex->requirements.fetchSites.size() == fetchCount;
                                                }),
                "leader_fetch_count");
        const auto stride = inputs.arguments.stride;
        require(inputs.streams == std::vector<std::uint32_t>{ 0 } && inputs.streamFetches.size() == 1 && inputs.streamBytes.size() == 1 && stride && stride % 4 == 0 && stride / 4 <= 0xFF,
                "leader_stream_form");
        require(inStage(inputs.vertexLiteralRegisters, false) && inStage(inputs.pixelLiteralRegisters, true), "leader_literal_stage");

        clock.Mark(LeaderBuildStage::Admit);
        std::vector<std::uint8_t> folded(inputs.vertexCode.begin(), inputs.vertexCode.end()), effectiveState;
        if (!FoldSolidShaderMetadata(inputs, folded, effectiveState, error))
            return false;
        SolidDrawInputs linked = inputs;
        linked.vertexCode      = folded;
        std::vector<std::uint8_t> patched;
        if (!PatchVertexFetch(linked, leaderAdmittedOffsets(inputs), patched, error))
            return false;

        clock.Mark(LeaderBuildStage::Fold);
        CorpusVertexIdentity identity;
        if (!identitySource(identity, error))
            return false;
        if (!CorpusIdentityMatchesInputs(inputs, inputs.vertexLiteralRegisters, identity))
        {
            error = "leader_corpus_identity_stale";
            return false;
        }
        clock.Mark(LeaderBuildStage::Identity);
        NativeCorpusDraw corpus;
        if (!MakeNativeCorpusDraw(pack, inputs, identity, corpus, error))
            return false;
        const auto* vertex = corpus.vertex();
        if (!vertex || corpus.pixel() != pixel || !NativeCorpusPairListed(family, *vertex, *pixel))
        {
            error = "leader_corpus_pair_unlisted";
            return false;
        }
        for (const auto& attribute : corpus.attributes())
            require(leaderAttribute(attribute, stride), "leader_vertex_fetch_layout");
        require(vertex->requirements.textures.empty() && !vertex->requirements.vertexTextureFetch, "leader_texture_fetch_layout");
        require(std::ranges::none_of(pixel->requirements.textures,
                                     [](const NativeCorpusTexture& texture)
                                     {
                                         return texture.dimension == NativeDrawReplayTextureDimension::Texture1D;
                                     }),
                "corpus_texture_1d");
        require(NativeCorpusExportsBoundTargets(*pixel, 1), "leader_color_targets");
        clock.Mark(LeaderBuildStage::Select);

        auto       registers = GuestDrawRegisters(effectiveState);
        const bool claiming  = SceneClaimActive();
        if (claiming && inputs.shadowReads)
            MarkGuestDrawRegisterReads(*inputs.shadowReads, kFoldedShadowWords);
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 3> program{ { { 0x2180, corpus.program() }, { 0x2181, corpus.context() }, { 0x2182, corpus.interpolators() } } };
        for (const auto& pinned : { std::span<const std::pair<std::uint32_t, std::uint32_t>>(kLeaderFixedState), std::span<const std::pair<std::uint32_t, std::uint32_t>>(program) })
            for (const auto [index, value] : pinned)
                if (registers[index] != value)
                {
                    error = std::format("leader_fixed_state {:#x}: {:#x}", index, registers[index]);
                    return false;
                }
        if (std::ranges::none_of(kLeaderTargetForms,
                                 [&](const LeaderTargetForm& form)
                                 {
                                     return registers[0x2082] == form.scissorBottomRight && registers[0x2111] == form.viewportYScale && registers[0x2112] == form.viewportYOffset;
                                 }))
        {
            error = std::format("leader_target_form: {:#x} {:#x} {:#x}", registers[0x2082], registers[0x2111], registers[0x2112]);
            return false;
        }
        for (const auto& [index, forms, code] : { std::tuple{ 0x2200U, std::span<const std::uint32_t>(kLeaderDepthControls), "leader_depth_control" },
                                                  std::tuple{ 0x2201U, std::span<const std::uint32_t>(kLeaderBlendControls), "leader_blend_control" },
                                                  std::tuple{ 0x2205U, std::span<const std::uint32_t>(kLeaderRasterControls), "leader_raster_control" } })
            if (std::ranges::find(forms, registers[index]) == forms.end())
            {
                error = std::format("{}: {:#x}", code, registers[index]);
                return false;
            }
        if (!OverlayShaderLiterals(registers, inputs.vertexLiteralRegisters, inputs.pixelLiteralRegisters, error))
            return false;

        clock.Mark(LeaderBuildStage::State);
        std::vector<NativeDrawReplayTexture>      decoded(textures);
        std::vector<NativeDrawReplaySampler>      samplers(textures);
        std::vector<NativeGameplayTextureBinding> bindings;
        for (std::uint32_t slot = 0; slot < textures; ++slot)
        {
            const auto& fetch = inputs.textureFetches[slot];
            for (std::size_t i = 0; i < fetch.size(); ++i)
                require(word(inputs.state, 0x480 + slot * 24 + i * 4) == fetch[i], "leader_texture_fetch_mismatch");
            const auto dimension = pixel->requirements.textures[slot].dimension;
            if (!DecodeLeaderSampler(fetch, dimension, samplers[slot], error, kLeaderAnisotropicOverride))
                return false;
            const auto& base = inputs.textureBaseBytes[slot];
            const auto& mips = inputs.textureMipBytes[slot];
            std::string textureError;
            if (slot < inputs.textureResolved.size() && inputs.textureResolved[slot])
                decoded[slot] = BindNativeResolvedTexture(*inputs.textureResolved[slot]);
            else if (!(cache ? cache->Decode(fetch, base, mips, decoded[slot], textureError)
                             : DecodeNativeTextureVersioned(fetch, base, mips, decoded[slot], textureError)))
            {
                error = "leader_texture_decode: " + textureError;
                return false;
            }
            require(decoded[slot].dimension == dimension, "leader_texture_dimension");
            bindings.push_back({ slot, &decoded[slot], &samplers[slot] });
            for (std::size_t i = 0; i < fetch.size(); ++i)
                registers[0x4800 + 6 * slot + i] = fetch[i];
        }

        clock.Mark(LeaderBuildStage::Textures);
        const auto& stream = inputs.streamFetches[0];
        registers[0x48BE]  = stream[0];
        registers[0x48BF]  = stream[1];
        const std::array<NativeGameplayVertexFetchSpan, 1> fetches{ { { 95, stream[0] & ~3U, inputs.streamBytes[0] } } };
        const auto                                         vs = microcode(corpus.effectiveCode()), ps = microcode(inputs.pixelCode);
        NativeGameplayDrawView                             view;
        view.registers       = registers;
        view.vertexMicrocode = vs;
        view.pixelMicrocode  = ps;
        view.vertexFetches   = fetches;
        view.textureBindings = bindings;
        view.indexBytes      = indexBytes(inputs);
        view.primitive       = inputs.primitive;
        view.indexCount      = inputs.indexCount;
        view.indexFormat     = 0;
        NativeGameplayDrawTarget target;
        target.fullViewportTarget = true;
        target.width              = 1280;
        target.height             = 720;
        if (!DecodeNativeGameplayViewportAndScissor(registers, target.viewport, target.scissor, error))
            return false;
        const std::array<float, 6> viewport{ target.viewport.x, target.viewport.y, target.viewport.width, target.viewport.height, target.viewport.minDepth, target.viewport.maxDepth };
        if (claiming && inputs.shadowReads)
            inputs.shadowReads->MarkBytes(0x3168, viewport.size() * 4);
        for (unsigned i = 0; i < viewport.size(); ++i)
            require(word(effectiveState, 0x3168 + i * 4) == std::bit_cast<std::uint32_t>(viewport[i]), "leader_viewport_shadow_scale_mismatch");
        const bool                             reuse = contentReuse.load(std::memory_order_relaxed) && !contentPaused && inputs.arguments.caller == kLeaderDrawCaller && !SceneVerifyingClaimedHit();
        const LeaderGeometryQuery              query{ NativeIndexConversionControls(view), corpus.attributes(), FloatRoundingMode(), view.indexBytes, fetches[0].bytes, inputs.indexBytes.Buffer(), inputs.streamBytes[0].Buffer() };
        NativeGameplayDecodedGeometry          geometry;
        std::shared_ptr<const LeaderCompanion> kept;
        bool                                   reused = false;
        if (reuse && findGeometry(query, geometry))
        {
            view.decodedGeometry = &geometry;
            reused               = true;
        }
        const bool             keep = reuse && !reused;
        NativeDrawReplayRecipe built;
        if (!BuildNativeCorpusDrawRecipe(view, corpus, target, built, error))
        {
            error = "leader_recipe_rejected: " + error;
            return false;
        }
        draw = std::move(built);
        clock.Mark(LeaderBuildStage::Recipe);
        if (profiled)
        {
            std::uint64_t textureBytes = 0;
            for (std::uint32_t slot = 0; slot < textures; ++slot)
                textureBytes += inputs.textureBaseBytes[slot].size() + inputs.textureMipBytes[slot].size();
            profile.built.fetch_add(1, std::memory_order_relaxed);
            profile.indexBytes.fetch_add(indexBytes(inputs).size(), std::memory_order_relaxed);
            profile.vertexBytes.fetch_add(inputs.streamBytes[0].size(), std::memory_order_relaxed);
            profile.codeBytes.fetch_add(inputs.vertexCode.size() + inputs.pixelCode.size(), std::memory_order_relaxed);
            profile.textureBytes.fetch_add(textureBytes, std::memory_order_relaxed);
            probeContent(inputs);
            clock.Skip();
        }
        if (claiming)
        {
            ClaimedDrawFacts facts;
            facts.c0x = { vertex->requirements.effectivePsC0xBits, pixel->requirements.effectivePsC0xBits };
            for (std::uint32_t slot = 0; slot < textures; ++slot)
                if (slot < inputs.textureResolved.size() && inputs.textureResolved[slot])
                    facts.resolved.emplace_back(slot, slot);
            facts.geometry = keep ? &geometry : nullptr;
            facts.kept     = reuse ? &kept : nullptr;
            facts.query    = reuse ? &query : nullptr;
            OfferClaimedDraw(inputs, identity, draw, std::move(facts));
        }
        if (keep && !(geometry.indices && geometry.vertices))
            geometry = copyGeometry(draw);
        if (keep)
            keepGeometry(query, geometry);
        if (kept)
            AttachLeaderCompanion(std::move(kept));
        clock.Mark(LeaderBuildStage::Offer);
        if (sampled)
        {
            profile.samples.fetch_add(1, std::memory_order_relaxed);
            for (std::size_t i = 0; i < sums.size(); ++i)
                profile.stageNanoseconds[i].fetch_add(sums[i], std::memory_order_relaxed);
            profile.indexNanoseconds.fetch_add(decode.indexNanoseconds, std::memory_order_relaxed);
            profile.vertexNanoseconds.fetch_add(decode.vertexNanoseconds, std::memory_order_relaxed);
            profile.indices.fetch_add(decode.indices, std::memory_order_relaxed);
            profile.vertices.fetch_add(decode.vertices, std::memory_order_relaxed);
            profile.decodedBytes.fetch_add(decode.vertexBytes + decode.indices * sizeof(std::uint32_t), std::memory_order_relaxed);
            if (reuse)
            {
                const auto total = std::accumulate(sums.begin(), sums.end(), std::uint64_t{ 0 });
                (reused ? profile.reuseSamples : profile.freshSamples).fetch_add(1, std::memory_order_relaxed);
                (reused ? profile.reuseNanoseconds : profile.freshNanoseconds).fetch_add(total, std::memory_order_relaxed);
            }
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

NativeDrawFamily MakeLeaderCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack)
{
    return MakeLeaderCorpusDrawFamily(std::move(read), std::move(pack), kLeaderBandPixelWordDigests);
}

NativeDrawFamily MakeLeaderCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::span<const std::string_view> bandPixels)
{
    const auto* manifest = pack ? pack->FindFamily("leader") : nullptr;
    if (!manifest)
        throw std::invalid_argument("leader_family_missing");
    auto cache = std::make_shared<LeaderTextureCache>();
    // The reader's digest views borrow from the pack, which both closures keep.
    auto shaders = LeaderCorpusPixelShaders(*pack, *manifest);
    auto band    = shaders;
    std::erase_if(band, [&](const IndexedBufferPixelShader& shader)
                  {
                      return std::ranges::find(bandPixels, shader.wordDigest) == bandPixels.end();
                  });
    return MakeReaderDrawFamily<IndexedBufferDrawInputs>(
        [read, pack, shaders = std::move(shaders), band = std::move(band), family = *manifest](const NativeDrawSubmission& submission, IndexedBufferDrawInputs& inputs, std::string& detail)
        {
            const bool model   = submission.caller != kSceneMeshDrawCaller;
            const bool counted = submission.caller == kLeaderDrawCaller && profile.enabled.load(std::memory_order_relaxed);
            const bool timed   = counted && profile.readSequence.fetch_add(1, std::memory_order_relaxed) % kLeaderBuildSampleEvery == 0;
            if (counted)
                profile.reads.fetch_add(1, std::memory_order_relaxed);
            const auto started = timed ? ProfileClock::now() : ProfileClock::time_point{};
            const bool readOk  = ReadIndexedBufferDrawInputs(submission, read, model ? shaders : band, inputs, detail, model ? IndexedBufferForm::Leader : IndexedBufferForm::SceneLeader, {}, {}, true);
            if (timed)
            {
                profile.readSamples.fetch_add(1, std::memory_order_relaxed);
                profile.readerNanoseconds.fetch_add(nanosecondsSince(started), std::memory_order_relaxed);
            }
            if (counted && readOk)
                profile.readsAccepted.fetch_add(1, std::memory_order_relaxed);
            if (!readOk)
                return false;
            // The Z prepass admits only a ONE/ZERO blend, which no leader form
            // has: a bracketed draw is left to the scene family.
            if (inputs.state.size() == 0x3500 && (inputs.state[0x2ABC] & 0x40))
            {
                detail.clear();
                return false;
            }
            if (model)
                return true;
            if (!inputs.sceneCandidate)
                return false;
            if (!(inputs.primitive == 4 && !inputs.baseVertex && inputs.indexCount && inputs.indexCount % 3 == 0 && inputs.indexFormat == 0 && inputs.indexEndian == 1))
            {
                detail.clear();
                return false;
            }
            CorpusVertexIdentity identity;
            NativeCorpusDraw     draw;
            std::string          error;
            if (!ReadDrawCorpusIdentity(read, inputs, identity, error) || !MakeNativeCorpusDraw(*pack, inputs, identity, draw, error))
            {
                detail = error.empty() ? "leader_recipe_rejected" : error;
                return false;
            }
            if (!draw.vertex() || !draw.pixel() || !NativeCorpusPairListed(family, *draw.vertex(), *draw.pixel()))
            {
                detail.clear();
                return false;
            }
            return true;
        },
        [read, pack, family = *manifest, cache](const IndexedBufferDrawInputs& inputs, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            detail.clear();
            if (!inputs.sceneCandidate)
                return false;
            const NativeCorpusIdentitySource identitySource = [&](CorpusVertexIdentity& identity, std::string& error)
            {
                return ReadDrawCorpusIdentity(read, inputs, identity, error);
            };
            if (!BuildLeaderCorpusDraw(inputs, identitySource, *pack, family, draw, detail, cache.get()))
            {
                if (detail.empty())
                    detail = "leader_recipe_rejected";
                return false;
            }
            return true;
        });
}

NativeDrawFamilyRegistration LeaderDrawFamily()
{
    return { "leader model", "leader", "leader model shader catalog", [](const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 auto catalog = std::make_shared<LeaderDrawCatalog>();
                 if (!LoadLeaderDrawCatalog(source, *catalog, error))
                     return false;
                 summary = std::format("({} pairs)", catalog->entries.size());
                 family  = MakeLeaderDrawFamily(std::move(read), std::move(catalog));
                 return true;
             },
             [](std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error)
             {
                 if (!AdmitLeaderCorpusFamily(*pack, kLeaderPixelWordDigests, summary, error))
                     return false;
                 family = MakeLeaderCorpusDrawFamily(std::move(read), std::move(pack));
                 return true;
             } };
}

} // namespace rerevved::gpu::guest_d3d
