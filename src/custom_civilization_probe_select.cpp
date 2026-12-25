#include "custom_civilization_probe.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REX_EXTERN(__imp__sub_82C7C3D0);
REX_EXTERN(__imp__sub_82D77670);
REX_EXTERN(__imp__sub_82C7C5C0);
REX_EXTERN(__imp__sub_82C7B810);

namespace probe = rerevved::custom_civilization_probe;

namespace
{

// Vector descriptor the movie senders take: begin at +4, end at +8.
constexpr uint32_t kVectorSize    = probe::kSelectionVectorSize;
constexpr uint32_t kVectorBegin   = 4;
constexpr uint32_t kVectorEnd     = 8;
constexpr uint32_t kPathSize      = probe::kSelectionPathSize;
constexpr uint32_t kMaxColourRows = probe::kSelectionMaxColourRows;

thread_local bool t_buildingRows = false;

std::string_view guestText(const uint8_t* base, uint32_t address, uint32_t limit)
{
    if (address == 0)
    {
        return {};
    }
    const char* text   = reinterpret_cast<const char*>(base + address);
    size_t      length = 0;
    while (length < limit && text[length] != 0)
    {
        ++length;
    }
    return { text, length };
}

uint32_t putText(uint8_t* base, uint32_t& cursor, std::string_view text)
{
    const uint32_t at = cursor;
    std::memcpy(base + at, text.data(), text.size());
    base[at + text.size()] = 0;
    cursor += static_cast<uint32_t>(text.size()) + 1;
    return at;
}

void setVectorRange(uint8_t* base, uint32_t vector, uint32_t pointers, uint32_t count)
{
    const uint32_t end = pointers + count * 4;
    rex::memory::store_and_swap<uint32_t>(base + vector + kVectorBegin, pointers);
    rex::memory::store_and_swap<uint32_t>(base + vector + kVectorEnd, end);
    rex::memory::store_and_swap<uint32_t>(base + vector + 12, end);
}

constexpr size_t kBlockCount = probe::kSelectionBlockCount;

} // namespace

// The selection constructor passes the movie name through 82E81AF8.
REX_HOOK_RAW(sub_82C7C3D0)
{
    if (ctx.lr == 0x82E81B24 && probe::Enabled() && probe::SelectionMoviePatched())
    {
        probe::UseSelectionMovieCopy(ctx.r4);
    }
    __imp__sub_82C7C3D0(ctx, base);
}

REX_HOOK_RAW(sub_82D77670)
{
    t_buildingRows = true;
    probe::SetSelectionRow(-1);
    __imp__sub_82D77670(ctx, base);
    t_buildingRows = false;
}

