#include "cvar_scope.hpp"
#include "mesh_buffer_reuse.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <filesystem>

#include <rex/cvar.h>
#include <rex/kernel/init.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

REXCVAR_DECLARE(bool, mesh_buffer_reuse);

void RecordFurMeshUpdate(PPCRegister& furObject);
bool ReuseMeshBuffers(PPCRegister& declaration, PPCRegister& data, PPCRegister& buffers);

namespace mbr = rerevved::mesh_buffer_reuse;

TEST_CASE("mesh_buffer_reuse_packs_once_per_update", "[ctest][mesh-buffer-reuse]")
{
    constexpr uint32_t kData        = 0x40001000;
    constexpr uint32_t kBuffers     = 0x40002000;
    constexpr uint32_t kDeclaration = 0x40003000;
    mbr::PackTracker   reuse;

    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Untracked);

    reuse.Updated(kData);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Pack);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Reuse);
    CHECK(reuse.Visit(kData + 4, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Untracked);

    reuse.Updated(kData);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Pack);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers, kDeclaration) == mbr::Pass::Reuse);

    // Another buffer set or shader declaration holds no pack of this data.
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers + 4, kDeclaration) == mbr::Pass::Pack);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers + 4, kDeclaration + 4) == mbr::Pass::Pack);
    CHECK(reuse.Visit(kData, mbr::kVolatile, kBuffers + 4, kDeclaration + 4) == mbr::Pass::Reuse);

    const mbr::Totals totals = reuse.GetTotals();
    CHECK(totals.packed == 4);
    CHECK(totals.reused == 3);
}

TEST_CASE("mesh_buffer_reuse_stops_tracking_a_mesh_without_updates", "[ctest][mesh-buffer-reuse]")
{
    constexpr uint32_t kData = 0x40001000;
    mbr::PackTracker   reuse;

    reuse.Updated(kData);
    CHECK(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Pack);
    for (uint32_t visit = 1; visit < mbr::kVisitsWithoutUpdate; ++visit)
    {
        REQUIRE(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Reuse);
    }
    CHECK(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Untracked);
    CHECK(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Untracked);

    // Static data at the address of a freed fur mesh ends tracking at once.
    reuse.Updated(kData);
    CHECK(reuse.Visit(kData, mbr::kVolatile | 0x0FFF, 1, 2) == mbr::Pass::Pack);
    CHECK(reuse.Visit(kData, 0x4000, 1, 2) == mbr::Pass::Untracked);
    CHECK(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Untracked);

    // An update between frames keeps the mesh tracked.
    reuse.Updated(kData);
    for (uint32_t frame = 0; frame < 3; ++frame)
    {
        CHECK(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Pack);
        for (uint32_t pass = 1; pass < 20; ++pass)
        {
            REQUIRE(reuse.Visit(kData, mbr::kVolatile, 1, 2) == mbr::Pass::Reuse);
        }
        reuse.Updated(kData);
    }
}

TEST_CASE("mesh_buffer_reuse_hooks_track_the_updated_data_and_follow_the_setting", "[ctest][mesh-buffer-reuse]")
{
    REREVVED_RESTORE_CVAR(mesh_buffer_reuse);
    rex::Runtime runtime(std::filesystem::path{});
    REQUIRE(runtime.Setup(rex::RuntimeConfig{
                .kernel_init = rex::kernel::InitializeKernel,
                .tool_mode   = true,
            }) == 0);
    auto*              memory = runtime.memory();
    constexpr uint32_t kPage  = 0x830E0000;
    auto*              heap   = memory->LookupHeap(kPage);
    REQUIRE((heap && heap->AllocFixed(kPage, 0x10000, 0x10000, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit, rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite)));
    constexpr uint32_t kFurObject   = kPage;
    constexpr uint32_t kGeometry    = kPage + 0x100;
    constexpr uint32_t kData        = kPage + 0x400;
    constexpr uint32_t kOtherData   = kPage + 0x500;
    constexpr uint32_t kBuffers     = kPage + 0x600;
    constexpr uint32_t kDeclaration = kPage + 0x700;
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(kFurObject + mbr::kFurGeometryOffset), kGeometry);
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(kGeometry + mbr::kGeometryDataOffset), kData);
    rex::memory::store_and_swap<uint16_t>(memory->TranslateVirtual<uint8_t*>(kData + mbr::kDataFlagsOffset), mbr::kVolatile);

    auto update = [](uint32_t object)
    {
        PPCRegister furObject{};
        furObject.u64 = object;
        RecordFurMeshUpdate(furObject);
        CHECK(furObject.u64 == object);
    };
    auto reuse = [](uint32_t vertexData)
    {
        PPCRegister declaration{}, data{}, buffers{};
        declaration.u64 = kDeclaration;
        data.u64        = vertexData;
        buffers.u64     = kBuffers;

        const bool result = ReuseMeshBuffers(declaration, data, buffers);
        CHECK(declaration.u64 == kDeclaration);
        CHECK(data.u64 == vertexData);
        CHECK(buffers.u64 == kBuffers);
        return result;
    };

    // An object outside guest memory is ignored.
    update(0x1000);
    CHECK_FALSE(reuse(kData));
    update(kFurObject);
    CHECK_FALSE(reuse(kData));
    CHECK(reuse(kData));
    CHECK_FALSE(reuse(kOtherData));
    update(kFurObject);
    CHECK_FALSE(reuse(kData));
    CHECK(reuse(kData));

    // With the setting off every pass packs; an update made meanwhile still forces a pack once it is on again.
    REQUIRE(rex::cvar::SetFlagByName("mesh_buffer_reuse", "false"));
    CHECK_FALSE(reuse(kData));
    update(kFurObject);
    CHECK_FALSE(reuse(kData));
    REQUIRE(rex::cvar::SetFlagByName("mesh_buffer_reuse", "true"));
    CHECK_FALSE(reuse(kData));
    CHECK(reuse(kData));
}
