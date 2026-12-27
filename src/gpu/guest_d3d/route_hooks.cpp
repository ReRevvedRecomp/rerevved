#include "developer_hooks.h"
#include "leaf_setter_hooks.h"

#include "drain_census.h"
#include "lowerer_consume.h"
#include "native_draw_hook.h"
#include "original_census.h"
#include "owned_state_hooks.h"
#include "resolve_consume.h"
#include "resource_mirror_hooks.h"
#include "ring_stubs.h"

#include "gpu/completion/guest_progress_hooks.h"

#if REREVVED_DEVELOPER
#include "gpu/diagnostics/route_effect_trace.h"
#endif

#include <rex/hook.h>

namespace
{

template <std::uint32_t Address>
void CountRouteEnter([[maybe_unused]] std::uint32_t lr) noexcept
{
    namespace census = rerevved::gpu::guest_d3d;
    if constexpr (census::RoutedCensusEntry(Address) != census::CensusEntry::Count)
    {
        census::CountCensusEnter(census::RoutedCensusEntry(Address));
        census::CountCensusCaller(census::RoutedCensusEntry(Address), lr);
        if constexpr (Address == 0x826A2B58 || Address == 0x826A3608)
            census::CountCensusOriginal(census::RoutedCensusEntry(Address), census::CensusCause::NoConsume);
    }
}

} // namespace

#if REREVVED_DEVELOPER

