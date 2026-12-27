#include "frame_capture.h"

#include <algorithm>
#include <bit>
#include <format>
#include <stdexcept>

#include <rex/hash.h>
#include <rex/logging.h>

namespace rerevved::gpu::guest_d3d
{

namespace fc = frame_capture;

namespace
{

thread_local const FrameCapture* activeCapture = nullptr;

// Room left for the record that ends a set when the budget is reached.
constexpr std::uint64_t kEndReserve = std::uint64_t(1) << 20;

std::size_t ThreadKey() noexcept
{
    return std::hash<std::thread::id>{}(std::this_thread::get_id()) | 1;
}

struct Lap
{
    std::atomic<std::uint64_t>&           total;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    ~Lap()
    {
        total.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
    }
};

} // namespace

namespace frame_capture
{

BlobId HashBytes(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.empty())
        return {};
    const auto hash = XXH3_128bits(bytes.data(), bytes.size());
    return { hash.low64, hash.high64 };
}

void PutSubmission(ByteWriter& out, const NativeDrawSubmission& submission, const BlobId& entryState)
{
    out.Put(submission.sequence);
    out.Put(submission.frame);
    out.Put(submission.operationMark);
    out.Put(std::uint8_t(submission.hook));
    out.Put(submission.caller);
    out.Put(submission.stack);
    for (const auto argument : submission.arguments)
        out.Put(argument);
    out.Put(submission.vertexShader);
    out.Put(submission.pixelShader);
    out.Put(submission.declaration);
    out.Put(std::uint8_t(submission.stateRead));
    out.Put(submission.result);
    out.Put(submission.nested);
    out.Put(std::uint8_t(submission.child.has_value()));
    out.Put(std::uint8_t(submission.child.value_or(NativeDrawHook::IndexedBuffer)));
    out.Put(submission.childCaller);
    out.Put(submission.childResult);
    out.Put(std::uint8_t(submission.nestingMismatch));
    out.Put(std::uint8_t(submission.entryState != nullptr));
    out.PutId(entryState);
    out.Put(std::uint8_t(submission.commit.has_value()));
    const NativeDrawCommit commit = submission.commit.value_or(NativeDrawCommit{});
    out.Put(std::uint8_t(commit.read));
    for (const auto value : { commit.pendingEnd, commit.commitEnd, commit.vertexDest, commit.indexDest, commit.vertexDwords, commit.indexDwords, commit.vertexOut, commit.indexOut, commit.vertexShader, commit.pixelShader, commit.declaration })
        out.Put(value);
}

bool GetSubmission(ByteReader& in, NativeDrawSubmission& submission, BlobId& entryState)
{
    submission.sequence      = in.Get<std::uint64_t>();
    submission.frame         = in.Get<std::uint64_t>();
    submission.operationMark = in.Get<std::uint64_t>();
    const auto hook          = in.Get<std::uint8_t>();
    if (hook >= kNativeDrawHookCount)
        return false;
    submission.hook   = NativeDrawHook(hook);
    submission.caller = in.Get<std::uint32_t>();
    submission.stack  = in.Get<std::uint32_t>();
    for (auto& argument : submission.arguments)
        argument = in.Get<std::uint32_t>();
    submission.vertexShader = in.Get<std::uint32_t>();
    submission.pixelShader  = in.Get<std::uint32_t>();
    submission.declaration  = in.Get<std::uint32_t>();
    submission.stateRead    = in.Get<std::uint8_t>() != 0;
    submission.result       = in.Get<std::uint32_t>();
    submission.nested       = in.Get<std::uint32_t>();
    const bool hasChild     = in.Get<std::uint8_t>() != 0;
    const auto child        = in.Get<std::uint8_t>();
    if (hasChild)
    {
        if (child >= kNativeDrawHookCount)
            return false;
        submission.child = NativeDrawHook(child);
    }
    submission.childCaller     = in.Get<std::uint32_t>();
    submission.childResult     = in.Get<std::uint32_t>();
    submission.nestingMismatch = in.Get<std::uint8_t>() != 0;
    const bool hasEntry        = in.Get<std::uint8_t>() != 0;
    entryState                 = in.GetId();
    (void)hasEntry;
    const bool       hasCommit = in.Get<std::uint8_t>() != 0;
    NativeDrawCommit commit;
    commit.read         = in.Get<std::uint8_t>() != 0;
    commit.pendingEnd   = in.Get<std::uint32_t>();
    commit.commitEnd    = in.Get<std::uint32_t>();
    commit.vertexDest   = in.Get<std::uint32_t>();
    commit.indexDest    = in.Get<std::uint32_t>();
    commit.vertexDwords = in.Get<std::uint32_t>();
    commit.indexDwords  = in.Get<std::uint32_t>();
    commit.vertexOut    = in.Get<std::uint32_t>();
    commit.indexOut     = in.Get<std::uint32_t>();
    commit.vertexShader = in.Get<std::uint32_t>();
    commit.pixelShader  = in.Get<std::uint32_t>();
    commit.declaration  = in.Get<std::uint32_t>();
    if (hasCommit)
        submission.commit = commit;
    submission.thread = std::this_thread::get_id();
    return in.Ok();
}

void PutRegistration(ByteWriter& out, const GuestResourceRegistration& registration)
{
    out.Put(std::uint8_t(registration.kind));
    out.Put(registration.header);
    for (const auto word : registration.words)
        out.Put(word);
    for (const auto& range : registration.ranges)
    {
        out.Put(range.address);
        out.Put(range.size);
    }
}

GuestResourceRegistration GetRegistration(ByteReader& in)
{
    GuestResourceRegistration registration;
    registration.kind   = GuestResourceKind(in.Get<std::uint8_t>());
    registration.header = in.Get<std::uint32_t>();
    for (auto& word : registration.words)
        word = in.Get<std::uint32_t>();
    for (auto& range : registration.ranges)
    {
        range.address = in.Get<std::uint32_t>();
        range.size    = in.Get<std::uint32_t>();
    }
    return registration;
}

void PutRequest(ByteWriter& out, const GuestResourceRead& request)
{
    out.Put(std::uint8_t(request.kind));
    out.Put(request.address);
    out.Put(request.size);
    out.Put(request.header);
    for (const auto word : request.words)
        out.Put(word);
}

GuestResourceRead GetRequest(ByteReader& in)
{
    GuestResourceRead request;
    request.kind    = GuestResourceKind(in.Get<std::uint8_t>());
    request.address = in.Get<std::uint32_t>();
    request.size    = in.Get<std::uint32_t>();
    request.header  = in.Get<std::uint32_t>();
    for (auto& word : request.words)
        word = in.Get<std::uint32_t>();
    return request;
}

} // namespace frame_capture

