#include "frame_replay.h"

#include "gpu/guest_d3d/frame_capture.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <sstream>
#include <thread>

namespace rerevved::gpu::guest_d3d
{

namespace fc = frame_capture;

namespace
{

using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;

constexpr std::size_t kCacheBytes = std::size_t(768) << 20;

// The draw profile's sampling position a profiled replay draw uses: one no hook uses.
constexpr std::size_t kProfilePosition = 7;

std::uint64_t Mix(std::uint64_t hash, std::uint64_t value) noexcept
{
    hash = (hash ^ value) * 0x9E3779B97F4A7C15ULL;
    return hash ^ (hash >> 29);
}

std::uint64_t ReadHash(std::uint64_t address, std::uint64_t size, bool physical) noexcept
{
    return Mix(Mix(Mix(1, address), size), physical);
}

std::uint64_t ResolvedHash(const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark) noexcept
{
    std::uint64_t hash = Mix(2, mark);
    for (const auto word : fetch)
        hash = Mix(hash, word);
    return hash;
}

std::uint64_t BindHash(const GuestResourceRead& request) noexcept
{
    std::uint64_t hash = Mix(Mix(Mix(Mix(3, std::uint64_t(request.kind)), request.address), request.size), request.header);
    for (const auto word : request.words)
        hash = Mix(hash, word);
    return hash;
}

bool SameRequest(const GuestResourceRead& a, const GuestResourceRead& b) noexcept
{
    return a.kind == b.kind && a.address == b.address && a.size == b.size && a.header == b.header && a.words == b.words;
}

const Bytes& EmptyBlob()
{
    static const Bytes empty = std::make_shared<const std::vector<std::uint8_t>>();
    return empty;
}

} // namespace

bool CaptureFiles::Load(const std::filesystem::path& directory, CaptureFiles& capture, std::string& error)
{
    std::ifstream header(directory / std::string(fc::kHeaderName), std::ios::binary);
    if (!header)
    {
        error = "no capture header in " + directory.string();
        return false;
    }
    for (std::string line; std::getline(header, line);)
        if (const auto at = line.find('='); at != std::string::npos)
            capture.header[line.substr(0, at)] = line.substr(at + 1);
    if (capture.header["format"] != fc::kMagic || capture.header["version"] != std::to_string(fc::kVersion))
    {
        error = "not a version " + std::to_string(fc::kVersion) + " frame capture: " + capture.header["format"] + " " + capture.header["version"];
        return false;
    }

    capture.blobFile.open(directory / std::string(fc::kBlobsName), std::ios::binary);
    if (!capture.blobFile)
    {
        error = "no blob file in " + directory.string();
        return false;
    }
    std::error_code sizeFailure;
    const auto      blobsSize = std::uint64_t(std::filesystem::file_size(directory / std::string(fc::kBlobsName), sizeFailure));
    for (std::uint64_t at = 0; !sizeFailure && at + 20 <= blobsSize;)
    {
        std::array<std::uint8_t, 20> head{};
        capture.blobFile.seekg(std::streamoff(at));
        capture.blobFile.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));
        if (capture.blobFile.gcount() != std::streamsize(head.size()))
            break;
        fc::ByteReader reader(head);
        const auto     id   = reader.GetId();
        const auto     size = reader.Get<std::uint32_t>();
        if (at + head.size() + size > blobsSize)
            break;
        capture.index.emplace(id, std::pair<std::uint64_t, std::uint32_t>{ at + head.size(), size });
        at += head.size() + size;
    }
    capture.blobFile.clear();

    std::ifstream             events(directory / std::string(fc::kEventsName), std::ios::binary);
    std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(events)), std::istreambuf_iterator<char>());
    std::size_t               position = 0;
    CapturedSet*              set      = nullptr;
    CapturedFrame*            frame    = nullptr;
    bool                      open     = false;
    const auto                finish   = [&](std::uint8_t reason)
    {
        if (!set)
            return;
        if (open)
        {
            set->draws.pop_back();
            if (frame && !frame->steps.empty() && frame->steps.back().draw)
                frame->steps.pop_back();
            ++capture.droppedDraws;
            open = false;
        }
        set->endReason = reason;
        set            = nullptr;
        frame          = nullptr;
    };
    const auto step = [&](std::shared_ptr<CapturedEvent> event)
    {
        if (!frame)
        {
            set->frames.push_back({ set->frame, {} });
            frame = &set->frames.back();
        }
        frame->steps.push_back({ false, 0, std::move(event) });
    };
    while (position + 5 <= data.size())
    {
        const auto    type = fc::Record(data[position]);
        std::uint32_t size = 0;
        std::memcpy(&size, data.data() + position + 1, 4);
        if (position + 5 + size > data.size())
            break;
        fc::ByteReader in(std::span<const std::uint8_t>(data.data() + position + 5, size));
        position += 5 + size;
        if (type == fc::Record::SetBegin)
        {
            finish(255);
            capture.sets.emplace_back();
            set        = &capture.sets.back();
            set->index = in.Get<std::uint32_t>();
            set->frame = in.Get<std::uint64_t>();
            continue;
        }
        if (!set)
            continue;
        if (type == fc::Record::SetEnd)
        {
            finish(in.Get<std::uint8_t>());
            continue;
        }
        if (type == fc::Record::FrameBegin)
        {
            set->frames.push_back({ in.Get<std::uint64_t>(), {} });
            frame = &set->frames.back();
            continue;
        }
        if (type == fc::Record::DrawBegin)
        {
            if (open)
            {
                set->draws.pop_back();
                frame->steps.pop_back();
                ++capture.droppedDraws;
            }
            CapturedDraw draw;
            if (!fc::GetSubmission(in, draw.submission, draw.entryState))
                continue;
            set->draws.push_back(std::move(draw));
            if (!frame)
            {
                set->frames.push_back({ set->frame, {} });
                frame = &set->frames.back();
            }
            frame->steps.push_back({ true, set->draws.size() - 1, nullptr });
            open = true;
            continue;
        }
        if (type == fc::Record::DrawEnd)
        {
            if (!open)
                continue;
            auto& outcome  = set->draws.back().outcome;
            outcome.result = in.Get<std::uint8_t>();
            outcome.detail = in.GetString();
            outcome.digest = in.Get<std::uint64_t>();
            in.Get<std::uint64_t>(); // the captured build time is not replayed
            open = false;
            continue;
        }
        if (type == fc::Record::Read || type == fc::Record::View || type == fc::Record::Resolved)
        {
            if (!open)
                continue;
            CapturedItem item;
            if (type == fc::Record::Resolved)
            {
                item.kind = CapturedItem::Kind::Resolved;
                for (auto& word : item.fetch)
                    word = in.Get<std::uint32_t>();
                item.operationMark           = in.Get<std::uint64_t>();
                item.present                 = in.Get<std::uint8_t>() != 0;
                item.miss                    = NativeResolvedTextureMiss(in.Get<std::uint8_t>());
                item.answer.frameTextureId   = in.Get<std::uint64_t>();
                item.answer.layout.width     = in.Get<std::uint32_t>();
                item.answer.layout.height    = in.Get<std::uint32_t>();
                item.answer.layout.format    = NativeDrawReplayTextureFormat(in.Get<std::uint32_t>());
                item.answer.layout.mipLevels = in.Get<std::uint32_t>();
                item.answer.layout.dimension = NativeDrawReplayTextureDimension(in.Get<std::uint32_t>());
                for (auto& value : item.answer.swizzle)
                    value = in.Get<std::uint8_t>();
            }
            else
            {
                item.kind     = type == fc::Record::Read ? CapturedItem::Kind::Read : CapturedItem::Kind::View;
                item.address  = in.Get<std::uint64_t>();
                item.size     = in.Get<std::uint64_t>();
                item.physical = in.Get<std::uint8_t>() != 0;
                item.shared   = (in.Get<std::uint8_t>() & 1) != 0;
                item.bytes    = in.GetId();
            }
            if (in.Ok())
                set->draws.back().items.push_back(std::move(item));
            continue;
        }

        auto  event = std::make_shared<CapturedEvent>();
        auto& body  = event->event;
        switch (type)
        {
            case fc::Record::Register:
                body.type         = GuestMirrorEventType::Register;
                body.registration = fc::GetRegistration(in);
                body.bound        = in.Get<std::uint8_t>() != 0;
                body.locks        = in.Get<std::uint32_t>();
                break;
            case fc::Record::Locked:
                body.type   = GuestMirrorEventType::Locked;
                body.kind   = GuestResourceKind(in.Get<std::uint8_t>());
                body.header = in.Get<std::uint32_t>();
                break;
            case fc::Record::Unlocked:
                body.type   = GuestMirrorEventType::Unlocked;
                body.header = in.Get<std::uint32_t>();
                break;
            case fc::Record::Released:
                body.type   = GuestMirrorEventType::Released;
                body.header = in.Get<std::uint32_t>();
                break;
            case fc::Record::ReleasedAll:
                body.type = GuestMirrorEventType::ReleasedAll;
                break;
            case fc::Record::Freed:
                body.type     = GuestMirrorEventType::Freed;
                body.physical = in.Get<std::uint32_t>();
                body.size     = in.Get<std::uint32_t>();
                break;
            case fc::Record::Written:
            case fc::Record::Notice:
                body.type    = type == fc::Record::Written ? GuestMirrorEventType::Written : GuestMirrorEventType::Notice;
                body.begin   = in.Get<std::uint64_t>();
                body.end     = in.Get<std::uint64_t>();
                body.resolve = in.Get<std::uint8_t>() != 0;
                break;
            case fc::Record::Epoch:
                body.type  = GuestMirrorEventType::Epoch;
                body.cause = in.Get<std::uint8_t>();
                break;
            case fc::Record::Prime:
                body.type         = GuestMirrorEventType::Prime;
                body.registration = fc::GetRegistration(in);
                body.locks        = in.Get<std::uint32_t>();
                body.resolved[0]  = in.Get<std::uint8_t>() != 0;
                body.resolved[1]  = in.Get<std::uint8_t>() != 0;
                event->held[0]    = in.GetId();
                event->held[1]    = in.GetId();
                break;
            case fc::Record::Bind:
            {
                body.type             = GuestMirrorEventType::Bind;
                body.request          = fc::GetRequest(in);
                event->resultPresent  = in.Get<std::uint8_t>() != 0;
                event->resultSize     = in.Get<std::uint32_t>();
                event->resultHash     = in.GetId();
                body.watch            = in.Get<std::uint8_t>();
                body.refreshed        = in.Get<std::uint8_t>() != 0;
                body.refreshAddress   = in.Get<std::uint32_t>();
                body.refreshSize      = in.Get<std::uint32_t>();
                event->refresh        = in.GetId();
                const bool drawThread = in.Get<std::uint8_t>() != 0;
                if (open && drawThread && in.Ok())
                {
                    CapturedItem item;
                    item.kind           = CapturedItem::Kind::Bind;
                    item.request        = body.request;
                    item.resultPresent  = event->resultPresent;
                    item.resultSize     = event->resultSize;
                    item.resultHash     = event->resultHash;
                    item.watch          = body.watch;
                    item.refreshed      = body.refreshed;
                    item.refreshAddress = body.refreshAddress;
                    item.refreshSize    = body.refreshSize;
                    item.bytes          = event->refresh;
                    set->draws.back().items.push_back(std::move(item));
                    continue;
                }
                break;
            }
            default:
                continue;
        }
        if (!in.Ok())
            continue;
        if (open)
        {
            CapturedItem item;
            item.kind  = CapturedItem::Kind::Event;
            item.event = std::move(event);
            set->draws.back().items.push_back(std::move(item));
        }
        else
            step(std::move(event));
    }
    capture.droppedBytes += data.size() - position;
    finish(255);
    return true;
}