// Sends one string vector to a movie variable. When the builder sends the
// Random row, the last one, each custom row is sent first and Random after them.
REX_HOOK_RAW(sub_82C7C5C0)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!t_buildingRows || !probe::SelectionRowAllowed() || !memory || ctx.r4.u32 == 0 || ctx.r5.u32 == 0)
    {
        __imp__sub_82C7C5C0(ctx, base);
        return;
    }
    const uint32_t begin = rex::memory::load_and_swap<uint32_t>(base + ctx.r5.u32 + kVectorBegin);
    const uint32_t end   = rex::memory::load_and_swap<uint32_t>(base + ctx.r5.u32 + kVectorEnd);
    if (begin == 0 || end - begin != probe::kSelectionRowStrings * 4 ||
        guestText(base, rex::memory::load_and_swap<uint32_t>(base + begin), 8) != probe::kSelectionRandomPortrait)
    {
        __imp__sub_82C7C5C0(ctx, base);
        return;
    }
    if (!probe::SelectionRowsReady())
    {
        REXLOG_WARN("Custom civilization probe: selection rows not added, movie not patched, no guest block or a row too long");
        probe::SetSelectionRow(-1);
        __imp__sub_82C7C5C0(ctx, base);
        return;
    }
    const std::string_view path   = guestText(base, ctx.r4.u32, kPathSize);
    const int32_t          first  = probe::SelectionSlotIndex(path);
    const size_t           digits = path.find_last_not_of("0123456789") + 1;
    const size_t           count  = rerevved::custom_civilization::LoadedCount();
    const uint32_t         screen = probe::NextSelectionScreen();
    using Row                     = std::array<std::string, probe::kSelectionRowStrings>;
    std::array<Row, rerevved::custom_civilization::kMaxCustomCivilizations> rows{};
    std::array<std::string, kBlockCount>                                    paths;
    bool                                                                    fits = first >= 0;
    for (size_t slot = 0; slot < count && fits; ++slot)
    {
        const auto* definition = rerevved::custom_civilization::Find(probe::SlotCivilization(slot));
        fits                   = definition != nullptr;
        if (fits)
        {
            rows[slot] = probe::BuildSelectionRow(*definition, slot, screen);
        }
    }
    for (size_t at = 0; at <= count && fits; ++at)
    {
        paths[at] = std::string(path.substr(0, digits)) + std::to_string(first + static_cast<int32_t>(at));
        fits      = paths[at].size() < kPathSize;
    }
    if (!fits)
    {
        REXLOG_WARN("Custom civilization probe: selection rows not added for path {}", path);
        probe::SetSelectionRow(-1);
        __imp__sub_82C7C5C0(ctx, base);
        return;
    }

    for (size_t slot = 0; slot < count; ++slot)
    {
        const uint32_t block    = probe::SelectionRowBlock(slot);
        uint32_t       cursor   = block;
        const uint32_t pathAt   = putText(base, cursor, paths[slot]);
        const uint32_t vector   = block + kPathSize;
        const uint32_t pointers = vector + kVectorSize;
        cursor                  = pointers + probe::kSelectionRowStrings * 4;
        std::memcpy(base + vector, base + ctx.r5.u32, kVectorSize);
        for (uint32_t i = 0; i < probe::kSelectionRowStrings; ++i)
        {
            rex::memory::store_and_swap<uint32_t>(base + pointers + i * 4, putText(base, cursor, rows[slot][i]));
        }
        setVectorRange(base, vector, pointers, probe::kSelectionRowStrings);
        PPCContext added = ctx;
        added.r4.u64     = pathAt;
        added.r5.u64     = vector;
        __imp__sub_82C7C5C0(added, base);
    }

    const uint32_t randomBlock = probe::SelectionRowBlock(kBlockCount - 1);
    uint32_t       cursor      = randomBlock;
    ctx.r4.u64                 = putText(base, cursor, paths[count]);
    if (probe::SelectionMoviePatched())
    {
        // Random's number moves off the custom icon frames.
        const uint32_t randomVector   = randomBlock + kPathSize;
        const uint32_t randomPointers = randomVector + kVectorSize;
        cursor                        = randomPointers + probe::kSelectionRowStrings * 4;
        std::memcpy(base + randomVector, base + ctx.r5.u32, kVectorSize);
        std::memcpy(base + randomPointers, base + begin, probe::kSelectionRowStrings * 4);
        rex::memory::store_and_swap<uint32_t>(base + randomPointers, putText(base, cursor, probe::kSelectionRandomMoved));
        setVectorRange(base, randomVector, randomPointers, probe::kSelectionRowStrings);
        ctx.r5.u64 = randomVector;
    }
    __imp__sub_82C7C5C0(ctx, base);
    probe::SetSelectionRow(first);
    for (size_t slot = 0; slot < count; ++slot)
    {
        REXLOG_INFO("Custom civilization probe: selection row {} is civilization {}, Random moved to {} (screen {}, art {})", first + static_cast<int32_t>(slot), probe::SlotCivilization(slot), paths[count], screen, rows[slot][0]);
    }
}

// The colour vector has no entry for Random, so custom colours go at its end.
REX_HOOK_RAW(sub_82C7B810)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (t_buildingRows && probe::SelectionRowAllowed() && memory && ctx.r4.u32 == probe::kSelectionColourPath && ctx.r5.u32 != 0 && probe::SelectionRowsReady())
    {
        const uint32_t begin = rex::memory::load_and_swap<uint32_t>(base + ctx.r5.u32 + kVectorBegin);
        const uint32_t end   = rex::memory::load_and_swap<uint32_t>(base + ctx.r5.u32 + kVectorEnd);
        const uint32_t bytes = end - begin;
        const size_t   count = rerevved::custom_civilization::LoadedCount();
        const uint32_t block = probe::SelectionColourBlock();
        if (block != 0 && begin != 0 && end >= begin && bytes % 4 == 0 && bytes / 4 <= kMaxColourRows && count != 0)
        {
            const uint32_t words = block + kVectorSize;
            std::memcpy(base + block, base + ctx.r5.u32, kVectorSize);
            std::memcpy(base + words, base + begin, bytes);
            uint32_t total = bytes;
            for (size_t slot = 0; slot < count; ++slot)
            {
                const auto* definition = rerevved::custom_civilization::Find(probe::SlotCivilization(slot));
                if (!definition)
                {
                    continue;
                }
                rex::memory::store_and_swap<uint32_t>(base + words + total, definition->colour & 0x00FFFFFF);
                total += 4;
            }
            rex::memory::store_and_swap<uint32_t>(base + block + kVectorBegin, words);
            rex::memory::store_and_swap<uint32_t>(base + block + kVectorEnd, words + total);
            rex::memory::store_and_swap<uint32_t>(base + block + 12, words + total);
            ctx.r5.u64 = block;
        }
    }
    __imp__sub_82C7B810(ctx, base);
}