// The scene observation body is expanded at each call site so neither the disabled nor the
// enabled path depends on the compiler inlining a helper.
#define ROUTE_HOOK_BODY(address)                                                                           \
    if constexpr (rerevved::gpu::diagnostics::SceneEntryObserved(0x##address))                             \
    {                                                                                                      \
        if (auto* scene = rerevved::gpu::diagnostics::sceneCaptureSession.load(std::memory_order_relaxed)) \
        {                                                                                                  \
            std::atomic_thread_fence(std::memory_order_acquire);                                           \
            struct SceneEndGuard                                                                           \
            {                                                                                              \
                rerevved::gpu::diagnostics::SceneHookToken token;                                          \
                const PPCContext&                          context;                                        \
                ~SceneEndGuard()                                                                           \
                {                                                                                          \
                    if (token.session)                                                                     \
                        rerevved::gpu::diagnostics::EndSceneEntry(token, context);                         \
                }                                                                                          \
            } guard{ rerevved::gpu::diagnostics::BeginSceneEntry(scene, 0x##address, ctx), ctx };          \
            __imp__sub_##address(ctx, base);                                                               \
            return;                                                                                        \
        }                                                                                                  \
    }                                                                                                      \
    __imp__sub_##address(ctx, base)

#define ROUTE_HOOK_RUN(address)                                                             \
    if (rerevved::gpu::diagnostics::TraceRouteEntry(                                        \
            rerevved::gpu::diagnostics::RouteFunction::sub_##address, ctx.lr)) [[unlikely]] \
    {                                                                                       \
        struct EffectEndGuard                                                               \
        {                                                                                   \
            rerevved::gpu::diagnostics::RouteEffectReaderToken token;                       \
            ~EffectEndGuard()                                                               \
            {                                                                               \
                if (token.recorder)                                                         \
                    rerevved::gpu::diagnostics::EndRouteEffectReader(token);                \
            }                                                                               \
        } effect{ rerevved::gpu::diagnostics::BeginRouteEffectReader(0x##address, ctx) };   \
        ROUTE_HOOK_BODY(address);                                                           \
        return;                                                                             \
    }                                                                                       \
    ROUTE_HOOK_BODY(address)

#else

#define ROUTE_HOOK_RUN(address) __imp__sub_##address(ctx, base)

#endif

// Progress observers run before ring stubs so the ledger sees fences and callbacks; replacing
// Original skips later observers.
#define ROUTE_HOOK_New(address)                                                                                             \
    REX_EXTERN(__imp__sub_##address);                                                                                       \
    REX_HOOK_RAW(sub_##address)                                                                                             \
    {                                                                                                                       \
        [[maybe_unused]] const rerevved::gpu::guest_d3d::HookDepthGuard hookDepth(                                          \
            rerevved::gpu::guest_d3d::RouteHookFamily(0x##address));                                                        \
        [[maybe_unused]] const auto ownedRoot  = rerevved::gpu::guest_d3d::ObserveOwnedRoot<0x##address>(ctx);              \
        [[maybe_unused]] const auto ownedState = rerevved::gpu::guest_d3d::ObserveOwnedState<0x##address>(ctx);             \
        rerevved::gpu::guest_d3d::NoteThreadBody(0x##address);                                                              \
        CountRouteEnter<0x##address>(static_cast<std::uint32_t>(ctx.lr));                                                   \
        [[maybe_unused]] const auto ringWait =                                                                              \
            rerevved::gpu::guest_d3d::ObserveRingWait<0x##address>(ctx.r3.u32, ctx.lr, ctx.r4.u32);                         \
        [[maybe_unused]] const auto completionProbe  = rerevved::gpu::guest_d3d::ObserveCompletionRoute<0x##address>(ctx);  \
        [[maybe_unused]] const auto tilingEndCall    = rerevved::gpu::guest_d3d::ObserveTilingEndCall<0x##address>(ctx);    \
        [[maybe_unused]] const auto tilingDependency = rerevved::gpu::guest_d3d::ObserveTilingDependency<0x##address>(ctx); \
        [[maybe_unused]] const auto guestApiCall =                                                                          \
            rerevved::gpu::guest_d3d::CountGuestApiCall<0x##address>();                                                     \
        [[maybe_unused]] const auto resourceMirror =                                                                        \
            rerevved::gpu::guest_d3d::ObserveResourceMirror<0x##address>(ctx);                                              \
        rerevved::gpu::guest_d3d::ObserveDrainCensusEntry<0x##address>(ctx);                                                \
        rerevved::gpu::completion::ObserveGuestProgress<0x##address>(ctx);                                                  \
        if constexpr (0x##address == 0x8269BF40)                                                                            \
            rerevved::gpu::guest_d3d::ObserveTilingRootEmit(ctx.r3.u32, ctx.r6.u32, ctx.r7.u32);                            \
        if constexpr (rerevved::gpu::guest_d3d::RingStubEntry(0x##address))                                                 \
        {                                                                                                                   \
            if (!rerevved::gpu::guest_d3d::ringStubsActive.load(std::memory_order_relaxed))                                 \
                rerevved::gpu::guest_d3d::CountCensusOriginal(                                                              \
                    rerevved::gpu::guest_d3d::RoutedCensusEntry(0x##address),                                               \
                    rerevved::gpu::guest_d3d::CensusCause::Inactive);                                                       \
            else if (rerevved::gpu::guest_d3d::RunRingStub(0x##address, ctx, base)) [[unlikely]]                            \
            {                                                                                                               \
                completionProbe.Stubbed();                                                                                  \
                rerevved::gpu::guest_d3d::NoteOwnedPath(rerevved::gpu::guest_d3d::OwnedPath::RingStubConsumed);             \
                return;                                                                                                     \
            }                                                                                                               \
        }                                                                                                                   \
        if constexpr (rerevved::gpu::guest_d3d::ResolveConsumeEntry(0x##address))                                           \
        {                                                                                                                   \
            rerevved::gpu::guest_d3d::NoteShadowRecordEvent(rerevved::gpu::guest_d3d::ShadowRecordEvent::Resolve);          \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ResolveEnter);                                             \
            if (!rerevved::gpu::guest_d3d::ResolveConsumeRequested())                                                       \
                rerevved::gpu::guest_d3d::CountCensusOriginal(                                                              \
                    rerevved::gpu::guest_d3d::RoutedCensusEntry(0x##address),                                               \
                    rerevved::gpu::guest_d3d::CensusCause::Off);                                                            \
            else if (rerevved::gpu::completion::detail::ConsumeGuestResolve(                                                \
                         ctx,                                                                                               \
                         rerevved::gpu::guest_d3d::DeveloperRecorderActive())) [[unlikely]]                                 \
            {                                                                                                               \
                ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ResolveConsumed);                                      \
                return;                                                                                                     \
            }                                                                                                               \
        }                                                                                                                   \
        if constexpr (rerevved::gpu::guest_d3d::ResolveConsumeEntry(0x##address))                                           \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ResolveOriginal);                                          \
        [[maybe_unused]] const auto nativeDraw =                                                                            \
            rerevved::gpu::guest_d3d::ObserveNativeDraw<0x##address>(ctx, base);                                            \
        [[maybe_unused]] const auto shaderHarvest =                                                                         \
            rerevved::gpu::guest_d3d::ObserveShaderHarvestEntry<0x##address>(ctx);                                          \
        if constexpr (rerevved::gpu::guest_d3d::LowererConsumeEntry(0x##address))                                           \
        {                                                                                                                   \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::LowererEnter);                                             \
            if (!rerevved::gpu::guest_d3d::LowererConsumeRequested())                                                       \
                rerevved::gpu::guest_d3d::CountCensusOriginal(                                                              \
                    rerevved::gpu::guest_d3d::RoutedCensusEntry(0x##address),                                               \
                    rerevved::gpu::guest_d3d::CensusCause::Off);                                                            \
            else if (rerevved::gpu::guest_d3d::ConsumeLowerer(                                                              \
                         nativeDraw,                                                                                        \
                         ctx,                                                                                               \
                         rerevved::gpu::guest_d3d::DeveloperRecorderActive())) [[unlikely]]                                 \
            {                                                                                                               \
                ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::LowererConsumed);                                      \
                return;                                                                                                     \
            }                                                                                                               \
        }                                                                                                                   \
        if constexpr (rerevved::gpu::guest_d3d::LowererConsumeEntry(0x##address))                                           \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::LowererOriginal);                                          \
        [[maybe_unused]] const auto lowererExit =                                                                           \
            rerevved::gpu::guest_d3d::ObserveLowererExit<0x##address>(ctx);                                                 \
        ROUTE_HOOK_RUN(address);                                                                                            \
    }
#define ROUTE_HOOK_Existing(address)
#if REREVVED_HOOK_LEAF_SETTERS
#define ROUTE_HOOK_Leaf(address) ROUTE_HOOK_New(address)
#else
#define ROUTE_HOOK_Leaf(address) \
    static_assert(rerevved::gpu::guest_d3d::LeafSetterUnhooked(0x##address), "unmarked leaf setter");
#endif
#define ROUTE_ENTRY(address, groups, mode) ROUTE_HOOK_##mode(address)
#include "route_entries.inc"
#undef ROUTE_ENTRY
#undef ROUTE_HOOK_Leaf
#undef ROUTE_HOOK_Existing
#undef ROUTE_HOOK_New
#undef ROUTE_HOOK_RUN
#if REREVVED_DEVELOPER
#undef ROUTE_HOOK_BODY
#endif
