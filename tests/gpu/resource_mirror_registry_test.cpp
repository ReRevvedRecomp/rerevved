#include "gpu/guest_d3d/native_frame_assembler.h"
#include "gpu/guest_d3d/resource_mirror_hooks.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/scene_input_epoch.h"

#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{

using namespace rerevved::gpu::guest_d3d;

void put(std::span<std::uint8_t> bytes, std::size_t offset, std::uint32_t value)
{
    bytes[offset]     = std::uint8_t(value >> 24);
    bytes[offset + 1] = std::uint8_t(value >> 16);
    bytes[offset + 2] = std::uint8_t(value >> 8);
    bytes[offset + 3] = std::uint8_t(value);
}

// Guest memory whose every byte derives from its address and a write epoch.
struct Memory
{
    std::uint8_t epoch = 1;
    int          reads = 0;

    std::vector<std::uint8_t> bytes(std::uint32_t address, std::uint32_t size) const
    {
        std::vector<std::uint8_t> result(size);
        for (std::uint32_t i = 0; i < size; ++i)
            result[i] = std::uint8_t((address + i) * 7 + epoch * 31);
        return result;
    }

    GuestResourceMirrors::RangeRead reader()
    {
        return [this](std::uint32_t address, std::uint32_t size)
        {
            ++reads;
            return GuestBytes(bytes(address, size));
        };
    }
};

GuestResourceMirrors::Config watched()
{
    return { .watch = [](std::uint32_t, std::uint32_t)
             {
                 return true;
             } };
}

// The loading logo fetch: tiled k_8_8_8_8 1024x256, one level at 1BBBA000.
constexpr std::array<std::uint32_t, 6> kLogo{ 0x88004802, 0x1BBBA086, 0x001FE3FF, 0x00A80C14, 0x003F0003, 0x00000218 };
constexpr std::uint32_t                kLogoBytes = 1024 * 256 * 4;

constexpr std::uint32_t kVertexHeader = 0x40001000, kIndexHeader = 0x40002000, kTextureHeader = 0x40003000, kSurfaceHeader = 0x40004000;

GuestResourceRegistration vertexBuffer(std::uint32_t header = kVertexHeader, std::uint32_t address = 0x0A000000, std::uint32_t size = 256)
{
    GuestResourceRegistration registration;
    registration.kind      = GuestResourceKind::VertexBuffer;
    registration.header    = header;
    registration.words     = { address | 3, size << 2 };
    registration.ranges[0] = { address, size };
    return registration;
}

GuestResourceRegistration logoTexture()
{
    GuestResourceRegistration registration;
    registration.kind      = GuestResourceKind::Texture;
    registration.header    = kTextureHeader;
    registration.words     = kLogo;
    registration.ranges[0] = { 0x1BBBA000, kLogoBytes };
    return registration;
}

GuestResourceRead stream(std::uint32_t address = 0x0A000000, std::uint32_t size = 256)
{
    return { GuestResourceKind::VertexBuffer, address, size, 0, { address | 3, size << 2 } };
}

void describe()
{
    // A texture header holds the fetch words at +0x1C; this base is a CPU
    // alias at E0000000 and above, which SetTexture moves up a page.
    std::array<std::uint8_t, kGuestTextureHeaderBytes> texture{};
    for (std::size_t i = 0; i < kLogo.size(); ++i)
        put(texture, 0x1C + i * 4, kLogo[i]);
    put(texture, 0x20, 0xFBBB9086);
    GuestResourceRegistration registration;
    UNSCOPED_INFO("a texture header describes");
    CHECK(DescribeGuestResource(GuestResourceKind::Texture, kTextureHeader, texture, registration));
    UNSCOPED_INFO("the E0000000 alias adds 0x1000 as SetTexture does");
    CHECK(registration.words == kLogo);
    UNSCOPED_INFO("the texture range is its base level");
    CHECK((registration.ranges[0].address == 0x1BBBA000 && registration.ranges[0].size == kLogoBytes));
    UNSCOPED_INFO("a short texture header is refused");
    CHECK(!DescribeGuestResource(GuestResourceKind::Texture, kTextureHeader, std::span<const std::uint8_t>(texture).first(0x30), registration));

    std::array<std::uint8_t, kGuestBufferHeaderBytes> buffer{};
    put(buffer, 0x18, 0x8A000003);
    put(buffer, 0x1C, 64 << 2);
    UNSCOPED_INFO("a vertex buffer header describes");
    CHECK(DescribeGuestResource(GuestResourceKind::VertexBuffer, kVertexHeader, buffer, registration));
    UNSCOPED_INFO("a vertex buffer binds its physical fetch pair over 64 dwords");
    CHECK((registration.words[0] == 0x0A000003 && registration.words[1] == 256 && registration.ranges[0].address == 0x0A000000 && registration.ranges[0].size == 256));

    put(buffer, 0x00, 0x00000002);
    put(buffer, 0x18, 0x8B000000);
    put(buffer, 0x1C, 128);
    UNSCOPED_INFO("an index buffer header describes");
    CHECK(DescribeGuestResource(GuestResourceKind::IndexBuffer, kIndexHeader, buffer, registration));
    UNSCOPED_INFO("an index buffer keeps its object words and its physical range");
    CHECK((registration.words[0] == 0x8B000000 && registration.words[1] == 128 && registration.words[2] == 2 && registration.ranges[0].address == 0x0B000000 &&
           registration.ranges[0].size == 128));

    std::array<std::uint8_t, kGuestSurfaceHeaderBytes> surface{};
    UNSCOPED_INFO("a surface is not registered");
    CHECK(!DescribeGuestResource(GuestResourceKind::Surface, kSurfaceHeader, surface, registration));
}

void uploadThenHit()
{
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    const auto           serial = mirrors.Register(vertexBuffer());
    UNSCOPED_INFO("registration assigns a serial");
    CHECK((serial && mirrors.SerialOf(kVertexHeader) == serial && mirrors.Objects() == 1));
    const auto first = mirrors.Bind(stream(), memory.reader());
    UNSCOPED_INFO("the first bind uploads the whole range");
    CHECK((first && *first == memory.bytes(0x0A000000, 256) && memory.reads == 1));
    const auto second = mirrors.Bind(stream(), memory.reader());
    UNSCOPED_INFO("a clean bind shares the buffer without a read");
    CHECK((second && first && second->SharesBuffer(*first) && memory.reads == 1));
    UNSCOPED_INFO("the registry holds the captured range");
    CHECK(mirrors.HeldBytes() == 256);

    // SetStreamSource with an offset moves the base and size by the same bytes.
    const auto offset = mirrors.Bind(stream(0x0A000040, 192), memory.reader());
    UNSCOPED_INFO("an offset stream is a sub-view");
    CHECK((offset && *offset == memory.bytes(0x0A000040, 192) && memory.reads == 1));
    const auto again = mirrors.Bind(stream(0x0A000040, 192), memory.reader());
    UNSCOPED_INFO("a repeated sub-view shares one copy");
    CHECK((again && offset && again->SharesBuffer(*offset)));

    auto counts = mirrors.TakeCounts();
    UNSCOPED_INFO("counts one upload and four hits");
    CHECK((counts.hits == 4 && counts.uploads == 1 && counts.uploadBytes == 256 && counts.fallbacks == 0));
    counts = mirrors.TakeCounts();
    UNSCOPED_INFO("TakeCounts resets");
    CHECK((!counts.hits && !counts.uploads));
}

// A read that returns a retained buffer, as the assembler's read mirror does:
// shareRead keeps it as the copy; its compare copies and checks the two.
void shareRead()
{
    Memory     memory;
    const auto retained = std::make_shared<std::vector<std::uint8_t>>(memory.bytes(0x0A000000, 256));
    int        reads    = 0;
    const auto reader   = [&](std::uint32_t, std::uint32_t)
    {
        ++reads;
        return GuestBytes::Shared(retained);
    };
    {
        auto config      = watched();
        config.shareRead = true;
        GuestResourceMirrors mirrors(config);
        mirrors.Register(vertexBuffer());
        const auto first = mirrors.Bind(stream(), reader);
        UNSCOPED_INFO("the registry keeps the read's buffer without copying it");
        CHECK((first && first->Buffer() == retained && *first == memory.bytes(0x0A000000, 256)));
        const auto second = mirrors.Bind(stream(), reader);
        UNSCOPED_INFO("a clean bind serves the kept buffer without a read");
        CHECK((second && second->Buffer() == retained && reads == 1));
        const auto counts = mirrors.TakeCounts();
        CHECK((counts.sharedReads == 1 && counts.uploads == 1 && counts.hits == 2 && !counts.shareVerified));
        UNSCOPED_INFO("an owned read is kept as before");
        GuestResourceMirrors owned(config);
        owned.Register(vertexBuffer());
        CHECK((owned.Bind(stream(), memory.reader()) && owned.TakeCounts().sharedReads == 0));
    }
    {
        auto config            = watched();
        config.shareReadVerify = 1;
        GuestResourceMirrors mirrors(config);
        mirrors.Register(vertexBuffer());
        const auto first = mirrors.Bind(stream(), reader);
        UNSCOPED_INFO("the compare serves a copy of its own");
        CHECK((first && first->IsShared() && first->Buffer() != retained && *first == memory.bytes(0x0A000000, 256)));
        CHECK(mirrors.Bind(stream(), reader));
        auto counts = mirrors.TakeCounts();
        UNSCOPED_INFO("a hit compares the held buffer with the copy");
        CHECK((counts.sharedReads == 0 && counts.shareVerified == 1 && counts.shareMismatches == 0));
        // A writer the rule does not allow: the compare reports it.
        (*retained)[7] ^= 0xFF;
        CHECK(mirrors.Bind(stream(), reader));
        counts = mirrors.TakeCounts();
        CHECK((counts.shareVerified == 1 && counts.shareMismatches == 1));
        UNSCOPED_INFO("the counters print when nonzero");
        CHECK(FormatGuestResourceMirrorCounts(GuestResourceMirrorCounts{ .sharedReads = 2, .shareVerified = 3, .shareMismatches = 1 }).find("mirror_shared_reads=2 mirror_share_verified=3 mirror_share_mismatches=1") != std::string::npos);
        CHECK(FormatGuestResourceMirrorCounts({}).find("mirror_share") == std::string::npos);
    }
}

