#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::size_t kShadowBytes     = 0x3500;
inline constexpr std::size_t kShadowWords     = kShadowBytes / 4;
inline constexpr std::size_t kShadowMaskWords = kShadowWords / 64;
static_assert(kShadowWords % 64 == 0);

// The float shader constants (vertex c0..c255, pixel c0..c223) and user clip
// plane 0 are refreshed from the live shadow on a repeat, never keyed.
inline constexpr std::size_t kShadowFloatBegin = 0x780, kShadowFloatEnd = 0x2580;
inline constexpr std::size_t kShadowClipBegin = 0x2820, kShadowClipEnd = 0x2830;

constexpr bool ShadowRefreshedWord(std::size_t offset) noexcept
{
    return (offset >= kShadowFloatBegin && offset < kShadowFloatEnd) || (offset >= kShadowClipBegin && offset < kShadowClipEnd);
}

// Every read of the shadow on the scene colour route goes through a marking accessor, so a scene colour draw
// depends only on these words and its non-shadow inputs.
class ShadowReadSet
{
public:
    void MarkWord(std::size_t offset) noexcept
    {
        const auto word = offset >> 2;
        if (word < kShadowWords)
            bits[word >> 6] |= std::uint64_t(1) << (word & 63);
    }

    void MarkBytes(std::size_t offset, std::size_t size) noexcept
    {
        if (!size)
            return;
        for (auto word = offset >> 2, last = (offset + size - 1) >> 2; word <= last && word < kShadowWords; ++word)
            bits[word >> 6] |= std::uint64_t(1) << (word & 63);
    }

    void MarkAll() noexcept
    {
        bits.fill(~std::uint64_t(0));
        for (std::size_t offset = kShadowFloatBegin; offset < kShadowFloatEnd; offset += 4)
            Clear(offset);
        for (std::size_t offset = kShadowClipBegin; offset < kShadowClipEnd; offset += 4)
            Clear(offset);
        whole = true;
    }

    void Merge(const ShadowReadSet& other) noexcept
    {
        for (std::size_t i = 0; i < bits.size(); ++i)
            bits[i] |= other.bits[i];
        whole = whole || other.whole;
    }

    bool Has(std::size_t offset) const noexcept
    {
        const auto word = offset >> 2;
        return word < kShadowWords && (bits[word >> 6] >> (word & 63) & 1U) != 0;
    }

    std::size_t Count() const noexcept
    {
        std::size_t count = 0;
        for (const auto chunk : bits)
            count += static_cast<std::size_t>(std::popcount(chunk));
        return count;
    }

    bool Whole() const noexcept
    {
        return whole;
    }

    const std::array<std::uint64_t, kShadowMaskWords>& Bits() const noexcept
    {
        return bits;
    }

private:
    void Clear(std::size_t offset) noexcept
    {
        const auto word = offset >> 2;
        bits[word >> 6] &= ~(std::uint64_t(1) << (word & 63));
    }

    std::array<std::uint64_t, kShadowMaskWords> bits{};
    bool                                        whole = false;
};

// A scope that `coversFamilies` spans the families before the scene family as well.
class ShadowReadScope
{
public:
    explicit ShadowReadScope(bool coversFamilies = false) noexcept
    : outer(current())
    , covers(coversFamilies)
    {
        current() = this;
    }

    // What this scope read is read by the scope around it too.
    ~ShadowReadScope()
    {
        current() = outer;
        if (outer)
            outer->set.Merge(set);
    }

    ShadowReadScope(const ShadowReadScope&)            = delete;
    ShadowReadScope& operator=(const ShadowReadScope&) = delete;

    ShadowReadSet& Reads() noexcept
    {
        return set;
    }

    const ShadowReadSet& Reads() const noexcept
    {
        return set;
    }

    bool CoversFamilies() const noexcept
    {
        return covers;
    }

    static ShadowReadScope* Current() noexcept
    {
        return current();
    }

private:
    static ShadowReadScope*& current() noexcept
    {
        static thread_local ShadowReadScope* scope = nullptr;
        return scope;
    }

    ShadowReadSet    set;
    ShadowReadScope* outer;
    bool             covers;
};

class ShadowWords
{
public:
    ShadowWords() = default;

    static ShadowWords Capture(const ShadowReadSet& reads, std::span<const std::uint8_t> shadow)
    {
        ShadowWords words;
        if (shadow.size() != kShadowBytes)
            return words;
        const auto& bits = reads.Bits();
        const auto  has  = [&](std::size_t word)
        {
            return (bits[word >> 6] >> (word & 63) & 1U) != 0;
        };
        std::size_t word = 0;
        while (word < kShadowWords)
        {
            const auto chunk = bits[word >> 6] >> (word & 63);
            if (!chunk)
            {
                word = (word | 63) + 1;
                continue;
            }
            word += static_cast<std::size_t>(std::countr_zero(chunk));
            const auto first = word;
            while (word < kShadowWords && has(word))
                ++word;
            words.runs.emplace_back(static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(word));
            words.bytes.insert(words.bytes.end(), shadow.begin() + std::ptrdiff_t(first * 4), shadow.begin() + std::ptrdiff_t(word * 4));
        }
        return words;
    }

