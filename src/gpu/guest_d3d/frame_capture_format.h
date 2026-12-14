#pragma once

#include "gpu/guest_d3d/native_draw_dispatch.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace rerevved::gpu::guest_d3d::frame_capture
{

// A capture is a directory: capture.txt (this format's text header), events.bin
// (records in the order the draw path saw them) and blobs.bin (byte contents,
// each stored once under the XXH3-128 of its bytes). Integers are little-endian.
inline constexpr std::string_view kMagic      = "rerevved-frame-capture";
inline constexpr std::uint32_t    kVersion    = 1;
inline constexpr std::string_view kHeaderName = "capture.txt";
inline constexpr std::string_view kEventsName = "events.bin";
inline constexpr std::string_view kBlobsName  = "blobs.bin";

// events.bin: records of [u8 type][u32 payload size][payload].
enum class Record : std::uint8_t
{
    SetBegin    = 0x01, // u32 set, u64 frame, u64 milliseconds since the capture opened
    SetEnd      = 0x02, // u8 reason: 0 frames recorded, 1 budget, 2 closed
    FrameBegin  = 0x03, // u64 frame
    DrawBegin   = 0x10, // submission
    DrawEnd     = 0x11, // u8 result (0 false, 1 built, 2 threw), string detail, u64 recipe digest, u64 build nanoseconds
    Read        = 0x20, // u64 address, u64 size, u8 physical, u8 flags (1: a retained shared buffer), blob id of the bytes (zero: empty)
    View        = 0x21, // as Read, for a view
    Resolved    = 0x22, // u32[6] fetch, u64 operation mark, u8 present, u8 miss, answer
    Register    = 0x30, // registry events, see GuestMirrorEvent
    Locked      = 0x31,
    Unlocked    = 0x32,
    Released    = 0x33,
    ReleasedAll = 0x34,
    Freed       = 0x35,
    Written     = 0x36,
    Notice      = 0x37,
    Epoch       = 0x38,
    Prime       = 0x39,
    Bind        = 0x3A, // request, answer by size and hash, write watch, refresh read
};

// blobs.bin: records of [u64 id low][u64 id high][u32 size][bytes].
struct BlobId
{
    std::uint64_t low = 0, high = 0;

    bool Empty() const noexcept
    {
        return !low && !high;
    }

    friend bool operator==(const BlobId&, const BlobId&) = default;
};

struct BlobIdHash
{
    std::size_t operator()(const BlobId& id) const noexcept
    {
        return std::size_t(id.low ^ (id.high * 0x9E3779B97F4A7C15ULL));
    }
};

BlobId HashBytes(std::span<const std::uint8_t> bytes) noexcept;

class ByteWriter
{
public:
    template <typename T>
    void Put(T value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        data.insert(data.end(), bytes, bytes + sizeof(T));
    }

    void PutId(const BlobId& id)
    {
        Put(id.low);
        Put(id.high);
    }

    void PutString(std::string_view text)
    {
        Put(std::uint32_t(text.size()));
        data.insert(data.end(), text.begin(), text.end());
    }

    std::vector<std::uint8_t> data;
};

class ByteReader
{
public:
    explicit ByteReader(std::span<const std::uint8_t> bytes) noexcept
    : bytes(bytes)
    {
    }

    template <typename T>
    T Get() noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        if (position + sizeof(T) > bytes.size())
        {
            good = false;
            return value;
        }
        std::memcpy(&value, bytes.data() + position, sizeof(T));
        position += sizeof(T);
        return value;
    }

    BlobId GetId() noexcept
    {
        BlobId id;
        id.low  = Get<std::uint64_t>();
        id.high = Get<std::uint64_t>();
        return id;
    }

    std::string GetString()
    {
        const auto size = Get<std::uint32_t>();
        if (position + size > bytes.size())
        {
            good = false;
            return {};
        }
        std::string text(reinterpret_cast<const char*>(bytes.data() + position), size);
        position += size;
        return text;
    }

    bool Ok() const noexcept
    {
        return good;
    }

private:
    std::span<const std::uint8_t> bytes;
    std::size_t                   position = 0;
    bool                          good     = true;
};

void                      PutSubmission(ByteWriter& out, const NativeDrawSubmission& submission, const BlobId& entryState);
bool                      GetSubmission(ByteReader& in, NativeDrawSubmission& submission, BlobId& entryState);
void                      PutRegistration(ByteWriter& out, const GuestResourceRegistration& registration);
GuestResourceRegistration GetRegistration(ByteReader& in);
void                      PutRequest(ByteWriter& out, const GuestResourceRead& request);
GuestResourceRead         GetRequest(ByteReader& in);

} // namespace rerevved::gpu::guest_d3d::frame_capture
