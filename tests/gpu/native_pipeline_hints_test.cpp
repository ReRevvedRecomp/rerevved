#include "gpu/d3d12/native_pipeline_hints.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <memory>
#include <vector>

using namespace rerevved::gpu;

namespace
{

struct Entry
{
    std::uint64_t             serial = 0;
    std::vector<std::uint8_t> key; // vertex bytes, pixel bytes, state byte
};

SharedShaderBytes payload(std::vector<std::uint8_t> bytes)
{
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
}

std::vector<std::uint8_t> keyOf(const SharedShaderBytes& vertex, const SharedShaderBytes& pixel, std::uint8_t state)
{
    std::vector<std::uint8_t> key(*vertex);
    key.insert(key.end(), pixel->begin(), pixel->end());
    key.push_back(state);
    return key;
}

// What the renderer does per draw: the hinted entry is accepted on its key,
// the scan compares the whole key.
std::size_t lookup(std::vector<Entry>& entries, GuestPipelineHints& hints, std::uint64_t tag, const SharedShaderBytes& vertex, const SharedShaderBytes& pixel, std::uint8_t state, std::uint64_t& steps)
{
    const GuestPipelineIdentity identity{ tag, &vertex, &pixel };
    const auto                  same = [&](const Entry& entry)
    {
        return entry.key == keyOf(vertex, pixel, state);
    };
    return FindGuestPipelineEntry(entries, hints, &identity, same, same, steps);
}

} // namespace

TEST_CASE("native_render_pipeline_hints_repeat", "[ctest][native-pipeline-hints]")
{
    const auto              vertex = payload({ 1, 2, 3 }), pixel = payload({ 4, 5 });
    std::vector<Entry>      entries{ { 10, keyOf(payload({ 9 }), payload({ 9 }), 0) }, { 11, keyOf(vertex, pixel, 7) } };
    GuestPipelineHints      hints;
    std::uint64_t           steps = 0;
    constexpr std::uint64_t tag   = 42;

    REQUIRE(lookup(entries, hints, tag, vertex, pixel, 7, steps) == 1);
    CHECK(steps == 2);
    steps = 0;
    REQUIRE(lookup(entries, hints, tag, vertex, pixel, 7, steps) == 1);
    CHECK(steps == 1);
    steps = 0;
    CHECK(lookup(entries, hints, tag, vertex, pixel, 8, steps) == kNoGuestPipelineEntry);
}

TEST_CASE("native_render_pipeline_hints_equal_bytes_other_object", "[ctest][native-pipeline-hints]")
{
    const auto         vertex = payload({ 1, 2, 3 }), pixel = payload({ 4, 5 });
    const auto         copyV = payload({ 1, 2, 3 }), copyP = payload({ 4, 5 });
    std::vector<Entry> entries{ { 1, keyOf(vertex, pixel, 7) } };
    GuestPipelineHints hints;
    std::uint64_t      steps = 0;

    REQUIRE(lookup(entries, hints, 5, vertex, pixel, 7, steps) == 0);
    // Other objects with the same bytes find the same entry through the scan.
    REQUIRE(lookup(entries, hints, 6, copyV, copyP, 7, steps) == 0);
    steps = 0;
    REQUIRE(lookup(entries, hints, 6, copyV, copyP, 7, steps) == 0);
    CHECK(steps == 1);
}

TEST_CASE("native_render_pipeline_hints_colliding_tags_select_by_bytes", "[ctest][native-pipeline-hints]")
{
    const auto         vertexA = payload({ 1, 2, 3 }), vertexB = payload({ 1, 2, 4 }), pixel = payload({ 4, 5 });
    std::vector<Entry> entries{ { 1, keyOf(vertexA, pixel, 7) }, { 2, keyOf(vertexB, pixel, 7) } };
    GuestPipelineHints hints;
    std::uint64_t      steps = 0;
    constexpr auto     tag   = std::uint64_t{ 99 };

    // The same tag and state, shaders that differ in one byte.
    REQUIRE(lookup(entries, hints, tag, vertexA, pixel, 7, steps) == 0);
    REQUIRE(lookup(entries, hints, tag, vertexB, pixel, 7, steps) == 1);
    REQUIRE(lookup(entries, hints, tag, vertexA, pixel, 7, steps) == 0);
    REQUIRE(lookup(entries, hints, tag, vertexB, pixel, 7, steps) == 1);
}

TEST_CASE("native_render_pipeline_hints_stale_position", "[ctest][native-pipeline-hints]")
{
    const auto         vertex = payload({ 1, 2, 3 }), pixel = payload({ 4, 5 }), other = payload({ 8 });
    std::vector<Entry> entries{ { 1, keyOf(other, pixel, 0) }, { 2, keyOf(vertex, pixel, 7) } };
    GuestPipelineHints hints;
    std::uint64_t      steps = 0;

    REQUIRE(lookup(entries, hints, 3, vertex, pixel, 7, steps) == 1);
    // The earlier entry leaves: the hinted position now names nothing.
    entries.erase(entries.begin());
    steps = 0;
    REQUIRE(lookup(entries, hints, 3, vertex, pixel, 7, steps) == 0);
    CHECK(steps == 1);
    // Another entry takes the hinted slot under a new serial, and the shaders'
    // entry leaves: the hint must not bind it.
    entries.erase(entries.begin());
    entries.push_back({ 5, keyOf(other, pixel, 0) });
    CHECK(lookup(entries, hints, 3, vertex, pixel, 7, steps) == kNoGuestPipelineEntry);
}

TEST_CASE("native_render_pipeline_hints_replaced_entry_is_scanned", "[ctest][native-pipeline-hints]")
{
    const auto         vertex = payload({ 1, 2, 3 }), pixel = payload({ 4, 5 }), other = payload({ 8 });
    std::vector<Entry> entries{ { 1, keyOf(other, pixel, 0) }, { 2, keyOf(vertex, pixel, 7) } };
    GuestPipelineHints hints;
    std::uint64_t      steps = 0;

    REQUIRE(lookup(entries, hints, 3, vertex, pixel, 7, steps) == 1);
    // The entry at the hinted position is rebuilt under a new serial with the same key.
    entries[1].serial = 9;
    steps             = 0;
    REQUIRE(lookup(entries, hints, 3, vertex, pixel, 7, steps) == 1);
    CHECK(steps == 3);
}

TEST_CASE("native_render_pipeline_hints_released_payload", "[ctest][native-pipeline-hints]")
{
    GuestPipelineHints hints;
    const auto         pixel = payload({ 4, 5 });
    {
        const auto vertex = payload({ 1, 2, 3 });
        hints.Store(7, vertex, pixel, 1, 0);
        REQUIRE(hints.Find(7, vertex, pixel));
    }
    // Whatever the allocator hands out next is a different owner.
    const auto replacement = payload({ 1, 2, 3 });
    CHECK_FALSE(hints.Find(7, replacement, pixel));
}

TEST_CASE("native_render_pipeline_hints_empty_pixel", "[ctest][native-pipeline-hints]")
{
    const auto         vertex = payload({ 1, 2, 3 }), none = SharedShaderBytes{};
    GuestPipelineHints hints;
    hints.Store(1, vertex, none, 4, 2);
    const auto found = hints.Find(1, vertex, none);
    REQUIRE(found);
    CHECK(found->position == 2);
    CHECK_FALSE(hints.Find(1, vertex, payload({ 4 })));
}