// The compare samples each copy at its own Nth bind, and a copy a draw still
// holds after the registry drops it is compared once more at its last release.
// The counters outlive the registry and read without it.
void shareVerifyPairs()
{
    Memory     memory;
    const auto retained = std::make_shared<std::vector<std::uint8_t>>(memory.bytes(0x0A000000, 256));
    const auto shared   = [&](std::uint32_t, std::uint32_t)
    {
        return GuestBytes::Shared(retained);
    };
    auto config            = watched();
    config.shareReadVerify = 2;
    auto       mirrors     = std::make_unique<GuestResourceMirrors>(config);
    const auto counters    = mirrors->ShareVerifyCounters();
    REQUIRE(counters);
    mirrors->Register(vertexBuffer());
    mirrors->Register(vertexBuffer(kVertexHeader + 0x100, 0x0B000000, 256));
    auto held = mirrors->Bind(stream(), shared);
    REQUIRE((held && mirrors->Bind(stream(0x0B000000, 256), memory.reader())));
    UNSCOPED_INFO("a read without a retained buffer is counted as skipped");
    REQUIRE((counters->Snapshot().skipped == 1 && counters->Snapshot().open == 1));
    mirrors->TakeCounts();
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(mirrors->Bind(stream(0x0B000000, 256), memory.reader()));
        REQUIRE(mirrors->Bind(stream(), shared));
    }
    UNSCOPED_INFO("binds of an unpaired copy do not use up a paired copy's samples");
    REQUIRE(mirrors->TakeCounts().shareVerified == 1);

    // A dropped copy a draw still holds: its pair lives with it.
    mirrors->Written(0x0A000000, 0x0A000100);
    REQUIRE(mirrors->Bind(stream(), shared));
    UNSCOPED_INFO("the drop compares, and both copies are still open");
    REQUIRE((mirrors->TakeCounts().shareVerified == 1 && counters->Snapshot().open == 2));
    // A writer the rule does not allow, while the draw still holds the old copy.
    (*retained)[3] ^= 0xFF;
    const auto before = counters->Snapshot();
    held.reset();
    const auto after = counters->Snapshot();
    UNSCOPED_INFO("the last release compares the dropped copy and finds the change");
    REQUIRE((after.compared == before.compared + 1 && after.mismatched == before.mismatched + 1 && after.open == 1));
    mirrors.reset();
    const auto closed = counters->Snapshot();
    UNSCOPED_INFO("the registry's own copy is compared at its release, and the counters read after the registry is gone");
    REQUIRE((closed.compared == after.compared + 1 && closed.mismatched == after.mismatched + 1 && closed.open == 0 && closed.skipped == 1));
}

// The same through the assembler's read mirror: a refresh while the registry
// holds a buffer, the compare's drop and close checks, and buffers that
// outlive the assembler and the registry.
void shareReadThroughAssembler()
{
    constexpr std::uint32_t   kBase = 0x0A000000, kSize = 256;
    std::vector<std::uint8_t> guest(8 * kSize);
    const auto                write = [&](std::uint32_t index, std::uint8_t value)
    {
        std::fill_n(guest.begin() + index * kSize, kSize, value);
    };
    for (std::uint32_t i = 0; i < 8; ++i)
        write(i, std::uint8_t(i + 1));
    const auto region = [&](std::uint32_t index)
    {
        return std::vector<std::uint8_t>(guest.begin() + index * kSize, guest.begin() + (index + 1) * kSize);
    };
    NativeFrameAssemblerConfig config;
    config.mirroredReadMinBytes = kSize;
    auto       assembler        = std::make_unique<NativeFrameAssembler>(config);
    const auto read             = [&](std::uint32_t address, std::uint32_t size)
    {
        GuestBytes  bytes;
        std::string error;
        REQUIRE(assembler->ReadResolved(address, size, [&]
                                        {
                                            return std::span<const std::uint8_t>(guest).subspan(address - kBase, size);
                                        },
                                        bytes,
                                        error));
        return bytes;
    };
    const auto retainedBytes = [&]
    {
        return assembler->ReadMirror().retainedBytes;
    };
    std::optional<GuestBytes> outlives;
    {
        auto mirrorsConfig      = watched();
        mirrorsConfig.shareRead = true;
        GuestResourceMirrors mirrors(mirrorsConfig);
        mirrors.Register(vertexBuffer(kVertexHeader, kBase, kSize));
        const auto first = mirrors.Bind(stream(kBase, kSize), read);
        UNSCOPED_INFO("the registry keeps the read mirror's buffer");
        REQUIRE((first && first->IsShared() && *first == region(0) && mirrors.TakeCounts().sharedReads == 1 && retainedBytes() == kSize));

        // A guest write the registry hears of: the read mirror cannot rewrite
        // a buffer the registry and a draw hold, so it reads into a new one.
        write(0, 0x40);
        mirrors.Written(kBase, kBase + kSize);
        const auto second = mirrors.Bind(stream(kBase, kSize), read);
        UNSCOPED_INFO("a refresh while held leaves the held buffer as it was");
        REQUIRE((second && *second == region(0) && !second->SharesBuffer(*first) && *first == std::vector<std::uint8_t>(kSize, 1)));

        // Another reader of the range after a write the registry has not
        // heard of yet: the buffer the registry keeps still does not change.
        write(0, 0x41);
        const auto other = read(kBase, kSize);
        const auto kept  = mirrors.Bind(stream(kBase, kSize), read);
        UNSCOPED_INFO("a read by someone else does not rewrite the kept buffer");
        REQUIRE((kept && kept->SharesBuffer(*second) && *kept == std::vector<std::uint8_t>(kSize, 0x40) && other == region(0)));

        // Four more ranges: the read mirror keeps them all, whatever the bytes held so far.
        for (std::uint32_t i = 1; i < 5; ++i)
            mirrors.Register(vertexBuffer(kVertexHeader + 0x100 * i, kBase + i * kSize, kSize));
        mirrors.TakeCounts();
        std::vector<GuestBytes> bound;
        for (std::uint32_t i = 1; i < 5; ++i)
        {
            const auto bytes = mirrors.Bind(stream(kBase + i * kSize, kSize), read);
            REQUIRE((bytes && *bytes == region(i)));
            bound.push_back(*bytes);
        }
        const auto counts = mirrors.TakeCounts();
        UNSCOPED_INFO("every read is shared, and the charge counts them all");
        REQUIRE((counts.uploads == 4 && counts.sharedReads == 4 && retainedBytes() >= 4 * kSize));
        UNSCOPED_INFO("a buffer the registry keeps still serves its bytes");
        for (std::uint32_t i = 1; i < 5; ++i)
        {
            const auto again = mirrors.Bind(stream(kBase + i * kSize, kSize), read);
            REQUIRE((again && again->SharesBuffer(bound[i - 1]) && *again == region(i)));
        }

        // Released objects go at the next drain; their charge goes with the
        // last holder, here the draws' bound bytes.
        const auto charged = retainedBytes();
        for (std::uint32_t i = 1; i < 5; ++i)
            mirrors.Released(kVertexHeader + 0x100 * i);
        mirrors.Register(vertexBuffer(kVertexHeader + 0x900, kBase + 7 * kSize, kSize));
        UNSCOPED_INFO("a buffer a draw still holds stays charged after release");
        REQUIRE(retainedBytes() == charged);
        bound.clear();
        UNSCOPED_INFO("the read mirror still keeps its buffers after the last holder's release");
        REQUIRE(retainedBytes() == charged);
        outlives = kept;
    }
    UNSCOPED_INFO("a buffer outlives the registry that kept it");
    REQUIRE(*outlives == std::vector<std::uint8_t>(kSize, 0x40));
    std::shared_ptr<GuestResourceMirrorShareVerify> verifyCounters;
    {
        auto mirrorsConfig            = watched();
        mirrorsConfig.shareReadVerify = 1;
        GuestResourceMirrors mirrors(mirrorsConfig);
        mirrors.Register(vertexBuffer(kVertexHeader, kBase + 5 * kSize, kSize));
        mirrors.Register(vertexBuffer(kVertexHeader + 0x100, kBase + 6 * kSize, kSize));
        const auto served = mirrors.Bind(stream(kBase + 5 * kSize, kSize), read);
        UNSCOPED_INFO("the compare serves its own copy");
        REQUIRE((served && *served == region(5) && mirrors.TakeCounts().sharedReads == 0));
        REQUIRE(mirrors.Bind(stream(kBase + 6 * kSize, kSize), read));
        write(5, 0x50);
        mirrors.Written(kBase + 5 * kSize, kBase + 6 * kSize);
        REQUIRE(mirrors.Bind(stream(kBase + 5 * kSize, kSize), read));
        UNSCOPED_INFO("a refresh compares the dropped copy with its held buffer");
        REQUIRE((mirrors.TakeCounts().shareVerified == 1 && mirrors.ShareVerifyCounters()->Snapshot().open == 3));
        verifyCounters = mirrors.ShareVerifyCounters();
    }
    const auto totals = verifyCounters->Snapshot();
    UNSCOPED_INFO("every copy, including one bound once and the served old copy, is compared at its last release");
    REQUIRE((totals.compared == 4 && totals.mismatched == 0 && totals.open == 0 && totals.skipped == 0));
    assembler.reset();
    UNSCOPED_INFO("a buffer outlives the assembler that made it");
    REQUIRE(*outlives == std::vector<std::uint8_t>(kSize, 0x40));
}

void recheck()
{
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    mirrors.Register(vertexBuffer());
    UNSCOPED_INFO("a stream that ends before its buffer falls back");
    CHECK(!mirrors.Bind(stream(0x0A000000, 128), memory.reader()));
    auto untyped = stream();
    untyped.words[0] &= ~3U;
    UNSCOPED_INFO("a fetch without the vertex type bits falls back");
    CHECK(!mirrors.Bind(untyped, memory.reader()));
    UNSCOPED_INFO("a read beyond the range falls back");
    CHECK(!mirrors.Bind(stream(0x0A000100, 16), memory.reader()));
    UNSCOPED_INFO("an unregistered range falls back");
    CHECK(!mirrors.Bind(stream(0x0C000000, 16), memory.reader()));
    UNSCOPED_INFO("fallbacks are counted and read nothing");
    CHECK((mirrors.TakeCounts().fallbacks == 4 && memory.reads == 0));

    mirrors.Register(logoTexture());
    GuestResourceRead read{ GuestResourceKind::Texture, 0x1BBBA000, kLogoBytes, 0, kLogo };
    const auto        bound = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("a texture binds by its fetch");
    CHECK((bound && memory.reads == 1));
    read.words[0] ^= 1U << 10; // clamp X
    read.words[5] ^= 0x1FFU;   // the mip word's sampler bits
    const auto sampled = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("sampler and clamp bits do not recheck");
    CHECK((sampled && bound && sampled->SharesBuffer(*bound)));
    read.words[0] ^= 1U << 22; // pitch
    UNSCOPED_INFO("another pitch falls back");
    CHECK(!mirrors.Bind(read, memory.reader()));
    const GuestResourceRead asStream{ GuestResourceKind::VertexBuffer, 0x1BBBA000, kLogoBytes, 0, { 0x1BBBA003, kLogoBytes << 2 } };
    UNSCOPED_INFO("a texture's storage does not bind as a stream");
    CHECK(!mirrors.Bind(asStream, memory.reader()));
}

