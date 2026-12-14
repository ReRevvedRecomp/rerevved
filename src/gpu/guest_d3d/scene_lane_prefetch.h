#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rerevved::gpu::guest_d3d
{

// Generation zero always runs the proof and never clears a proof kept for a generation.
// Callers hold the lock that guards the owner of the memo.
class GenerationMemo
{
public:
    template <typename Prove>
    bool Holds(std::uint64_t generation, Prove&& prove) const
    {
        if (generation && proved == generation)
            return true;
        if (!prove())
            return false;
        if (generation)
            proved = generation;
        return true;
    }

private:
    mutable std::uint64_t proved = 0;
};

// Integers only handed to a prefetch, never read through: a freed address is harmless.
inline constexpr std::size_t kSuccessorLines = 10;

struct SuccessorHint
{
    std::uintptr_t                              entry  = 0;
    std::uint64_t                               serial = 0;
    std::array<std::uintptr_t, kSuccessorLines> lines{};
    std::uint8_t                                count = 0;

    void Add(const void* address) noexcept
    {
        if (address && count < lines.size())
            lines[count++] = reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t(63);
    }

    void AddLines(const void* address, std::size_t lineCount) noexcept
    {
        if (!address)
            return;
        const auto first = reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t(63);
        for (std::size_t i = 0; i < lineCount && count < lines.size(); ++i)
            lines[count++] = first + i * 64;
    }

    void Issue() const noexcept
    {
        for (std::size_t i = 0; i < count; ++i)
            __builtin_prefetch(reinterpret_cast<const void*>(lines[i]), 0, 3);
    }
};

enum class SuccessorOutcome : std::uint8_t
{
    None,
    Hit,
    Miss,
};

} // namespace rerevved::gpu::guest_d3d
