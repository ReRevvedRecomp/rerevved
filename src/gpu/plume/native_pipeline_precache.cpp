#include "gpu/plume/native_pipeline_precache.h"

#include "gpu/d3d12/native_render_frame.h"
#include "gpu/native_shader_format.h"
#include "gpu/plume/native_plume_objects.h"

#include <rex/crypto/sha256.h>
#include <rex/logging.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <set>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace rerevved::gpu
{

namespace
{

constexpr std::array<std::uint8_t, 8> kMagic = { 'R', 'R', 'P', 'K', 'E', 'Y', 'S', '1' };
// Magic, format, layout version, pack digest, entry count, FNV-1a 64 of the body.
constexpr std::size_t kHeaderBytes    = 8 + 4 + 4 + 32 + 4 + 8;
constexpr std::size_t kMaxShaderBytes = 4ULL * 1024 * 1024;

enum : std::uint8_t
{
    kFlagDepthOnly    = 1,
    kFlagVertexInline = 2,
    kFlagPixelInline  = 4,
};

template <typename T>
void put(std::vector<std::uint8_t>& out, T value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto at = out.size();
    out.resize(at + sizeof(value));
    std::memcpy(out.data() + at, &value, sizeof(value));
}

void putBytes(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> bytes)
{
    out.insert(out.end(), bytes.begin(), bytes.end());
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) noexcept
{
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto byte : bytes)
    {
        hash ^= byte;
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

struct Reader
{
    std::span<const std::uint8_t> bytes;
    std::size_t                   at = 0;
    bool                          ok = true;

    template <typename T>
    T get()
    {
        T value{};
        if (!ok || bytes.size() - at < sizeof(T))
        {
            ok = false;
            return value;
        }
        std::memcpy(&value, bytes.data() + at, sizeof(T));
        at += sizeof(T);
        return value;
    }

    std::span<const std::uint8_t> take(std::size_t size)
    {
        if (!ok || bytes.size() - at < size)
        {
            ok = false;
            return {};
        }
        const auto out = bytes.subspan(at, size);
        at += size;
        return out;
    }

    bool done() const noexcept
    {
        return ok && at == bytes.size();
    }
};

NativeShaderIdentity Sha256Of(std::span<const std::uint8_t> bytes)
{
    NativeShaderIdentity          identity{};
    const auto                    hex = rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    NativePipelineKeyFileIdentity parsed;
    if (NativePipelineKeyFileIdentityOf(hex, parsed))
        identity = parsed.packDigest;
    return identity;
}

bool HexToBytes(std::string_view hex, NativeShaderIdentity& out)
{
    NativePipelineKeyFileIdentity parsed;
    if (!NativePipelineKeyFileIdentityOf(hex, parsed))
        return false;
    out = parsed.packDigest;
    return true;
}

std::string EntryIdentity(const NativePipelineKeyEntry& entry)
{
    std::string text;
    text.reserve(2 + 64 + entry.lookupState.size());
    text.push_back(static_cast<char>(entry.kind));
    text.push_back(static_cast<char>(entry.depthOnly));
    text.append(reinterpret_cast<const char*>(entry.vertex.data()), entry.vertex.size());
    text.append(reinterpret_cast<const char*>(entry.pixel.data()), entry.pixel.size());
    text.append(reinterpret_cast<const char*>(entry.lookupState.data()), entry.lookupState.size());
    return text;
}

std::string KeyDigest(std::span<const std::uint8_t> key)
{
    const auto digest = Sha256Of(key);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

std::string PathText(const std::filesystem::path& path)
{
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

void putBlend(std::vector<std::uint8_t>& out, const NativeDrawReplayBlendState& blend)
{
    put<std::uint8_t>(out, blend.enabled);
    put<std::uint8_t>(out, blend.alphaToCoverage);
    put<std::uint8_t>(out, blend.logicOpEnabled);
    put(out, static_cast<std::uint8_t>(blend.sourceColor));
    put(out, static_cast<std::uint8_t>(blend.destinationColor));
    put(out, static_cast<std::uint8_t>(blend.colorOp));
    put(out, static_cast<std::uint8_t>(blend.sourceAlpha));
    put(out, static_cast<std::uint8_t>(blend.destinationAlpha));
    put(out, static_cast<std::uint8_t>(blend.alphaOp));
    put(out, blend.writeMask);
}

bool getBool(Reader& in, bool& value)
{
    const auto byte = in.get<std::uint8_t>();
    value           = byte != 0;
    return byte <= 1;
}

bool getBlend(Reader& in, NativeDrawReplayBlendState& blend)
{
    // Each field is read whatever the one before held, so a bad value never shifts the rest.
    bool ok           = getBool(in, blend.enabled);
    ok                = getBool(in, blend.alphaToCoverage) && ok;
    ok                = getBool(in, blend.logicOpEnabled) && ok;
    const auto factor = [&](NativeDrawReplayBlendFactor& value)
    {
        const auto byte = in.get<std::uint8_t>();
        value           = static_cast<NativeDrawReplayBlendFactor>(byte);
        ok              = ok && byte <= static_cast<std::uint8_t>(NativeDrawReplayBlendFactor::InverseBlendFactor);
    };
    const auto op = [&](NativeDrawReplayBlendOp& value)
    {
        const auto byte = in.get<std::uint8_t>();
        value           = static_cast<NativeDrawReplayBlendOp>(byte);
        ok              = ok && byte <= static_cast<std::uint8_t>(NativeDrawReplayBlendOp::Maximum);
    };
    factor(blend.sourceColor);
    factor(blend.destinationColor);
    op(blend.colorOp);
    factor(blend.sourceAlpha);
    factor(blend.destinationAlpha);
    op(blend.alphaOp);
    blend.writeMask = in.get<std::uint8_t>();
    return ok && in.ok;
}

bool getTargetFormat(Reader& in, NativeDrawReplayTargetFormat& format)
{
    const auto byte = in.get<std::uint8_t>();
    format          = static_cast<NativeDrawReplayTargetFormat>(byte);
    return byte <= static_cast<std::uint8_t>(NativeDrawReplayTargetFormat::Rg16Snorm);
}

#if defined(_WIN32)
void SetPriority(std::thread& thread, int priority)
{
    SetThreadPriority(static_cast<HANDLE>(thread.native_handle()), priority);
}
#endif

} // namespace

bool NativePipelineKeyFileIdentityOf(std::string_view packDigestHex, NativePipelineKeyFileIdentity& identity)
{
    if (packDigestHex.size() != 64)
        return false;
    const auto nibble = [](char c) -> int
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    for (std::size_t index = 0; index < 32; ++index)
    {
        const int high = nibble(packDigestHex[2 * index]), low = nibble(packDigestHex[2 * index + 1]);
        if (high < 0 || low < 0)
            return false;
        identity.packDigest[index] = static_cast<std::uint8_t>(high * 16 + low);
    }
    identity.layoutVersion = kNativePipelineKeyLayoutVersion;
    return true;
}

std::vector<std::uint8_t> EncodeNativePipelineKeyFile(const NativePipelineKeyFileIdentity& identity, std::span<const NativePipelineKeyEntry> entries)
{
    std::vector<std::uint8_t> body;
    for (const auto& entry : entries)
    {
        std::uint8_t flags = entry.depthOnly ? kFlagDepthOnly : 0;
        if (!entry.vertexBytes.empty())
            flags |= kFlagVertexInline;
        if (!entry.pixelBytes.empty())
            flags |= kFlagPixelInline;
        put(body, entry.order);
        put(body, entry.kind);
        put(body, flags);
        putBytes(body, entry.vertex);
        putBytes(body, entry.pixel);
        if (flags & (kFlagVertexInline | kFlagPixelInline))
            put(body, static_cast<std::uint8_t>(entry.inlineFormat));
        if (flags & kFlagVertexInline)
        {
            put(body, static_cast<std::uint32_t>(entry.vertexBytes.size()));
            putBytes(body, entry.vertexBytes);
        }
        if (flags & kFlagPixelInline)
        {
            put(body, static_cast<std::uint32_t>(entry.pixelBytes.size()));
            putBytes(body, entry.pixelBytes);
        }
        put(body, static_cast<std::uint16_t>(entry.lookupState.size()));
        putBytes(body, entry.lookupState);
        put(body, static_cast<std::uint16_t>(entry.descState.size()));
        putBytes(body, entry.descState);
        put(body, entry.sessions);
    }
    std::vector<std::uint8_t> file;
    file.reserve(kHeaderBytes + body.size());
    putBytes(file, kMagic);
    put(file, kNativePipelineKeyFileFormat);
    put(file, identity.layoutVersion);
    putBytes(file, identity.packDigest);
    put(file, static_cast<std::uint32_t>(entries.size()));
    put(file, fnv1a64(body));
    putBytes(file, body);
    return file;
}

NativePipelineKeyFileCheck DecodeNativePipelineKeyFile(std::span<const std::uint8_t> file, const NativePipelineKeyFileIdentity& expected, std::vector<NativePipelineKeyEntry>& entries, std::string& detail, std::size_t* rejected, std::size_t* overCap)
{
    entries.clear();
    detail.clear();
    if (rejected)
        *rejected = 0;
    if (overCap)
        *overCap = 0;
    if (file.size() < kHeaderBytes || std::memcmp(file.data(), kMagic.data(), kMagic.size()) != 0)
    {
        detail = "no key file header";
        return NativePipelineKeyFileCheck::Corrupt;
    }
    Reader header{ file.first(kHeaderBytes) };
    (void)header.take(kMagic.size());
    const auto format = header.get<std::uint32_t>();
    const auto layout = header.get<std::uint32_t>();
    const auto digest = header.take(32);
    const auto count  = header.get<std::uint32_t>();
    const auto hash   = header.get<std::uint64_t>();
    const auto body   = file.subspan(kHeaderBytes);
    // A damaged body is corrupt whatever its header names, so the order of checks keeps
    // a truncated file of another pack from reading as merely mismatched.
    if (fnv1a64(body) != hash)
    {
        detail = "the body hash does not match";
        return NativePipelineKeyFileCheck::Corrupt;
    }
    if (format != kNativePipelineKeyFileFormat)
    {
        detail = "format " + std::to_string(format);
        return NativePipelineKeyFileCheck::Mismatched;
    }
    if (layout != expected.layoutVersion)
    {
        detail = "key layout version " + std::to_string(layout);
        return NativePipelineKeyFileCheck::Mismatched;
    }
    if (!std::equal(digest.begin(), digest.end(), expected.packDigest.begin()))
    {
        detail = "another shader pack";
        return NativePipelineKeyFileCheck::Mismatched;
    }
    Reader                              in{ body };
    std::vector<NativePipelineKeyEntry> out;
    for (std::uint32_t index = 0; index < count && in.ok; ++index)
    {
        NativePipelineKeyEntry entry;
        entry.order       = in.get<std::uint32_t>();
        entry.kind        = in.get<std::uint8_t>();
        const auto flags  = in.get<std::uint8_t>();
        const auto vertex = in.take(32), pixel = in.take(32);
        if (!in.ok || entry.kind != 0 || (flags & ~(kFlagDepthOnly | kFlagVertexInline | kFlagPixelInline)))
        {
            detail = "entry " + std::to_string(index) + " is damaged";
            return NativePipelineKeyFileCheck::Corrupt;
        }
        std::copy(vertex.begin(), vertex.end(), entry.vertex.begin());
        std::copy(pixel.begin(), pixel.end(), entry.pixel.begin());
        entry.depthOnly = flags & kFlagDepthOnly;
        if (flags & (kFlagVertexInline | kFlagPixelInline))
        {
            const auto shaderFormat = in.get<std::uint8_t>();
            if (shaderFormat != static_cast<std::uint8_t>(plume::RenderShaderFormat::DXIL) && shaderFormat != static_cast<std::uint8_t>(plume::RenderShaderFormat::SPIRV))
                in.ok = false;
            entry.inlineFormat = static_cast<plume::RenderShaderFormat>(shaderFormat);
        }
        // Sound SPIR-V that vkCreateShaderModule requires to be whole words opening with the magic.
        bool       badPayload = false;
        const auto inlined    = [&](std::uint8_t flag, std::vector<std::uint8_t>& bytes, const NativeShaderIdentity& identity)
        {
            if (!(flags & flag) || !in.ok)
                return;
            const auto size = in.get<std::uint32_t>();
            if (size == 0 || size > kMaxShaderBytes)
            {
                in.ok = false;
                return;
            }
            const auto run = in.take(size);
            if (!in.ok || Sha256Of(run) != identity)
            {
                in.ok = false;
                return;
            }
            bytes.assign(run.begin(), run.end());
            if (entry.inlineFormat == plume::RenderShaderFormat::SPIRV)
            {
                std::uint32_t magic = 0;
                if (run.size() >= 20)
                    std::memcpy(&magic, run.data(), sizeof(magic));
                badPayload = badPayload || run.size() % 4 != 0 || magic != 0x07230203U;
            }
        };
        inlined(kFlagVertexInline, entry.vertexBytes, entry.vertex);
        inlined(kFlagPixelInline, entry.pixelBytes, entry.pixel);
        const auto lookup = in.take(in.get<std::uint16_t>());
        entry.lookupState.assign(lookup.begin(), lookup.end());
        const auto desc = in.take(in.get<std::uint16_t>());
        entry.descState.assign(desc.begin(), desc.end());
        entry.sessions = in.get<std::uint16_t>();
        NativeGraphicsPipelineDesc decoded;
        const auto                 state = in.ok ? DecodeNativePipelineDescState(entry.descState, decoded) : NativePipelineDescStateCheck::Malformed;
        if (!in.ok || entry.lookupState.empty() || state == NativePipelineDescStateCheck::Malformed)
        {
            detail = "entry " + std::to_string(index) + " is damaged";
            return NativePipelineKeyFileCheck::Corrupt;
        }
        if (state != NativePipelineDescStateCheck::Valid || decoded.noPixelStage != entry.depthOnly || badPayload)
        {
            if (rejected)
                ++*rejected;
            continue;
        }
        if (out.size() >= kMaxNativePipelineKeyEntries)
        {
            if (overCap)
                ++*overCap;
            continue;
        }
        out.push_back(std::move(entry));
    }
    if (!in.done())
    {
        detail = "the entries do not fill the body";
        return NativePipelineKeyFileCheck::Corrupt;
    }
    entries = std::move(out);
    return NativePipelineKeyFileCheck::Valid;
}

NativePipelineKeyFileLoadResult LoadNativePipelineKeyFile(const std::filesystem::path& file, const NativePipelineKeyFileIdentity& expected)
{
    NativePipelineKeyFileLoadResult result;
    const auto                      unreadable = [&](std::string detail)
    {
        std::error_code error;
        if (std::filesystem::status(file, error).type() != std::filesystem::file_type::not_found)
        {
            result.status = NativePipelineKeyFileLoad::Unreadable;
            result.detail = std::move(detail);
        }
        return result;
    };
    std::error_code error;
    const auto      status = std::filesystem::status(file, error);
    if (status.type() == std::filesystem::file_type::not_found)
        return result;
    if (error)
        return unreadable("could not read its metadata: " + error.message());
    if (!std::filesystem::is_regular_file(status))
        return unreadable("it is not a regular file");
    // One handle for the size and the bytes, so a file replaced meanwhile is read whole or not at all.
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return unreadable("could not open it");
    in.seekg(0, std::ios::end);
    const auto end = static_cast<std::streamoff>(in.tellg());
    if (!in || end < 0)
        return unreadable("could not read its size");
    if (static_cast<std::uint64_t>(end) > kMaxNativePipelineKeyFileBytes)
    {
        result.status = NativePipelineKeyFileLoad::Rejected;
        result.detail = "larger than the key file limit";
        return result;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(end));
    in.seekg(0, std::ios::beg);
    if (!in || !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        return unreadable("could not read it");
    const auto check = DecodeNativePipelineKeyFile(bytes, expected, result.entries, result.detail, &result.rejectedEntries, &result.overCapEntries);
    result.status    = check == NativePipelineKeyFileCheck::Valid ? NativePipelineKeyFileLoad::Loaded : NativePipelineKeyFileLoad::Rejected;
    return result;
}

NativePipelineKeyFileLock::NativePipelineKeyFileLock(const std::filesystem::path& file, std::chrono::milliseconds wait)
{
#if defined(_WIN32)
    std::error_code ec;
    auto            text = std::filesystem::absolute(file, ec).lexically_normal().wstring();
    if (ec)
        text = file.wstring();
    std::uint64_t hash = 14695981039346656037ULL;
    for (const wchar_t c : text)
    {
        hash ^= static_cast<std::uint64_t>(towlower(c));
        hash *= 1099511628211ULL;
    }
    // A writer this misses (another session, a path alias) can lose keys, never the replaced-whole file.
    wchar_t name[48];
    swprintf(name, std::size(name), L"Local\\rerevved-pipeline-keys-%016llx", static_cast<unsigned long long>(hash));
    const HANDLE handle = CreateMutexW(nullptr, FALSE, name);
    if (!handle)
        return;
    handle_          = handle;
    const auto state = WaitForSingleObject(handle, static_cast<DWORD>(std::clamp<std::int64_t>(wait.count(), 0, INFINITE - 1)));
    // An abandoned mutex is owned all the same; its writer died between steps that leave no partial file.
    held_ = state == WAIT_OBJECT_0 || state == WAIT_ABANDONED;
#else
    (void)file;
    (void)wait;
    held_ = true;
#endif
}

NativePipelineKeyFileLock::~NativePipelineKeyFileLock()
{
#if defined(_WIN32)
    if (held_)
        ReleaseMutex(static_cast<HANDLE>(handle_));
    if (handle_)
        CloseHandle(static_cast<HANDLE>(handle_));
#endif
}

bool SaveNativePipelineKeyFile(const std::filesystem::path& file, const NativePipelineKeyFileIdentity& identity, std::span<const NativePipelineKeyEntry> entries, std::string& error)
{
    error.clear();
    const auto      image = EncodeNativePipelineKeyFile(identity, entries);
    std::error_code ec;
    if (image.size() > kMaxNativePipelineKeyFileBytes)
    {
        error = "the key file would pass its size limit";
        return false;
    }
    if (file.has_parent_path())
    {
        std::filesystem::create_directories(file.parent_path(), ec);
        if (ec)
        {
            error = "could not create " + PathText(file.parent_path()) + ": " + ec.message();
            return false;
        }
    }
    // On Windows the process id and a save sequence keep the temporary name unique per writer.
    static std::atomic<std::uint64_t> saves{ 0 };
#if defined(_WIN32)
    const auto process = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const std::uint64_t process = 0;
#endif
    auto temporary = file;
    temporary += "." + std::to_string(process) + "." + std::to_string(saves.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size())) || !out.flush())
        {
            out.close();
            std::filesystem::remove(temporary, ec);
            error = "could not write " + PathText(temporary);
            return false;
        }
    }
    std::filesystem::rename(temporary, file, ec);
    if (!ec)
        return true;
    error = "could not replace " + PathText(file) + ": " + ec.message();
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return false;
}

void AppendNativePipelineDescState(std::vector<std::uint8_t>& out, const NativeGraphicsPipelineDesc& desc)
{
    put<std::uint8_t>(out, desc.noPixelStage);
    put(out, desc.vertexAttributeCount);
    put(out, desc.textureCount);
    put(out, static_cast<std::uint8_t>(desc.topology));
    put(out, desc.sampleCount);
    put(out, desc.rasterSampleMask);
    put(out, desc.cull);
    put<std::uint8_t>(out, desc.frontCounterClockwise);
    put<std::uint8_t>(out, desc.depthClip);
    put<std::uint8_t>(out, desc.multisampleRaster);
    put<std::uint8_t>(out, desc.depthEnabled);
    put<std::uint8_t>(out, desc.depthWriteEnabled);
    put(out, desc.depthCompare);
    put<std::uint8_t>(out, desc.stencilEnabled);
    put(out, desc.stencilReadMask);
    put(out, desc.stencilWriteMask);
    for (const auto& face : { desc.stencilFront, desc.stencilBack })
    {
        put(out, face.compare);
        put(out, face.fail);
        put(out, face.depthFail);
        put(out, face.pass);
    }
    put<std::uint8_t>(out, desc.depthFormat.has_value());
    if (desc.depthFormat)
        put(out, static_cast<std::uint8_t>(*desc.depthFormat));
    putBlend(out, desc.blend);
    put(out, desc.extraTargetCount);
    for (const auto& extra : desc.extraTargets)
    {
        put(out, static_cast<std::uint8_t>(extra.format));
        putBlend(out, extra.blend);
    }
    put<std::uint8_t>(out, desc.maskUnboundTargets);
    put(out, desc.renderTargetCount);
    for (const auto& format : desc.targetFormats)
    {
        put<std::uint8_t>(out, format.has_value());
        if (format)
            put(out, static_cast<std::uint8_t>(*format));
    }
}

NativePipelineDescStateCheck DecodeNativePipelineDescState(std::span<const std::uint8_t> bytes, NativeGraphicsPipelineDesc& desc)
{
    desc = {};
    Reader in{ bytes };
    // Every value is read first and judged after, so a damaged length is told from a bad value.
    bool ok                   = getBool(in, desc.noPixelStage);
    desc.vertexAttributeCount = in.get<std::uint32_t>();
    desc.textureCount         = in.get<std::uint32_t>();
    ok                        = in.get<std::uint8_t>() == static_cast<std::uint8_t>(NativePrimitiveTopologyClass::Triangle) && ok;
    desc.sampleCount          = in.get<std::uint32_t>();
    desc.rasterSampleMask     = in.get<std::uint32_t>();
    desc.cull                 = in.get<std::uint32_t>();
    ok                        = getBool(in, desc.frontCounterClockwise) && ok;
    ok                        = getBool(in, desc.depthClip) && ok;
    ok                        = getBool(in, desc.multisampleRaster) && ok;
    ok                        = getBool(in, desc.depthEnabled) && ok;
    ok                        = getBool(in, desc.depthWriteEnabled) && ok;
    desc.depthCompare         = in.get<std::uint32_t>();
    ok                        = getBool(in, desc.stencilEnabled) && ok;
    desc.stencilReadMask      = in.get<std::uint8_t>();
    desc.stencilWriteMask     = in.get<std::uint8_t>();
    for (auto* face : { &desc.stencilFront, &desc.stencilBack })
    {
        face->compare   = in.get<std::uint8_t>();
        face->fail      = in.get<std::uint8_t>();
        face->depthFail = in.get<std::uint8_t>();
        face->pass      = in.get<std::uint8_t>();
    }
    bool hasDepth = false;
    ok            = getBool(in, hasDepth) && ok;
    if (hasDepth)
    {
        ok               = in.get<std::uint8_t>() == static_cast<std::uint8_t>(NativeDepthFormat::D24S8) && ok;
        desc.depthFormat = NativeDepthFormat::D24S8;
    }
    ok                    = getBlend(in, desc.blend) && ok;
    desc.extraTargetCount = in.get<std::uint8_t>();
    for (auto& extra : desc.extraTargets)
    {
        ok = getTargetFormat(in, extra.format) && ok;
        ok = getBlend(in, extra.blend) && ok;
    }
    ok                     = getBool(in, desc.maskUnboundTargets) && ok;
    desc.renderTargetCount = in.get<std::uint32_t>();
    for (auto& format : desc.targetFormats)
    {
        bool has = false;
        ok       = getBool(in, has) && ok;
        if (has)
        {
            NativeDrawReplayTargetFormat value{};
            ok     = getTargetFormat(in, value) && ok;
            format = value;
        }
    }
    if (!in.done())
        return NativePipelineDescStateCheck::Malformed;
    const auto stencilFace = [](const NativeDrawReplayStencilState::Face& face)
    {
        return face.compare >= 1 && face.compare <= 8 && face.fail >= 1 && face.fail <= 8 && face.depthFail >= 1 && face.depthFail <= 8 && face.pass >= 1 && face.pass <= 8;
    };
    const auto sampleCount = desc.sampleCount;
    ok                     = ok && desc.vertexAttributeCount <= 16 && desc.textureCount <= kNativeDrawReplayTextureSlots && (sampleCount == 0 || sampleCount == 1 || sampleCount == 2 || sampleCount == 4 || sampleCount == 8) &&
                             desc.cull <= 2 && desc.depthCompare >= 1 && desc.depthCompare <= 8 && stencilFace(desc.stencilFront) && stencilFace(desc.stencilBack) && desc.blend.writeMask <= 0x0F &&
                             desc.extraTargetCount <= desc.extraTargets.size() && desc.renderTargetCount <= desc.targetFormats.size();
    for (const auto& extra : desc.extraTargets)
        ok = ok && extra.blend.writeMask <= 0x0F;
    return ok ? NativePipelineDescStateCheck::Valid : NativePipelineDescStateCheck::OutOfRange;
}

NativeGraphicsPipelineDesc NativePipelineGuestDesc(const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount)
{
    std::array<NativeDrawReplayTargetFormat, 4> slotFormats;
    const auto                                  drawTarget = NativeRenderFrameDrawTarget(recipe);
    for (std::uint32_t slot = 0; slot < slotFormats.size(); ++slot)
        slotFormats[slot] = NativeRenderFrameSlotFormat(drawTarget, slot);
    return MakeNativeGuestPipelineDesc(recipe, textureCount, slotFormats);
}

std::vector<std::uint8_t> NativePipelineLookupKey(std::span<const std::uint8_t> vertex, std::span<const std::uint8_t> pixel, std::span<const std::uint8_t> state)
{
    std::vector<std::uint8_t> key;
    key.reserve(16 + vertex.size() + pixel.size() + state.size());
    put(key, static_cast<std::uint64_t>(vertex.size()));
    putBytes(key, vertex);
    put(key, static_cast<std::uint64_t>(pixel.size()));
    putBytes(key, pixel);
    putBytes(key, state);
    return key;
}

bool SplitNativePipelineLookupKey(std::span<const std::uint8_t> key, std::span<const std::uint8_t>& vertex, std::span<const std::uint8_t>& pixel, std::span<const std::uint8_t>& state)
{
    Reader in{ key };
    vertex = in.take(static_cast<std::size_t>(std::min<std::uint64_t>(in.get<std::uint64_t>(), key.size())));
    pixel  = in.take(static_cast<std::size_t>(std::min<std::uint64_t>(in.get<std::uint64_t>(), key.size())));
    state  = in.ok ? key.subspan(in.at) : std::span<const std::uint8_t>{};
    return in.ok && !state.empty();
}

NativePipelineShaderIndex::NativePipelineShaderIndex(const NativeCorpusPack& pack)
{
    const bool spirv = pack.format() == NativeShaderFormat::Spirv;
    for (const auto& stage : pack.stages())
        for (const auto& variant : stage.variants)
        {
            const auto& artifact = NativeCorpusVariantArtifact(variant);
            if (!artifact || artifact->empty())
                continue;
            NativeShaderIdentity identity{}, digest{};
            const auto&          own = spirv ? variant.spirvDigest : variant.dxilDigest;
            if (!HexToBytes(own, digest))
                continue;
            if (variant.dxilDigest.empty() || !HexToBytes(variant.dxilDigest, identity))
                identity = digest;
            byData_.emplace(artifact->data(), identity);
            byDigest_.emplace(digest, identity);
            artifacts_.emplace(identity, artifact);
        }
}

bool NativePipelineShaderIndex::Identify(std::span<const std::uint8_t> bytes, NativeShaderIdentity& identity) const
{
    if (const auto found = byData_.find(bytes.data()); found != byData_.end())
        if (const auto artifact = artifacts_.find(found->second); artifact != artifacts_.end() && artifact->second->size() == bytes.size())
        {
            identity = found->second;
            return true;
        }
    const auto digest = Sha256Of(bytes);
    if (const auto found = byDigest_.find(digest); found != byDigest_.end())
    {
        identity = found->second;
        return true;
    }
    identity = digest;
    return false;
}

std::shared_ptr<const std::vector<std::uint8_t>> NativePipelineShaderIndex::Resolve(const NativeShaderIdentity& identity) const
{
    const auto found = artifacts_.find(identity);
    return found == artifacts_.end() ? nullptr : found->second;
}

bool NativePipelineKeyEntryOf(const NativeDrawReplayRecipe& recipe, const NativePipelineShaderIndex& index, plume::RenderShaderFormat format, NativePipelineKeyEntry& entry)
{
    entry                  = {};
    const auto vertexBytes = recipe.vertexShaderBytes();
    const auto pixelBytes  = recipe.depthOnly ? std::span<const std::uint8_t>{} : recipe.pixelShaderBytes();
    if (vertexBytes.empty() || (!recipe.depthOnly && pixelBytes.empty()))
        return false;
    const auto textureCount = static_cast<std::uint32_t>(std::popcount(recipe.textureMask));
    AppendNativePipelineLookupState(entry.lookupState, recipe, textureCount);
    AppendNativePipelineDescState(entry.descState, NativePipelineGuestDesc(recipe, textureCount));
    entry.depthOnly = recipe.depthOnly;
    if (!index.Identify(vertexBytes, entry.vertex))
        entry.vertexBytes.assign(vertexBytes.begin(), vertexBytes.end());
    if (!recipe.depthOnly && !index.Identify(pixelBytes, entry.pixel))
        entry.pixelBytes.assign(pixelBytes.begin(), pixelBytes.end());
    if (!entry.vertexBytes.empty() || !entry.pixelBytes.empty())
        entry.inlineFormat = format;
    return true;
}

std::vector<NativePipelineKeyEntry> MergeNativePipelineKeyEntries(std::span<const NativePipelineKeyEntry> shipped, std::span<const NativePipelineKeyEntry> recorded)
{
    std::vector<NativePipelineKeyEntry> merged;
    std::set<std::string>               seen;
    for (const auto* list : { &shipped, &recorded })
        for (const auto& entry : *list)
            if (seen.insert(EntryIdentity(entry)).second)
                merged.push_back(entry);
    return merged;
}

std::uint32_t NativePipelinePrecacheThreads(std::uint32_t requested, std::uint32_t hardware)
{
    const std::uint32_t most = std::max<std::uint32_t>(1, std::min<std::uint32_t>(4, hardware > 2 ? hardware - 2 : 1));
    return std::clamp<std::uint32_t>(requested, 1, most);
}

NativePipelinePrecache::NativePipelinePrecache(const Options& options, NativePipelineShaderIndex index, const NativePipelineKeyFileIdentity& identity, std::vector<NativePipelineKeyEntry> shipped, std::vector<NativePipelineKeyEntry> recorded)
: options_(options)
, index_(std::move(index))
, identity_(identity)
{
    for (const auto& entry : recorded)
        recordedKeys_.insert(EntryIdentity(entry));
    const auto merged = options_.build ? MergeNativePipelineKeyEntries(shipped, recorded) : std::vector<NativePipelineKeyEntry>{};
    recorded_         = std::move(recorded);
    stats_.entries    = merged.size();
    std::map<NativeShaderIdentity, std::shared_ptr<const std::vector<std::uint8_t>>> inlinedShaders;
    std::set<const std::vector<std::uint8_t>*>                                       counted;
    std::uint64_t                                                                    shaderBytes = options_.shaderBytesPreloadForTest;
    for (const auto& entry : merged)
    {
        Item       item;
        const auto resolve = [&](const NativeShaderIdentity& identity, const std::vector<std::uint8_t>& inlined) -> std::shared_ptr<const std::vector<std::uint8_t>>
        {
            if (inlined.empty())
                return index_.Resolve(identity);
            if (entry.inlineFormat != options_.shaderFormat)
                return nullptr;
            auto& held = inlinedShaders[identity];
            if (!held)
                held = std::make_shared<const std::vector<std::uint8_t>>(inlined);
            return held;
        };
        item.vertex = resolve(entry.vertex, entry.vertexBytes);
        if (!entry.depthOnly)
            item.pixel = resolve(entry.pixel, entry.pixelBytes);
        DecodeNativePipelineDescState(entry.descState, item.desc);
        if (!item.vertex || (!entry.depthOnly && !item.pixel))
        {
            ++stats_.unresolved;
            continue;
        }
        std::uint64_t added = 0;
        for (const auto* shader : { item.vertex.get(), item.pixel.get() })
            if (shader && !counted.contains(shader))
                added += shader->size();
        item.desc.vertexShader = *item.vertex;
        item.desc.pixelShader  = item.pixel ? std::span<const std::uint8_t>(*item.pixel) : std::span<const std::uint8_t>{};
        item.textureCount      = item.desc.textureCount;
        item.lookupState       = entry.lookupState;
        auto digest            = KeyDigest(NativePipelineLookupKey(*item.vertex, item.pixel ? std::span<const std::uint8_t>(*item.pixel) : std::span<const std::uint8_t>{}, item.lookupState));
        if (byKey_.contains(digest))
            continue;
        shaderBytes += added;
        counted.insert(item.vertex.get());
        if (item.pixel)
            counted.insert(item.pixel.get());
        byKey_.emplace(std::move(digest), items_.size());
        items_.push_back(std::move(item));
    }
    stats_.shaderBytes = shaderBytes;
}

NativePipelinePrecache::~NativePipelinePrecache()
{
    Stop();
}

void NativePipelinePrecache::Start(plume::RenderDevice& device, const LayoutOf& layoutOf)
{
    std::unique_lock lock(mutex_);
    if (started_ || stopping_)
        return;
    started_   = true;
    device_    = &device;
    startedAt_ = std::chrono::steady_clock::now();
    if (!options_.build || items_.empty())
    {
        stats_.finished = true;
        done_.notify_all();
        return;
    }
    // Layouts are the resources' own objects, made here on their thread; the pool only reads them.
    for (auto& item : items_)
    {
        if (item.state != State::Queued)
            continue;
        auto found = layouts_.find(item.textureCount);
        if (found == layouts_.end())
            found = layouts_.emplace(item.textureCount, layoutOf(item.textureCount)).first;
        if (!found->second)
        {
            item.state = State::Closed;
            ++stats_.skipped;
        }
        else
            ++open_;
    }
    if (open_ == 0)
    {
        stats_.finished = true;
        done_.notify_all();
        return;
    }
    const auto threads = NativePipelinePrecacheThreads(options_.threads, std::max(1U, std::thread::hardware_concurrency()));
    for (std::uint32_t worker = 0; worker < threads; ++worker)
    {
        try
        {
            if (worker >= options_.threadStartLimitForTest)
                throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            threads_.emplace_back(&NativePipelinePrecache::Work, this, worker);
        }
        catch (const std::system_error& error)
        {
            REXLOG_WARN("Native pipeline precache: pool thread {} of {} did not start ({}); {}", worker + 1, threads, error.what(), threads_.empty() ? "the stream thread builds every pipeline itself" : "the others build the set");
            break;
        }
    }
    if (threads_.empty())
    {
        for (auto& item : items_)
            if (item.state == State::Queued)
            {
                item.state = State::Closed;
                ++stats_.skipped;
            }
        open_           = 0;
        stats_.finished = true;
        done_.notify_all();
        return;
    }
#if defined(_WIN32)
    for (auto& thread : threads_)
        SetPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

void NativePipelinePrecache::Work(std::size_t worker)
{
#if defined(_WIN32)
    SetThreadDescription(GetCurrentThread(), L"NativePipelinePrecache");
#endif
    for (;;)
    {
        std::size_t at = 0;
        {
            std::unique_lock lock(mutex_);
            while (cursor_ < items_.size() && items_[cursor_].state != State::Queued)
                ++cursor_;
            if (stopping_ || cursor_ >= items_.size())
                return;
            at                = cursor_++;
            items_[at].state  = State::Building;
            items_[at].worker = static_cast<int>(worker);
        }
        // Shader bytes, description and texture count are fixed once queued.
        const auto&                  item  = items_[at];
        const auto                   begin = std::chrono::steady_clock::now();
        NativePlumePrecachedPipeline result;
        bool                         failed = true;
        try
        {
            const auto*                          layout = layouts_.at(item.textureCount);
            auto                                 vertex = device_->createShader(item.vertex->data(), item.vertex->size(), "main", options_.shaderFormat);
            std::unique_ptr<plume::RenderShader> pixel;
            if (!item.desc.noPixelStage)
                pixel = device_->createShader(item.pixel->data(), item.pixel->size(), "main", options_.shaderFormat);
            if (options_.midBuildForTest)
                options_.midBuildForTest(at);
            if (vertex && NativePlumeShaderUsable(*vertex) && (item.desc.noPixelStage || (pixel && NativePlumeShaderUsable(*pixel))))
            {
                auto created = CreateNativePlumeGraphicsPipeline(*device_, layout, vertex.get(), pixel.get(), item.desc);
                if (created.object && NativePlumePipelineUsable(*created.object))
                {
                    result.pipeline = std::move(created.object);
                    failed          = false;
                }
                else if (!created.object && created.refusal)
                {
                    result.refusal = created.refusal;
                    failed         = false;
                }
            }
            // Both backends copy the stage code into the pipeline, so the shader objects go with this scope.
            if (!failed)
                result.check = NativePlumePipelineKey(item.desc);
        }
        catch (...)
        {
            result = {};
            failed = true;
        }
        const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
        {
            std::lock_guard lock(mutex_);
            auto&           done = items_[at];
            done.result          = std::move(result);
            done.state           = State::Done;
            stats_.buildNs += ns;
            if (failed)
                ++stats_.failures;
            else if (done.result.pipeline)
                ++stats_.created;
            else
                ++stats_.refusals;
            if (!failed)
                finished_.push_back(at);
            if (done.boosted)
            {
                done.boosted = false;
                Boost(worker, false);
            }
            if (open_ && --open_ == 0)
            {
                stats_.finished = true;
                stats_.wallNs   = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startedAt_).count());
            }
        }
        done_.notify_all();
    }
}

void NativePipelinePrecache::Boost(std::size_t worker, bool raise)
{
#if defined(_WIN32)
    if (worker < threads_.size())
        SetPriority(threads_[worker], raise ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
#else
    (void)worker;
    (void)raise;
#endif
}

void NativePipelinePrecache::Stop()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    done_.notify_all();
    for (auto& thread : threads_)
        if (thread.joinable())
            thread.join();
    std::lock_guard lock(mutex_);
    // Nothing that was never adopted has been seen by a GPU, so it is destroyed here.
    for (auto& item : items_)
        item.result = {};
    finished_.clear();
}

void NativePipelinePrecache::Drain(const std::function<bool(std::span<const std::uint8_t>, NativePlumePrecachedPipeline&)>& adopt)
{
    std::deque<std::size_t> ready;
    {
        std::lock_guard lock(mutex_);
        if (finished_.empty())
            return;
        ready.swap(finished_);
        for (const auto at : ready)
            items_[at].state = State::Closed;
    }
    std::uint64_t adopted = 0, duplicates = 0;
    for (const auto at : ready)
    {
        auto&                        item = items_[at];
        NativePlumePrecachedPipeline pipeline;
        {
            std::lock_guard lock(mutex_);
            pipeline = std::move(item.result);
        }
        const auto key = NativePipelineLookupKey(*item.vertex, item.pixel ? std::span<const std::uint8_t>(*item.pixel) : std::span<const std::uint8_t>{}, item.lookupState);
        if (adopt(key, pipeline))
            ++adopted;
        else
            ++duplicates;
    }
    std::lock_guard lock(mutex_);
    stats_.adopted += adopted;
    stats_.duplicates += duplicates;
}

bool NativePipelinePrecache::Take(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& out)
{
    const auto       digest = KeyDigest(key);
    std::unique_lock lock(mutex_);
    const auto       found = byKey_.find(digest);
    if (found == byKey_.end())
    {
        ++stats_.unknown;
        return false;
    }
    auto& item = items_[found->second];
    if (item.state == State::Queued)
    {
        item.state = State::Closed;
        ++stats_.taken;
        if (started_ && open_ && --open_ == 0)
        {
            stats_.finished = true;
            stats_.wallNs   = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startedAt_).count());
            done_.notify_all();
        }
        return false;
    }
    if (item.state == State::Building)
    {
        const auto begin = std::chrono::steady_clock::now();
        item.boosted     = true;
        Boost(static_cast<std::size_t>(item.worker), true);
        done_.wait(lock, [&]
                   {
                       return item.state != State::Building;
                   });
        ++stats_.waits;
        stats_.waitNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
    }
    if (item.state != State::Done || (!item.result.pipeline && !item.result.refusal))
        return false;
    out        = std::move(item.result);
    item.state = State::Closed;
    std::erase(finished_, found->second);
    ++stats_.adopted;
    return true;
}

