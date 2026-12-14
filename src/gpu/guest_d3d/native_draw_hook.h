#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

enum class NativeDrawHook : std::uint8_t
{
    IndexedBuffer,    // 0x826A39F8
    IndexedUp,        // 0x826A3568; calls IndexedUpLowerer at 0x826A35AC
    NonindexedUp,     // 0x826A3000; calls NonindexedSink at 0x826A3020
    IndexedUpLowerer, // 0x826A3048; also called directly by guest code
    NonindexedSink,   // 0x826A2B58; also called directly by guest code
    AutomaticIndex,   // 0x826A3608
};
inline constexpr std::size_t kNativeDrawHookCount = 6;
static_assert(static_cast<std::size_t>(NativeDrawHook::AutomaticIndex) + 1 == kNativeDrawHookCount);

inline constexpr std::array<std::uint32_t, kNativeDrawHookCount> kNativeDrawHookAddresses{
    0x826A39F8, 0x826A3568, 0x826A3000, 0x826A3048, 0x826A2B58, 0x826A3608
};

inline constexpr std::uint32_t kIndexedUpLowererReturn = 0x826A35B0;
inline constexpr std::uint32_t kNonindexedSinkReturn   = 0x826A3024;

// 0x826A2FF0 publishes a pending sink draw (G+0x30 = G+0x3484). A direct
// IndexedUpLowerer caller fills the reserved vertices and indices, then calls it.
inline constexpr std::uint32_t kNativeDrawCommitAddress = 0x826A2FF0;

constexpr std::uint32_t NativeDrawHookAddress(NativeDrawHook hook) noexcept
{
    return kNativeDrawHookAddresses[static_cast<std::size_t>(hook)];
}

constexpr std::optional<NativeDrawHook> FindNativeDrawHook(std::uint32_t address) noexcept
{
    for (std::size_t i = 0; i < kNativeDrawHookCount; ++i)
        if (kNativeDrawHookAddresses[i] == address)
            return static_cast<NativeDrawHook>(i);
    return std::nullopt;
}

class NativeDrawDispatcher;

// Null keeps every hook on its unchanged Original path. Owners publish and withdraw it only through
// Install/RemoveNativeDrawDispatcher.
extern std::atomic<NativeDrawDispatcher*> nativeDrawDispatcher;
extern std::atomic<std::uint64_t>         nativeDrawInFlight;

// Set while this thread runs an observed draw, so its children fold into it
// even after the dispatcher was withdrawn.
inline thread_local bool nativeDrawThreadActive = false;

enum class ShadowRecordEvent : std::uint8_t
{
    Clear   = 1,
    Resolve = 2,
};
extern std::atomic<std::uint32_t> nativeShadowRecordEvents;
void                              NoteShadowRecordEventSlow(ShadowRecordEvent event) noexcept;

inline void NoteShadowRecordEvent(ShadowRecordEvent event) noexcept
{
    if (nativeShadowRecordEvents.load(std::memory_order_relaxed)) [[unlikely]]
        NoteShadowRecordEventSlow(event);
}

inline constexpr std::size_t kNativeDrawRepeatHeaderBytes = 32, kNativeDrawRepeatLookupBytes = 24;

enum class NativeDrawRepeatOutcome : std::uint8_t
{
    None,        // no lookup was noted
    NotScene,    // not a scene draw
    Ineligible,  // no key: the table is off or the index header is unavailable
    NoBucket,    // a key with no bucket
    NoEntry,     // a bucket with no entry that matches
    Matched,     // a matching entry
    Busy,        // IdentifyRepeat only: a key, but the table was in use
    Unavailable, // IdentifyRepeat only: a key, but the table's cache is gone or its table is off
};

enum class NativeDrawRepeatHeld : std::uint8_t
{
    NotAsked, // the query named no serial, or the table was not searched
    Matches,  // the bucket of the query's key holds the entry, and the key matches it
    Differs,  // the bucket holds the entry, but the key does not match it
    Absent,   // the bucket holds no entry with the serial
};