std::uint64_t NativeRecipeDigest(const NativeDrawReplayRecipe& draw)
{
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    std::vector<std::uint8_t> out;
    const auto                drain = [&]
    {
        if (!out.empty())
            XXH3_64bits_update(&state, out.data(), out.size());
        out.clear();
    };
    const auto scalar = [&](const auto& value)
    {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    };
    const auto payload = [&](std::span<const std::uint8_t> bytes)
    {
        scalar(std::uint64_t(bytes.size()));
        drain();
        if (!bytes.empty())
            XXH3_64bits_update(&state, bytes.data(), bytes.size());
    };
    const auto floats = [&](std::initializer_list<float> values)
    {
        for (const auto value : values)
            scalar(std::bit_cast<std::uint32_t>(value));
    };
    const auto blend = [&](const NativeDrawReplayBlendState& b)
    {
        for (const auto value : { b.enabled, b.alphaToCoverage, b.logicOpEnabled })
            scalar(value);
        for (const auto value : { std::uint32_t(b.sourceColor), std::uint32_t(b.destinationColor), std::uint32_t(b.colorOp), std::uint32_t(b.sourceAlpha), std::uint32_t(b.destinationAlpha), std::uint32_t(b.alphaOp), std::uint32_t(b.writeMask) })
            scalar(value);
    };
    const auto sampler = [&](const NativeDrawReplaySampler& s)
    {
        for (const auto value : { s.minLinear, s.magLinear, s.mipLinear })
            scalar(value);
        scalar(s.anisotropy);
        scalar(s.address);
        floats({ s.border[0], s.border[1], s.border[2], s.border[3], s.minLod, s.maxLod, s.mipBias });
    };
    scalar(draw.schemaVersion);
    payload(draw.vertexShaderBytes());
    payload(draw.pixelShaderBytes());
    payload(draw.vertexBytes());
    payload({ reinterpret_cast<const std::uint8_t*>(draw.indexSpan().data()), draw.indexSpan().size() * 4 });
    for (const auto* bytes : { &draw.vertexConstants, &draw.pixelConstants, &draw.sharedConstants, &draw.initialSample0, &draw.initialSample1, &draw.depth.initialSamples })
        payload(*bytes);
    scalar(draw.clearColor);
    const auto& v = draw.viewport;
    floats({ v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth });
    for (const auto value : { draw.scissor.left, draw.scissor.top, draw.scissor.right, draw.scissor.bottom })
        scalar(value);
    blend(draw.blend);
    for (const auto& texture : draw.textures)
    {
        payload(texture.payloadBytes());
        for (const auto value : { texture.width, texture.height, std::uint32_t(texture.format), texture.mipLevels, std::uint32_t(texture.dimension) })
            scalar(value);
        scalar(texture.swizzle);
        scalar(texture.frameTextureId);
        scalar(bool(texture.textureVersion));
        if (texture.textureVersion)
        {
            payload(texture.textureVersion->Payload() ? std::span<const std::uint8_t>(*texture.textureVersion->Payload()) : std::span<const std::uint8_t>());
            const auto& layout = texture.textureVersion->Layout();
            for (const auto value : { layout.width, layout.height, std::uint32_t(layout.format), layout.mipLevels, std::uint32_t(layout.dimension) })
                scalar(value);
        }
    }
    sampler(draw.sampler);
    scalar(std::uint64_t(draw.samplers.size()));
    for (const auto& s : draw.samplers)
        sampler(s);
    for (const auto value : { draw.depth.enabled, draw.depth.writeEnabled })
        scalar(value);
    scalar(draw.depth.compare);
    floats({ draw.depth.initialClear });
    scalar(draw.rasterizer.cull);
    for (const auto value : { draw.rasterizer.frontCounterClockwise, draw.rasterizer.depthClip })
        scalar(value);
    scalar(std::uint32_t(draw.targetFormat));
    scalar(draw.extraTargetCount);
    for (const auto& extra : draw.extraTargets)
    {
        scalar(std::uint32_t(extra.format));
        blend(extra.blend);
    }
    for (const auto value : { draw.width, draw.height, draw.sampleCount, draw.sampleMask, draw.vertexStrideBytes, draw.vertexAttributeCount, draw.indexCount, draw.textureMask })
        scalar(value);
    scalar(draw.vertexShaderHash);
    scalar(draw.pixelShaderHash);
    const auto& st = draw.stencil;
    for (const auto value : { std::uint32_t(st.enabled), std::uint32_t(st.reference), std::uint32_t(st.readMask), std::uint32_t(st.writeMask) })
        scalar(value);
    for (const auto* face : { &st.front, &st.back })
        for (const auto value : { face->compare, face->fail, face->depthFail, face->pass })
            scalar(value);
    scalar(draw.depthOnly);
    scalar(draw.maskUnboundTargets);
    scalar(draw.userClipPlane);
    scalar(bool(draw.shaderVersion));
    drain();
    return XXH3_64bits_digest(&state);
}