// Hints reuse identical live reads; registration/release/changed reads retry.
void hints()
{
    Memory                memory;
    GuestResourceMirrors  mirrors(watched());
    const auto            first = mirrors.Register(vertexBuffer());
    GuestResourceBindHint hint;
    auto                  read = stream();
    read.hint                  = &hint;
    const auto plain           = mirrors.Bind(stream(), memory.reader());
    const auto hinted          = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("a hinted bind finds the object a plain bind does");
    CHECK((plain && hinted && hinted->SharesBuffer(*plain) && hint.found && hint.serial == first));
    const auto again = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("a reused hint binds the same copy");
    CHECK((again && again->SharesBuffer(*plain) && memory.reads == 1));

    // A newer object over the storage is a newer match.
    const auto second = mirrors.Register(vertexBuffer(kVertexHeader + 0x100));
    const auto newer  = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("a registration sends a hint back to the lookup");
    CHECK((newer && !newer->SharesBuffer(*plain) && hint.serial == second && memory.reads == 2));
    mirrors.Released(kVertexHeader + 0x100);
    const auto older = mirrors.Bind(read, memory.reader());
    UNSCOPED_INFO("a released object's hint finds the live one");
    CHECK((older && older->SharesBuffer(*plain) && hint.serial == first));

    // Another read through the same hint is looked up for itself.
    auto untyped = read;
    untyped.words[0] &= ~3U;
    UNSCOPED_INFO("a hint made for other words is not reused");
    CHECK((!mirrors.Bind(untyped, memory.reader()) && !hint.found));
    UNSCOPED_INFO("the hint is rewritten for the read it serves");
    CHECK((mirrors.Bind(read, memory.reader()) && hint.found && hint.serial == first));

    // A lookup that found nothing holds only until a registration.
    GuestResourceBindHint missing;
    auto                  elsewhere = stream(0x0C000000, 64);
    elsewhere.hint                  = &missing;
    UNSCOPED_INFO("an unregistered range falls back through its hint");
    CHECK((!mirrors.Bind(elsewhere, memory.reader()) && !missing.found));
    mirrors.Register(vertexBuffer(kVertexHeader + 0x200, 0x0C000000, 64));
    UNSCOPED_INFO("a registration lets an unfound hint bind");
    CHECK((mirrors.Bind(elsewhere, memory.reader()) && missing.found));

    // A replacement registry in the same generation, with an unrelated
    // object under the hint's serial, looks the read up for itself.
    GuestResourceBindHint carried;
    auto                  carriedRead = stream();
    carriedRead.hint                  = &carried;
    {
        GuestResourceMirrors replaced(watched());
        replaced.Register(vertexBuffer());
        UNSCOPED_INFO("the first registry's hint names its object");
        CHECK((replaced.Bind(carriedRead, memory.reader()) && carried.found && carried.serial == 1));
    }
    GuestResourceMirrors replacement(watched());
    replacement.Register(vertexBuffer(kVertexHeader, 0x0B000000, 64));
    const auto reads = memory.reads;
    UNSCOPED_INFO("another registry's hint is not reused");
    CHECK((!replacement.Bind(carriedRead, memory.reader()) && !carried.found && memory.reads == reads));
}

void dirtyRanges()
{
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    mirrors.Register(vertexBuffer());
    const auto first = mirrors.Bind(stream(), memory.reader());
    ++memory.epoch;
    mirrors.Written(0x0A0000F0, 0x0A000100);
    const auto written = mirrors.Bind(stream(), memory.reader());
    UNSCOPED_INFO("a write notice rereads the range");
    CHECK((written && *written == memory.bytes(0x0A000000, 256) && memory.reads == 2));
    UNSCOPED_INFO("a held bind keeps its bytes");
    CHECK((first && *first == Memory{}.bytes(0x0A000000, 256)));
    mirrors.Written(0x0A000100, 0x0A000200);
    mirrors.Written(0x09000000, 0x0A000000);
    UNSCOPED_INFO("writes beside the range leave it clean");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 2));

    ++memory.epoch;
    mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    UNSCOPED_INFO("a locked object is not captured");
    CHECK((!mirrors.Bind(stream(), memory.reader()) && memory.reads == 2));
    mirrors.Unlocked(kVertexHeader);
    const auto unlocked = mirrors.Bind(stream(), memory.reader());
    UNSCOPED_INFO("an unlock rereads the range");
    CHECK((unlocked && *unlocked == memory.bytes(0x0A000000, 256) && memory.reads == 3));
    mirrors.TakeCounts();
    const auto notice = GuestResourceMirrors::WriteNotice(&mirrors, 0x0A000000, 4, false);
    UNSCOPED_INFO("the write notice unwatches only its pages");
    CHECK((notice.first == 0x0A000000 && notice.second == 4));
    GuestResourceMirrors::WriteNotice(&mirrors, 0x0A000000, 4, false);
    UNSCOPED_INFO("a notice over a captured range counts once");
    CHECK(mirrors.TakeCounts().watchDirty == 1);
    UNSCOPED_INFO("the SDK write notice dirties the range");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 4));
    mirrors.Written(0x0A000000, 0x0A000004);
    UNSCOPED_INFO("host writes are not watch writes");
    CHECK(mirrors.TakeCounts().watchDirty == 0);
    mirrors.Unlocked(kVertexHeader);
    UNSCOPED_INFO("an unlock without a lock still dirties");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 5));

    // A write while the bind reads: the bind returns its bytes and keeps none.
    ++memory.epoch;
    mirrors.Written(0x0A000000, 0x0A000001);
    const GuestResourceMirrors::RangeRead racing = [&](std::uint32_t address, std::uint32_t size)
    {
        auto bytes = memory.reader()(address, size);
        mirrors.Written(address, std::uint64_t(address) + size);
        return bytes;
    };
    mirrors.TakeCounts();
    const auto raced = mirrors.Bind(stream(0x0A000040, 192), racing);
    UNSCOPED_INFO("a raced bind returns the bytes it read");
    CHECK((raced && *raced == memory.bytes(0x0A000040, 192) && !raced->IsShared()));
    auto counts = mirrors.TakeCounts();
    UNSCOPED_INFO("a raced bind is a fallback");
    CHECK((counts.fallbacks == 1 && counts.uploads == 0));
    UNSCOPED_INFO("the next bind uploads again");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 7 && mirrors.TakeCounts().uploads == 1));

    // Resolve destinations stay on the bytes path.
    mirrors.Written(0x0A000000, 0x0A000100, true);
    UNSCOPED_INFO("a resolved range is not mirrored");
    CHECK(!mirrors.Bind(stream(), memory.reader()));
    mirrors.Written(0x0A000000, 0x0A000100);
    UNSCOPED_INFO("a resolved range stays resolved");
    CHECK((!mirrors.Bind(stream(), memory.reader()) && memory.reads == 7));
    counts = mirrors.TakeCounts();
    UNSCOPED_INFO("resolved reads are counted apart from fallbacks");
    CHECK((counts.resolved == 2 && counts.fallbacks == 0));
}

void watchAndHeldBytes()
{
    Memory               memory;
    GuestResourceMirrors unwatched({});
    unwatched.Register(vertexBuffer());
    UNSCOPED_INFO("an unset watch falls back");
    CHECK((!unwatched.Bind(stream(), memory.reader()) && memory.reads == 0));
    GuestResourceMirrors refused({ .watch = [](std::uint32_t, std::uint32_t)
                                   {
                                       return false;
                                   } });
    refused.Register(vertexBuffer());
    UNSCOPED_INFO("a range the watch cannot cover falls back");
    CHECK((!refused.Bind(stream(), memory.reader()) && refused.TakeCounts().fallbacks == 1 && memory.reads == 0));

    // Counted bytes past the former 1 GiB do not turn a capture into a fallback.
    GuestResourceMirrors heavy(watched());
    heavy.SeamHeldBytes(std::size_t(1) << 30);
    heavy.Register(vertexBuffer());
    const auto kept = heavy.Bind(stream(0x0A000040, 192), memory.reader());
    UNSCOPED_INFO("a capture beside 1 GiB of counted bytes is kept");
    CHECK((kept && *kept == memory.bytes(0x0A000040, 192) && heavy.HeldBytes() > (std::size_t(1) << 30)));
    const auto counts = heavy.TakeCounts();
    UNSCOPED_INFO("and is an upload, not a fallback");
    CHECK((counts.fallbacks == 0 && counts.uploads == 1));

    GuestResourceMirrors truncated(watched());
    truncated.Register(vertexBuffer());
    const GuestResourceMirrors::RangeRead shortRead = [](std::uint32_t, std::uint32_t)
    {
        return GuestBytes(std::vector<std::uint8_t>(8));
    };
    UNSCOPED_INFO("a short read falls back");
    CHECK(!truncated.Bind(stream(), shortRead));
}

