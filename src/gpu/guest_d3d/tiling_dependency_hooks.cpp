#include <rex/hook.h>
#include <rex/ppc/context.h>

#include "original_census.h"
#include "tiling_probe.h"

REX_EXTERN(__imp__sub_826A9810);
REX_EXTERN(__imp__sub_8268CF60);

REX_HOOK_RAW(sub_826A9810)
{
    [[maybe_unused]] const rerevved::gpu::guest_d3d::HookDepthGuard hookDepth(rerevved::gpu::guest_d3d::HookFamily::Aux);
    const rerevved::gpu::guest_d3d::TilingDependencyScope           scope(rerevved::gpu::guest_d3d::TilingDependencySite::SinkDispatch, ctx);
    __imp__sub_826A9810(ctx, base);
}

REX_HOOK_RAW(sub_8268CF60)
{
    [[maybe_unused]] const rerevved::gpu::guest_d3d::HookDepthGuard hookDepth(rerevved::gpu::guest_d3d::HookFamily::Aux);
    const rerevved::gpu::guest_d3d::TilingDependencyScope           scope(rerevved::gpu::guest_d3d::TilingDependencySite::Suspend, ctx);
    __imp__sub_8268CF60(ctx, base);
}