FrameCapture::FrameCapture(FrameCaptureOptions options)
: options(std::move(options))
, opened(std::chrono::steady_clock::now())
{
}

std::shared_ptr<FrameCapture> FrameCapture::Open(const FrameCaptureOptions& options, std::string& error)
{
    if (options.directory.empty() || !options.frames || !options.sets || !options.budgetBytes)
    {
        error = "a capture needs a directory, at least one frame, one set and a budget";
        return nullptr;
    }
    std::error_code failure;
    if (std::filesystem::exists(options.directory, failure) || failure)
    {
        error = "the capture directory exists already";
        return nullptr;
    }
    if (!std::filesystem::create_directories(options.directory, failure) || failure)
    {
        error = "the capture directory cannot be created: " + failure.message();
        return nullptr;
    }
    std::shared_ptr<FrameCapture> capture(new FrameCapture(options));
    capture->events.open(options.directory / std::string(fc::kEventsName), std::ios::binary);
    capture->blobs.open(options.directory / std::string(fc::kBlobsName), std::ios::binary);
    std::ofstream header(options.directory / std::string(fc::kHeaderName), std::ios::binary);
    if (!capture->events || !capture->blobs || !header)
    {
        error = "the capture files cannot be created";
        return nullptr;
    }
    header << "format=" << fc::kMagic << "\n"
           << "version=" << fc::kVersion << "\n"
           << "byte_order=little\n"
           << "events=events.bin: records of [u8 type][u32 payload size][payload]; types SetBegin 1, SetEnd 2, FrameBegin 3, DrawBegin 16, DrawEnd 17, Read 32, View 33, Resolved 34, Register 48 to Bind 58\n"
           << "blobs=blobs.bin: records of [u64 id low][u64 id high][u32 size][bytes]; the id is the XXH3-128 of the bytes\n"
           << "frames_per_set=" << options.frames << "\n"
           << "sets=" << options.sets << "\n"
           << "min_draws=" << options.minDraws << "\n"
           << "spacing_ms=" << options.spacing.count() << "\n"
           << "budget_bytes=" << options.budgetBytes << "\n"
           << "memo_and_fast_table=off while a set records\n";
    for (const auto& [key, value] : options.notes)
        header << "note." << key << "=" << value << "\n";
    header.flush();
    if (!header)
    {
        error = "the capture header cannot be written";
        return nullptr;
    }
    GuestMirrorTap* none = nullptr;
    if (!guestMirrorTap.compare_exchange_strong(none, capture.get()))
    {
        error = "another capture is recording";
        return nullptr;
    }
    capture->bytesWritten = std::uint64_t(header.tellp());
    return capture;
}