void retire()
{
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    const auto           first = mirrors.Register(vertexBuffer());
    const auto           held  = mirrors.Bind(stream(), memory.reader());
    mirrors.Released(kVertexHeader);
    UNSCOPED_INFO("a released object stops binding at once and has no serial");
    CHECK((first && mirrors.Objects() == 0 && mirrors.Entries() == 1 && !mirrors.SerialOf(kVertexHeader)));
    UNSCOPED_INFO("a released object falls back and drops its buffer");
    CHECK((!mirrors.Bind(stream(), memory.reader()) && mirrors.HeldBytes() == 0));
    UNSCOPED_INFO("the next bind erases the released entry");
    CHECK((mirrors.Entries() == 0 && !mirrors.SerialOf(kVertexHeader)));
    UNSCOPED_INFO("a frame's held bytes outlive the release");
    CHECK((held && *held == Memory{}.bytes(0x0A000000, 256)));

    // A new object over the released storage binds.
    const auto second = mirrors.Register(vertexBuffer(kVertexHeader + 0x100));
    UNSCOPED_INFO("a new object takes the released storage");
    CHECK((second > first && mirrors.Objects() == 1));
    UNSCOPED_INFO("the replacement binds");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 2));
    const auto third = mirrors.Register(vertexBuffer(kVertexHeader + 0x100, 0x0A000000, 128));
    UNSCOPED_INFO("a re-registered header replaces its object");
    CHECK((third > second && mirrors.SerialOf(kVertexHeader + 0x100) == third && mirrors.Objects() == 1 && mirrors.HeldBytes() == 0));

    // Live overlapping objects both stay until the device goes.
    mirrors.Register(vertexBuffer(kVertexHeader + 0x200, 0x0A000000, 128));
    UNSCOPED_INFO("live overlapping objects both stay");
    CHECK(mirrors.Objects() == 2);
    UNSCOPED_INFO("an overlapped range binds");
    CHECK(mirrors.Bind(stream(0x0A000000, 128), memory.reader()).has_value());
    mirrors.ReleasedAll();
    UNSCOPED_INFO("a device release releases and erases every object");
    CHECK((mirrors.Objects() == 0 && !mirrors.Bind(stream(0x0A000000, 128), memory.reader()) && mirrors.HeldBytes() == 0 && mirrors.Entries() == 0));
    mirrors.Released(0x12345678);
    mirrors.Locked(GuestResourceKind::Texture, 0x12345678);
    mirrors.Unlocked(0x12345678);

    // A free with its heap extent releases every object intersecting the
    // allocation, wherever it starts.
    GuestResourceMirrors sized(watched());
    sized.Register(vertexBuffer(kVertexHeader, 0x0D000000, 0x100));
    sized.Register(vertexBuffer(kVertexHeader + 0x100, 0x0D008000, 0x100));
    sized.Register(vertexBuffer(kVertexHeader + 0x200, 0x0CFFFF00, 0x200));
    sized.Register(vertexBuffer(kVertexHeader + 0x300, 0x0D010000, 0x100));
    sized.Register(vertexBuffer(kVertexHeader + 0x400, 0x0CFFFE00, 0x100));
    sized.Freed(0x0D000000, 0x10000);
    UNSCOPED_INFO("a sized free releases every object intersecting its allocation");
    CHECK((sized.Objects() == 2 && !sized.Bind(stream(0x0D008000, 0x100), memory.reader()) && !sized.Bind(stream(0x0D000000, 0x100), memory.reader()) &&
           sized.Bind(stream(0x0D010000, 0x100), memory.reader()) && sized.Bind(stream(0x0CFFFE00, 0x100), memory.reader())));
    UNSCOPED_INFO("a sized free is not counted as unsized");
    CHECK(sized.TakeCounts().freeUnsized == 0);

    // Without an extent, a freed backing releases the objects over it, by address.
    GuestResourceMirrors freed(watched());
    freed.Register(vertexBuffer(kVertexHeader, 0x0A000000, 256));
    freed.Register(vertexBuffer(kVertexHeader + 0x100, 0x0A000800, 256));
    freed.Register(vertexBuffer(kVertexHeader + 0x200, 0x0A001000, 256));
    freed.Register(vertexBuffer(kVertexHeader + 0x300, 0x09FFFF00, 0x200));
    freed.Freed(0x0A000000);
    UNSCOPED_INFO("an unsized free releases objects starting in its page or holding its address");
    CHECK((freed.Objects() == 1 && freed.Bind(stream(0x0A001000, 256), memory.reader()) && !freed.Bind(stream(0x0A000800, 256), memory.reader())));
    UNSCOPED_INFO("an unsized free is counted");
    CHECK(freed.TakeCounts().freeUnsized == 1);
    UNSCOPED_INFO("released entries are erased at the next bind");
    CHECK(freed.Entries() == 1);
    freed.Register(vertexBuffer(kVertexHeader + 0x400, 0x0A000000, 256));
    UNSCOPED_INFO("a reused backing binds its new object");
    CHECK((freed.Objects() == 2 && freed.Bind(stream(), memory.reader())));

    // The free names no size: the span runs to the end of the largest range
    // starting in the freed page, and every object starting in it goes.
    GuestResourceMirrors allocation(watched());
    allocation.Register(vertexBuffer(kVertexHeader, 0x0B000000, 0x10000));
    allocation.Register(vertexBuffer(kVertexHeader + 0x100, 0x0B008000, 0x100));
    allocation.Register(vertexBuffer(kVertexHeader + 0x200, 0x0B00FF00, 0x100));
    allocation.Register(vertexBuffer(kVertexHeader + 0x300, 0x0B010000, 0x100));
    allocation.Freed(0x0B000000);
    UNSCOPED_INFO("a free releases objects inside the largest range at its base");
    CHECK((allocation.Objects() == 1 && allocation.Bind(stream(0x0B010000, 0x100), memory.reader()) && !allocation.Bind(stream(0x0B008000, 0x100), memory.reader())));
}

void pendingLocks()
{
    // A lock before the first registration carries over to it.
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    mirrors.Register(vertexBuffer(), true);
    UNSCOPED_INFO("a lock opened before registration keeps the object uncaptured");
    CHECK((!mirrors.Bind(stream(), memory.reader()) && memory.reads == 0));
    mirrors.Unlocked(kVertexHeader);
    UNSCOPED_INFO("its unlock lets the next bind capture");
    CHECK((mirrors.Bind(stream(), memory.reader()) && memory.reads == 1));

    // A lock closed before registration leaves nothing open.
    mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader + 0x100);
    mirrors.Unlocked(kVertexHeader + 0x100);
    mirrors.Register(vertexBuffer(kVertexHeader + 0x100, 0x0C000000, 256));
    UNSCOPED_INFO("a closed pending lock leaves the object bindable");
    CHECK((mirrors.Bind(stream(0x0C000000, 256), memory.reader()) && memory.reads == 2));

    // A lock after a release goes to the pending set, and its unlock closes
    // it there: the re-registered object binds.
    GuestResourceMirrors released(watched());
    Memory               fresh;
    released.Register(vertexBuffer());
    released.Released(kVertexHeader);
    released.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    released.Unlocked(kVertexHeader);
    released.Register(vertexBuffer());
    released.TakeCounts();
    UNSCOPED_INFO("an unlock after a release closes the pending lock");
    CHECK((released.Bind(stream(), fresh.reader()) && released.Bind(stream(), fresh.reader()) && fresh.reads == 1));
    UNSCOPED_INFO("the re-registered object binds without fallback");
    CHECK(released.TakeCounts().fallbacks == 0);

    // A lock open on an object when it is released moves to the pending set,
    // and its unlock closes it there.
    released.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    released.Released(kVertexHeader);
    released.Unlocked(kVertexHeader);
    released.Register(vertexBuffer());
    released.TakeCounts();
    UNSCOPED_INFO("a released object's closed lock leaves its successor bindable");
    CHECK((released.Bind(stream(), fresh.reader()) && fresh.reads == 2 && released.TakeCounts().fallbacks == 0));

    // A lock still open at a release carries to the successor: the
    // predecessor's late unlock closes it, not the successor's own lock.
    GuestResourceMirrors late(watched());
    Memory               lateMemory;
    late.Register(vertexBuffer());
    late.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    late.Released(kVertexHeader);
    late.Register(vertexBuffer());
    late.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    late.Unlocked(kVertexHeader);
    late.TakeCounts();
    UNSCOPED_INFO("a successor stays locked while the guest holds the other lock");
    CHECK((!late.Bind(stream(), lateMemory.reader()) && lateMemory.reads == 0 && late.TakeCounts().fallbacks == 1));
    late.Unlocked(kVertexHeader);
    UNSCOPED_INFO("the last unlock lets the successor capture and hit");
    CHECK((late.Bind(stream(), lateMemory.reader()) && late.Bind(stream(), lateMemory.reader()) && lateMemory.reads == 1 && late.TakeCounts().fallbacks == 0));

    // A free over a released object's storage ends the locks it still held:
    // an unrelated object reusing its header binds.
    GuestResourceMirrors reused(watched());
    Memory               reusedMemory;
    reused.Register(vertexBuffer());
    reused.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    reused.Released(kVertexHeader);
    reused.Locked(GuestResourceKind::VertexBuffer, kVertexHeader + 0x100);
    reused.Freed(0x0A000000, 0x1000);
    reused.Register(vertexBuffer(kVertexHeader, 0x0E000000, 256));
    reused.Register(vertexBuffer(kVertexHeader + 0x100, 0x0E001000, 256));
    reused.TakeCounts();
    UNSCOPED_INFO("a free ends the locks its released object held");
    CHECK((reused.Bind(stream(0x0E000000, 256), reusedMemory.reader()) && reused.TakeCounts().fallbacks == 0));
    UNSCOPED_INFO("a free keeps locks opened before any registration");
    CHECK(!reused.Bind(stream(0x0E001000, 256), reusedMemory.reader()));

    // An unlock of a pending header closes the inherited lock first, so a
    // free leaves the newer lock open on the successor.
    GuestResourceMirrors mixed(watched());
    Memory               mixedMemory;
    mixed.Register(vertexBuffer());
    mixed.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    mixed.Released(kVertexHeader);
    mixed.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    mixed.Unlocked(kVertexHeader);
    mixed.Freed(0x0A000000, 0x1000);
    mixed.Register(vertexBuffer());
    UNSCOPED_INFO("a free keeps a pending lock not known to be inherited");
    CHECK((!mixed.Bind(stream(), mixedMemory.reader()) && mixedMemory.reads == 0));
    mixed.Unlocked(kVertexHeader);
    UNSCOPED_INFO("the last unlock lets the successor capture");
    CHECK((mixed.Bind(stream(), mixedMemory.reader()) && mixedMemory.reads == 1));

    // A re-registration during an open lock keeps it open.
    mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
    mirrors.Register(vertexBuffer(), true);
    UNSCOPED_INFO("a replaced object's open lock carries over");
    CHECK(!mirrors.Bind(stream(), memory.reader()));
    mirrors.Unlocked(kVertexHeader);
    UNSCOPED_INFO("and closes at its unlock");
    CHECK(mirrors.Bind(stream(), memory.reader()).has_value());
}

void views()
{
    // Sub-range copies count against the held total; an object keeps eight.
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    mirrors.Register(vertexBuffer(kVertexHeader, 0x0A000000, 4096));
    std::size_t expected = 4096;
    for (std::uint32_t i = 0; i < 10; ++i)
    {
        const auto bound = mirrors.Bind(stream(0x0A000000 + 16 * i, 4096 - 16 * i), memory.reader());
        UNSCOPED_INFO("an offset stream binds its bytes");
        CHECK((bound && *bound == memory.bytes(0x0A000000 + 16 * i, 4096 - 16 * i)));
        if (i >= 2)
            expected += 4096 - 16 * i;
    }
    UNSCOPED_INFO("the eight newest views are held with the range");
    CHECK((memory.reads == 1 && mirrors.HeldBytes() == expected));
    auto counts = mirrors.TakeCounts();
    UNSCOPED_INFO("the oldest view is evicted past the cap");
    CHECK((counts.viewEvictions == 1 && counts.hits == 10));
    const auto again = mirrors.Bind(stream(0x0A000000 + 16 * 9, 4096 - 16 * 9), memory.reader());
    const auto same  = mirrors.Bind(stream(0x0A000000 + 16 * 9, 4096 - 16 * 9), memory.reader());
    UNSCOPED_INFO("a held view is shared");
    CHECK((again && same && again->SharesBuffer(*same)));

    // A view is kept beside any count of held bytes: only the view count limits it.
    GuestResourceMirrors heavy(watched());
    heavy.SeamHeldBytes(std::size_t(1) << 30);
    heavy.Register(vertexBuffer(kVertexHeader, 0x0A000000, 4096));
    const auto offset = heavy.Bind(stream(0x0A000010, 4096 - 16), memory.reader());
    const auto total  = heavy.HeldBytes();
    UNSCOPED_INFO("a view beside 1 GiB of counted bytes is kept");
    CHECK((offset && *offset == memory.bytes(0x0A000010, 4096 - 16) && total == (std::size_t(1) << 30) + 4096 + 4096 - 16));
    counts = heavy.TakeCounts();
    UNSCOPED_INFO("and is no eviction");
    CHECK((counts.viewEvictions == 0 && counts.hits == 1 && counts.fallbacks == 0));
}

