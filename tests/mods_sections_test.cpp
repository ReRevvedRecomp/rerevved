#include "mods_sections.h"

#include <catch2/catch_test_macros.hpp>

#include <array>

namespace
{

namespace ms = rerevved::mods_sections;
using ms::Position;

} // namespace

TEST_CASE("mods sections locate and flatten indexes across sections", "[ctest][mods-sections]")
{
    const std::array<size_t, 3> sizes{ 2, 0, 3 };
    CHECK(ms::Total(sizes) == 5);
    CHECK(ms::Locate(sizes, 0) == Position{ 0, 0 });
    CHECK(ms::Locate(sizes, 1) == Position{ 0, 1 });
    CHECK(ms::Locate(sizes, 2) == Position{ 2, 0 });
    CHECK(ms::Locate(sizes, 4) == Position{ 2, 2 });
    CHECK_FALSE(ms::Locate(sizes, 5));
    for (size_t flat = 0; flat < 5; ++flat)
        CHECK(ms::Flat(sizes, *ms::Locate(sizes, flat)) == flat);
    CHECK_FALSE(ms::Flat(sizes, Position{ 1, 0 }));
    CHECK_FALSE(ms::Flat(sizes, Position{ 2, 3 }));
    CHECK_FALSE(ms::Flat(sizes, Position{ 3, 0 }));
}

TEST_CASE("mods sections step across section ends and stop at the list ends", "[ctest][mods-sections]")
{
    const std::array<size_t, 2> two{ 2, 2 };
    CHECK(ms::Step(two, Position{ 0, 0 }, 1) == Position{ 0, 1 });
    CHECK(ms::Step(two, Position{ 0, 1 }, 1) == Position{ 1, 0 });
    CHECK(ms::Step(two, Position{ 1, 0 }, -1) == Position{ 0, 1 });
    CHECK(ms::Step(two, Position{ 1, 1 }, 1) == Position{ 1, 1 });
    CHECK(ms::Step(two, Position{ 0, 0 }, -1) == Position{ 0, 0 });
    CHECK(ms::Step(two, Position{ 0, 1 }, 0) == Position{ 0, 1 });
}

TEST_CASE("mods sections skip empty sections", "[ctest][mods-sections]")
{
    const std::array<size_t, 4> sizes{ 1, 0, 0, 2 };
    CHECK(ms::Step(sizes, Position{ 0, 0 }, 1) == Position{ 3, 0 });
    CHECK(ms::Step(sizes, Position{ 3, 0 }, -1) == Position{ 0, 0 });
    CHECK(ms::Step(sizes, Position{ 3, 1 }, 1) == Position{ 3, 1 });

    const std::array<size_t, 2> leadingEmpty{ 0, 3 };
    CHECK(ms::Step(leadingEmpty, Position{ 1, 0 }, -1) == Position{ 1, 0 });
    CHECK(ms::Step(leadingEmpty, Position{ 1, 2 }, 1) == Position{ 1, 2 });
}

TEST_CASE("mods sections rank notes across sections", "[ctest][mods-sections]")
{
    using rerevved::mods_list::NoteKind;
    const std::array<NoteKind, 2> lockThenRestart{ NoteKind::kLocked, NoteKind::kRestart };
    CHECK(ms::PickNote(lockThenRestart) == 1);
    const std::array<NoteKind, 2> lockThenStatus{ NoteKind::kLocked, NoteKind::kStatus };
    CHECK(ms::PickNote(lockThenStatus) == 1);
    const std::array<NoteKind, 2> unsavedThenRestart{ NoteKind::kUnsaved, NoteKind::kRestart };
    CHECK(ms::PickNote(unsavedThenRestart) == 0);
    const std::array<NoteKind, 2> restartThenStatus{ NoteKind::kRestart, NoteKind::kStatus };
    CHECK(ms::PickNote(restartThenStatus) == 1);
    const std::array<NoteKind, 2> tie{ NoteKind::kUnsaved, NoteKind::kUnsaved };
    CHECK(ms::PickNote(tie) == 0);
    const std::array<NoteKind, 2> lockOnly{ NoteKind::kLocked, NoteKind::kNone };
    CHECK(ms::PickNote(lockOnly) == 0);
}

TEST_CASE("mods sections save only sections with something to write", "[ctest][mods-sections]")
{
    CHECK(ms::SaveVisits(true, false, true));
    CHECK(ms::SaveVisits(false, true, true));
    CHECK_FALSE(ms::SaveVisits(false, false, true));
    CHECK(ms::SaveVisits(false, false, false));
}

TEST_CASE("mods sections settle a position that no longer exists", "[ctest][mods-sections]")
{
    const std::array<size_t, 3> sizes{ 2, 0, 1 };
    CHECK(ms::Settle(sizes, Position{ 0, 1 }) == Position{ 0, 1 });
    CHECK(ms::Settle(sizes, Position{ 0, 5 }) == Position{ 0, 1 });
    CHECK(ms::Settle(sizes, Position{ 1, 0 }) == Position{ 2, 0 });
    CHECK(ms::Settle(sizes, Position{ 9, 0 }) == Position{ 2, 0 });

    const std::array<size_t, 2> tailEmpty{ 2, 0 };
    CHECK(ms::Settle(tailEmpty, Position{ 1, 0 }) == Position{ 0, 1 });
    CHECK(ms::Step(tailEmpty, Position{ 1, 0 }, 1) == Position{ 0, 1 });

    const std::array<size_t, 2> none{ 0, 0 };
    CHECK_FALSE(ms::Settle(none, Position{ 0, 0 }));
    CHECK_FALSE(ms::Step(none, Position{ 1, 0 }, 1));
    CHECK(ms::Total(none) == 0);
}
