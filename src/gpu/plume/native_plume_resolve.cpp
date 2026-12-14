// The Plume executor's resolves into frame textures, resolve surfaces and the surface store.
#include "gpu/native_texture_footprint.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_executor.h"
#include "gpu/plume/native_plume_executor_internal.h"
#include "gpu/plume/native_plume_formats.h"

#include <algorithm>
#include <cstring>

namespace rerevved::gpu
{

using namespace plume;
using namespace plume_exec;

namespace
{

struct ResolveConstants
{
    std::uint32_t sampleA, sampleB;
    float         scale;
    std::uint32_t swap;
    std::int32_t  offsetX, offsetY;
    std::uint32_t roundUnorm8, fixed16;
};

struct GuestWordConstants
{
    std::uint32_t sampleA, sampleB, packing, padding;
    std::int32_t  offsetX, offsetY;
};

static_assert(sizeof(ResolveConstants) <= kNativePlumeConstantAlignment && sizeof(GuestWordConstants) <= kNativePlumeConstantAlignment);

constexpr std::uint64_t kFillBandBytes = 1U << 20;

// Placement alignment of a buffer to texture copy on D3D12.
constexpr std::uint32_t kPlacement = 512;

NativeTextureUse RestoredUse(bool depth)
{
    return depth ? NativeTextureUse::DepthWrite : NativeTextureUse::ColorTarget;
}

void DrawTriangle(RenderCommandList& list, const NativePlumeHelpers& helpers, NativePlumeHelperPass pass, const RenderPipeline& pipeline, RenderDescriptorSet& set, const RenderBuffer& arena, std::uint64_t constantsOffset, const NativePlumeTarget& target, std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height)
{
    list.setFramebuffer(target.framebufferColor);
    list.setGraphicsPipelineLayout(&helpers.Layout(pass));
    list.setPipeline(&pipeline);
    list.setGraphicsDescriptorSet(&set, 0);
    if (NativePlumeHelperHasConstants(pass))
        list.setGraphicsRootDescriptor(RenderBufferReference(&arena, constantsOffset), 0);
    const RenderViewport viewport(float(x), float(y), float(width), float(height), 0.0F, 1.0F);
    const RenderRect     scissor(x, y, x + static_cast<std::int32_t>(width), y + static_cast<std::int32_t>(height));
    list.setViewports(&viewport, 1);
    list.setScissors(&scissor, 1);
    list.drawInstanced(3, 1, 0, 0);
}

bool DrawsSample(const NativeRenderFrame& frame, std::uint64_t id)
{
    for (const auto& pass : frame.passes)
        for (std::size_t index = 0; index < pass.DrawCount(); ++index)
            for (const auto& texture : pass.Draw(index).textures)
                if (texture.frameTextureId == id)
                    return true;
    return false;
}

NativeRenderFramePass::Clear ZeroColor(std::uint32_t width, std::uint32_t height)
{
    NativeRenderFramePass::Clear clear;
    clear.rectangle    = { 0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height) };
    clear.color        = true;
    clear.colorTargets = 1;
    return clear;
}

} // namespace

NativeTextureDesc NativePlumeFrameTextureDesc(const NativeRenderFrameTexture& texture, bool castable)
{
    NativeTextureDesc desc;
    desc.width      = texture.width;
    desc.height     = texture.height;
    desc.format     = NativeTextureFormatOf(texture.format);
    desc.usage      = kNativeTextureColorTarget | kNativeTextureSampled | kNativeTextureCopySource;
    desc.initialUse = NativeTextureInitialUse::ColorTarget;
    desc.castable   = castable;
    return desc;
}

bool NativePlumeExecutor::EnsureHelpers(std::string& error)
{
    if (!helpersTried_)
    {
        helpersTried_   = true;
        auto created    = NativePlumeHelpers::Create(device_, options_.resources.shaderFormat);
        helpers_        = std::move(created.object);
        helpersRefusal_ = created.refusal;
    }
    if (!helpers_)
    {
        error = helpersRefusal_ ? Cannot(helpersRefusal_) : std::string("native plume helper creation failed");
        return false;
    }
    return true;
}