struct NativeDrawRepeatAnswer
{
    NativeDrawRepeatOutcome                                outcome = NativeDrawRepeatOutcome::None;
    NativeDrawRepeatHeld                                   held    = NativeDrawRepeatHeld::NotAsked;
    std::uint64_t                                          hash = 0, serial = 0, version = 0, nextSerial = 0;
    std::uint64_t                                          cache = 0;
    std::array<std::uint8_t, kNativeDrawRepeatLookupBytes> lookup{};
    std::array<std::uint8_t, kNativeDrawRepeatHeaderBytes> header{};

    bool Keyed() const noexcept
    {
        return outcome == NativeDrawRepeatOutcome::NoBucket || outcome == NativeDrawRepeatOutcome::NoEntry || outcome == NativeDrawRepeatOutcome::Matched;
    }

    bool HasHash() const noexcept
    {
        return Keyed() || outcome == NativeDrawRepeatOutcome::Busy || outcome == NativeDrawRepeatOutcome::Unavailable;
    }
};

struct NativeDrawRepeatQuery
{
    NativeDrawHook                hook   = NativeDrawHook::IndexedBuffer;
    std::uint32_t                 caller = 0;
    std::array<std::uint32_t, 5>  arguments{};
    std::span<const std::uint8_t> shadow, header;
    std::uint64_t                 cache  = 0;
    std::uint64_t                 serial = 0;
};

// One slot per guest thread, trivially destructible: a root's end may run on a thread whose other thread-locals
// are gone. `owner` names the root's job; only that job takes the answer.
struct NativeDrawRepeatSlot
{
    bool                   wanted = false;
    const void*            owner  = nullptr;
    NativeDrawRepeatAnswer answer;
};

inline thread_local NativeDrawRepeatSlot nativeDrawRepeatSlot;

struct NativeDrawToken
{
    std::uint64_t generation = 0; // zero: nothing observed
    bool          root       = false;
    int           exceptions = 0;
};

NativeDrawToken BeginNativeDraw(NativeDrawHook hook, const PPCContext& ctx, const std::uint8_t* base) noexcept;
void            EndNativeDraw(const NativeDrawToken& token, const PPCContext& ctx) noexcept;
void            ObserveNativeDrawCommit(const PPCContext& ctx, const std::uint8_t* base) noexcept;

inline void NoteNativeDrawCommit(const PPCContext& ctx, const std::uint8_t* base) noexcept
{
    if (nativeDrawInFlight.load(std::memory_order_relaxed) && nativeDrawThreadActive) [[unlikely]]
        ObserveNativeDrawCommit(ctx, base);
}

class NativeDrawScope
{
public:
    NativeDrawScope(NativeDrawHook hook, const PPCContext& ctx, const std::uint8_t* base) noexcept
    {
        if (nativeDrawDispatcher.load(std::memory_order_relaxed) ||
            (nativeDrawInFlight.load(std::memory_order_relaxed) && nativeDrawThreadActive)) [[unlikely]]
        {
            token   = BeginNativeDraw(hook, ctx, base);
            context = &ctx;
        }
    }

    struct Adopt
    {
    };

    NativeDrawScope(Adopt, const NativeDrawToken& opened, const PPCContext& ctx) noexcept
    : token(opened)
    , context(&ctx)
    {
    }

    ~NativeDrawScope()
    {
        if (token.generation)
            EndNativeDraw(token, *context);
    }

    NativeDrawScope(const NativeDrawScope&)            = delete;
    NativeDrawScope& operator=(const NativeDrawScope&) = delete;

    bool Observed() const noexcept
    {
        return token.generation != 0;
    }

    std::uint64_t Generation() const noexcept
    {
        return token.generation;
    }

    bool Root() const noexcept
    {
        return token.generation != 0 && token.root;
    }

    std::uint32_t EntryStack() const noexcept;
    std::uint32_t EntryPcr() const noexcept;

private:
    NativeDrawToken   token;
    const PPCContext* context = nullptr;
};

struct NativeDrawUnobserved
{
};

template <std::uint32_t Address>
auto ObserveNativeDraw(const PPCContext& ctx, const std::uint8_t* base) noexcept
{
    if constexpr (constexpr auto hook = FindNativeDrawHook(Address); hook.has_value())
        return NativeDrawScope(*hook, ctx, base);
    else
        return NativeDrawUnobserved{};
}

} // namespace rerevved::gpu::guest_d3d