Bytes CaptureFiles::Blob(const fc::BlobId& id) const
{
    if (id.Empty())
        return EmptyBlob();
    if (const auto found = cache.find(id); found != cache.end())
        return found->second;
    const auto at = index.find(id);
    if (at == index.end())
        return nullptr;
    auto bytes = std::make_shared<std::vector<std::uint8_t>>(at->second.second);
    blobFile.clear();
    blobFile.seekg(std::streamoff(at->second.first));
    blobFile.read(reinterpret_cast<char*>(bytes->data()), std::streamsize(bytes->size()));
    if (blobFile.gcount() != std::streamsize(bytes->size()))
        return nullptr;
    if (cached + bytes->size() > kCacheBytes)
    {
        cache.clear();
        cached = 0;
    }
    cached += bytes->size();
    return cache.emplace(id, std::move(bytes)).first->second;
}

namespace
{

struct Prepared
{
    const CapturedDraw*                                  draw = nullptr;
    std::vector<Bytes>                                   first, second;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> table;
    std::vector<std::uint8_t>                            used;
    std::vector<std::uint32_t>                           eventItems;
    std::size_t                                          nextEvent = 0;
    Bytes                                                entryState;

    struct Check
    {
        GuestResourceRead         request;
        std::optional<GuestBytes> result;
        std::uint32_t             item = 0;
    };

    std::vector<Check> checks;
};

class Environment
{
public:
    Environment(const CaptureFiles& capture, ReplayErrors& errors)
    : shaderCache(std::make_shared<GuestShaderReadCache>())
    , capture(capture)
    , errors(errors)
    {
        GuestResourceMirrors::Config config;
        config.watch = [this](std::uint32_t, std::uint32_t)
        {
            return !context || context->watch != 2;
        };
        registry  = std::make_unique<GuestResourceMirrors>(std::move(config));
        read      = ReadMemory([this](std::uint64_t address, std::uint64_t size, bool physical)
                               {
                              return Read(address, size, physical);
                               });
        read.view = [this](std::uint64_t address, std::uint64_t size, bool physical)
        {
            return View(address, size, physical);
        };
        read.shaderCache     = shaderCache;
        read.resolvedTexture = [this](const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark, NativeResolvedTextureMiss& miss)
        {
            return Resolved(fetch, mark, miss);
        };
        read.mirroredResource = [this](const GuestResourceRead& request)
        {
            return Bind(request);
        };
    }

    void Prepare(const CapturedDraw& draw, Prepared& prepared)
    {
        prepared      = Prepared{};
        prepared.draw = &draw;
        const auto n  = draw.items.size();
        prepared.first.resize(n);
        prepared.second.resize(n);
        prepared.used.assign(n, 0);
        prepared.table.reserve(n);
        if (!draw.entryState.Empty())
            prepared.entryState = capture.Blob(draw.entryState);
        for (std::uint32_t i = 0; i < n; ++i)
        {
            const auto& item = draw.items[i];
            switch (item.kind)
            {
                case CapturedItem::Kind::Read:
                case CapturedItem::Kind::View:
                    prepared.first[i] = capture.Blob(item.bytes);
                    prepared.table.emplace_back(ReadHash(item.address, item.size, item.physical), i);
                    break;
                case CapturedItem::Kind::Resolved:
                    prepared.table.emplace_back(ResolvedHash(item.fetch, item.operationMark), i);
                    break;
                case CapturedItem::Kind::Bind:
                    prepared.first[i] = capture.Blob(item.bytes);
                    prepared.table.emplace_back(BindHash(item.request), i);
                    break;
                case CapturedItem::Kind::Event:
                    prepared.first[i]  = capture.Blob(item.event->event.type == GuestMirrorEventType::Bind ? item.event->refresh : item.event->held[0]);
                    prepared.second[i] = capture.Blob(item.event->held[1]);
                    prepared.eventItems.push_back(i);
                    break;
            }
        }
        std::ranges::sort(prepared.table);
    }

