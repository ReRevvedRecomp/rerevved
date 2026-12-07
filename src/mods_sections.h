#pragma once

// Section arithmetic of the Mods tab: one flat list of rows split into sections, each with its own row count.

#include <cstddef>
#include <optional>
#include <span>

#include "mods_list.h"

namespace rerevved::mods_sections
{

struct Position
{
    size_t section = 0;
    size_t row     = 0;

    friend constexpr bool operator==(const Position&, const Position&) = default;
};

constexpr size_t Total(std::span<const size_t> sizes)
{
    size_t total = 0;
    for (const size_t size : sizes)
        total += size;
    return total;
}

// The section and row of a flat index; empty when it is past the last row.
constexpr std::optional<Position> Locate(std::span<const size_t> sizes, size_t flat)
{
    for (size_t section = 0; section < sizes.size(); ++section)
    {
        if (flat < sizes[section])
            return Position{ section, flat };
        flat -= sizes[section];
    }
    return std::nullopt;
}

// The flat index of a position; empty when the section or row does not exist.
constexpr std::optional<size_t> Flat(std::span<const size_t> sizes, Position at)
{
    if (at.section >= sizes.size() || at.row >= sizes[at.section])
        return std::nullopt;
    size_t flat = at.row;
    for (size_t section = 0; section < at.section; ++section)
        flat += sizes[section];
    return flat;
}

// `from` if it exists; else the last row of its section when the row is past the end, else the first row of the
// next non-empty section, else the last row before it. Empty when every section is empty.
constexpr std::optional<Position> Settle(std::span<const size_t> sizes, Position from)
{
    if (Flat(sizes, from))
        return from;
    if (from.section < sizes.size() && sizes[from.section] > 0)
        return Position{ from.section, sizes[from.section] - 1 };
    for (size_t section = from.section; section < sizes.size(); ++section)
    {
        if (sizes[section] > 0)
            return Position{ section, 0 };
    }
    for (size_t section = sizes.size() < from.section ? sizes.size() : from.section; section-- > 0;)
    {
        if (sizes[section] > 0)
            return Position{ section, sizes[section] - 1 };
    }
    return std::nullopt;
}

// One row up (-1) or down (+1), crossing into the next non-empty section; stays at the first or last row.
constexpr std::optional<Position> Step(std::span<const size_t> sizes, Position from, int direction)
{
    const auto at = Settle(sizes, from);
    if (!at || direction == 0)
        return at;
    if (direction < 0)
    {
        if (at->row > 0)
            return Position{ at->section, at->row - 1 };
        for (size_t section = at->section; section-- > 0;)
        {
            if (sizes[section] > 0)
                return Position{ section, sizes[section] - 1 };
        }
        return at;
    }
    if (at->row + 1 < sizes[at->section])
        return Position{ at->section, at->row + 1 };
    for (size_t section = at->section + 1; section < sizes.size(); ++section)
    {
        if (sizes[section] > 0)
            return Position{ section, 0 };
    }
    return at;
}

// Lower is more pressing. A save result or a pending change of any section outranks another section's lock.
constexpr int NoteRank(mods_list::NoteKind kind)
{
    using mods_list::NoteKind;
    switch (kind)
    {
        case NoteKind::kMoving:
            return 0;
        case NoteKind::kStatus:
            return 1;
        case NoteKind::kSelectedInvalid:
            return 2;
        case NoteKind::kCurrentInvalid:
            return 3;
        case NoteKind::kUnsaved:
            return 4;
        case NoteKind::kRestart:
            return 5;
        case NoteKind::kLocked:
            return 6;
        case NoteKind::kCatalog:
            return 7;
        case NoteKind::kNone:
            break;
    }
    return 8;
}

// The index of the most pressing note; the first wins a tie.
constexpr size_t PickNote(std::span<const mods_list::NoteKind> kinds)
{
    size_t best = 0;
    for (size_t i = 1; i < kinds.size(); ++i)
    {
        if (NoteRank(kinds[i]) < NoteRank(kinds[best]))
            best = i;
    }
    return best;
}

// Save changes with edits somewhere visits only the sections with edits to write or a live apply to run, so a
// section it did not change never asks to replace its file. With no edits anywhere it visits every section, which
// is how a missing or invalid order file gets written.
constexpr bool SaveVisits(bool dirty, bool liveApply, bool anyDirty)
{
    return dirty || liveApply || !anyDirty;
}

} // namespace rerevved::mods_sections