FrameCapture::~FrameCapture()
{
    Close();
    // Quiesce tap callers before destruction; this lock alone cannot drain readers that already loaded the tap.
    WithdrawGuestMirrorTap(this);
}

void FrameCapture::Close()
{
    if (closed)
        return;
    closed = true;
    if (inSet)
        EndSet(2);
    std::lock_guard lock(fileMutex);
    events.flush();
    blobs.flush();
}

FrameCaptureCounts FrameCapture::Counts() const
{
    FrameCaptureCounts counts;
    counts.sets         = setsDone;
    counts.frames       = std::uint32_t(frameCount);
    counts.draws        = drawCount;
    counts.blobs        = blobCount;
    counts.blobBytes    = blobBytes;
    counts.bytes        = bytesWritten.load(std::memory_order_relaxed);
    counts.exhausted    = exhausted.load(std::memory_order_relaxed);
    counts.hashNs       = hashNs.load(std::memory_order_relaxed);
    counts.hashedBytes  = hashedBytes.load(std::memory_order_relaxed);
    counts.blobWriteNs  = blobWriteNs.load(std::memory_order_relaxed);
    counts.encodeNs     = encodeNs.load(std::memory_order_relaxed);
    counts.eventWriteNs = eventWriteNs.load(std::memory_order_relaxed);
    counts.pushNs       = pushNs.load(std::memory_order_relaxed);
    counts.digestNs     = digestNs.load(std::memory_order_relaxed);
    counts.innerNs      = innerNs.load(std::memory_order_relaxed);
    counts.buildNs      = buildNs.load(std::memory_order_relaxed);
    counts.noteNs       = noteNs.load(std::memory_order_relaxed);
    return counts;
}

NativeFrameDrawBuilder FrameCapture::WrapBuild(NativeFrameDrawBuilder build)
{
    return [self = shared_from_this(), build = std::move(build)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        return self->Build(build, submission, draw, detail);
    };
}