    void Begin(Prepared* prepared)
    {
        current  = prepared;
        excluded = 0;
    }

    void End()
    {
        ApplyUntil(UINT32_MAX);
        for (const auto& check : current->checks)
        {
            const auto& item = current->draw->items[check.item];
            if (check.result.has_value() != item.resultPresent)
                Fail(errors.bindPresence, std::format("bind {:08X}+{:X} answered {} the capture {}", check.request.address, check.request.size, check.result ? "bytes where" : "nothing where", item.resultPresent ? "had bytes" : "had none"));
            else if (check.result)
            {
                if (check.result->size() != item.resultSize)
                    Fail(errors.bindSize, std::format("bind {:08X}+{:X} answered {} bytes, the capture {}", check.request.address, check.request.size, check.result->size(), item.resultSize));
                else if (fc::HashBytes(std::span<const std::uint8_t>(*check.result)) != item.resultHash)
                    Fail(errors.bindBytes, std::format("bind {:08X}+{:X} answered other bytes than the capture", check.request.address, check.request.size));
            }
        }
        current = nullptr;
    }

    void Apply(const CapturedEvent& event, const Bytes& first, const Bytes& second)
    {
        const auto& body = event.event;
        switch (body.type)
        {
            case GuestMirrorEventType::Register:
                if (skipRepeatPrimes)
                    for (const auto& range : body.registration.ranges)
                        primes.Changed(body.registration.header, range.address, range.size);
                registry->Register(body.registration, body.bound);
                break;
            case GuestMirrorEventType::Locked:
                if (skipRepeatPrimes)
                    primes.Changed(body.header, 0, 0);
                registry->Locked(body.kind, body.header);
                break;
            case GuestMirrorEventType::Unlocked:
                if (skipRepeatPrimes)
                    primes.Changed(body.header, 0, 0);
                registry->Unlocked(body.header);
                break;
            case GuestMirrorEventType::Released:
                if (skipRepeatPrimes)
                    primes.Changed(body.header, 0, 0);
                registry->Released(body.header);
                break;
            case GuestMirrorEventType::ReleasedAll:
                if (skipRepeatPrimes)
                    primes.Clear();
                registry->ReleasedAll();
                break;
            case GuestMirrorEventType::Freed:
                if (skipRepeatPrimes)
                    primes.Freed(body.physical, body.size);
                registry->Freed(body.physical, body.size);
                break;
            case GuestMirrorEventType::Written:
                if (skipRepeatPrimes)
                    primes.Changed(0, body.begin, body.end - body.begin);
                registry->Written(body.begin, body.end, body.resolve);
                break;
            case GuestMirrorEventType::Notice:
                if (skipRepeatPrimes)
                    primes.Changed(0, body.begin, body.end - body.begin);
                GuestResourceMirrors::WriteNotice(registry.get(), std::uint32_t(body.begin), std::uint32_t(body.end - body.begin), false);
                break;
            case GuestMirrorEventType::Epoch:
                AdvanceGuestShaderEpoch(GuestShaderEpochCause(body.cause));
                break;
            case GuestMirrorEventType::Prime:
                if (skipRepeatPrimes)
                {
                    if (repeating && primes.Skip(&event, body.registration.header, registry->SerialOf(body.registration.header)))
                    {
                        ++primesSkipped;
                        break;
                    }
                    primesApplied += repeating;
                }
                registry->Restore(body.registration, body.locks, body.resolved, { event.held[0].Empty() ? nullptr : first, event.held[1].Empty() ? nullptr : second });
                if (skipRepeatPrimes)
                    primes.Applied(&event, body.registration, registry->SerialOf(body.registration.header));
                break;
            case GuestMirrorEventType::Bind:
            {
                if (skipRepeatPrimes)
                    primes.Bound(body.request.kind, body.request.header, body.request.address, body.request.size);
                BindContext other{ body.watch, body.refreshed, body.refreshAddress, body.refreshSize, first };
                context = &other;
                (void)registry->Bind(body.request, [this](std::uint32_t address, std::uint32_t size)
                                     {
                                         return Refresh(address, size);
                                     });
                context = nullptr;
                break;
            }
        }
    }

    ReadMemory                            read;
    std::unique_ptr<GuestResourceMirrors> registry;
    std::shared_ptr<GuestShaderReadCache> shaderCache;
    std::uint64_t                         excluded         = 0;
    bool                                  skipRepeatPrimes = false, repeating = false;
    std::uint64_t                         primesSkipped = 0, primesApplied = 0;

private:
    struct BindContext
    {
        std::uint8_t  watch     = 0;
        bool          refreshed = false;
        std::uint32_t address = 0, size = 0;
        Bytes         bytes;
    };

    RepeatPrimes primes;

    void Fail(std::uint64_t& counter, std::string text)
    {
        ++counter;
        if (errors.examples.size() < 16 && std::ranges::find(errors.examples, text) == errors.examples.end())
            errors.examples.push_back(std::move(text));
    }

    void ApplyUntil(std::uint32_t item)
    {
        while (current->nextEvent < current->eventItems.size() && current->eventItems[current->nextEvent] < item)
        {
            const auto i = current->eventItems[current->nextEvent++];
            Apply(*current->draw->items[i].event, current->first[i], current->second[i]);
        }
    }

    // The nth call of a key finds the nth recorded one; later calls repeat the last.
    template <typename Match>
    std::optional<std::uint32_t> Find(std::uint64_t hash, const Match& match)
    {
        auto                         it = std::lower_bound(current->table.begin(), current->table.end(), std::pair<std::uint64_t, std::uint32_t>{ hash, 0 });
        std::optional<std::uint32_t> last;
        for (; it != current->table.end() && it->first == hash; ++it)
        {
            if (!match(current->draw->items[it->second]))
                continue;
            last = it->second;
            if (!current->used[it->second])
            {
                current->used[it->second] = 1;
                return last;
            }
        }
        return last;
    }

    std::optional<std::uint32_t> FindRead(std::uint64_t address, std::uint64_t size, bool physical)
    {
        return Find(ReadHash(address, size, physical), [&](const CapturedItem& item)
                    {
                        return (item.kind == CapturedItem::Kind::Read || item.kind == CapturedItem::Kind::View) && item.address == address && item.size == size && item.physical == physical;
                    });
    }

    std::optional<std::uint32_t> Covering(std::uint64_t address, std::uint64_t size, bool physical) const
    {
        for (std::uint32_t i = 0; i < current->draw->items.size(); ++i)
        {
            const auto& item = current->draw->items[i];
            if ((item.kind == CapturedItem::Kind::Read || item.kind == CapturedItem::Kind::View) && item.physical == physical && current->first[i] && item.address <= address &&
                address + size <= item.address + item.size && current->first[i]->size() == item.size)
                return i;
        }
        return std::nullopt;
    }

