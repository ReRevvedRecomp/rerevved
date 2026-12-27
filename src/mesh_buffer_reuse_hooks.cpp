#include "mesh_buffer_reuse.h"

#include <cstdint>
#include <mutex>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(mesh_buffer_reuse, true, "ReRevved", "Build a fur mesh's buffers once per fur update and reuse them for the remaining shell passes");

namespace
{

namespace mbr = rerevved::mesh_buffer_reuse;

// Packs before the one log line that shows the reuse rate.
constexpr uint64_t kReportAtPacks = 64;

std::mutex       g_mutex;
mbr::PackTracker g_reuse;

bool LoadWord(uint32_t address, uint32_t& value)
{
    auto* kernel = REX_KERNEL_STATE();
    auto* memory = kernel ? kernel->memory() : nullptr;
    if (!memory)
    {
        return false;
    }
    auto* heap = memory->LookupHeap(address);
    if (!heap || heap->QueryRangeAccess(address, address + 3) == rex::memory::PageAccess::kNoAccess)
    {
        return false;
    }
    value = rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<const uint8_t*>(address));
    return true;
}

} // namespace

// Updates count with the setting off, so turning it on never reuses an older pack.
void RecordFurMeshUpdate(PPCRegister& furObject)
{
    uint32_t geometry = 0;
    uint32_t data     = 0;
    if (!LoadWord(furObject.u32 + mbr::kFurGeometryOffset, geometry) || !LoadWord(geometry + mbr::kGeometryDataOffset, data) || data == 0)
    {
        return;
    }
    const std::lock_guard lock(g_mutex);
    g_reuse.Updated(data);
}

// True takes the uploader's static-data return, which leaves the buffer set as it is.
bool ReuseMeshBuffers(PPCRegister& declaration, PPCRegister& data, PPCRegister& buffers)
{
    auto* kernel = REX_KERNEL_STATE();
    auto* memory = kernel ? kernel->memory() : nullptr;
    if (!memory || !REXCVAR_GET(mesh_buffer_reuse))
    {
        return false;
    }
    // The hooked instruction loads this halfword, so it is readable.
    const auto  flags = rex::memory::load_and_swap<uint16_t>(memory->TranslateVirtual<const uint8_t*>(data.u32 + mbr::kDataFlagsOffset));
    mbr::Totals totals;
    mbr::Pass   pass = mbr::Pass::Untracked;
    {
        const std::lock_guard lock(g_mutex);
        pass   = g_reuse.Visit(data.u32, flags, buffers.u32, declaration.u32);
        totals = g_reuse.GetTotals();
    }
    if (pass == mbr::Pass::Pack && totals.packed == kReportAtPacks)
    {
        REXLOG_INFO("Mesh buffer reuse: packed={} reused={}", totals.packed, totals.reused);
    }
    return pass == mbr::Pass::Reuse;
}