bool NativePlumeExecutor::SingleTarget(RenderTexture* texture, Recording& recording, std::uint32_t& id, std::string& error)
{
    if (const auto found = recording.singleTargets.find(texture); found != recording.singleTargets.end())
    {
        id = found->second;
        return true;
    }
    NativePlumeTargetDesc desc;
    desc.colorCount  = 1;
    desc.color[0]    = texture;
    const auto added = resources_->AddTarget(desc);
    if (added.id == kNativeRecordNone)
    {
        error = added.refusal ? CannotCreate(added.refusal) : std::string("native plume target creation failed");
        return false;
    }
    recording.singleTargets.emplace(texture, added.id);
    id = added.id;
    return true;
}

bool NativePlumeExecutor::ImportFrameTextures(const NativeRenderFrame& frame, Recording& recording, std::string& error)
{
    // Ignore a failed import unless a draw samples it or it is the frame's output.
    std::string failure;
    const auto  attempt = [&](const NativeRenderFrameTexture& texture)
    {
        if (!texture.imported || recording.frameTextures.contains(texture.id))
            return true;
        std::string reason;
        auto        owner = ResolveImport(texture, reason);
        if (!owner)
        {
            if (!(DrawsSample(frame, texture.id) || (texture.id && texture.id == frame.outputTextureId)))
                return true;
            failure = std::move(reason);
            return false;
        }
        recording.frameTextures[texture.id] = Recording::FrameTexture{ owner, owner->texture.get(), owner->desc, true };
        return true;
    };
    bool ok = true;
    for (const auto& texture : frame.textures)
        ok = ok && attempt(texture);
    if (ok && recording.chainDeclared)
        for (const auto& texture : *recording.chainDeclared)
            ok = ok && (FindDeclared(frame, texture.id) || attempt(texture));
    if (!ok)
        error = std::move(failure);
    return ok;
}

NativePlumeExecutor::Shared NativePlumeExecutor::ResolveImport(const NativeRenderFrameTexture& texture, std::string& error)
{
    const auto desc = NativeTextureFormatOf(texture.format);
    if (!texture.producerVersion)
    {
        const auto found = surfaces_.find(texture.persistentKey);
        if (found != surfaces_.end() && found->second)
        {
            const auto& stored = found->second->desc;
            if (stored.width != texture.width || stored.height != texture.height || stored.format != desc || !found->second->texture ||
                (texture.importedWords != NativeGuestWordPacking::None && !stored.castable))
            {
                error = "native surface import does not match its stored texture";
                return nullptr;
            }
            return found->second;
        }
    }
    Shared owner;
    if (texture.producerVersion)
    {
        // The proof fields of a version are private to the raw executor, and this executor has no version to give.
        error = "native texture import has no exact same-queue producer proof";
        return nullptr;
    }
    const auto retained = retained_.find(texture.persistentKey);
    if (retained == retained_.end() || !retained->second || retained->second->desc.width != texture.width || retained->second->desc.height != texture.height || retained->second->desc.format != desc)
    {
        error = "native texture import has no matching completed producer version";
        return nullptr;
    }
    owner = retained->second;
    if (!owner->texture)
    {
        error = "native texture import resource expired";
        return nullptr;
    }
    ++stats_.importsFromRetained;
    return owner;
}