    GuestBytes Read(std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (!current)
            return {};
        if (const auto found = FindRead(address, size, physical))
        {
            const auto& blob = current->first[*found];
            if (!blob)
            {
                Fail(errors.read, std::format("read {:08X}+{:X}: blob missing from the capture", address, size));
                return {};
            }
            if (blob->empty())
                return {};
            return current->draw->items[*found].shared ? GuestBytes::Shared(blob) : GuestBytes(std::vector<std::uint8_t>(*blob));
        }
        if (const auto covering = Covering(address, size, physical))
        {
            ++errors.sliced;
            const auto& blob = current->first[*covering];
            const auto  from = address - current->draw->items[*covering].address;
            return GuestBytes(std::vector<std::uint8_t>(blob->begin() + from, blob->begin() + from + size));
        }
        Fail(errors.read, std::format("read {:08X}+{:X} {} not held", address, size, physical ? "physical" : "virtual"));
        return {};
    }

    std::span<const std::uint8_t> View(std::uint64_t address, std::uint64_t size, bool physical)
    {
        if (!current)
            return {};
        if (const auto found = FindRead(address, size, physical))
        {
            const auto& blob = current->first[*found];
            if (blob)
                return *blob;
            Fail(errors.view, std::format("view {:08X}+{:X}: blob missing from the capture", address, size));
            return {};
        }
        if (const auto covering = Covering(address, size, physical))
        {
            ++errors.sliced;
            const auto from = address - current->draw->items[*covering].address;
            return std::span<const std::uint8_t>(*current->first[*covering]).subspan(from, size);
        }
        Fail(errors.view, std::format("view {:08X}+{:X} {} not held", address, size, physical ? "physical" : "virtual"));
        return {};
    }

    std::optional<NativeResolvedTexture> Resolved(const std::array<std::uint32_t, 6>& fetch, std::uint64_t mark, NativeResolvedTextureMiss& miss)
    {
        miss = NativeResolvedTextureMiss::Unmodeled;
        if (!current)
            return std::nullopt;
        const auto found = Find(ResolvedHash(fetch, mark), [&](const CapturedItem& item)
                                {
                                    return item.kind == CapturedItem::Kind::Resolved && item.fetch == fetch && item.operationMark == mark;
                                });
        if (!found)
        {
            Fail(errors.resolved, std::format("resolved texture query {:08X} {:08X} at mark {} not held", fetch[0], fetch[1], mark));
            return std::nullopt;
        }
        const auto& item = current->draw->items[*found];
        miss             = item.miss;
        return item.present ? std::optional<NativeResolvedTexture>(item.answer) : std::nullopt;
    }

    std::optional<GuestBytes> Bind(const GuestResourceRead& request)
    {
        if (!current)
            return std::nullopt;
        const auto found = Find(BindHash(request), [&](const CapturedItem& item)
                                {
                                    return item.kind == CapturedItem::Kind::Bind && SameRequest(item.request, request);
                                });
        if (!found)
        {
            Fail(errors.bind, std::format("bind kind {} {:08X}+{:X} not held", int(request.kind), request.address, request.size));
            return std::nullopt;
        }
        // A caller that registers an object when its bind finds none binds again: the capture then
        // holds the first bind, the registration and a second bind of the same request.
        std::optional<GuestBytes> result;
        for (auto index = *found;;)
        {
            const auto& item    = current->draw->items[index];
            const auto  started = std::chrono::steady_clock::now();
            ApplyUntil(index);
            excluded += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
            BindContext bound{ item.watch, item.refreshed, item.refreshAddress, item.refreshSize, current->first[index] };
            context = &bound;
            result  = registry->Bind(request, [this](std::uint32_t address, std::uint32_t size)
                                     {
                                        return Refresh(address, size);
                                     });
            context = nullptr;
            current->checks.push_back({ request, result, index });
            if (result || item.resultPresent)
                break;
            auto next = index + 1;
            while (next < current->draw->items.size() && current->draw->items[next].kind == CapturedItem::Kind::Event && current->draw->items[next].event->event.type == GuestMirrorEventType::Register)
                ++next;
            if (next == index + 1 || next >= current->draw->items.size() || current->draw->items[next].kind != CapturedItem::Kind::Bind || !SameRequest(current->draw->items[next].request, request))
                break;
            current->used[next] = 1;
            index               = std::uint32_t(next);
        }
        return result;
    }

    GuestBytes Refresh(std::uint32_t address, std::uint32_t size)
    {
        if (!context || !context->refreshed || context->address != address || context->size != size || !context->bytes)
        {
            Fail(errors.refresh, std::format("registry refresh read {:08X}+{:X} not held", address, size));
            return {};
        }
        return GuestBytes(std::vector<std::uint8_t>(*context->bytes));
    }