void bindsAndLocks()
{
    Memory                    memory;
    GuestResourceMirrors      mirrors(watched());
    GuestResourceRegistration index;
    index.kind      = GuestResourceKind::IndexBuffer;
    index.header    = kIndexHeader;
    index.words     = { 0x8B000000, 128, 2 };
    index.ranges[0] = { 0x0B000000, 128 };
    mirrors.Register(index);
    GuestResourceRead draw{ GuestResourceKind::IndexBuffer, 0x0B000010, 32, kIndexHeader, { 0x8B000000, 128 } };
    const auto        indices = mirrors.Bind(draw, memory.reader());
    UNSCOPED_INFO("an index range binds by its object");
    CHECK((indices && *indices == memory.bytes(0x0B000010, 32)));
    draw.words[1] = 64;
    UNSCOPED_INFO("an object whose words changed falls back");
    CHECK(!mirrors.Bind(draw, memory.reader()));
    draw.words[1] = 128;
    draw.header   = kIndexHeader + 4;
    UNSCOPED_INFO("an unregistered object falls back");
    CHECK(!mirrors.Bind(draw, memory.reader()));

    // A bind hook registers a header only when it does not hold its words.
    UNSCOPED_INFO("the registry holds a registered object");
    CHECK(mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, { 0x8B000000, 128, 2 }));
    UNSCOPED_INFO("other words or another kind are not held");
    CHECK((!mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, { 0x8B000000, 64, 2 }) &&
           !mirrors.Holds(GuestResourceKind::VertexBuffer, kIndexHeader, { 0x8B000000, 128, 2 })));
    auto sampled = kLogo;
    sampled[0] ^= 1U << 10;
    mirrors.Register(logoTexture(), true);
    UNSCOPED_INFO("a texture is held by its storage words");
    CHECK((mirrors.Holds(GuestResourceKind::Texture, kTextureHeader, sampled) && mirrors.TakeCounts().bindRegistrations == 1));

    // A repeated answer follows registry changes.
    const std::array<std::uint32_t, 6> indexWords{ 0x8B000000, 128, 2 };
    UNSCOPED_INFO("a repeated Holds answer is stable");
    CHECK((mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, indexWords) && mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, indexWords)));
    mirrors.Released(kIndexHeader);
    UNSCOPED_INFO("a release ends a cached true answer");
    CHECK(!mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, indexWords));
    mirrors.Register(index);
    UNSCOPED_INFO("a registration ends a cached false answer");
    CHECK(mirrors.Holds(GuestResourceKind::IndexBuffer, kIndexHeader, indexWords));

    // A level lock names its texture; locks are counted by the locked kind.
    const GuestResourceRead read{ GuestResourceKind::Texture, 0x1BBBA000, kLogoBytes, 0, kLogo };
    mirrors.Bind(read, memory.reader());
    const auto reads = memory.reads;
    mirrors.Locked(GuestResourceKind::Surface, kTextureHeader);
    UNSCOPED_INFO("a texture with an open level lock falls back");
    CHECK(!mirrors.Bind(read, memory.reader()));
    mirrors.Unlocked(kTextureHeader);
    UNSCOPED_INFO("the unlock core dirties the texture");
    CHECK((mirrors.Bind(read, memory.reader()) && memory.reads == reads + 1));
    const GuestResourceRead indexRead{ GuestResourceKind::IndexBuffer, 0x0B000010, 32, kIndexHeader, { 0x8B000000, 128 } };
    mirrors.Locked(GuestResourceKind::IndexBuffer, kIndexHeader);
    mirrors.Locked(GuestResourceKind::IndexBuffer, kIndexHeader);
    mirrors.Unlocked(kIndexHeader);
    UNSCOPED_INFO("nested locks stay open");
    CHECK(!mirrors.Bind(indexRead, memory.reader()));
    mirrors.Unlocked(kIndexHeader);
    UNSCOPED_INFO("the last unlock closes them");
    CHECK(mirrors.Bind(indexRead, memory.reader()).has_value());
    const auto counts = mirrors.TakeCounts();
    UNSCOPED_INFO("locks are counted by kind");
    CHECK((counts.locks[std::size_t(GuestResourceKind::Surface)] == 1 && counts.locks[std::size_t(GuestResourceKind::IndexBuffer)] == 2 &&
           counts.locks[std::size_t(GuestResourceKind::Texture)] == 0));

    std::array<std::uint8_t, kGuestBufferHeaderBytes> buffer{};
    put(buffer, 0x18, 0x8A000003);
    put(buffer, 0x1C, 0x10000002 | 256);
    std::array<std::uint32_t, 6> words{};
    UNSCOPED_INFO("a vertex buffer header gives its fetch pair");
    CHECK((GuestResourceWords(GuestResourceKind::VertexBuffer, buffer, words) && words[0] == 0x0A000003 && words[1] == (0x10000002U | 256)));
    GuestResourceRegistration registration;
    UNSCOPED_INFO("the size word flag bits are not length");
    CHECK((DescribeGuestResource(GuestResourceKind::VertexBuffer, kVertexHeader, buffer, registration) && registration.ranges[0].size == 256));
}

// Newest live covering object wins; a locked intended object falls back.
void manyObjects()
{
    constexpr std::uint32_t kCount = 600, kBase = 0x0A000000, kStride = 0x2000, kBytes = 0x400, kHeaderBase = 0x50000000;
    const auto              header = [](std::uint32_t i)
    {
        return kHeaderBase + i * 0x40;
    };
    const auto address = [](std::uint32_t i)
    {
        return kBase + i * kStride;
    };
    Memory               memory;
    GuestResourceMirrors mirrors(watched());
    for (std::uint32_t i = 0; i < kCount; ++i)
        mirrors.Register(vertexBuffer(header(i), address(i), kBytes));
    // One large range, so a lookup has many objects to rule out below it.
    mirrors.Register(vertexBuffer(0x5FFF0000, kBase, kCount * kStride));

    for (int round = 0; round < 2; ++round)
        for (std::uint32_t i = 0; i < kCount; i += 7)
        {
            const auto bound = mirrors.Bind(stream(address(i), kBytes), memory.reader());
            UNSCOPED_INFO("a bind among many objects serves its own range");
            CHECK((bound && *bound == memory.bytes(address(i), kBytes)));
        }
    auto       counts = mirrors.TakeCounts();
    const auto binds  = (kCount + 6) / 7;
    UNSCOPED_INFO("repeated binds share the first capture");
    CHECK((counts.hits == 2 * binds && counts.uploads == binds && counts.fallbacks == 0));

    // A newer object over the same range wins; locking it shows the choice.
    constexpr std::uint32_t kTarget = 301, kNewer = 0x50010000, kNewest = 0x50010040;
    mirrors.Register(vertexBuffer(kNewer, address(kTarget), kBytes));
    mirrors.Locked(GuestResourceKind::VertexBuffer, kNewer);
    UNSCOPED_INFO("a newer registration is chosen over the cached older object");
    CHECK(!mirrors.Bind(stream(address(kTarget), kBytes), memory.reader()));
    mirrors.Locked(GuestResourceKind::VertexBuffer, header(kTarget));
    mirrors.Unlocked(kNewer);
    UNSCOPED_INFO("an unlocked newer object serves the bind while the older one is locked");
    CHECK((mirrors.Bind(stream(address(kTarget), kBytes), memory.reader()) && mirrors.TakeCounts().fallbacks == 1));
    mirrors.Unlocked(header(kTarget));

    // Releasing the newer object returns the bind to the older one.
    mirrors.Released(kNewer);
    mirrors.Locked(GuestResourceKind::VertexBuffer, header(kTarget));
    UNSCOPED_INFO("a released object stops binding at once and the older object answers");
    CHECK(!mirrors.Bind(stream(address(kTarget), kBytes), memory.reader()));
    mirrors.Unlocked(header(kTarget));

    // Three registrations over one range: the newest is chosen, and once it is
    // released the oldest live one answers again.
    mirrors.Register(vertexBuffer(kNewest, address(kTarget), kBytes));
    mirrors.Locked(GuestResourceKind::VertexBuffer, kNewest);
    UNSCOPED_INFO("the newest of several registrations over a range is chosen");
    CHECK(!mirrors.Bind(stream(address(kTarget), kBytes), memory.reader()));
    mirrors.Released(kNewest);
    mirrors.Unlocked(kNewest);
    UNSCOPED_INFO("the older live object answers once the newest is released");
    CHECK(bool(mirrors.Bind(stream(address(kTarget), kBytes), memory.reader())));

    // The large range is a stream of its own.
    const auto whole = mirrors.Bind(stream(kBase, kCount * kStride), memory.reader());
    UNSCOPED_INFO("the large range binds as itself");
    CHECK((whole && whole->size() == kCount * kStride));

    // A free over the target's storage releases it and the large range with
    // it; cached answers for both stop binding.
    mirrors.Freed(address(kTarget), kBytes);
    UNSCOPED_INFO("a freed object no longer binds from a cached answer");
    CHECK(!mirrors.Bind(stream(address(kTarget), kBytes), memory.reader()));
    UNSCOPED_INFO("a freed large range no longer binds from a cached answer");
    CHECK(!mirrors.Bind(stream(kBase, kCount * kStride), memory.reader()));
    mirrors.TakeCounts();

    // Index buffers go by their object header among many.
    for (std::uint32_t i = 0; i < kCount; ++i)
    {
        GuestResourceRegistration index;
        index.kind      = GuestResourceKind::IndexBuffer;
        index.header    = 0x60000000 + i * 0x40;
        index.words     = { 0x8C000000 + i * 0x100, 0x80, 0 };
        index.ranges[0] = { GuestPhysicalAddress(index.words[0]), 0x80 };
        mirrors.Register(index);
    }
    for (std::uint32_t i = 0; i < kCount; i += 11)
    {
        const auto physical = GuestPhysicalAddress(0x8C000000 + i * 0x100);
        const auto bound    = mirrors.Bind({ GuestResourceKind::IndexBuffer, physical, 0x80, 0x60000000 + i * 0x40, { 0x8C000000 + i * 0x100, 0x80 } }, memory.reader());
        UNSCOPED_INFO("an index buffer binds by its header");
        CHECK((bound && *bound == memory.bytes(physical, 0x80)));
        UNSCOPED_INFO("another object's header with these words falls back");
        CHECK(!mirrors.Bind({ GuestResourceKind::IndexBuffer, physical, 0x80, 0x60000000 + ((i + 1) % kCount) * 0x40, { 0x8C000000 + i * 0x100, 0x80 } }, memory.reader()));
    }
}