    bool Matches(std::span<const std::uint8_t> shadow) const noexcept
    {
        if (shadow.size() != kShadowBytes)
            return false;
        const auto* held = bytes.data();
        for (const auto& [first, last] : runs)
        {
            const auto size = std::size_t(last - first) * 4;
            if (!SameBytes(shadow.data() + std::size_t(first) * 4, held, size))
                return false;
            held += size;
        }
        return true;
    }

    static constexpr std::size_t kNoDifference = ~std::size_t(0);

    std::size_t FirstDifference(std::span<const std::uint8_t> shadow, std::span<const std::size_t> skipped = {}) const noexcept
    {
        if (shadow.size() != kShadowBytes)
            return 0;
        const auto* held = bytes.data();
        for (const auto& [first, last] : runs)
        {
            const auto size = std::size_t(last - first) * 4;
            if (!SameBytes(shadow.data() + std::size_t(first) * 4, held, size))
                for (std::size_t word = first; word < last; ++word)
                    if (std::memcmp(shadow.data() + word * 4, held + (word - first) * 4, 4) != 0 && std::ranges::find(skipped, word * 4) == skipped.end())
                        return word * 4;
            held += size;
        }
        return kNoDifference;
    }

    bool SameButFor(const ShadowWords& other, std::span<const std::size_t> skipped) const noexcept
    {
        if (runs != other.runs)
            return false;
        std::size_t offset = 0;
        for (const auto& [first, last] : runs)
        {
            const auto size = std::size_t(last - first) * 4;
            if (!SameBytes(bytes.data() + offset, other.bytes.data() + offset, size))
                for (std::size_t word = first; word < last; ++word)
                    if (std::memcmp(bytes.data() + offset + (word - first) * 4, other.bytes.data() + offset + (word - first) * 4, 4) != 0 && std::ranges::find(skipped, word * 4) == skipped.end())
                        return false;
            offset += size;
        }
        return true;
    }

    bool ByteAt(std::size_t offset, std::uint8_t& value) const noexcept
    {
        const auto  word = offset >> 2;
        const auto* held = bytes.data();
        for (const auto& [first, last] : runs)
        {
            if (word >= first && word < last)
            {
                value = held[(word - first) * 4 + (offset & 3)];
                return true;
            }
            held += std::size_t(last - first) * 4;
        }
        return false;
    }

    // The word this holds for the shadow word at `offset`, most significant byte first as the guest stores it;
    // false when the word is not one of these.
    bool WordAt(std::size_t offset, std::uint32_t& value) const noexcept
    {
        std::array<std::uint8_t, 4> raw{};
        for (std::size_t i = 0; i < raw.size(); ++i)
            if (!ByteAt((offset & ~std::size_t(3)) + i, raw[i]))
                return false;
        value = (std::uint32_t(raw[0]) << 24) | (std::uint32_t(raw[1]) << 16) | (std::uint32_t(raw[2]) << 8) | raw[3];
        return true;
    }

    ShadowWords Recaptured(std::span<const std::uint8_t> shadow) const
    {
        ShadowWords words;
        if (shadow.size() != kShadowBytes)
            return words;
        words.runs = runs;
        words.bytes.reserve(bytes.size());
        for (const auto& [first, last] : runs)
            words.bytes.insert(words.bytes.end(), shadow.begin() + std::ptrdiff_t(first * 4), shadow.begin() + std::ptrdiff_t(last * 4));
        return words;
    }

    void CountDifferences(std::span<const std::uint8_t> shadow, std::uint64_t* counters) const noexcept
    {
        if (shadow.size() != kShadowBytes)
            return;
        const auto* held = bytes.data();
        for (const auto& [first, last] : runs)
        {
            const auto size = std::size_t(last - first) * 4;
            if (std::memcmp(shadow.data() + std::size_t(first) * 4, held, size) != 0)
                for (std::size_t word = first; word < last; ++word)
                    if (std::memcmp(shadow.data() + word * 4, held + (word - first) * 4, 4) != 0)
                        ++counters[word];
            held += size;
        }
    }

    std::span<const std::uint8_t> Held() const noexcept
    {
        return bytes;
    }

    std::span<const std::pair<std::uint16_t, std::uint16_t>> Runs() const noexcept
    {
        return runs;
    }

    std::size_t Words() const noexcept
    {
        return bytes.size() / 4;
    }

    std::size_t Bytes() const noexcept
    {
        return bytes.size() + runs.size() * sizeof(runs[0]);
    }

private:
    std::vector<std::pair<std::uint16_t, std::uint16_t>> runs;
    std::vector<std::uint8_t>                            bytes;

    // memcmp(a, b, size) == 0, as one pass of eight-byte words that a run of a few words costs no call for.
    static bool SameBytes(const std::uint8_t* a, const std::uint8_t* b, std::size_t size) noexcept
    {
        std::uint64_t difference = 0;
        std::size_t   at         = 0;
        for (; at + 8 <= size; at += 8)
        {
            std::uint64_t x, y;
            std::memcpy(&x, a + at, 8);
            std::memcpy(&y, b + at, 8);
            difference |= x ^ y;
        }
        for (; at < size; ++at)
            difference |= std::uint64_t(a[at] ^ b[at]);
        return difference == 0;
    }
};

} // namespace rerevved::gpu::guest_d3d