    const CaptureFiles& capture;
    ReplayErrors&       errors;
    Prepared*           current = nullptr;
    const BindContext*  context = nullptr;
};

std::string ClassOf(const NativeDrawSubmission& submission, const SceneDrawFastCounters& pre, const SceneDrawFastCounters& post, const SceneDrawMemoCounters& memoPre, const SceneDrawMemoCounters& memoPost, bool threw, bool built, const std::string& detail, std::size_t family, bool pixelless, std::optional<bool> uiHit)
{
    const std::string kind     = pixelless ? "scene depth-only" : "scene colour";
    const auto        registry = NativeDrawFamilyRegistry();
    std::size_t       scene    = kNoFamily;
    for (std::size_t i = 0; i < registry.size(); ++i)
        if (registry[i].directory == "scene")
            scene = i;
    const auto changed = [&](std::uint64_t SceneDrawFastCounters::* field)
    {
        return post.*field != pre.*field;
    };
    std::string base;
    if (family != kNoFamily && family != scene)
    {
        base = family < registry.size() ? std::string(registry[family].name) : "family " + std::to_string(family);
        if (uiHit)
            base += *uiHit ? ": table hit" : ": table miss";
    }
    else if (changed(&SceneDrawFastCounters::hits))
        base = kind + ": fast hit";
    else if (changed(&SceneDrawFastCounters::lookups))
    {
        static constexpr std::pair<std::uint64_t SceneDrawFastCounters::*, const char*> kCauses[] = { { &SceneDrawFastCounters::noEntry, "no_entry" },
                                                                                                      { &SceneDrawFastCounters::keyBytes, "key" },
                                                                                                      { &SceneDrawFastCounters::stamp, "stamp" },
                                                                                                      { &SceneDrawFastCounters::shaderEpoch, "shader_epoch" },
                                                                                                      { &SceneDrawFastCounters::frameChange, "frame_change" },
                                                                                                      { &SceneDrawFastCounters::slotPattern, "slot" },
                                                                                                      { &SceneDrawFastCounters::facts, "facts" },
                                                                                                      { &SceneDrawFastCounters::ineligible, "ineligible" } };
        const char*                                                                     cause     = "other";
        for (const auto& [field, name] : kCauses)
            if (changed(field))
            {
                cause = name;
                break;
            }
        base = std::format("{}: miss {}, {}", kind, cause, memoPost.hits != memoPre.hits ? "template memo hit" : "built or declined by the families");
    }
    else if (family == scene)
        base = submission.hook == NativeDrawHook::IndexedUpLowerer ? "scene family: particle lowerer" : "scene family: no lookup";
    else
        base = "not mine (every family declined)";
    if (threw)
        return "threw: " + base;
    return !built && !detail.empty() ? "refused: " + base : base;
}

SceneDrawFastCounters Delta(SceneDrawFastCounters after, const SceneDrawFastCounters& before)
{
    for (std::uint64_t SceneDrawFastCounters::* field : { &SceneDrawFastCounters::lookups, &SceneDrawFastCounters::hits, &SceneDrawFastCounters::noEntry, &SceneDrawFastCounters::keyBytes, &SceneDrawFastCounters::stamp, &SceneDrawFastCounters::shaderEpoch, &SceneDrawFastCounters::slotPattern, &SceneDrawFastCounters::facts, &SceneDrawFastCounters::ineligible, &SceneDrawFastCounters::frameChange, &SceneDrawFastCounters::hookAdvances, &SceneDrawFastCounters::hookSkips, &SceneDrawFastCounters::revalidated, &SceneDrawFastCounters::verified, &SceneDrawFastCounters::mismatches, &SceneDrawFastCounters::bucketOverflows })
        after.*field -= before.*field;
    return after;
}

UiDrawFastCounters Delta(UiDrawFastCounters after, const UiDrawFastCounters& before)
{
    for (std::uint64_t UiDrawFastCounters::* field : { &UiDrawFastCounters::lookups, &UiDrawFastCounters::hits, &UiDrawFastCounters::noEntry, &UiDrawFastCounters::state, &UiDrawFastCounters::reads, &UiDrawFastCounters::stamp, &UiDrawFastCounters::ineligible, &UiDrawFastCounters::admitted, &UiDrawFastCounters::refused, &UiDrawFastCounters::verified, &UiDrawFastCounters::mismatches, &UiDrawFastCounters::replaced, &UiDrawFastCounters::clears, &UiDrawFastCounters::noEntryFirst, &UiDrawFastCounters::noEntryKnown, &UiDrawFastCounters::journalReads, &UiDrawFastCounters::journalViews, &UiDrawFastCounters::admissionReused, &UiDrawFastCounters::admissionBuilt, &UiDrawFastCounters::admissionRefused })
        after.*field -= before.*field;
    for (std::size_t way = 0; way < after.wayHits.size(); ++way)
        after.wayHits[way] -= before.wayHits[way];
    for (std::size_t i = 0; i < after.families.size() && i < before.families.size(); ++i)
    {
        after.families[i].hits -= before.families[i].hits;
        after.families[i].misses -= before.families[i].misses;
    }
    return after;
}

void Add(UiDrawFastCounters& into, const UiDrawFastCounters& from)
{
    for (std::uint64_t UiDrawFastCounters::* field : { &UiDrawFastCounters::lookups, &UiDrawFastCounters::hits, &UiDrawFastCounters::noEntry, &UiDrawFastCounters::state, &UiDrawFastCounters::reads, &UiDrawFastCounters::stamp, &UiDrawFastCounters::ineligible, &UiDrawFastCounters::admitted, &UiDrawFastCounters::refused, &UiDrawFastCounters::verified, &UiDrawFastCounters::mismatches, &UiDrawFastCounters::replaced, &UiDrawFastCounters::clears, &UiDrawFastCounters::noEntryFirst, &UiDrawFastCounters::noEntryKnown, &UiDrawFastCounters::journalReads, &UiDrawFastCounters::journalViews, &UiDrawFastCounters::admissionReused, &UiDrawFastCounters::admissionBuilt, &UiDrawFastCounters::admissionRefused })
        into.*field += from.*field;
    for (std::size_t way = 0; way < into.wayHits.size(); ++way)
        into.wayHits[way] += from.wayHits[way];
    into.entries = from.entries;
    into.shapes  = from.shapes;
    if (into.families.size() < from.families.size())
        into.families.resize(from.families.size());
    for (std::size_t i = 0; i < from.families.size(); ++i)
    {
        into.families[i].name = from.families[i].name;
        into.families[i].hits += from.families[i].hits;
        into.families[i].misses += from.families[i].misses;
    }
}

SceneDrawMemoCounters Delta(SceneDrawMemoCounters after, const SceneDrawMemoCounters& before)
{
    after.hits -= before.hits;
    after.misses -= before.misses;
    after.stores -= before.stores;
    after.evictions -= before.evictions;
    after.disqualified -= before.disqualified;
    after.firstSightings -= before.firstSightings;
    after.verified -= before.verified;
    after.mismatches -= before.mismatches;
    return after;
}

} // namespace

namespace
{

bool rangeReaches(const GuestResourceRange& range, std::uint64_t address, std::uint64_t size)
{
    return size && range.size && address < std::uint64_t(range.address) + range.size && std::uint64_t(range.address) < address + size;
}

} // namespace

void RepeatPrimes::Changed(std::uint32_t header, std::uint64_t address, std::uint64_t size)
{
    std::erase_if(primed, [&](const auto& item)
                  {
                      return (header && item.first == header) || std::ranges::any_of(item.second.ranges, [&](const GuestResourceRange& range)
                                                                                     {
                                                                                         return rangeReaches(range, address, size);
                                                                                     });
                  });
}

void RepeatPrimes::Bound(GuestResourceKind kind, std::uint32_t header, std::uint64_t address, std::uint64_t size)
{
    const auto holds = [&](const Primed& item)
    {
        return item.kind == kind && std::ranges::any_of(item.ranges, [&](const GuestResourceRange& range)
                                                        {
                                                            return size && range.address <= address && address + size <= std::uint64_t(range.address) + range.size;
                                                        });
    };
    std::optional<std::uint32_t> own;
    if (header)
        own = header;
    else
        for (const auto& [at, item] : primed)
            if (holds(item))
            {
                if (own)
                {
                    own.reset();
                    break;
                }
                own = at;
            }
    std::erase_if(primed, [&](const auto& item)
                  {
                      return item.first != own && std::ranges::any_of(item.second.ranges, [&](const GuestResourceRange& range)
                                                                      {
                                                                          return rangeReaches(range, address, size);
                                                                      });
                  });
}

void RepeatPrimes::Freed(std::uint64_t physical, std::uint64_t size)
{
    if (size)
    {
        Changed(0, physical, size);
        return;
    }
    const std::uint64_t begin = physical & ~0xFFFULL;
    std::uint64_t       end   = begin + 0x1000;
    for (const auto& [header, item] : primed)
        for (const auto& range : item.ranges)
            if (range.size && range.address >= begin && range.address < begin + 0x1000)
                end = std::max(end, std::uint64_t(range.address) + range.size);
    Changed(0, begin, end - begin);
}

void RepeatPrimes::Clear()
{
    primed.clear();
}

void RepeatPrimes::Applied(const void* event, const GuestResourceRegistration& registration, std::optional<std::uint64_t> serial)
{
    for (const auto& range : registration.ranges)
        Changed(registration.header, range.address, range.size);
    if (serial)
        primed[registration.header] = { event, registration.kind, registration.ranges, *serial };
}

bool RepeatPrimes::Skip(const void* event, std::uint32_t header, std::optional<std::uint64_t> live) const
{
    const auto found = primed.find(header);
    return found != primed.end() && found->second.event == event && live && *live == found->second.serial;
}