bool NativePlumeExecutor::RecordResolve(const NativeRenderFrameResolve& resolve, Recording& recording, std::string& error)
{
    const auto* const declared = recording.Declared(resolve.textureId);
    if (!declared)
    {
        error = "native plume resolve has no declared destination";
        return false;
    }
    const auto&    current = recording.current;
    RenderTexture* source  = nullptr;
    if (current.valid)
        source = resolve.depth ? current.depth : (resolve.colorTarget < current.colorCount ? current.color[resolve.colorTarget] : nullptr);
    if (!source)
    {
        error = "native plume resolve requires an ordered source attachment";
        return false;
    }
    const bool guestWords = resolve.guestWords != NativeGuestWordPacking::None;
    if (guestWords && declared->format != NativeDrawReplayTextureFormat::R32Uint)
    {
        error = Cannot("a guest-word resolve into another format");
        return false;
    }
    if (!EnsureHelpers(error))
        return false;
    const auto pass         = guestWords ? (resolve.depth ? NativePlumeHelperPass::GuestWordDepth : NativePlumeHelperPass::GuestWordColor) : NativePlumeHelperPass::FrameResolve;
    const auto multisample  = current.key.sampleCount != 1;
    const auto fixedTarget  = NativePlumeHelperFixedTarget(pass);
    const auto targetFormat = fixedTarget != RenderFormat::UNKNOWN ? fixedTarget : NativePlumeResourceFormat(NativeTextureFormatOf(declared->format));
    const auto pipeline     = helpers_->Pipeline(pass, multisample, NativePlumeHelperTarget{ targetFormat });
    if (!pipeline.pipeline)
    {
        error = pipeline.refusal ? Cannot(pipeline.refusal) : std::string("native plume helper pipeline creation failed");
        return false;
    }

    if (!ReserveCommands(recording, 1, error))
        return false;
    const auto          serial    = recording.batchSerial;
    const std::uint64_t size      = kNativePlumeConstantAlignment;
    const std::uint32_t alignment = kNativePlumeConstantAlignment;
    NativeUploadRef     range;
    if (!AllocateUploads(recording, &size, &alignment, &range, 1, error))
        return false;
    if (recording.batchSerial != serial)
        recording.batchCommands = 1;
    auto* const bytes = resources_->Data(range);
    std::memset(bytes, 0, kNativePlumeConstantAlignment);
    const auto offsetX = static_cast<std::int32_t>(resolve.sourceX) - static_cast<std::int32_t>(resolve.destinationX);
    const auto offsetY = static_cast<std::int32_t>(resolve.sourceY);
    if (guestWords)
    {
        const GuestWordConstants constants{ resolve.samples[0], resolve.samples[1], static_cast<std::uint32_t>(resolve.guestWords), 0, offsetX, offsetY };
        std::memcpy(bytes, &constants, sizeof(constants));
    }
    else
    {
        const auto             sourceFormat = resolve.depth ? NativeDrawReplayTargetFormat::Rgba8 : NativeRenderFrameSlotFormat(current.key, resolve.colorTarget);
        const bool             fixed16      = !resolve.depth && sourceFormat == NativeDrawReplayTargetFormat::Rg16Snorm && declared->format == NativeDrawReplayTextureFormat::Rg16Float && resolve.valueScale == 32.0F;
        const bool             round8       = !resolve.depth && sourceFormat == NativeDrawReplayTargetFormat::Rgba8 && declared->format == NativeDrawReplayTextureFormat::Rgba8 && resolve.valueScale == 1.0F;
        const ResolveConstants constants{ resolve.samples[0], resolve.samples[1], resolve.valueScale, resolve.swapRedBlue ? 1U : 0U, offsetX, offsetY, round8 ? 1U : 0U, fixed16 ? 1U : 0U };
        std::memcpy(bytes, &constants, sizeof(constants));
    }

    auto       found = recording.frameTextures.find(declared->id);
    const bool first = found == recording.frameTextures.end();
    if (first)
    {
        const auto desc  = NativePlumeFrameTextureDesc(*declared, declared->format == NativeDrawReplayTextureFormat::R32Uint && device_.getCapabilities().castableFormats);
        auto       owner = TakeShared(desc, recording, error);
        if (!owner)
            return false;
        auto* const texture = owner->texture.get();
        found               = recording.frameTextures.emplace(declared->id, Recording::FrameTexture{ std::move(owner), texture, desc, false }).first;
    }
    else if (found->second.imported)
    {
        error = "an imported native texture version is immutable";
        return false;
    }
    const auto destination = found->second;

    std::uint32_t targetId = 0;
    if (!SingleTarget(destination.texture, recording, targetId, error))
        return false;
    const std::array<NativePlumeHelperSlot, 2> slots{ { { source, false }, { source, true } } };
    const char*                                refusal = nullptr;
    auto* const                                set     = resources_->AddHelperSet({ slots.data(), pass == NativePlumeHelperPass::GuestWordDepth ? 2U : 1U }, refusal);
    if (!set)
    {
        error = refusal ? Cannot(refusal) : std::string("native plume helper descriptor creation failed");
        return false;
    }

    auto&                   recorder = *recording.recorder;
    NativePlumeCopyRecorder copies(recorder.CommandList());
    const NativeTextureRef  sourceRef{ source }, destinationRef{ destination.texture };
    copies.TransitionTexture(sourceRef, RestoredUse(resolve.depth), NativeTextureUse::PixelShaderRead);
    copies.TransitionTexture(destinationRef, NativeTextureUse::ShaderRead, NativeTextureUse::ColorTarget);
    recorder.BindTarget(targetId, false);
    // A first resolve that leaves part of the destination unwritten starts from zeros.
    if (first && (resolve.destinationX != 0 || resolve.width < declared->width || resolve.height < declared->height))
        recorder.Clear(targetId, ZeroColor(declared->width, declared->height));
    DrawTriangle(recorder.CommandList(), *helpers_, pass, *pipeline.pipeline, *set, *resources_->Upload(0), range.offset, resources_->Target(targetId), static_cast<std::int32_t>(resolve.destinationX), 0, resolve.width, resolve.height);
    copies.TransitionTexture(destinationRef, NativeTextureUse::ColorTarget, NativeTextureUse::ShaderRead);
    copies.TransitionTexture(sourceRef, NativeTextureUse::PixelShaderRead, RestoredUse(resolve.depth));
    ++stats_.resolvesRecorded;
    return true;
}