void formatAndPublish()
{
    GuestResourceMirrorCounts counts;
    counts.hits                                                = 12;
    counts.fallbacks                                           = 3;
    counts.uploads                                             = 2;
    counts.uploadBytes                                         = 1500000;
    counts.resolved                                            = 1;
    counts.watchDirty                                          = 4;
    counts.viewEvictions                                       = 6;
    counts.bindRegistrations                                   = 5;
    counts.freeUnsized                                         = 7;
    counts.locks[std::size_t(GuestResourceKind::VertexBuffer)] = 2;
    const auto fields                                          = FormatGuestResourceMirrorCounts(counts);
    UNSCOPED_INFO("the timing fields:" + fields);
    CHECK(fields == " mirror_hits=12 mirror_fallbacks=3 mirror_uploads=2 mirror_upload_mb=1.5 mirror_resolved=1 mirror_watch_dirty=4 mirror_bind_registrations=5 "
                    "mirror_view_evictions=6 mirror_free_unsized=7 mirror_locks_vertex_buffer=2");

    UNSCOPED_INFO("nothing is published by default");
    CHECK((!PublishedGuestResourceMirrors() && !guestResourceMirrorsEnabled.load()));
    auto mirrors = std::make_shared<GuestResourceMirrors>(watched());
    PublishGuestResourceMirrors(mirrors);
    UNSCOPED_INFO("a published registry enables the hooks");
    CHECK((guestResourceMirrorsEnabled.load() && PublishedGuestResourceMirrors() == mirrors));
    mirrors.reset();
    UNSCOPED_INFO("a destroyed registry disables the hooks");
    CHECK((!PublishedGuestResourceMirrors() && !guestResourceMirrorsEnabled.load()));
}

// The stamp a bind returns stays current only while nothing that can change the
// bind's bytes happens to its range.
struct StampedBind
{
    bool               served = false;
    GuestResourceStamp stamp;
};

StampedBind stamped(GuestResourceMirrors& mirrors, Memory& memory, std::uint32_t address = 0x0A000000, std::uint32_t size = 256)
{
    StampedBind result;
    auto        read = stream(address, size);
    read.stamp       = &result.stamp;
    result.served    = mirrors.Bind(read, memory.reader()).has_value();
    return result;
}

void stamps()
{
    const auto settled = [](GuestResourceMirrors& mirrors, Memory& memory)
    {
        const auto bound = stamped(mirrors, memory);
        UNSCOPED_INFO("a bind that a mirror serves carries a current stamp");
        CHECK((bound.served && bound.stamp.counter && bound.stamp.Current()));
        return bound;
    };
    const auto fresh = []
    {
        auto mirrors = std::make_unique<GuestResourceMirrors>(watched());
        mirrors->Register(vertexBuffer());
        return mirrors;
    };

    Memory memory;
    {
        auto       mirrors = fresh();
        const auto first   = settled(*mirrors, memory);
        const auto hit     = stamped(*mirrors, memory);
        UNSCOPED_INFO("a hit returns the same counter and value");
        CHECK((hit.stamp.counter == first.stamp.counter && hit.stamp.value == first.stamp.value));
        const auto sub = stamped(*mirrors, memory, 0x0A000040, 192);
        UNSCOPED_INFO("a sub-view shares its range's stamp");
        CHECK((sub.served && sub.stamp.counter == first.stamp.counter && sub.stamp.value == first.stamp.value));
        UNSCOPED_INFO("a bind that no mirror serves leaves the stamp empty");
        const auto missing = stamped(*mirrors, memory, 0x0C000000, 16);
        CHECK((!missing.served && !missing.stamp.counter && !missing.stamp.Current()));
    }

    // Each event that can change what a bind returns retires the stamp; a rebind
    // that a mirror serves carries a new current one.
    struct Event
    {
        const char*                                name;
        std::function<void(GuestResourceMirrors&)> apply;
        bool                                       serves;
    };

    const std::vector<Event> events{
        { "a write notice over the range", [](auto& mirrors)
          {
              mirrors.Written(0x0A0000F0, 0x0A000100);
          },
          true },
        { "a write over its first byte", [](auto& mirrors)
          {
              mirrors.Written(0x09FFFFFF, 0x0A000001);
          },
          true },
        { "a resolve over the range", [](auto& mirrors)
          {
              mirrors.Written(0x0A000000, 0x0A000100, true);
          },
          false },
        { "a lock", [](auto& mirrors)
          {
              mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
          },
          false },
        { "an unlock", [](auto& mirrors)
          {
              mirrors.Unlocked(kVertexHeader);
          },
          true },
        { "a guest write notice", [](auto& mirrors)
          {
              GuestResourceMirrors::WriteNotice(&mirrors, 0x0A000000, 4, false);
          },
          true },
        { "a release", [](auto& mirrors)
          {
              mirrors.Released(kVertexHeader);
          },
          false },
        { "a free over the range", [](auto& mirrors)
          {
              mirrors.Freed(0x0A000000, 256);
          },
          false },
        { "an unsized free", [](auto& mirrors)
          {
              mirrors.Freed(0x0A000000);
          },
          false },
        { "a device release", [](auto& mirrors)
          {
              mirrors.ReleasedAll();
          },
          false },
        { "a registration of the same header", [](auto& mirrors)
          {
              mirrors.Register(vertexBuffer());
          },
          true },
        { "a registration of another object over the range", [](auto& mirrors)
          {
              mirrors.Register(vertexBuffer(kVertexHeader + 0x100, 0x0A000080, 64));
          },
          true },
    };
    for (const auto& event : events)
    {
        auto       mirrors = fresh();
        const auto before  = settled(*mirrors, memory);
        // A neighbor the event does not touch.
        mirrors->Register(vertexBuffer(kVertexHeader + 0x200, 0x0B000000, 64));
        const auto neighbor = stamped(*mirrors, memory, 0x0B000000, 64);
        UNSCOPED_INFO(std::string("the stamp is current before ") + event.name);
        REQUIRE((before.stamp.Current() && neighbor.stamp.Current()));
        event.apply(*mirrors);
        UNSCOPED_INFO(std::string(event.name) + " retires the stamp");
        CHECK(!before.stamp.Current());
        const auto after = stamped(*mirrors, memory);
        UNSCOPED_INFO(std::string("the rebind after ") + event.name);
        CHECK(after.served == event.serves);
        if (event.serves)
            CHECK((after.stamp.counter && after.stamp.Current()));
        else
            CHECK(!after.stamp.counter);
        const bool touchesNeighbor = std::string_view(event.name) == "a device release";
        UNSCOPED_INFO(std::string("an untouched range keeps its stamp across ") + event.name);
        CHECK(neighbor.stamp.Current() == !touchesNeighbor);
    }

    // A range registered over the selected one while its bytes are read leaves
    // no current stamp on the bind: a later change to the new range could not
    // retire it.
    {
        auto               mirrors = fresh();
        GuestResourceStamp stamp;
        auto               read = stream();
        read.stamp              = &stamp;
        bool       registered   = false;
        const auto served       = mirrors->Bind(read, [&](std::uint32_t address, std::uint32_t size)
                                                {
                                              if (!registered)
                                              {
                                                  registered = true;
                                                  mirrors->Register(vertexBuffer(kVertexHeader + 0x100, 0x0A000000, 256));
                                              }
                                              return GuestBytes(memory.bytes(address, size));
                                                });
        UNSCOPED_INFO("an overlapping registration during the read leaves no current stamp");
        CHECK(registered);
        CHECK(!stamp.Current());
        UNSCOPED_INFO("the bytes still serve this bind");
        CHECK((served && served->size() == 256));
        const auto next = stamped(*mirrors, memory);
        UNSCOPED_INFO("the next bind selects afresh and stamps current");
        CHECK((next.served && next.stamp.Current()));
        mirrors->Locked(GuestResourceKind::VertexBuffer, kVertexHeader + 0x100);
        UNSCOPED_INFO("a change to the newer range retires the stamp the next bind took");
        CHECK(!next.stamp.Current());
    }

    // A write beside the range changes nothing.
    {
        auto       mirrors = fresh();
        const auto before  = settled(*mirrors, memory);
        mirrors->Written(0x0A000100, 0x0A000200);
        mirrors->Written(0x09000000, 0x0A000000);
        mirrors->Locked(GuestResourceKind::VertexBuffer, kVertexHeader + 0x500);
        mirrors->Unlocked(kVertexHeader + 0x500);
        UNSCOPED_INFO("writes and locks beside the range keep the stamp");
        CHECK(before.stamp.Current());
    }

    // The shader epoch advances on its own and is shared by every reader.
    const auto epoch = GuestShaderEpoch();
    AdvanceGuestShaderEpoch();
    UNSCOPED_INFO("the shader epoch advances");
    CHECK(GuestShaderEpoch() > epoch);
}