ReplayResult ReplayFrameCapture(const CaptureFiles& capture, const ReplayOptions& options)
{
    ReplayResult result;
    result.name = options.name;
    for (const auto& set : capture.sets)
    {
        if (set.endReason == 255 && set.draws.empty())
            continue;
        if (!options.sets.empty() && std::ranges::find(options.sets, set.index) == options.sets.end())
            continue;
        ReplaySet replayed;
        replayed.index     = set.index;
        replayed.frame     = set.frame;
        replayed.endReason = set.endReason;
        SetSceneCorpusDrawMemo(options.memo, options.memoVerify, options.classify, options.fast, options.fastVerify, options.keepFirstMiss);
        Environment environment(capture, replayed.errors);
        environment.skipRepeatPrimes = options.skipRepeatPrimes;
        std::string      error;
        const ReadMemory read  = options.wrapReads ? options.wrapReads(environment.read) : environment.read;
        auto             build = options.compose ? options.compose(read, error) : NativeFrameDrawBuilder{};
        if (build && options.wrapBuild)
            build = options.wrapBuild(std::move(build));
        if (!build)
        {
            result.failures.push_back(std::format("set {}: the composition failed: {}", set.index, error));
            result.sets.push_back(std::move(replayed));
            continue;
        }
        (void)SceneCorpusDrawFastCounters(true);
        (void)UiDrawFastCountersSnapshot(true);
        (void)SceneCorpusDrawMissReport(true);
        SceneDrawFastStages    stageSink;
        volatile std::uint32_t warmSink = 0;
        if (options.stages)
            SetSceneCorpusDrawFastStages(&stageSink);
        Prepared                          prepared;
        std::vector<const CapturedFrame*> order;
        for (const auto& frame : set.frames)
            order.push_back(&frame);
        for (std::size_t i = options.againFrom; i < set.frames.size(); ++i)
            order.push_back(&set.frames[i]);
        for (std::size_t position = 0; position < order.size(); ++position)
        {
            const auto& frame     = *order[position];
            environment.repeating = position >= set.frames.size();
            ReplayFrame out;
            out.frame              = frame.frame;
            const auto fastBefore  = SceneCorpusDrawFastCounters();
            const auto memoBefore  = SceneCorpusDrawMemoCounters();
            const auto uiBefore    = UiDrawFastCountersSnapshot();
            const auto stageBefore = stageSink;
            for (const auto& step : frame.steps)
            {
                if (!step.draw)
                {
                    environment.Apply(*step.event, capture.Blob(step.event->event.type == GuestMirrorEventType::Bind ? step.event->refresh : step.event->held[0]), capture.Blob(step.event->held[1]));
                    continue;
                }
                const auto& draw = set.draws[step.index];
                environment.Prepare(draw, prepared);
                NativeDrawSubmission submission = draw.submission;
                submission.entryState           = prepared.entryState;
                submission.thread               = std::this_thread::get_id();
                NativeDrawReplayRecipe recipe;
                std::string            detail;
                bool                   built = false, threw = false;
                environment.Begin(&prepared);
                if (options.warmShadow)
                {
                    std::uint32_t sum = 0;
                    for (std::size_t i = 0; i < draw.items.size(); ++i)
                        if (draw.items[i].kind == CapturedItem::Kind::View && prepared.first[i])
                            for (std::size_t offset = 0; offset < prepared.first[i]->size(); offset += 64)
                                sum += (*prepared.first[i])[offset];
                    warmSink = warmSink + sum;
                }
                SceneDrawFastCounters fastPre;
                SceneDrawMemoCounters memoPre;
                std::uint64_t         uiLookupsPre = 0, uiHitsPre = 0;
                bool                  pixelless = false;
                if (options.attribute)
                {
                    for (std::size_t i = 0; i < draw.items.size(); ++i)
                    {
                        const auto& item = draw.items[i];
                        if (item.kind == CapturedItem::Kind::View && !item.physical && item.address == submission.arguments[0] && item.size == 0x3500 && prepared.first[i] && prepared.first[i]->size() == 0x3500)
                        {
                            const auto& shadow = *prepared.first[i];
                            pixelless          = !shadow[0x3194] && !shadow[0x3195] && !shadow[0x3196] && !shadow[0x3197];
                            break;
                        }
                    }
                    fastPre       = SceneCorpusDrawFastCounters();
                    memoPre       = SceneCorpusDrawMemoCounters();
                    const auto ui = UiDrawFastCountersSnapshot();
                    uiLookupsPre  = ui.lookups;
                    uiHitsPre     = ui.hits;
                }
                // The class the families give a build is read from the profile's root, which a replay resets for
                // each draw; a profiled draw is the sampled root, so the marks the families make are timed too.
                detail::drawProfileRoot = {};
                if (options.sample && options.profile)
                {
                    detail::drawProfileSeen[kProfilePosition] = kDrawProfileSampleEvery - 1;
                    DrawProfileBegin(kProfilePosition);
                }
                const auto started = std::chrono::steady_clock::now();
                try
                {
                    built = build(submission, recipe, detail);
                }
                catch (const std::exception& failure)
                {
                    threw  = true;
                    detail = failure.what();
                }
                const auto spent  = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
                const auto family = LastNativeDrawFamily();
                DrawProfileMark(DrawProfileStage::Close);
                const auto profiled = detail::drawProfileRoot;
                DrawProfileDrop();
                environment.End();
                ++out.draws;
                out.built += built;
                if (built && options.observe)
                    options.observe(frame.frame, LastNativeDrawFamily(), submission, recipe);
                const auto timed = spent > environment.excluded ? spent - environment.excluded : 0;
                out.nanoseconds += timed;
                if (options.attribute)
                {
                    const auto          ui = UiDrawFastCountersSnapshot();
                    std::optional<bool> uiHit;
                    if (ui.lookups != uiLookupsPre)
                        uiHit = ui.hits != uiHitsPre;
                    auto& row = out.classes[ClassOf(submission, fastPre, SceneCorpusDrawFastCounters(), memoPre, SceneCorpusDrawMemoCounters(), threw, built, detail, LastNativeDrawFamily(), pixelless, uiHit)];
                    ++row.first;
                    row.second += timed;
                }
                const auto&   expected = draw.outcome;
                bool          same     = threw ? expected.result == 2 : (expected.result != 2 && built == (expected.result == 1) && detail == expected.detail);
                std::uint64_t digest   = 0;
                if (same && built)
                {
                    digest = NativeRecipeDigest(recipe);
                    same   = digest == expected.digest;
                }
                if (!same)
                {
                    ++out.mismatches;
                    const bool sameOutcome = threw ? expected.result == 2 : (expected.result != 2 && built == (expected.result == 1));
                    const bool sameDetail  = threw || detail == expected.detail;
                    if (replayed.errors.examples.size() < 16)
                        replayed.errors.examples.push_back(std::format("mismatch: frame {} caller {:08X} hook {}: {}; replay {} '{}', capture {} '{}'", frame.frame, draw.submission.caller, int(draw.submission.hook), !sameOutcome ? "the outcome differs" : !sameDetail ? "the detail differs"
                                                                                                                                                                                                                                                                           : std::format("the recipe digest differs (replay {:016X}, capture {:016X}): a shader, vertex, index, constant, state or texture byte or a frame texture id differs, or the pack is not the capture's", digest, expected.digest),
                                                                       threw ? "threw" : built ? "built"
                                                                                               : "refused",
                                                                       detail,
                                                                       expected.result == 2 ? "threw" : expected.result == 1 ? "built"
                                                                                                                             : "refused",
                                                                       expected.detail));
                }
                if (options.sample)
                {
                    ReplayDrawSample sample;
                    sample.set         = set.index;
                    sample.frame       = replayed.frames.size();
                    sample.draw        = out.draws - 1;
                    sample.cls         = profiled.cls;
                    sample.family      = family;
                    sample.built       = built;
                    sample.same        = same;
                    sample.nanoseconds = timed;
                    sample.stages      = profiled.stages;
                    options.sample(sample);
                }
            }
            const auto fastAfter = SceneCorpusDrawFastCounters();
            out.audit            = fastAfter.audit;
            out.audit.Subtract(fastBefore.audit);
            out.fast   = Delta(fastAfter, fastBefore);
            out.memo   = Delta(SceneCorpusDrawMemoCounters(), memoBefore);
            out.ui     = Delta(UiDrawFastCountersSnapshot(), uiBefore);
            out.stages = { stageSink.hits - stageBefore.hits, stageSink.key - stageBefore.key, stageSink.checks - stageBefore.checks, stageSink.slots - stageBefore.slots, stageSink.serve - stageBefore.serve, stageSink.finish - stageBefore.finish, stageSink.views - stageBefore.views, stageSink.copy - stageBefore.copy };
            replayed.frames.push_back(std::move(out));
        }
        if (options.stages)
            SetSceneCorpusDrawFastStages(nullptr);

        const auto tail              = SceneCorpusDrawFastCounters();
        replayed.keyWords            = tail.keyWords;
        replayed.repeatPrimesSkipped = environment.primesSkipped;
        replayed.repeatPrimesApplied = environment.primesApplied;
        if (options.classify)
            replayed.keyWords += "\n" + SceneCorpusDrawMissReport().Format();
        result.sets.push_back(std::move(replayed));
    }
    SetSceneCorpusDrawMemo(true, 0);
    return result;
}