ReadMemory FrameCapture::WrapReads(ReadMemory inner)
{
    const auto            self = shared_from_this();
    const GuestMemoryRead base = inner;
    ReadMemory            outer([self, base](std::uint64_t address, std::uint64_t size, bool physical)
                                {
                         auto bytes = base(address, size, physical);
                         self->NoteRead(fc::Record::Read, address, size, physical, bytes, &bytes);
                         return bytes;
                                });
    if (inner.view)
        outer.view = [self, view = inner.view](std::uint64_t address, std::uint64_t size, bool physical)
        {
            const auto bytes = view(address, size, physical);
            self->NoteRead(fc::Record::View, address, size, physical, bytes, nullptr);
            return bytes;
        };
    if (inner.resolvedTexture)
        outer.resolvedTexture = [self, query = inner.resolvedTexture](const std::array<std::uint32_t, 6>& fetch, std::uint64_t operationMark, NativeResolvedTextureMiss& miss)
        {
            auto answer = query(fetch, operationMark, miss);
            self->NoteResolved(fetch, operationMark, answer, miss);
            return answer;
        };
    outer.mirroredResource = inner.mirroredResource;
    outer.shaderCache      = inner.shaderCache;
    return outer;
}

bool FrameCapture::Build(const NativeFrameDrawBuilder& inner, const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
{
    {
        const Lap boundary{ buildNs };
        Boundary(submission);
    }
    ++drawsInFrame;
    if (!recording.load(std::memory_order_acquire) || activeCapture)
        return inner(submission, draw, detail);
    const Lap whole{ buildNs };
    {
        fc::ByteWriter out;
        fc::BlobId     entry;
        if (submission.entryState)
            entry = Intern(*submission.entryState, nullptr, true);
        fc::PutSubmission(out, submission, entry);
        Push(fc::Record::DrawBegin, out);
    }
    drawThreadKey.store(ThreadKey(), std::memory_order_release);
    activeCapture = this;

    struct Done
    {
        FrameCapture& owner;

        ~Done()
        {
            activeCapture = nullptr;
            owner.drawThreadKey.store(0, std::memory_order_release);
        }
    } done{ *this };

    const auto started = std::chrono::steady_clock::now();
    const auto end     = [&](std::uint8_t result, const std::string& text, std::uint64_t digest)
    {
        fc::ByteWriter out;
        out.Put(result);
        out.PutString(text);
        out.Put(digest);
        out.Put(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
        Push(fc::Record::DrawEnd, out);
        ++drawCount;
        Flush();
    };
    bool built = false;
    try
    {
        built = inner(submission, draw, detail);
    }
    catch (...)
    {
        end(2, std::string(), 0);
        throw;
    }
    innerNs.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
    std::uint64_t digest = 0;
    if (built)
    {
        const Lap lap{ digestNs };
        digest = NativeRecipeDigest(draw);
    }
    end(built ? 1 : 0, detail, digest);
    return built;
}

void FrameCapture::Boundary(const NativeDrawSubmission& submission)
{
    if (closed)
        return;
    if (inSet && !recording.load(std::memory_order_acquire))
        EndSet(1);
    if (frameSeen && submission.frame == currentFrame)
        return;
    const auto previousDraws = drawsInFrame;
    const bool first         = !frameSeen;
    frameSeen                = true;
    currentFrame             = submission.frame;
    drawsInFrame             = 0;
    bool endedHere           = false;
    if (inSet)
    {
        if (framesInSet < options.frames)
        {
            fc::ByteWriter out;
            out.Put(currentFrame);
            Push(fc::Record::FrameBegin, out);
            ++framesInSet;
            ++frameCount;
        }
        else
        {
            EndSet(0);
            endedHere = true;
        }
    }
    if (inSet || endedHere || first || exhausted.load(std::memory_order_relaxed) || setsDone >= options.sets || previousDraws < options.minDraws)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (!qualified)
    {
        qualified   = true;
        qualifiedAt = now;
    }
    if (now - (haveLastSetEnd ? lastSetEnd : qualifiedAt) < options.spacing)
        return;
    BeginSet(currentFrame);
}

void FrameCapture::BeginSet(std::uint64_t frame)
{
    if (options.bypass)
        options.bypass(true);
    {
        std::lock_guard lock(mutex);
        known.clear();
        queue.clear();
    }
    {
        std::lock_guard lock(blobMutex);
        identities.clear();
    }
    inSet = true;
    recording.store(true, std::memory_order_release);
    fc::ByteWriter out;
    out.Put(std::uint32_t(setsDone));
    out.Put(frame);
    out.Put(std::uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opened).count()));
    Push(fc::Record::SetBegin, out);
    fc::ByteWriter frameStart;
    frameStart.Put(frame);
    Push(fc::Record::FrameBegin, frameStart);
    framesInSet = 1;
    ++frameCount;
    REXLOG_INFO("Frame capture: set {} starts at frame {}", setsDone, frame);
}