void shaderEpochHooks()
{
    static_assert(FindGuestResourceHook(0x826944D8) == GuestResourceHook::CreatePixelShader);
    static_assert(FindGuestResourceHook(0x826945E8) == GuestResourceHook::CreateVertexShader);
    static_assert(FindGuestResourceHook(0x82692FA8) == GuestResourceHook::CreateVertexDeclaration);
    PPCContext ctx{};
    for (const auto hook : { GuestResourceHook::CreatePixelShader, GuestResourceHook::CreateVertexShader, GuestResourceHook::CreateVertexDeclaration })
    {
        const auto epoch = GuestShaderEpoch();
        const auto input = SceneInputBumps(SceneInputSource::Shader);
        ObserveGuestResourceCall(hook, 0, 0, ctx);
        UNSCOPED_INFO("a shader or declaration create advances the epoch");
        CHECK(GuestShaderEpoch() > epoch);
        UNSCOPED_INFO("and the scene input epoch");
        CHECK(SceneInputBumps(SceneInputSource::Shader) > input);
    }

    auto mirrors = std::make_shared<GuestResourceMirrors>(watched());
    PublishGuestResourceMirrors(mirrors);
    mirrors->Register(vertexBuffer());
    ctx.r3.u32       = 0;
    const auto known = GuestShaderEpoch();
    ObserveGuestResourceCall(GuestResourceHook::ReleaseResource, kVertexHeader, 0, ctx);
    UNSCOPED_INFO("the last release of a header a mirror also names advances the epoch");
    CHECK(GuestShaderEpoch() > known);
    ObserveGuestResourceCall(GuestResourceHook::ReleaseResource, 0x40005000, 0, ctx);
    UNSCOPED_INFO("the last release of an object no mirror holds advances it");
    CHECK(GuestShaderEpoch() > known);
    const auto unknown = GuestShaderEpoch();
    ctx.r3.u32         = 1;
    ObserveGuestResourceCall(GuestResourceHook::ReleaseResource, 0x40005000, 0, ctx);
    UNSCOPED_INFO("a release that leaves a reference does not");
    CHECK(GuestShaderEpoch() == unknown);

    // A final release of a header the entry found to be the registered buffer leaves the epoch alone.
    const auto releaseOther = GuestShaderEpochAdvances(GuestShaderEpochCause::ReleaseOther);
    const auto skips        = GuestShaderEpochSkips();
    const auto kept         = GuestShaderEpoch();
    ctx.r3.u32              = 0;
    ObserveGuestResourceCall(GuestResourceHook::ReleaseResource, kVertexHeader, kGuestReleasedRegisteredBuffer, ctx);
    UNSCOPED_INFO("the last release of a registered buffer leaves the epoch and counts a skip");
    CHECK((GuestShaderEpoch() == kept && GuestShaderEpochSkips() == skips + 1 && GuestShaderEpochAdvances(GuestShaderEpochCause::ReleaseOther) == releaseOther));
    ObserveGuestResourceCall(GuestResourceHook::ReleaseResource, kVertexHeader, 0, ctx);
    UNSCOPED_INFO("the last release of any other object advances it, counted as a release");
    CHECK((GuestShaderEpoch() > kept && GuestShaderEpochAdvances(GuestShaderEpochCause::ReleaseOther) == releaseOther + 1 && GuestShaderEpochSkips() == skips + 1));
    mirrors.reset();

    // The entry takes a header for a registered buffer only when its bytes still are one: a shader
    // created at a freed buffer's header, or a buffer of other words, is not.
    {
        const auto registered = std::make_shared<GuestResourceMirrors>(watched());
        registered->Register(vertexBuffer(kVertexHeader, 0x0A000000, 64));
        std::array<std::uint8_t, kGuestBufferHeaderBytes> buffer{};
        put(buffer, 0x00, 1);
        put(buffer, 0x18, 0x8A000003);
        put(buffer, 0x1C, 64 << 2);
        UNSCOPED_INFO("the registered vertex buffer's header is held");
        CHECK(GuestRegisteredBufferBytes(*registered, kVertexHeader, buffer));
        UNSCOPED_INFO("another header is not");
        CHECK(!GuestRegisteredBufferBytes(*registered, kVertexHeader + 0x100, buffer));
        for (const std::uint32_t type : { 0U, 3U, 4U, 5U, 6U, 9U })
        {
            auto object = buffer;
            put(object, 0x00, type);
            UNSCOPED_INFO("an object of another common type at the header is not");
            CHECK(!GuestRegisteredBufferBytes(*registered, kVertexHeader, object));
        }
        auto index = buffer;
        put(index, 0x00, 2);
        UNSCOPED_INFO("an index buffer at a vertex buffer's header is not");
        CHECK(!GuestRegisteredBufferBytes(*registered, kVertexHeader, index));
        auto moved = buffer;
        put(moved, 0x18, 0x8B000003);
        UNSCOPED_INFO("a buffer of other fetch words is not");
        CHECK(!GuestRegisteredBufferBytes(*registered, kVertexHeader, moved));
        UNSCOPED_INFO("a short image is not");
        CHECK(!GuestRegisteredBufferBytes(*registered, kVertexHeader, std::span<const std::uint8_t>(buffer).first(8)));
    }
}

// Every change of a stamp, a registration or a release is counted as a scene input change
// (scene_input_epoch.h), and none moves the epoch word: the scene lane checks the stamps on every root. The
// device's publication of the registry does move it, as it changes the view the lane's queries are given.
void sceneInputEpochMoves()
{
    const auto moves = [](const char* what, SceneInputSource source, const auto& change)
    {
        const auto epoch = SceneInputEpoch();
        const auto bumps = SceneInputBumps(source);
        change();
        UNSCOPED_INFO(what);
        CHECK(SceneInputBumps(source) > bumps);
        CHECK((SceneInputEpoch() > epoch) == SceneInputMovesEpoch(source));
    };
    constexpr auto       kMirror = SceneInputSource::Mirror;
    GuestResourceMirrors mirrors(watched());
    moves("a registration", kMirror, [&]
          {
              mirrors.Register(vertexBuffer());
          });
    moves("a lock of the object", kMirror, [&]
          {
              mirrors.Locked(GuestResourceKind::VertexBuffer, kVertexHeader);
          });
    moves("an unlock of the object", kMirror, [&]
          {
              mirrors.Unlocked(kVertexHeader);
          });
    moves("a guest write over its range", kMirror, [&]
          {
              mirrors.Written(0x0A000000, 0x0A000100);
          });
    moves("the write notice over its range", kMirror, [&]
          {
              GuestResourceMirrors::WriteNotice(&mirrors, 0x0A000000, 0x100, true);
          });
    moves("a release of its header", kMirror, [&]
          {
              mirrors.Released(kVertexHeader);
          });
    moves("a registration after it", kMirror, [&]
          {
              mirrors.Register(vertexBuffer(kIndexHeader, 0x0B000000));
          });
    moves("a physical free over its range", kMirror, [&]
          {
              mirrors.Freed(0x0B000000, 256);
          });
    moves("a registration for the device release", kMirror, [&]
          {
              mirrors.Register(vertexBuffer(kTextureHeader, 0x0C000000));
          });
    moves("the device's release of every object", kMirror, [&]
          {
              mirrors.ReleasedAll();
          });
    moves("an object restored as a capture held it", kMirror, [&]
          {
              mirrors.Restore(vertexBuffer(kSurfaceHeader, 0x0D000000), 0, {}, {});
          });
    moves("a shader epoch advance", SceneInputSource::Shader, []
          {
              AdvanceGuestShaderEpoch();
          });
    const auto published = std::make_shared<GuestResourceMirrors>(watched());
    moves("a registry published", SceneInputSource::Device, [&]
          {
              PublishGuestResourceMirrors(published);
          });
    moves("a registry withdrawn", SceneInputSource::Device, []
          {
              PublishGuestResourceMirrors(nullptr);
          });
}

// Holds keeps its answers per header: a registration of one header leaves the cached answers of the others, yet
// every answer, cached or not, is the registry's own. A long mixed sequence of registrations, replacements,
// releases, frees and device releases over more headers than the cache or the counters have slots is checked
// against a model of the registered objects after every operation.
void holdsFollowsRegistry()
{
    struct Model
    {
        GuestResourceKind            kind = GuestResourceKind::VertexBuffer;
        std::array<std::uint32_t, 6> words{};
        std::uint32_t                address  = 0;
        bool                         released = false;
    };

    constexpr std::uint32_t kHeaders = 3000;
    const auto              header   = [](std::uint32_t i)
    {
        return 0x40000000U + i * 0x40;
    };
    const auto address = [](std::uint32_t i)
    {
        return 0x0A000000U + i * 0x400;
    };
    const auto make = [&](GuestResourceKind kind, std::uint32_t i, std::uint32_t size)
    {
        GuestResourceRegistration registration;
        registration.kind      = kind;
        registration.header    = header(i);
        registration.words     = kind == GuestResourceKind::VertexBuffer ? std::array<std::uint32_t, 6>{ address(i) | 3, size << 2 } : std::array<std::uint32_t, 6>{ address(i), size, 2 };
        registration.ranges[0] = { address(i), size };
        return registration;
    };

    GuestResourceMirrors                     mirrors(watched());
    std::unordered_map<std::uint32_t, Model> model;
    std::uint64_t                            state = 0x9E3779B97F4A7C15ULL;
    const auto                               next  = [&](std::uint32_t bound)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<std::uint32_t>((state >> 33) % bound);
    };
    const auto check = [&](std::uint32_t i, GuestResourceKind kind, std::uint32_t size)
    {
        const auto asked = make(kind, i, size);
        const auto found = model.find(i);
        const bool want  = found != model.end() && !found->second.released && found->second.kind == kind && found->second.words == asked.words;
        UNSCOPED_INFO("Holds answers as the registered objects say");
        REQUIRE(mirrors.Holds(kind, header(i), asked.words) == want);
        // Asked twice, the second answer comes from the thread's cache.
        REQUIRE(mirrors.Holds(kind, header(i), asked.words) == want);
    };
    std::size_t held = 0;
    for (std::size_t step = 0; step < 24000; ++step)
    {
        const auto i    = next(kHeaders);
        const auto kind = next(2) ? GuestResourceKind::VertexBuffer : GuestResourceKind::IndexBuffer;
        const auto size = next(2) ? 256U : 128U;
        switch (next(10))
        {
            case 0:
            case 1:
            case 2:
            case 3:
            case 4:
            {
                const auto registration = make(kind, i, size);
                mirrors.Register(registration, next(2) != 0);
                model[i] = { kind, registration.words, address(i), false };
                break;
            }
            case 5:
            case 6:
                mirrors.Released(header(i));
                if (const auto found = model.find(i); found != model.end())
                    found->second.released = true;
                break;
            case 7:
                mirrors.Freed(address(i), 256);
                if (const auto found = model.find(i); found != model.end())
                    found->second.released = true;
                break;
            case 8:
                if (next(40) == 0)
                {
                    mirrors.ReleasedAll();
                    for (auto& [_, object] : model)
                        object.released = true;
                }
                break;
            default:
            {
                const auto registration = make(kind, i, size);
                mirrors.Restore(registration, 0, {}, {});
                model[i] = { kind, registration.words, address(i), false };
                break;
            }
        }
        // The header just touched, a few others, and one never registered.
        check(i, kind, size);
        check(i, kind == GuestResourceKind::VertexBuffer ? GuestResourceKind::IndexBuffer : GuestResourceKind::VertexBuffer, size);
        for (int probe = 0; probe < 3; ++probe)
            check(next(kHeaders), next(2) ? GuestResourceKind::VertexBuffer : GuestResourceKind::IndexBuffer, next(2) ? 256U : 128U);
        const auto live = model.find(i);
        held += live != model.end() && !live->second.released;
    }
    UNSCOPED_INFO("the sequence held objects as well as releasing them");
    REQUIRE(held > 4000);
    // A registration of one header does not end the cached answer of another.
    GuestResourceMirrors keep(watched());
    const auto           first  = make(GuestResourceKind::VertexBuffer, 1, 256);
    const auto           second = make(GuestResourceKind::VertexBuffer, 2, 256);
    keep.Register(first);
    UNSCOPED_INFO("a first answer misses the cache and takes the mutex");
    REQUIRE((keep.Holds(first.kind, first.header, first.words) && keep.TakeCounts().holdMisses == 1));
    UNSCOPED_INFO("a repeated answer is cached");
    REQUIRE((keep.Holds(first.kind, first.header, first.words) && keep.TakeCounts().holdMisses == 0));
    keep.Register(second);
    UNSCOPED_INFO("registering another header leaves this one cached");
    REQUIRE((keep.Holds(first.kind, first.header, first.words) && keep.TakeCounts().holdMisses == 0));
    keep.Released(first.header);
    UNSCOPED_INFO("releasing this header ends its cached answer");
    REQUIRE((!keep.Holds(first.kind, first.header, first.words) && keep.TakeCounts().holdMisses == 1));
}