namespace
{

std::string Percent(std::uint64_t part, std::uint64_t whole)
{
    return whole ? std::format("{:.1f}%", 100.0 * double(part) / double(whole)) : std::string("n/a");
}

std::string FrameLine(const std::string& label, std::uint64_t draws, std::uint64_t nanoseconds, const SceneDrawFastCounters& fast, const SceneDrawMemoCounters& memo, std::uint64_t mismatches)
{
    return std::format("  {}: {} draws, {:.2f} us per draw, mismatches {}; fast {}/{} hits ({}), misses: no_entry {} key {} stamp {} shader_epoch {} frame_change {} slot {} facts {} ineligible {}, revalidated {}; depth-only draws not looked up 0; memo {}/{} hits ({}), stores {}",
                       label,
                       draws,
                       draws ? double(nanoseconds) / 1e3 / double(draws) : 0.0,
                       mismatches,
                       fast.hits,
                       fast.lookups,
                       Percent(fast.hits, fast.lookups),
                       fast.noEntry,
                       fast.keyBytes,
                       fast.stamp,
                       fast.shaderEpoch,
                       fast.frameChange,
                       fast.slotPattern,
                       fast.facts,
                       fast.ineligible,
                       fast.revalidated,
                       memo.hits,
                       memo.hits + memo.misses,
                       Percent(memo.hits, memo.hits + memo.misses),
                       memo.stores);
}

struct ClassTable
{
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> rows;
    std::uint64_t                                                  draws = 0, nanoseconds = 0;
};

std::string FormatClasses(const std::string& label, const ClassTable& table, std::size_t frames)
{
    std::vector<std::pair<std::string, std::pair<std::uint64_t, std::uint64_t>>> rows(table.rows.begin(), table.rows.end());
    std::ranges::sort(rows, [](const auto& a, const auto& b)
                      {
                          return a.second.second > b.second.second;
                      });
    std::string text = std::format("  per class, {}: draws per frame, us per draw, share of the time{}", label, "\n");
    const auto  line = [&](const std::string& name, std::uint64_t draws, std::uint64_t nanoseconds)
    {
        text += std::format("    {:<72}{:>9.1f}{:>9.2f}{:>8.1f}%{}", name, double(draws) / double(frames), draws ? double(nanoseconds) / 1e3 / double(draws) : 0.0, table.nanoseconds ? 100.0 * double(nanoseconds) / double(table.nanoseconds) : 0.0, "\n");
    };
    for (const auto& [name, row] : rows)
        line(name, row.first, row.second);
    line("all", table.draws, table.nanoseconds);
    return text;
}

} // namespace

std::vector<ReplayFrameWorkload> ReplayWorkload(const ReplayResult& result, const std::vector<ReplayDrawSample>& samples)
{
    std::vector<ReplayFrameWorkload>                             rows;
    std::map<std::pair<std::uint32_t, std::size_t>, std::size_t> at;
    for (const auto& set : result.sets)
        for (std::size_t i = 0; i < set.frames.size(); ++i)
        {
            const auto&         frame = set.frames[i];
            ReplayFrameWorkload row;
            row.set              = set.index;
            row.frame            = i;
            row.captureFrame     = frame.frame;
            row.draws            = frame.draws;
            row.built            = frame.built;
            row.fastLookups      = frame.fast.lookups;
            row.fastHits         = frame.fast.hits;
            row.uiLookups        = frame.ui.lookups;
            row.uiHits           = frame.ui.hits;
            at[{ set.index, i }] = rows.size();
            rows.push_back(row);
        }
    for (const auto& sample : samples)
        if (const auto found = at.find({ sample.set, sample.frame }); found != at.end())
            ++rows[found->second].classes[std::size_t(sample.cls)];
    return rows;
}

std::string FormatReplayWorkload(const std::vector<ReplayFrameWorkload>& workload)
{
    std::string text = "replay workload 1\n";
    for (const auto& row : workload)
    {
        text += std::format("set {} frame {} capture {} draws {} built {} fast {} {} ui {} {} classes", row.set, row.frame, row.captureFrame, row.draws, row.built, row.fastLookups, row.fastHits, row.uiLookups, row.uiHits);
        for (const auto count : row.classes)
            text += std::format(" {}", count);
        text += "\n";
    }
    return text;
}

bool ParseReplayWorkload(const std::string& text, std::vector<ReplayFrameWorkload>& workload)
{
    workload.clear();
    std::istringstream in(text);
    std::string        line;
    if (!std::getline(in, line) || line != "replay workload 1")
        return false;
    while (std::getline(in, line))
    {
        if (line.empty())
            continue;
        std::istringstream  row(line);
        std::string         word;
        ReplayFrameWorkload value;
        const auto          expect = [&](const char* name)
        {
            return bool(row >> word) && word == name;
        };
        if (!(expect("set") && row >> value.set && expect("frame") && row >> value.frame && expect("capture") && row >> value.captureFrame && expect("draws") && row >> value.draws && expect("built") && row >> value.built && expect("fast") && row >> value.fastLookups >> value.fastHits &&
              expect("ui") && row >> value.uiLookups >> value.uiHits && expect("classes")))
            return false;
        for (auto& count : value.classes)
            if (!(row >> count))
                return false;
        workload.push_back(value);
    }
    return !workload.empty();
}

std::string DiffReplayWorkload(const std::vector<ReplayFrameWorkload>& expected, const std::vector<ReplayFrameWorkload>& actual, std::size_t fromFrame, std::uint64_t tolerance)
{
    std::string text;
    std::size_t lines = 0;
    const auto  add   = [&](const std::string& line)
    {
        if (++lines <= 24)
            text += line + "\n";
    };
    const auto find = [](const std::vector<ReplayFrameWorkload>& rows, std::uint32_t set, std::size_t frame) -> const ReplayFrameWorkload*
    {
        for (const auto& row : rows)
            if (row.set == set && row.frame == frame)
                return &row;
        return nullptr;
    };
    for (const auto& want : expected)
    {
        if (want.frame < fromFrame)
            continue;
        const auto* got = find(actual, want.set, want.frame);
        if (!got)
        {
            add(std::format("set {} frame {}: the replay has no such frame", want.set, want.frame));
            continue;
        }
        std::string what;
        const auto  field = [&](const char* name, std::uint64_t was, std::uint64_t now, std::uint64_t allowed = 0)
        {
            if ((was > now ? was - now : now - was) > allowed)
                what += std::format(" {} {} -> {};", name, was, now);
        };
        field("draws", want.draws, got->draws);
        field("built", want.built, got->built, tolerance);
        field("fast lookups", want.fastLookups, got->fastLookups, tolerance);
        field("fast hits", want.fastHits, got->fastHits, tolerance);
        field("ui lookups", want.uiLookups, got->uiLookups, tolerance);
        field("ui hits", want.uiHits, got->uiHits, tolerance);
        for (std::size_t c = 0; c < kDrawProfileClassCount; ++c)
            field(std::string(kDrawProfileClassNames[c]).c_str(), want.classes[c], got->classes[c], tolerance);
        if (!what.empty())
            add(std::format("set {} frame {} (capture frame {}):{}", want.set, want.frame, want.captureFrame, what));
    }
    for (const auto& got : actual)
        if (got.frame >= fromFrame && !find(expected, got.set, got.frame))
            add(std::format("set {} frame {}: the expected workload has no such frame", got.set, got.frame));
    if (lines > 24)
        text += std::format("... and {} more\n", lines - 24);
    return text;
}