void FrameCapture::EndSet(std::uint8_t reason)
{
    Flush();
    recording.store(false, std::memory_order_release);
    {
        // The record that ends a set is written whatever the budget says.
        std::vector<std::uint8_t> out{ std::uint8_t(fc::Record::SetEnd), 1, 0, 0, 0, reason };
        std::lock_guard           lock(fileMutex);
        events.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        events.flush();
        blobs.flush();
        bytesWritten.fetch_add(out.size(), std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(mutex);
        queue.clear();
    }
    {
        std::lock_guard lock(blobMutex);
        identities.clear();
    }
    if (options.bypass)
        options.bypass(false);
    inSet = false;
    ++setsDone;
    lastSetEnd     = std::chrono::steady_clock::now();
    haveLastSetEnd = true;
    REXLOG_INFO("Frame capture: set {} ended ({}), {} bytes written", setsDone - 1, reason == 1 ? "budget reached" : reason == 2 ? "closed"
                                                                                                                                 : "frames recorded",
                bytesWritten.load(std::memory_order_relaxed));
    {
        const auto counts = Counts();
        const auto ms     = [](std::uint64_t ns)
        {
            return ns / 1000000;
        };
        REXLOG_INFO("Frame capture: so far {} frames and {} draws took {} ms in builds, of which {} ms the draw build itself (its read records {} ms), {} ms recipe digests, {} ms hashing {} bytes, {} ms blob writes, {} ms encoding and {} ms writing events",
                    counts.frames,
                    counts.draws,
                    ms(counts.buildNs),
                    ms(counts.innerNs),
                    ms(counts.noteNs),
                    ms(counts.digestNs),
                    ms(counts.hashNs),
                    counts.hashedBytes,
                    ms(counts.blobWriteNs),
                    ms(counts.encodeNs),
                    ms(counts.eventWriteNs));
    }
}

void FrameCapture::Push(fc::Record type, const fc::ByteWriter& payload)
{
    const Lap                 lap{ pushNs };
    std::vector<std::uint8_t> framed;
    framed.reserve(payload.data.size() + 5);
    framed.push_back(std::uint8_t(type));
    const auto size = std::uint32_t(payload.data.size());
    framed.insert(framed.end(), reinterpret_cast<const std::uint8_t*>(&size), reinterpret_cast<const std::uint8_t*>(&size) + 4);
    framed.insert(framed.end(), payload.data.begin(), payload.data.end());
    std::lock_guard lock(mutex);
    if (recording.load(std::memory_order_relaxed))
        queue.emplace_back(std::move(framed));
}

bool FrameCapture::Reserve(std::size_t size)
{
    const auto written = bytesWritten.load(std::memory_order_relaxed);
    if (written + size + kEndReserve <= options.budgetBytes)
    {
        bytesWritten.fetch_add(size, std::memory_order_relaxed);
        return true;
    }
    if (!exhausted.exchange(true))
    {
        recording.store(false, std::memory_order_release);
        REXLOG_WARN("Frame capture: the {} byte budget is reached after {} bytes; no further records are written", options.budgetBytes, written);
    }
    return false;
}

void FrameCapture::Flush()
{
    std::vector<Item> items;
    {
        std::lock_guard lock(mutex);
        items.swap(queue);
    }
    std::vector<std::uint8_t> out;
    {
        const Lap lap{ encodeNs };
        for (auto& item : items)
        {
            if (const auto* framed = std::get_if<std::vector<std::uint8_t>>(&item))
                out.insert(out.end(), framed->begin(), framed->end());
            else
                Encode(std::get<Queued>(item), out);
        }
    }
    if (out.empty() || exhausted.load(std::memory_order_relaxed))
        return;
    std::lock_guard lock(fileMutex);
    if (!Reserve(out.size()))
        return;
    const Lap writeLap{ eventWriteNs };
    events.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

void FrameCapture::Encode(const Queued& queued, std::vector<std::uint8_t>& out)
{
    const auto&    event = queued.event;
    fc::ByteWriter body;
    fc::Record     type = fc::Record::Epoch;
    switch (event.type)
    {
        case GuestMirrorEventType::Register:
            type = fc::Record::Register;
            fc::PutRegistration(body, event.registration);
            body.Put(std::uint8_t(event.bound));
            body.Put(event.locks);
            break;
        case GuestMirrorEventType::Locked:
            type = fc::Record::Locked;
            body.Put(std::uint8_t(event.kind));
            body.Put(event.header);
            break;
        case GuestMirrorEventType::Unlocked:
            type = fc::Record::Unlocked;
            body.Put(event.header);
            break;
        case GuestMirrorEventType::Released:
            type = fc::Record::Released;
            body.Put(event.header);
            break;
        case GuestMirrorEventType::ReleasedAll:
            type = fc::Record::ReleasedAll;
            break;
        case GuestMirrorEventType::Freed:
            type = fc::Record::Freed;
            body.Put(event.physical);
            body.Put(event.size);
            break;
        case GuestMirrorEventType::Written:
        case GuestMirrorEventType::Notice:
            type = event.type == GuestMirrorEventType::Written ? fc::Record::Written : fc::Record::Notice;
            body.Put(event.begin);
            body.Put(event.end);
            body.Put(std::uint8_t(event.resolve));
            break;
        case GuestMirrorEventType::Epoch:
            type = fc::Record::Epoch;
            body.Put(event.cause);
            break;
        case GuestMirrorEventType::Prime:
        {
            type = fc::Record::Prime;
            fc::PutRegistration(body, event.registration);
            body.Put(event.locks);
            body.Put(std::uint8_t(event.resolved[0]));
            body.Put(std::uint8_t(event.resolved[1]));
            for (const auto& held : event.held)
            {
                if (!held)
                {
                    body.PutId({});
                    continue;
                }
                const auto bytes = GuestBytes::Shared(held);
                body.PutId(Intern(*held, &bytes, true));
            }
            break;
        }
        case GuestMirrorEventType::Bind:
        {
            type = fc::Record::Bind;
            fc::PutRequest(body, event.request);
            body.Put(std::uint8_t(event.result.has_value()));
            body.Put(std::uint32_t(event.result ? event.result->size() : 0));
            body.PutId(event.result ? Intern(std::span<const std::uint8_t>(*event.result), &*event.result, false) : fc::BlobId{});
            body.Put(event.watch);
            body.Put(std::uint8_t(event.refreshed));
            body.Put(event.refreshAddress);
            body.Put(event.refreshSize);
            body.PutId(event.refreshed ? Intern(std::span<const std::uint8_t>(event.refresh), &event.refresh, true) : fc::BlobId{});
            body.Put(std::uint8_t(queued.drawThread));
            break;
        }
    }
    out.push_back(std::uint8_t(type));
    const auto size = std::uint32_t(body.data.size());
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&size), reinterpret_cast<const std::uint8_t*>(&size) + 4);
    out.insert(out.end(), body.data.begin(), body.data.end());
}

