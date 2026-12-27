#include "clear_derive.h"
#include "developer_hooks.h"
#include "lowerer_derive.h"
#include "original_census.h"
#include "resolve_derive.h"
#include "ring_stubs.h"
#include "window_writer_consume.h"

#include <rex/hook.h>

// native_consume_window_writer may replace 0x8268D3A0 only for a known exit; consume runs first, so consumed calls are never probed.
REX_EXTERN(__imp__sub_8268D3A0);

REX_HOOK_RAW(sub_8268D3A0)
{
    [[maybe_unused]] const rerevved::gpu::guest_d3d::HookDepthGuard hookDepth(rerevved::gpu::guest_d3d::HookFamily::WindowWriter);
    auto* const                                                     memory = rerevved::gpu::guest_d3d::GuestRingMemory();
    rerevved::gpu::guest_d3d::CountCensusEnter(rerevved::gpu::guest_d3d::CensusEntry::WindowWriter);
    if (!rerevved::gpu::guest_d3d::WindowWriterConsumeRequested()) [[likely]]
        rerevved::gpu::guest_d3d::CountCensusOriginal(rerevved::gpu::guest_d3d::CensusEntry::WindowWriter, rerevved::gpu::guest_d3d::CensusCause::Off);
    else if (rerevved::gpu::guest_d3d::ConsumeWindowWriter(
                 ctx,
                 memory,
                 rerevved::gpu::guest_d3d::DeveloperRecorderActive() ||
                     rerevved::gpu::guest_d3d::ClearDeriveCheckRequested() ||
                     rerevved::gpu::guest_d3d::ClearEffectCheckRequested() ||
                     rerevved::gpu::guest_d3d::ResolveDeriveCheckRequested() ||
                     rerevved::gpu::guest_d3d::ResolveEffectCheckRequested() ||
                     rerevved::gpu::guest_d3d::LowererExitCheckRequested())) [[unlikely]]
        return;
    [[maybe_unused]] const rerevved::gpu::guest_d3d::WindowWriterExitProbe windowWriterExit(ctx, memory);
    __imp__sub_8268D3A0(ctx, base);
}
