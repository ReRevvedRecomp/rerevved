#include "gpu/guest_d3d/shadow_record.h"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>

using namespace rerevved::gpu::guest_d3d;

namespace
{

using Bytes = std::array<std::uint8_t, 0x3500>;

Bytes pattern(std::uint32_t seed)
{
    Bytes        bytes;
    std::mt19937 random(seed);
    for (auto& byte : bytes)
        byte = static_cast<std::uint8_t>(random());
    return bytes;
}

void storeDirty(Bytes& bytes, std::size_t offset, std::uint64_t value)
{
    for (std::size_t i = 0; i < 8; ++i)
        bytes[offset + i] = static_cast<std::uint8_t>(value >> (56 - 8 * i));
}

void clearDirty(Bytes& bytes)
{
    for (std::size_t offset = 0; offset < 0x28; offset += 8)
        storeDirty(bytes, offset, 0);
}

std::uint32_t loadWord(const Bytes& bytes, std::size_t offset)
{
    return std::uint32_t(bytes[offset]) << 24 | std::uint32_t(bytes[offset + 1]) << 16 | std::uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

void storeWord(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
}

// What a record of `shadow` must do to `running`: the head and the registers through
// the tail always, with the pixel float tail between them, and the one dirty-selected
// range when there is one.
Bytes expectedAfter(const Bytes& running, const Bytes& shadow, std::size_t selectedBegin, std::size_t selectedLength)
{
    Bytes expected = running;
    std::memcpy(expected.data(), shadow.data(), 0x480);
    std::memcpy(expected.data() + 0x2580, shadow.data() + 0x2580, 0x200);
    std::memcpy(expected.data() + 0x2880, shadow.data() + 0x2880, 0x3500 - 0x2880);
    if (selectedLength)
        std::memcpy(expected.data() + selectedBegin, shadow.data() + selectedBegin, selectedLength);
    return expected;
}

// One dirty-selected row of the shadow, with its literal layout.
struct Row
{
    const char* name;
    std::size_t dirtyOffset;
    std::size_t count;
    unsigned (*bit)(std::size_t);
    std::size_t (*begin)(std::size_t);
    std::size_t length;
};

void requireRowCopiesExactRanges(const Row& row)
{
    for (std::size_t i = 0; i < row.count; ++i)
    {
        CAPTURE(row.name, i);
        auto shadow = pattern(11);
        clearDirty(shadow);
        storeDirty(shadow, row.dirtyOffset, std::uint64_t{ 1 } << row.bit(i));
        const auto   running = pattern(12);
        auto         copy    = running;
        ShadowRecord record;
        BuildShadowRecord(shadow, false, record);
        REQUIRE_FALSE(record.keyframe);
        REQUIRE(record.selectedBytes == row.length);
        REQUIRE(ApplyShadowRecord(record, copy));
        const auto expected = expectedAfter(running, shadow, row.begin(i), row.length);
        REQUIRE(copy == expected);
    }
}

} // namespace

TEST_CASE("shadow_record_vertex_float_bits", "[ctest][shadow-record][timeout-60]")
{
    requireRowCopiesExactRanges({ "vertex float", 0x00, 64, [](std::size_t g)
                                  {
                                      return unsigned(63 - g);
                                  },
                                  [](std::size_t g)
                                  {
                                      return 0x780 + 64 * g;
                                  },
                                  64 });
}

TEST_CASE("shadow_record_pixel_float_bits", "[ctest][shadow-record][timeout-60]")
{
    requireRowCopiesExactRanges({ "pixel float", 0x08, 56, [](std::size_t g)
                                  {
                                      return unsigned(63 - g);
                                  },
                                  [](std::size_t g)
                                  {
                                      return 0x1780 + 64 * g;
                                  },
                                  64 });
}

TEST_CASE("shadow_record_fetch_slot_bits", "[ctest][shadow-record][timeout-60]")
{
    requireRowCopiesExactRanges({ "fetch slot", 0x18, 32, [](std::size_t s)
                                  {
                                      return unsigned(31 - s);
                                  },
                                  [](std::size_t s)
                                  {
                                      return 0x480 + 24 * s;
                                  },
                                  24 });
}

TEST_CASE("shadow_record_bool_int_bit", "[ctest][shadow-record][timeout-60]")
{
    requireRowCopiesExactRanges({ "bool and int", 0x20, 1, [](std::size_t)
                                  {
                                      return 56U;
                                  },
                                  [](std::size_t)
                                  {
                                      return std::size_t{ 0x2780 };
                                  },
                                  0xA0 });
}

TEST_CASE("shadow_record_clip_plane_bits", "[ctest][shadow-record][timeout-60]")
{
    requireRowCopiesExactRanges({ "clip plane", 0x20, 6, [](std::size_t p)
                                  {
                                      return unsigned(54 - p);
                                  },
                                  [](std::size_t p)
                                  {
                                      return 0x2820 + 16 * p;
                                  },
                                  16 });
}

TEST_CASE("shadow_record_bits_outside_the_table_copy_nothing_selected", "[ctest][shadow-record][timeout-60]")
{
    // G+0x10, the pixel bits past group 55 and the unnamed bits of G+0x18 and G+0x20 select nothing.
    auto shadow = pattern(21);
    clearDirty(shadow);
    storeDirty(shadow, 0x08, 0xFF);
    storeDirty(shadow, 0x10, ~std::uint64_t{ 0 });
    storeDirty(shadow, 0x18, ~std::uint64_t{ 0 } << 32);
    storeDirty(shadow, 0x20, ~((std::uint64_t{ 1 } << 56) | (std::uint64_t{ 0x3F } << 49)));
    const auto   running = pattern(22);
    auto         copy    = running;
    ShadowRecord record;
    BuildShadowRecord(shadow, false, record);
    REQUIRE(record.selectedBytes == 0);
    REQUIRE(ApplyShadowRecord(record, copy));
    REQUIRE(copy == expectedAfter(running, shadow, 0, 0));
}

TEST_CASE("shadow_record_carries_always_copied_areas_without_dirty_bits", "[ctest][shadow-record][timeout-60]")
{
    auto shadow = pattern(31);
    clearDirty(shadow);
    const auto   running = pattern(32);
    auto         copy    = running;
    ShadowRecord record;
    BuildShadowRecord(shadow, false, record);
    REQUIRE_FALSE(record.keyframe);
    REQUIRE(record.selectedBytes == 0);
    // Three segments: the head, the pixel float tail, and the registers through the tail.
    REQUIRE(record.used == 3 * 4 + 0x480 + 0x200 + (0x3500 - 0x2880));
    REQUIRE(ApplyShadowRecord(record, copy));
    REQUIRE(copy == expectedAfter(running, shadow, 0, 0));
    // The areas a clear bit leaves alone keep the running bytes.
    REQUIRE(std::memcmp(copy.data() + 0x480, running.data() + 0x480, 0x2580 - 0x480) == 0);
    REQUIRE(std::memcmp(copy.data() + 0x2780, running.data() + 0x2780, 0x2880 - 0x2780) == 0);
}

TEST_CASE("shadow_record_keyframe_reproduces_any_shadow", "[ctest][shadow-record][timeout-60]")
{
    auto shadow = pattern(41);
    // Dirty bits in every row do not change what a keyframe carries.
    storeDirty(shadow, 0x00, 0x00FF00FF00FF00FFULL);
    storeDirty(shadow, 0x20, ~std::uint64_t{ 0 });
    auto         running = pattern(42);
    ShadowRecord record;
    BuildShadowRecord(shadow, true, record);
    REQUIRE(record.keyframe);
    REQUIRE(record.selectedBytes == 0);
    REQUIRE(record.used == 4 + 0x3500);
    REQUIRE(ApplyShadowRecord(record, running));
    REQUIRE(running == shadow);
    ShadowMismatch mismatch;
    REQUIRE(CompareShadow(running, shadow, mismatch) == 0);
}

TEST_CASE("shadow_record_compare_reports_a_change_without_its_bit", "[ctest][shadow-record][timeout-60]")
{
    struct Change
    {
        const char* name;
        std::size_t offset;
        ShadowArea  area;
    };

    const Change changes[]{
        { "fetch slot 3", 0x480 + 24 * 3 + 8, ShadowArea::Fetch },
        { "vertex group 5", 0x780 + 64 * 5 + 12, ShadowArea::VertexFloat },
        { "pixel group 55", 0x1780 + 64 * 55 + 60, ShadowArea::PixelFloat },
        { "bool and int", 0x2780 + 0x20, ShadowArea::BoolInt },
        { "clip plane 2", 0x2820 + 16 * 2 + 4, ShadowArea::Clip },
    };
    for (const auto& change : changes)
    {
        CAPTURE(change.name);
        auto shadow = pattern(51);
        clearDirty(shadow);
        Bytes        running = shadow;
        ShadowRecord record;
        const auto   before = loadWord(shadow, change.offset);
        storeWord(shadow, change.offset, before ^ 0xA5A5A5A5U);
        // The change is in the shadow, and no dirty bit names it.
        BuildShadowRecord(shadow, false, record);
        REQUIRE(ApplyShadowRecord(record, running));
        ShadowMismatch mismatch;
        REQUIRE(CompareShadow(running, shadow, mismatch) == 1);
        REQUIRE(mismatch.words == 1);
        for (std::size_t area = 0; area < kShadowAreaCount; ++area)
            REQUIRE(mismatch.area[area] == (area == static_cast<std::size_t>(change.area) ? 1U : 0U));
        REQUIRE(mismatch.firstCount == 1);
        REQUIRE(mismatch.first[0].offset == change.offset);
        REQUIRE(mismatch.first[0].running == before);
        REQUIRE(mismatch.first[0].shadow == (before ^ 0xA5A5A5A5U));
    }
}

TEST_CASE("shadow_record_compare_ignores_changes_the_record_carries", "[ctest][shadow-record][timeout-60]")
{
    auto shadow = pattern(61);
    clearDirty(shadow);
    Bytes        running = shadow;
    ShadowRecord record;
    for (const std::size_t offset : { std::size_t{ 0x30 }, std::size_t{ 0x100 }, std::size_t{ 0x2600 }, std::size_t{ 0x2900 }, std::size_t{ 0x2B00 }, std::size_t{ 0x3100 }, std::size_t{ 0x3300 } })
        storeWord(shadow, offset, loadWord(shadow, offset) ^ 0x01010101U);
    BuildShadowRecord(shadow, false, record);
    REQUIRE(ApplyShadowRecord(record, running));
    ShadowMismatch mismatch;
    REQUIRE(CompareShadow(running, shadow, mismatch) == 0);
}

TEST_CASE("shadow_record_compare_counts_by_area_and_keeps_the_first_words", "[ctest][shadow-record][timeout-60]")
{
    // One differing word per area, at an offset inside it.
    const std::size_t offsets[kShadowAreaCount]{ 0x100, 0x500, 0x900, 0x2000, 0x2790, 0x2830, 0x2900, 0x2B00, 0x3100, 0x3300 };
    const auto        shadow  = pattern(71);
    auto              running = shadow;
    for (const auto offset : offsets)
        storeWord(running, offset, loadWord(running, offset) ^ 0xFFFFFFFFU);
    ShadowMismatch mismatch;
    REQUIRE(CompareShadow(running, shadow, mismatch) == kShadowAreaCount);
    for (std::size_t area = 0; area < kShadowAreaCount; ++area)
        REQUIRE(mismatch.area[area] == 1);
    // Eight words are kept, in ascending offset order, though ten differ.
    REQUIRE(mismatch.firstCount == kShadowMismatchWords);
    for (std::size_t i = 0; i < kShadowMismatchWords; ++i)
    {
        REQUIRE(mismatch.first[i].offset == offsets[i]);
        REQUIRE(mismatch.first[i].running == (loadWord(shadow, offsets[i]) ^ 0xFFFFFFFFU));
        REQUIRE(mismatch.first[i].shadow == loadWord(shadow, offsets[i]));
    }
    // The cursor words before 0x28 are not compared.
    auto head = shadow;
    storeWord(head, 0x10, loadWord(head, 0x10) ^ 1);
    storeWord(head, 0x24, loadWord(head, 0x24) ^ 1);
    REQUIRE(CompareShadow(head, shadow, mismatch) == 0);
    storeWord(head, 0x28, loadWord(head, 0x28) ^ 1);
    REQUIRE(CompareShadow(head, shadow, mismatch) == 1);
    REQUIRE((mismatch.first[0].offset == 0x28 && mismatch.area[static_cast<std::size_t>(ShadowArea::Head)] == 1));
}

static_assert(ShadowAreaOf(0x47F) == ShadowArea::Head && ShadowAreaOf(0x480) == ShadowArea::Fetch);
static_assert(ShadowAreaOf(0x77F) == ShadowArea::Fetch && ShadowAreaOf(0x780) == ShadowArea::VertexFloat);
static_assert(ShadowAreaOf(0x177F) == ShadowArea::VertexFloat && ShadowAreaOf(0x1780) == ShadowArea::PixelFloat);
static_assert(ShadowAreaOf(0x277F) == ShadowArea::PixelFloat && ShadowAreaOf(0x2780) == ShadowArea::BoolInt);
static_assert(ShadowAreaOf(0x281F) == ShadowArea::BoolInt && ShadowAreaOf(0x2820) == ShadowArea::Clip);
static_assert(ShadowAreaOf(0x287F) == ShadowArea::Clip && ShadowAreaOf(0x2880) == ShadowArea::Registers);
static_assert(ShadowAreaOf(0x2A6F) == ShadowArea::Registers && ShadowAreaOf(0x2A70) == ShadowArea::Mid);
static_assert(ShadowAreaOf(0x308F) == ShadowArea::Mid && ShadowAreaOf(0x3090) == ShadowArea::Bindings);
static_assert(ShadowAreaOf(0x31FF) == ShadowArea::Bindings && ShadowAreaOf(0x3200) == ShadowArea::Tail);
static_assert(ShadowAreaOf(0x34FF) == ShadowArea::Tail);

TEST_CASE("shadow_record_random_mutations_reproduce_the_shadow", "[ctest][shadow-record][timeout-60]")
{
    std::mt19937 random(0x5EED);
    auto         shadow = pattern(81);
    clearDirty(shadow);
    Bytes        running{};
    ShadowRecord record;
    BuildShadowRecord(shadow, true, record);
    REQUIRE(ApplyShadowRecord(record, running));

    std::array<std::uint64_t, 5> dirty{};
    const auto                   mutate = [&](std::size_t begin, std::size_t length)
    {
        const auto offset = begin + 4 * (random() % (length / 4));
        storeWord(shadow, offset, loadWord(shadow, offset) ^ (random() | 1U));
        return offset;
    };
    std::size_t bad = 0, firstBad = 0;
    for (std::size_t round = 0; round < 3000; ++round)
    {
        // The guest's flush consumed the previous draw's bits.
        dirty = {};
        for (auto count = 1 + random() % 6; count; --count)
        {
            switch (random() % 8)
            {
                case 0:
                    mutate(0x28, 0x480 - 0x28);
                    break;
                case 1:
                {
                    const auto slot = (mutate(0x480, 24 * 32) - 0x480) / 24;
                    dirty[3] |= std::uint64_t{ 1 } << (31 - slot);
                    break;
                }
                case 2:
                {
                    const auto group = (mutate(0x780, 64 * 64) - 0x780) / 64;
                    dirty[0] |= std::uint64_t{ 1 } << (63 - group);
                    break;
                }
                case 3:
                {
                    const auto group = (mutate(0x1780, 64 * 56) - 0x1780) / 64;
                    dirty[1] |= std::uint64_t{ 1 } << (63 - group);
                    break;
                }
                case 4:
                    mutate(0x2780, 0xA0);
                    dirty[4] |= std::uint64_t{ 1 } << 56;
                    break;
                case 5:
                {
                    const auto plane = (mutate(0x2820, 16 * 6) - 0x2820) / 16;
                    dirty[4] |= std::uint64_t{ 1 } << (54 - plane);
                    break;
                }
                case 6:
                    // The pixel float tail has no bit and is carried.
                    mutate(0x2580, 0x200);
                    break;
                default:
                    mutate(0x2880, 0x3500 - 0x2880);
                    break;
            }
        }
        // A bit with no change behind it is as harmless as a change with its bit.
        if (random() % 4 == 0)
            dirty[0] |= std::uint64_t{ 1 } << (random() % 64);
        for (std::size_t i = 0; i < dirty.size(); ++i)
            storeDirty(shadow, 8 * i, dirty[i]);
        BuildShadowRecord(shadow, false, record);
        ShadowMismatch mismatch;
        if (!ApplyShadowRecord(record, running) || CompareShadow(running, shadow, mismatch))
        {
            firstBad = bad ? firstBad : round;
            ++bad;
        }
        // The dirty qwords themselves are carried with the head.
        if (std::memcmp(running.data(), shadow.data(), 0x28) != 0)
            ++bad;
    }
    INFO("first failing round " << firstBad);
    REQUIRE(bad == 0);
}

TEST_CASE("shadow_record_buffer_is_reused_without_growth", "[ctest][shadow-record][timeout-60]")
{
    std::mt19937 random(0xB0F);
    auto         shadow = pattern(91);
    Bytes        running{};
    ShadowRecord record;
    BuildShadowRecord(shadow, true, record);
    const auto* data     = record.storage.data();
    const auto  capacity = record.storage.capacity();
    const auto  size     = record.storage.size();
    REQUIRE(size >= record.used);

    // The most segments one record can hold: every other group, slot and plane.
    auto worst = pattern(92);
    storeDirty(worst, 0x00, 0x5555555555555555ULL);
    storeDirty(worst, 0x08, 0x5555555555555555ULL);
    storeDirty(worst, 0x18, 0x0000000055555555ULL);
    storeDirty(worst, 0x20, (std::uint64_t{ 1 } << 56) | (std::uint64_t{ 0x15 } << 49));
    BuildShadowRecord(worst, false, record);
    REQUIRE(record.used <= kShadowRecordCapacity);
    REQUIRE(ApplyShadowRecord(record, running));

    for (std::size_t round = 0; round < 400; ++round)
    {
        auto next = pattern(100 + static_cast<std::uint32_t>(round));
        for (std::size_t offset = 0; offset < 0x28; offset += 8)
            storeDirty(next, offset, (std::uint64_t{ random() } << 32) | random());
        BuildShadowRecord(next, round % 7 == 0, record);
        REQUIRE(record.used <= kShadowRecordCapacity);
        REQUIRE(ApplyShadowRecord(record, running));
        REQUIRE(record.storage.data() == data);
        REQUIRE(record.storage.capacity() == capacity);
        REQUIRE(record.storage.size() == size);
    }
    BuildShadowRecord(worst, false, record);
    REQUIRE(record.storage.data() == data);
}

TEST_CASE("shadow_record_apply_refuses_a_malformed_record", "[ctest][shadow-record][timeout-60]")
{
    Bytes        running = pattern(111);
    const auto   before  = running;
    ShadowRecord record;
    record.storage.assign(16, 0);
    // A segment that runs past the shadow.
    const std::uint16_t offset = 0x34FE, length = 4;
    std::memcpy(record.storage.data(), &offset, 2);
    std::memcpy(record.storage.data() + 2, &length, 2);
    record.used = 8;
    REQUIRE_FALSE(ApplyShadowRecord(record, running));
    REQUIRE(running == before);
    // A header with its payload missing.
    record.used                = 6;
    const std::uint16_t inside = 0x100;
    std::memcpy(record.storage.data(), &inside, 2);
    REQUIRE_FALSE(ApplyShadowRecord(record, running));
    REQUIRE(running == before);
    record.used = 2;
    REQUIRE_FALSE(ApplyShadowRecord(record, running));
    // A length that claims more than the buffer holds.
    record.used = static_cast<std::uint32_t>(record.storage.size() + 1);
    REQUIRE_FALSE(ApplyShadowRecord(record, running));
    REQUIRE(running == before);
}

TEST_CASE("shadow_record_counts_line", "[ctest][shadow-record][timeout-60]")
{
    ShadowRecordStats stats;
    REQUIRE(FormatShadowRecordCounts(stats.Snapshot()).starts_with("records=0 keyframes=0 "));
    stats.NoteRecord(true, 0x3504, 0);
    stats.NoteRecord(false, 0x1000, 0x180);
    stats.NoteCapture(500);
    stats.NoteCapture(700);
    stats.NoteVerified();
    stats.NoteVerified();
    stats.NoteVerified();
    ShadowMismatch mismatch;
    mismatch.words                                                  = 3;
    mismatch.area[static_cast<std::size_t>(ShadowArea::PixelFloat)] = 2;
    mismatch.area[static_cast<std::size_t>(ShadowArea::Fetch)]      = 1;
    stats.NoteMismatch(mismatch, { true, false, true });
    stats.NoteMismatch(mismatch, {});
    stats.NoteUnreadable();
    stats.NoteEviction();
    stats.NoteEviction();
    const auto counts = stats.Snapshot();
    REQUIRE((counts.records == 2 && counts.keyframes == 1 && counts.recordBytes == 0x3504 + 0x1000 && counts.selectedBytes == 0x180));
    REQUIRE((counts.captureNanoseconds == 1200 && counts.captureSamples == 2 && counts.verified == 3));
    REQUIRE((counts.mismatchRecords == 2 && counts.mismatchWords == 6));
    REQUIRE((counts.afterClear == 1 && counts.afterResolve == 0 && counts.shaderChanged == 1 && counts.none == 1 && counts.unreadable == 1 && counts.evictions == 2));
    const auto line = FormatShadowRecordCounts(counts);
    for (const char* field : { "records=2 ", "keyframes=1 ", "record_bytes=17668 ", "selected_bytes=384 ", "capture_ns=1200 ", "capture_samples=2 ", "verified=3 ", "mismatch_records=2 ", "mismatch_words=6 ", "words_head=0 ", "words_fetch=2 ", "words_vs_float=0 ", "words_ps_float=4 ", "words_bool_int=0 ", "words_clip=0 ", "words_registers=0 ", "words_mid=0 ", "words_bindings=0 ", "words_tail=0 ", "after_clear=1 ", "after_resolve=0 ", "shader_changed=1 ", "none=1 ", "unreadable=1 ", "evictions=2" })
    {
        CAPTURE(field, line);
        REQUIRE(line.find(field) != std::string::npos);
    }
    REQUIRE(DescribeShadowCause({}) == "none");
    REQUIRE(DescribeShadowCause({ true, true, true }) == "after_clear+after_resolve+shader_changed");
}