std::string CheckReplayClean(const ReplayResult& result)
{
    std::string text;
    for (const auto& failure : result.failures)
        text += "FAILED " + failure + "\n";
    for (const auto& set : result.sets)
    {
        const auto& e = set.errors;
        if (e.Total())
            text += std::format("set {}: replay errors {} (read {} view {} resolved {} bind {} refresh {}; binds answered differently: presence {} size {} bytes {})\n", set.index, e.Total(), e.read, e.view, e.resolved, e.bind, e.refresh, e.bindPresence, e.bindSize, e.bindBytes);
        for (const auto& example : e.examples)
            text += "  " + example + "\n";
        for (std::size_t i = 0; i < set.frames.size(); ++i)
        {
            const auto& frame = set.frames[i];
            if (frame.mismatches || frame.fast.mismatches || frame.memo.mismatches || frame.ui.mismatches)
                text += std::format("set {} frame {}: outcome or recipe differs from the capture in {} draws; verified hits that differ from a build: fast {} memo {} ui {}\n", set.index, i, frame.mismatches, frame.fast.mismatches, frame.memo.mismatches, frame.ui.mismatches);
        }
    }
    return text;
}

std::string FormatReplay(const CaptureFiles& capture, const ReplayResult& result)
{
    std::ostringstream out;
    out << "== replay " << result.name << " ==\n";
    for (const auto& failure : result.failures)
        out << "FAILED " << failure << "\n";
    for (const auto& set : result.sets)
    {
        std::uint64_t draws = 0, mismatches = 0;
        for (const auto& frame : set.frames)
        {
            draws += frame.draws;
            mismatches += frame.mismatches;
        }
        const auto& e = set.errors;
        out << std::format("set {} (from frame {}, {} frames, {} draws, ended {}): outcome mismatches {}, replay errors {} (read {} view {} resolved {} bind {} refresh {}; binds answered differently: presence {} size {} bytes {}; reads served from a covering read {})\n",
                           set.index,
                           set.frame,
                           set.frames.size(),
                           draws,
                           set.endReason == 0 ? "frames recorded" : set.endReason == 1 ? "budget"
                                                                : set.endReason == 2   ? "closed"
                                                                                       : "file ended",
                           mismatches,
                           e.Total(),
                           e.read,
                           e.view,
                           e.resolved,
                           e.bind,
                           e.refresh,
                           e.bindPresence,
                           e.bindSize,
                           e.bindBytes,
                           e.sliced);
        std::uint64_t                                                  restDraws = 0, restNanoseconds = 0, restMismatches = 0;
        SceneDrawFastCounters                                          restFast;
        SceneDrawMemoCounters                                          restMemo;
        UiDrawFastCounters                                             restUi;
        SceneDrawFastAudit                                             restAudit;
        std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> restClasses;
        SceneDrawFastStages                                            restStages;
        for (std::size_t i = 0; i < set.frames.size(); ++i)
        {
            const auto& frame = set.frames[i];
            out << FrameLine(std::format("frame {}{}", frame.frame, i ? "" : " (first of the set)"), frame.draws, frame.nanoseconds, frame.fast, frame.memo, frame.mismatches) << "\n";
            if (frame.ui.lookups)
                out << "    ui table: " << frame.ui.Format() << "\n";
            if (!i)
                continue;
            Add(restUi, frame.ui);
            restDraws += frame.draws;
            restNanoseconds += frame.nanoseconds;
            restMismatches += frame.mismatches;
            restFast.lookups += frame.fast.lookups;
            restFast.hits += frame.fast.hits;
            restFast.noEntry += frame.fast.noEntry;
            restFast.keyBytes += frame.fast.keyBytes;
            restFast.stamp += frame.fast.stamp;
            restFast.shaderEpoch += frame.fast.shaderEpoch;
            restFast.frameChange += frame.fast.frameChange;
            restFast.slotPattern += frame.fast.slotPattern;
            restFast.facts += frame.fast.facts;
            restFast.ineligible += frame.fast.ineligible;
            restFast.revalidated += frame.fast.revalidated;
            restMemo.hits += frame.memo.hits;
            restMemo.misses += frame.memo.misses;
            restMemo.stores += frame.memo.stores;
            restAudit.Add(frame.audit);
            restStages.hits += frame.stages.hits;
            restStages.key += frame.stages.key;
            restStages.checks += frame.stages.checks;
            restStages.slots += frame.stages.slots;
            restStages.serve += frame.stages.serve;
            restStages.finish += frame.stages.finish;
            restStages.views += frame.stages.views;
            restStages.copy += frame.stages.copy;
            for (const auto& [name, row] : frame.classes)
            {
                restClasses[name].first += row.first;
                restClasses[name].second += row.second;
            }
        }
        if (set.frames.size() > 1)
        {
            out << FrameLine("frames after the first", restDraws, restNanoseconds, restFast, restMemo, restMismatches) << "\n";
            if (restUi.lookups)
                out << "    ui table: " << restUi.Format() << "\n";
            if (const auto audit = restAudit.Format(); !audit.empty())
                out << "  frames after the first, " << audit;
        }
        if (restStages.hits)
        {
            const auto per = [&](std::uint64_t nanoseconds)
            {
                return double(nanoseconds) / 1e3 / double(restStages.hits);
            };
            out << std::format("  fast hit stages, frames after the first ({} hits), us per hit: views {:.3f} key {:.3f} checks {:.3f} recipe copy {:.3f} constants {:.3f} resolved queries {:.3f} hand-over {:.3f}, total {:.3f}\n", restStages.hits, per(restStages.views), per(restStages.key), per(restStages.checks), per(restStages.copy), per(restStages.serve), per(restStages.slots), per(restStages.finish), per(restStages.views + restStages.key + restStages.checks + restStages.copy + restStages.serve + restStages.slots + restStages.finish));
        }
        if (!restClasses.empty())
        {
            const std::size_t steadyFrom = set.frames.size() > 4 ? set.frames.size() - 3 : 1;
            ClassTable        steady;
            for (std::size_t i = steadyFrom; i < set.frames.size(); ++i)
            {
                steady.draws += set.frames[i].draws;
                steady.nanoseconds += set.frames[i].nanoseconds;
                for (const auto& [name, row] : set.frames[i].classes)
                {
                    steady.rows[name].first += row.first;
                    steady.rows[name].second += row.second;
                }
            }
            out << FormatClasses(std::format("frames after the first ({} frames)", set.frames.size() - 1), { restClasses, restDraws, restNanoseconds }, set.frames.size() - 1);
            if (steadyFrom > 1)
                out << FormatClasses(std::format("the last {} frames", set.frames.size() - steadyFrom), steady, set.frames.size() - steadyFrom);
        }
        if (!set.keyWords.empty())
            out << "  fast table key words and classified misses:\n"
                << set.keyWords << "\n";
        for (const auto& example : set.errors.examples)
            out << "  " << example << "\n";
    }
    if (capture.droppedBytes || capture.droppedDraws)
        out << std::format("capture: {} trailing bytes and {} draws that did not end were dropped\n", capture.droppedBytes, capture.droppedDraws);
    return out.str();
}

} // namespace rerevved::gpu::guest_d3d