bool FrameCapture::WantsPrime(std::uint64_t registry, std::uint64_t serial) noexcept
{
    try
    {
        std::lock_guard lock(mutex);
        return recording.load(std::memory_order_relaxed) && known.emplace(registry, serial).second;
    }
    catch (...)
    {
        return false;
    }
}

void FrameCapture::Event(GuestMirrorEvent&& event) noexcept
{
    try
    {
        if (!recording.load(std::memory_order_acquire))
            return;
        const auto      key = drawThreadKey.load(std::memory_order_acquire);
        std::lock_guard lock(mutex);
        if (!recording.load(std::memory_order_relaxed))
            return;
        if (event.type == GuestMirrorEventType::Register || event.type == GuestMirrorEventType::Prime)
            known.emplace(event.registry, event.serial);
        queue.emplace_back(Queued{ std::move(event), key && key == ThreadKey() });
    }
    catch (...)
    {
    }
}

fc::BlobId FrameCapture::Intern(std::span<const std::uint8_t> bytes, const GuestBytes* held, bool store)
{
    if (bytes.empty())
        return {};
    std::lock_guard lock(blobMutex);
    const void*     identity = held && held->Buffer() ? held->Buffer().get() : nullptr;
    fc::BlobId      id;
    bool            cached = false;
    if (identity)
        if (const auto found = identities.find(identity); found != identities.end())
        {
            id     = found->second.second;
            cached = true;
        }
    if (!cached)
    {
        {
            const Lap lap{ hashNs };
            id = fc::HashBytes(bytes);
        }
        hashedBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
        if (identity)
            identities.emplace(identity, std::pair{ held->Buffer(), id });
    }
    if (!store || stored.contains(id))
        return id;
    stored.insert(id);
    if (exhausted.load(std::memory_order_relaxed))
        return id;
    std::vector<std::uint8_t> head;
    head.reserve(20);
    const auto size = std::uint32_t(bytes.size());
    for (const auto value : { id.low, id.high })
        head.insert(head.end(), reinterpret_cast<const std::uint8_t*>(&value), reinterpret_cast<const std::uint8_t*>(&value) + 8);
    head.insert(head.end(), reinterpret_cast<const std::uint8_t*>(&size), reinterpret_cast<const std::uint8_t*>(&size) + 4);
    if (!Reserve(head.size() + bytes.size()))
        return id;
    const Lap writeLap{ blobWriteNs };
    blobs.write(reinterpret_cast<const char*>(head.data()), std::streamsize(head.size()));
    blobs.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    ++blobCount;
    blobBytes += bytes.size();
    return id;
}