// A thread's snapshot of a header is the registry's state for it, whatever words are asked: three headers of
// one bucket take turns in its two ways, absent and released headers are kept as answers too, and another
// thread's cache ends with the registry change it never made itself.
void holdsSnapshots()
{
    const auto bucket = [](std::uint32_t header)
    {
        return (header * 2654435761U) >> 22;
    };
    std::vector<std::uint32_t> same;
    for (std::uint32_t header = 0x40000000; same.size() < 3; header += 0x20)
        if (bucket(header) == bucket(0x40000000))
            same.push_back(header);
    const auto make = [&](std::size_t i, std::uint32_t address)
    {
        return vertexBuffer(same[i], address, 256);
    };

    GuestResourceMirrors                     mirrors(watched());
    std::array<GuestResourceRegistration, 3> registered;
    for (std::size_t i = 0; i < 3; ++i)
    {
        registered[i] = make(i, 0x0A000000 + std::uint32_t(i) * 0x1000);
        mirrors.Register(registered[i]);
    }
    const auto holds = [&](std::size_t header, std::size_t words)
    {
        return mirrors.Holds(GuestResourceKind::VertexBuffer, same[header], registered[words].words);
    };
    for (int round = 0; round < 4; ++round)
        for (std::size_t header = 0; header < 3; ++header)
            for (std::size_t words = 0; words < 3; ++words)
            {
                UNSCOPED_INFO("headers sharing a bucket answer with their own words");
                REQUIRE(holds(header, words) == (header == words));
            }
    mirrors.Released(same[1]);
    for (std::size_t header = 0; header < 3; ++header)
    {
        UNSCOPED_INFO("a release ends only that header's answer, though its bucket-mates reload");
        REQUIRE((holds(header, header) == (header != 1)));
    }
    // The header registers again at the same header with other words: the old words are no longer held.
    const auto again = make(1, 0x0A800000);
    mirrors.Register(again);
    UNSCOPED_INFO("a re-registration at the same header holds its new words and not its old");
    REQUIRE((mirrors.Holds(GuestResourceKind::VertexBuffer, same[1], again.words) && !holds(1, 1)));

    // Absent and released headers are answered from the cache after one miss.
    GuestResourceMirrors keep(watched());
    const auto           bound = make(0, 0x0A000000);
    UNSCOPED_INFO("an unregistered header misses once, then answers false from the cache");
    REQUIRE((!keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 1));
    REQUIRE((!keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 0));
    keep.Register(bound, true);
    UNSCOPED_INFO("registering it ends the cached false");
    REQUIRE((keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 1));
    keep.Released(bound.header);
    REQUIRE((!keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 1));
    UNSCOPED_INFO("a released header stays answered from the cache");
    REQUIRE((!keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 0));
    keep.Register(bound, true);
    UNSCOPED_INFO("registering it again at the same header holds it");
    REQUIRE((keep.Holds(bound.kind, bound.header, bound.words) && keep.TakeCounts().holdMisses == 1));

    // Other words of one header do not miss: the snapshot is the registry's, compared on every call.
    GuestResourceMirrors textures(watched());
    textures.Register(logoTexture());
    auto sampler = kLogo;
    sampler[0] ^= 1U << 10;
    UNSCOPED_INFO("a texture asked with sampler bits flipped is held without another miss");
    REQUIRE((textures.Holds(GuestResourceKind::Texture, kTextureHeader, kLogo) && textures.TakeCounts().holdMisses == 1));
    REQUIRE((textures.Holds(GuestResourceKind::Texture, kTextureHeader, sampler) && textures.TakeCounts().holdMisses == 0));
    auto storage = kLogo;
    storage[2] ^= 1;
    UNSCOPED_INFO("a storage word that differs is not held, and needs no miss to say so");
    REQUIRE((!textures.Holds(GuestResourceKind::Texture, kTextureHeader, storage) && textures.TakeCounts().holdMisses == 0));

    // Another thread's cached answers follow changes this thread makes.
    GuestResourceMirrors shared(watched());
    const auto           object = make(0, 0x0A000000);
    shared.Register(object);
    std::promise<void> filled, changed, sawRelease, reregistered, done;
    std::atomic<int>   wrong{ 0 };
    std::thread        worker(
        [&]
        {
            const auto ask = [&](bool want)
            {
                if (shared.Holds(object.kind, object.header, object.words) != want)
                    ++wrong;
            };
            ask(true);
            ask(true);
            filled.set_value();
            changed.get_future().wait();
            ask(false);
            ask(false);
            sawRelease.set_value();
            reregistered.get_future().wait();
            ask(true);
            done.set_value();
        });
    filled.get_future().wait();
    shared.Released(object.header);
    changed.set_value();
    sawRelease.get_future().wait();
    shared.Register(object);
    reregistered.set_value();
    done.get_future().wait();
    worker.join();
    UNSCOPED_INFO("a thread that cached a held header sees its release and its re-registration");
    REQUIRE(wrong == 0);
}

// What a bind registers: the header's bytes as the bind hook reads them. A repeat of what the registry holds
// registers nothing; a release, a header rewrite, a free or a device release makes the next bind register.
void registerBoundBytes()
{
    GuestResourceMirrors                              mirrors(watched());
    std::array<std::uint8_t, kGuestBufferHeaderBytes> buffer{};
    put(buffer, 0x00, 1);
    put(buffer, 0x18, 0x8A000003);
    put(buffer, 0x1C, 64 << 2);
    const auto bind = [&](std::span<const std::uint8_t> bytes)
    {
        return GuestRegisterBoundBytes(mirrors, GuestResourceKind::VertexBuffer, kVertexHeader, bytes);
    };
    UNSCOPED_INFO("a header the registry does not hold registers at its bind");
    REQUIRE(bind(buffer));
    UNSCOPED_INFO("the same bytes again register nothing");
    REQUIRE((!bind(buffer) && !bind(buffer) && mirrors.TakeCounts().bindRegistrations == 1));
    mirrors.Released(kVertexHeader);
    UNSCOPED_INFO("a release makes the same bytes register again");
    REQUIRE((bind(buffer) && !bind(buffer)));
    auto moved = buffer;
    put(moved, 0x18, 0x8B000003);
    UNSCOPED_INFO("a header write that moves the storage registers the new words");
    REQUIRE((bind(moved) && !bind(moved)));
    UNSCOPED_INFO("and the old words register again over them");
    REQUIRE((bind(buffer) && !bind(buffer)));
    mirrors.Freed(0x0A000000, 256);
    UNSCOPED_INFO("a free of the storage makes the next bind register");
    REQUIRE((bind(buffer) && !bind(buffer)));
    mirrors.ReleasedAll();
    UNSCOPED_INFO("a device release makes the next bind register");
    REQUIRE((bind(buffer) && !bind(buffer)));
    UNSCOPED_INFO("a short image registers nothing");
    REQUIRE(!bind(std::span<const std::uint8_t>(buffer).first(8)));
    UNSCOPED_INFO("a surface holds no storage, so a bind of one registers nothing");
    REQUIRE(!GuestRegisterBoundBytes(mirrors, GuestResourceKind::Surface, kSurfaceHeader, std::array<std::uint8_t, kGuestSurfaceHeaderBytes>{}));
}

} // namespace

TEST_CASE("resource_mirror_scene_input_epoch", "[ctest][resource-mirror-registry]")
{
    sceneInputEpochMoves();
}

TEST_CASE("resource_mirror_registry", "[ctest][resource-mirror-registry]")
{
    describe();
    uploadThenHit();
    shareRead();
    shareVerifyPairs();
    shareReadThroughAssembler();
    recheck();
    hints();
    dirtyRanges();
    watchAndHeldBytes();
    retire();
    pendingLocks();
    views();
    bindsAndLocks();
    manyObjects();
    formatAndPublish();
    stamps();
    shaderEpochHooks();
    holdsFollowsRegistry();
    holdsSnapshots();
    registerBoundBytes();
}

#if REREVVED_DEVELOPER
namespace
{

class InertTap final : public rerevved::gpu::guest_d3d::GuestMirrorTap
{
public:
    bool WantsPrime(std::uint64_t, std::uint64_t) noexcept override
    {
        return false;
    }

    void Event(rerevved::gpu::guest_d3d::GuestMirrorEvent&&) noexcept override
    {
    }
};

} // namespace

// A hold pins the tap and is counted; the withdrawal returns once the hold ends.
TEST_CASE("resource_mirror_tap_hold_is_counted_until_withdrawal_returns", "[ctest][resource-mirror-registry]")
{
    using namespace rerevved::gpu::guest_d3d;
    InertTap        tap;
    GuestMirrorTap* none = nullptr;
    REQUIRE(guestMirrorTap.compare_exchange_strong(none, &tap));

    std::optional<GuestMirrorTapUse> held;
    held.emplace();
    REQUIRE(bool(*held));
    REQUIRE(guestMirrorTapUsers.load() == 1);

    std::thread withdrawer([&]
                           {
                               WithdrawGuestMirrorTap(&tap);
                           });
    CHECK(guestMirrorTapUsers.load() == 1);
    held.reset();
    withdrawer.join();

    CHECK(guestMirrorTap.load() == nullptr);
    CHECK(guestMirrorTapUsers.load() == 0);
    UNSCOPED_INFO("a call that starts after the withdrawal sees no tap");
    const GuestMirrorTapUse late;
    CHECK_FALSE(bool(late));
}
#endif