void NativePipelinePrecache::Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t ns)
{
    if (!options_.record)
        return;
    std::span<const std::uint8_t> vertex, pixel, state;
    // Only a guest draw's key, whose runs are the description's own shader bytes, is recorded.
    if (!SplitNativePipelineLookupKey(key, vertex, pixel, state) || !std::ranges::equal(vertex, desc.vertexShader) || desc.noPixelStage != pixel.empty() ||
        (!desc.noPixelStage && !std::ranges::equal(pixel, desc.pixelShader)))
        return;
    NativePipelineKeyEntry entry;
    entry.depthOnly = desc.noPixelStage;
    entry.lookupState.assign(state.begin(), state.end());
    AppendNativePipelineDescState(entry.descState, desc);
    if (!index_.Identify(desc.vertexShader, entry.vertex))
        entry.vertexBytes.assign(vertex.begin(), vertex.end());
    if (!desc.noPixelStage && !index_.Identify(desc.pixelShader, entry.pixel))
        entry.pixelBytes.assign(pixel.begin(), pixel.end());
    if (!entry.vertexBytes.empty() || !entry.pixelBytes.empty())
        entry.inlineFormat = options_.shaderFormat;
    const auto      digest = KeyDigest(key);
    std::lock_guard lock(mutex_);
    if (byKey_.contains(digest))
        return;
    const auto identity = EntryIdentity(entry);
    if (recordedKeys_.contains(identity))
        return;
    entry.order = static_cast<std::uint32_t>(recorded_.size());
    recordedKeys_.insert(identity);
    recorded_.push_back(std::move(entry));
    ++stats_.recorded;
    REXLOG_INFO("Native pipeline precache: recorded key {:016X} ({} texture(s){}) built in {:.2f} ms", fnv1a64(key), desc.textureCount, desc.noPixelStage ? ", depth only" : "", double(ns) / 1e6);
}