bool NativePlumeExecutor::RecordOutput(const NativeRenderFrame& frame, Recording& recording, std::string& error)
{
    const auto source = recording.frameTextures.find(frame.outputTextureId);
    if (source == recording.frameTextures.end() || !source->second.texture)
    {
        error = "native plume frame output was not resolved or imported";
        return false;
    }
    const auto& sourceDesc = source->second.desc;
    if (sourceDesc.width != kOutputWidth || sourceDesc.height != kOutputHeight || sourceDesc.format != NativeTextureFormat::Rgba8 || sourceDesc.sampleCount != 1)
    {
        error = "native plume frame output has incompatible storage";
        return false;
    }
    if (!EnsureHelpers(error))
        return false;
    const auto blit  = helpers_->Pipeline(NativePlumeHelperPass::Copy, false, NativePlumeHelperTarget{ RenderFormat::R8G8B8A8_UNORM });
    const auto gamma = helpers_->Pipeline(NativePlumeHelperPass::Gamma, false, NativePlumeHelperTarget{ NativePlumeHelperFixedTarget(NativePlumeHelperPass::Gamma) });
    for (const auto* pipeline : { &blit, &gamma })
        if (!pipeline->pipeline)
        {
            error = pipeline->refusal ? Cannot(pipeline->refusal) : std::string("native plume helper pipeline creation failed");
            return false;
        }

    // A resolved readback takes its buffer first and adds its copy to the batch as a third command.
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       copyBytes = 0;
    std::unique_ptr<RenderBuffer>       copyBuffer;
    if (frame.returnResolvedOutput)
    {
        if (const char* footprintRefusal = NativeTextureFootprints(NativePlumeOutputTextureDesc(), 0, 1, 0, footprints, copyBytes))
        {
            error = Cannot(footprintRefusal);
            return false;
        }
        copyBuffer = TakeReadbackBuffer(copyBytes, error);
        if (!copyBuffer)
            return false;
    }
    const std::size_t commands = frame.returnResolvedOutput ? 3 : 2;
    if (!ReserveCommands(recording, commands, error))
        return false;
    const auto          serial    = recording.batchSerial;
    const std::uint64_t size      = sizeof(frame.gammaTable);
    const std::uint32_t alignment = kNativePlumeConstantAlignment;
    static_assert(sizeof(frame.gammaTable) % kNativePlumeConstantAlignment == 0);
    if (!FitsEmptyRing(&size, &alignment, 1, resources_->UploadCapacity()))
    {
        error = Cannot("a gamma ramp the upload ring cannot hold");
        return false;
    }
    NativeUploadRef range;
    if (!AllocateUploads(recording, &size, &alignment, &range, 1, error))
        return false;
    if (recording.batchSerial != serial)
        recording.batchCommands = commands;
    std::memcpy(resources_->Data(range), frame.gammaTable.data(), size);

    NativeTextureDesc blitDesc;
    blitDesc.width          = kOutputWidth;
    blitDesc.height         = kOutputHeight;
    blitDesc.format         = NativeTextureFormat::Rgba8;
    blitDesc.usage          = kNativeTextureColorTarget | kNativeTextureSampled;
    blitDesc.initialUse     = NativeTextureInitialUse::ColorTarget;
    auto* const blitTexture = Take(blitDesc, recording, error);
    if (!blitTexture)
        return false;
    auto& slot = *recording.output;
    if (!slot.texture)
    {
        auto taken = resources_->TakeTexture(NativePlumeOutputTextureDesc(), recording.completed);
        if (!taken.texture)
        {
            error = taken.refusal ? CannotCreate(taken.refusal) : std::string("native plume texture creation failed");
            return false;
        }
        slot.texture = std::move(taken.texture);
    }
    std::uint32_t blitId = 0, outputId = 0;
    if (!SingleTarget(blitTexture, recording, blitId, error) || !SingleTarget(slot.texture.get(), recording, outputId, error))
        return false;
    const char*                                refusal = nullptr;
    const std::array<NativePlumeHelperSlot, 1> blitSlot{ { { source->second.texture, false, frame.outputSwizzle, sourceDesc.format } } };
    auto* const                                blitSet = resources_->AddHelperSet(blitSlot, refusal);
    if (!blitSet)
    {
        error = refusal ? Cannot(refusal) : std::string("native plume helper descriptor creation failed");
        return false;
    }
    const std::array<NativePlumeHelperSlot, 1> gammaSlot{ { { blitTexture, false } } };
    auto* const                                gammaSet = resources_->AddHelperSet(gammaSlot, refusal);
    if (!gammaSet)
    {
        error = refusal ? Cannot(refusal) : std::string("native plume helper descriptor creation failed");
        return false;
    }

    // Everything that can fail is done: the commands below change the layouts Plume tracks.
    recording.outputTouched      = true;
    auto&                   list = recording.recorder->CommandList();
    NativePlumeCopyRecorder copies(list);
    const NativeTextureRef  blitRef{ blitTexture }, outputRef{ slot.texture.get() };
    const auto&             arena = *resources_->Upload(0);
    copies.TransitionTexture(blitRef, NativeTextureUse::ShaderRead, NativeTextureUse::ColorTarget);
    recording.recorder->BindTarget(blitId, false);
    DrawTriangle(list, *helpers_, NativePlumeHelperPass::Copy, *blit.pipeline, *blitSet, arena, 0, resources_->Target(blitId), 0, 0, kOutputWidth, kOutputHeight);
    copies.TransitionTexture(blitRef, NativeTextureUse::ColorTarget, NativeTextureUse::PixelShaderRead);
    copies.TransitionTexture(outputRef, NativeTextureUse::CopySource, NativeTextureUse::ColorTarget);
    recording.recorder->BindTarget(outputId, false);
    DrawTriangle(list, *helpers_, NativePlumeHelperPass::Gamma, *gamma.pipeline, *gammaSet, arena, range.offset, resources_->Target(outputId), 0, 0, kOutputWidth, kOutputHeight);
    copies.TransitionTexture(outputRef, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
    if (frame.returnResolvedOutput)
    {
        const auto&             footprint = footprints[0];
        NativeBufferTextureCopy copy;
        copy.texture     = outputRef;
        copy.buffer      = { copyBuffer.get() };
        copy.layout      = footprint.layout;
        copy.imageWidth  = footprint.mipWidth;
        copy.imageHeight = footprint.mipHeight;
        copies.CopyTextureToBuffer(copy);
        auto& out    = recording.rawOutput;
        out.buffer   = std::move(copyBuffer);
        out.bytes    = copyBytes;
        out.offset   = footprint.layout.offset;
        out.rowPitch = footprint.layout.rowPitch;
        out.width    = kOutputWidth;
        out.height   = kOutputHeight;
        out.resolved = true;
        ++stats_.resolvedOutputReadbacks;
    }
    return true;
}

RenderTexture* NativePlumeExecutor::FindSurface(const Recording& recording, std::uint64_t key, const NativeTextureDesc& shape, bool& staged) const
{
    const auto fits = [&](const NativeTextureDesc& desc)
    {
        return desc.width == shape.width && desc.height == shape.height && desc.format == shape.format && desc.usage == shape.usage;
    };
    for (const auto& entry : recording.staged)
        if (entry.key == key)
        {
            staged = true;
            return fits(entry.owner->desc) ? entry.owner->texture.get() : nullptr;
        }
    staged           = false;
    const auto found = surfaces_.find(key);
    return found != surfaces_.end() && found->second && found->second->texture && fits(found->second->desc) ? found->second->texture.get() : nullptr;
}

bool NativePlumeExecutor::CopyWhole(RenderTexture* dst, RenderTexture* src, Recording& recording, std::string& error)
{
    if (!ReserveCommands(recording, 1, error))
        return false;
    NativePlumeCopyRecorder copies(recording.recorder->CommandList());
    const NativeTextureRef  dstRef{ dst }, srcRef{ src };
    copies.TransitionTexture(dstRef, NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
    copies.TransitionTexture(srcRef, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    copies.CopyTexture({ dstRef, srcRef, 0, 0 });
    copies.TransitionTexture(srcRef, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    copies.TransitionTexture(dstRef, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
    return true;
}

void NativePlumeExecutor::StageSurface(Recording& recording, std::uint64_t key, Shared owner)
{
    for (auto& staged : recording.staged)
        if (staged.key == key)
        {
            recording.spent.push_back(std::move(staged.owner));
            staged.owner = std::move(owner);
            return;
        }
    recording.staged.push_back({ key, std::move(owner) });
}

bool NativePlumeExecutor::StageAdoptedSurfaces(const NativeRenderFrame& frame, Recording& recording, std::string& error)
{
    for (const auto& surface : frame.surfaces)
    {
        if (surface.width)
            continue;
        const auto found = recording.frameTextures.find(surface.textureId);
        if (found == recording.frameTextures.end() || found->second.imported || !found->second.owner || !found->second.texture || !recording.Declared(surface.textureId))
            continue;
        StageSurface(recording, surface.key, found->second.owner);
    }
    return true;
}

bool NativePlumeExecutor::ZeroFill(RenderTexture* texture, const NativeTextureDesc& desc, Recording& recording, std::string& error)
{
    NativeTextureDesc row = desc;
    row.height            = 1;
    NativeTextureFootprint rowFootprint;
    if (const char* refusal = NativeTextureFootprintOf(row, 0, 0, rowFootprint))
    {
        error = Cannot(refusal);
        return false;
    }
    const std::uint64_t    band     = std::max<std::uint64_t>(1, std::min<std::uint64_t>(kFillBandBytes, resources_->UploadCapacity() / 2));
    const auto             bandRows = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, std::min<std::uint64_t>(desc.height, band / rowFootprint.layout.rowPitch)));
    const NativeTextureRef target{ texture };
    {
        NativePlumeCopyRecorder copies(recording.recorder->CommandList());
        copies.TransitionTexture(target, NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
    }
    for (std::uint32_t top = 0; top < desc.height; top += bandRows)
    {
        NativeTextureDesc part = desc;
        part.height            = std::min(bandRows, desc.height - top);
        NativeTextureFootprint footprint;
        if (const char* refusal = NativeTextureFootprintOf(part, 0, 0, footprint))
        {
            error = Cannot(refusal);
            return false;
        }
        const std::uint64_t size      = static_cast<std::uint64_t>(footprint.layout.rowPitch) * (footprint.rows - 1) + footprint.rowBytes;
        const std::uint32_t alignment = kPlacement;
        if (!FitsEmptyRing(&size, &alignment, 1, resources_->UploadCapacity()))
        {
            error = Cannot("a surface row the upload ring cannot hold");
            return false;
        }
        if (!ReserveCommands(recording, 1, error))
            return false;
        const auto      serial = recording.batchSerial;
        NativeUploadRef range;
        if (!AllocateUploads(recording, &size, &alignment, &range, 1, error))
            return false;
        if (recording.batchSerial != serial)
            recording.batchCommands = 1;
        std::memset(resources_->Data(range), 0, static_cast<std::size_t>(size));
        NativePlumeCopyRecorder copies(recording.recorder->CommandList());
        NativeBufferTextureCopy copy;
        copy.texture = target;
        copy.buffer  = { const_cast<RenderBuffer*>(resources_->Upload(0)) };
        copy.layout  = footprint.layout;
        copy.layout.offset += range.offset;
        copy.mipLevels   = 1;
        copy.imageWidth  = footprint.mipWidth;
        copy.imageHeight = footprint.mipHeight;
        copy.y           = top;
        copies.CopyBufferToTexture(copy);
    }
    return true;
}

bool NativePlumeExecutor::RecordSurfaceAssembly(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, Recording& recording, std::string& error)
{
    const auto source = recording.frameTextures.find(tile.id);
    if (source == recording.frameTextures.end() || !source->second.texture || tile.imported || surface.x > surface.width || tile.width > surface.width - surface.x || surface.y > surface.height || tile.height > surface.height - surface.y)
    {
        error = "native surface assembly does not fit its stored texture";
        return false;
    }
    NativeTextureDesc desc;
    desc.width        = surface.width;
    desc.height       = surface.height;
    desc.format       = NativeTextureFormatOf(tile.format);
    desc.usage        = kNativeTextureSampled | kNativeTextureCopySource | kNativeTextureCopyDest;
    desc.castable     = tile.format == NativeDrawReplayTextureFormat::R32Uint && device_.getCapabilities().castableFormats;
    const bool covers = surface.x == 0 && surface.y == 0 && tile.width == surface.width && tile.height == surface.height;
    if (!ReserveCommands(recording, 1, error))
        return false;
    // A stored texture is only read, so a frame that fails leaves it as it was.
    bool           staged = false;
    RenderTexture* old    = FindSurface(recording, surface.key, desc, staged);
    RenderTexture* stored = staged ? old : nullptr;
    if (!stored)
    {
        auto owner = TakeShared(desc, recording, error);
        if (!owner)
            return false;
        stored = owner->texture.get();
        StageSurface(recording, surface.key, std::move(owner));
        if (!covers && (old ? !CopyWhole(stored, old, recording, error) : !ZeroFill(stored, desc, recording, error)))
            return false;
    }
    // A fill may have moved the frame to a new list.
    NativePlumeCopyRecorder copies(recording.recorder->CommandList());
    const NativeTextureRef  storedRef{ stored }, sourceRef{ source->second.texture };
    copies.TransitionTexture(storedRef, NativeTextureUse::ShaderRead, NativeTextureUse::CopyDestination);
    copies.TransitionTexture(sourceRef, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    copies.CopyTexture({ storedRef, sourceRef, surface.x, surface.y });
    copies.TransitionTexture(sourceRef, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    copies.TransitionTexture(storedRef, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
    ++stats_.surfaceAssemblies;
    return true;
}

bool NativePlumeExecutor::RecordSurfaceConversion(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, Recording& recording, std::string& error)
{
    const auto          source = recording.frameTextures.find(tile.id);
    const bool          placed = surface.width != 0;
    const std::uint32_t x = placed ? surface.x : 0, y = placed ? surface.y : 0;
    const std::uint32_t width = placed ? surface.width : tile.width, height = placed ? surface.height : tile.height;
    if (source == recording.frameTextures.end() || !source->second.texture || tile.imported || tile.format != NativeDrawReplayTextureFormat::R32Uint || x > width || tile.width > width - x || y > height || tile.height > height - y)
    {
        error = "native surface depth conversion does not fit its stored texture";
        return false;
    }
    if (!EnsureHelpers(error))
        return false;
    const auto pipeline = helpers_->Pipeline(NativePlumeHelperPass::SurfaceDepth, false, NativePlumeHelperTarget{ NativePlumeHelperFixedTarget(NativePlumeHelperPass::SurfaceDepth) });
    if (!pipeline.pipeline)
    {
        error = pipeline.refusal ? Cannot(pipeline.refusal) : std::string("native plume helper pipeline creation failed");
        return false;
    }
    NativeTextureDesc desc;
    desc.width        = width;
    desc.height       = height;
    desc.format       = NativeTextureFormat::R32Float;
    desc.usage        = kNativeTextureColorTarget | kNativeTextureSampled | kNativeTextureCopySource | kNativeTextureCopyDest;
    desc.initialUse   = NativeTextureInitialUse::ColorTarget;
    const bool covers = x == 0 && y == 0 && tile.width == width && tile.height == height;
    // A conversion that is not placed makes a texture of its own every time.
    bool           staged = false;
    RenderTexture* old    = placed ? FindSurface(recording, surface.depthKey, desc, staged) : nullptr;
    RenderTexture* stored = staged ? old : nullptr;
    const bool     fresh  = !stored;
    if (fresh)
    {
        auto owner = TakeShared(desc, recording, error);
        if (!owner)
            return false;
        stored = owner->texture.get();
        StageSurface(recording, surface.depthKey, std::move(owner));
        if (old && !covers && !CopyWhole(stored, old, recording, error))
            return false;
    }

    if (!ReserveCommands(recording, 1, error))
        return false;
    const auto          serial    = recording.batchSerial;
    const std::uint64_t size      = kNativePlumeConstantAlignment;
    const std::uint32_t alignment = kNativePlumeConstantAlignment;
    NativeUploadRef     range;
    if (!AllocateUploads(recording, &size, &alignment, &range, 1, error))
        return false;
    if (recording.batchSerial != serial)
        recording.batchCommands = 1;
    auto* const bytes = resources_->Data(range);
    std::memset(bytes, 0, kNativePlumeConstantAlignment);
    const GuestWordConstants constants{ 0, 0, 0, 0, static_cast<std::int32_t>(x), static_cast<std::int32_t>(y) };
    std::memcpy(bytes, &constants, sizeof(constants));

    std::uint32_t targetId = 0;
    if (!SingleTarget(stored, recording, targetId, error))
        return false;
    const std::array<NativePlumeHelperSlot, 1> slots{ { { source->second.texture, false } } };
    const char*                                refusal = nullptr;
    auto* const                                set     = resources_->AddHelperSet(slots, refusal);
    if (!set)
    {
        error = refusal ? Cannot(refusal) : std::string("native plume helper descriptor creation failed");
        return false;
    }

    auto&                   recorder = *recording.recorder;
    NativePlumeCopyRecorder copies(recorder.CommandList());
    const NativeTextureRef  storedRef{ stored };
    copies.TransitionTexture(storedRef, NativeTextureUse::ShaderRead, NativeTextureUse::ColorTarget);
    recorder.BindTarget(targetId, false);
    if (fresh && !old && !covers)
        recorder.Clear(targetId, ZeroColor(width, height));
    DrawTriangle(recorder.CommandList(), *helpers_, NativePlumeHelperPass::SurfaceDepth, *pipeline.pipeline, *set, *resources_->Upload(0), range.offset, resources_->Target(targetId), static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), tile.width, tile.height);
    copies.TransitionTexture(storedRef, NativeTextureUse::ColorTarget, NativeTextureUse::ShaderRead);
    ++stats_.surfaceConversions;
    return true;
}

void NativePlumeExecutor::PrepareSurfaceCommit(Recording& recording)
{
    recording.placeholders.reserve(recording.staged.size());
    for (const auto& staged : recording.staged)
        if (surfaces_.try_emplace(staged.key).second)
            recording.placeholders.push_back(staged.key);
}

void NativePlumeExecutor::CommitSurfaces(Recording& recording, Pending& pending, std::uint64_t value) noexcept
{
    // The store's old texture may still be sampled by lists in flight: its last holder returns it to the pool under this frame's value.
    const auto retire = [&](Shared& old)
    {
        if (auto refused = ReleaseShared(old, value))
            pending.held.push_back(std::move(*refused));
    };
    for (auto& staged : recording.staged)
    {
        const auto entry = surfaces_.find(staged.key);
        retire(entry->second);
        entry->second = std::move(staged.owner);
        ++stats_.surfacesStored;
    }
    recording.staged.clear();
    for (const auto key : recording.released)
        if (const auto entry = surfaces_.find(key); entry != surfaces_.end())
        {
            retire(entry->second);
            surfaces_.erase(entry);
            ++stats_.surfacesReleased;
        }
    recording.placeholders.clear();
}

void NativePlumeExecutor::AbortSurfaceCommit(Recording& recording) noexcept
{
    for (const auto key : recording.placeholders)
        if (const auto entry = surfaces_.find(key); entry != surfaces_.end() && !entry->second)
            surfaces_.erase(entry);
    recording.placeholders.clear();
}

} // namespace rerevved::gpu