void FrameCapture::NoteRead(fc::Record type, std::uint64_t address, std::uint64_t size, bool physical, std::span<const std::uint8_t> bytes, const GuestBytes* held)
{
    if (activeCapture != this || !recording.load(std::memory_order_acquire))
        return;
    const Lap      lap{ noteNs };
    fc::ByteWriter out;
    out.Put(address);
    out.Put(size);
    out.Put(std::uint8_t(physical));
    out.Put(std::uint8_t(held && held->IsShared()));
    out.PutId(Intern(bytes, held, true));
    Push(type, out);
}

void FrameCapture::NoteResolved(const std::array<std::uint32_t, 6>& fetch, std::uint64_t operationMark, const std::optional<NativeResolvedTexture>& answer, NativeResolvedTextureMiss miss)
{
    if (activeCapture != this || !recording.load(std::memory_order_acquire))
        return;
    fc::ByteWriter out;
    for (const auto word : fetch)
        out.Put(word);
    out.Put(operationMark);
    out.Put(std::uint8_t(answer.has_value()));
    out.Put(std::uint8_t(miss));
    const NativeResolvedTexture resolved = answer.value_or(NativeResolvedTexture{});
    out.Put(resolved.frameTextureId);
    out.Put(resolved.layout.width);
    out.Put(resolved.layout.height);
    out.Put(std::uint32_t(resolved.layout.format));
    out.Put(resolved.layout.mipLevels);
    out.Put(std::uint32_t(resolved.layout.dimension));
    for (const auto value : resolved.swizzle)
        out.Put(value);
    Push(fc::Record::Resolved, out);
}

} // namespace rerevved::gpu::guest_d3d