void NativePipelinePrecache::Mismatched(std::span<const std::uint8_t> key)
{
    std::lock_guard lock(mutex_);
    ++stats_.mismatches;
    if (!mismatchLogged_)
    {
        mismatchLogged_ = true;
        REXLOG_WARN("Native pipeline precache: an adopted pipeline (key {:016X}) does not match its first draw's description; the stream thread built its own", fnv1a64(key));
    }
}

bool NativePipelinePrecache::WaitFinished(std::chrono::steady_clock::time_point deadline)
{
    std::unique_lock lock(mutex_);
    return done_.wait_until(lock, deadline, [&]
                            {
                                return stats_.finished || stopping_;
                            }) &&
           stats_.finished;
}

NativePipelinePrecacheStats NativePipelinePrecache::Stats() const
{
    std::lock_guard lock(mutex_);
    return stats_;
}

std::vector<NativePipelineKeyEntry> NativePipelinePrecache::RecordedEntries() const
{
    std::lock_guard lock(mutex_);
    return recorded_;
}

bool NativePipelinePrecache::SaveRecorded(const std::filesystem::path& file, std::string& error, std::chrono::milliseconds lockWait) const
{
    const NativePipelineKeyFileLock lock(file, lockWait);
    if (!lock.Held())
    {
        error = "another writer held " + PathText(file) + " too long";
        return false;
    }
    // An unreadable file may hold keys this save would drop; a damaged or foreign one is replaced.
    const auto current = LoadNativePipelineKeyFile(file, identity_);
    if (current.status == NativePipelineKeyFileLoad::Unreadable)
    {
        error = PathText(file) + " could not be read: " + current.detail;
        return false;
    }
    auto entries = MergeNativePipelineKeyEntries(current.entries, RecordedEntries());
    for (std::size_t at = 0; at < entries.size(); ++at)
        entries[at].order = static_cast<std::uint32_t>(at);
    return SaveNativePipelineKeyFile(file, identity_, entries, error);
}

bool NativePipelineBuildLog::Take(std::span<const std::uint8_t>, NativePlumePrecachedPipeline&)
{
    return false;
}

void NativePipelineBuildLog::Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t ns)
{
    Note note;
    note.key.assign(key.begin(), key.end());
    AppendNativePipelineDescState(note.descState, desc);
    note.ns = ns;
    notes_.push_back(std::move(note));
}

void NativePipelineBuildLog::Mismatched(std::span<const std::uint8_t>)
{
}

void NativePipelineBuildLog::Replay(NativePipelinePrecache& precache)
{
    for (const auto& note : notes_)
    {
        NativeGraphicsPipelineDesc    desc;
        std::span<const std::uint8_t> vertex, pixel, state;
        if (DecodeNativePipelineDescState(note.descState, desc) != NativePipelineDescStateCheck::Valid || !SplitNativePipelineLookupKey(note.key, vertex, pixel, state))
            continue;
        desc.vertexShader = vertex;
        desc.pixelShader  = pixel;
        precache.Built(note.key, desc, note.ns);
    }
    notes_.clear();
    notes_.shrink_to_fit();
}

} // namespace rerevved::gpu
