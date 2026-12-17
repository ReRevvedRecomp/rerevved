#include "developer_hooks.h"
#include "drain_census.h"
#include "leaf_setter_hooks.h"
#include "resource_mirror_hooks.h"

#include "clear_consume.h"
#include "native_draw_families.h"
#include "native_draw_hook.h"
#include "original_census.h"
#include "owned_state_hooks.h"
#include "ring_stubs.h"
#include "set_predication_consume.h"

#include "gpu/completion/guest_progress_hooks.h"

#include <rex/hook.h>

// Only Clear 0x826A2970 and SetPredication 0x8269CD20 may consume after progress setup; the SetPredication
// exit probe follows the consume, so consumed calls are never probed.
#define GUEST_API_HOOK_Census(address)                                                                                  \
    REX_EXTERN(__imp__sub_##address);                                                                                   \
    REX_HOOK_RAW(sub_##address)                                                                                         \
    {                                                                                                                   \
        [[maybe_unused]] const rerevved::gpu::guest_d3d::HookDepthGuard hookDepth(                                      \
            rerevved::gpu::guest_d3d::HookFamily::GuestApi);                                                            \
        [[maybe_unused]] const auto ownedState = rerevved::gpu::guest_d3d::ObserveOwnedState<0x##address>(ctx);         \
        [[maybe_unused]] const auto setPredicationCall =                                                                \
            rerevved::gpu::guest_d3d::ObserveSetPredicationCall<0x##address>(ctx);                                      \
        [[maybe_unused]] const auto guestApiCall = rerevved::gpu::guest_d3d::CountGuestApiCall<0x##address>();          \
        if constexpr (0x##address == 0x826945E8)                                                                        \
            rerevved::gpu::guest_d3d::ObserveGuestVertexShader(ctx.r3.u32);                                             \
        [[maybe_unused]] const auto resourceMirror = rerevved::gpu::guest_d3d::ObserveResourceMirror<0x##address>(ctx); \
        rerevved::gpu::guest_d3d::ObserveDrainCensusEntry<0x##address>(ctx);                                            \
        rerevved::gpu::completion::ObserveGuestProgress<0x##address>(ctx);                                              \
        if constexpr (rerevved::gpu::guest_d3d::ClearConsumeEntry(0x##address))                                         \
        {                                                                                                               \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ClearEnter);                                           \
            rerevved::gpu::guest_d3d::CountCensusEnter(rerevved::gpu::guest_d3d::CensusEntry::Clear);                   \
            rerevved::gpu::guest_d3d::NoteShadowRecordEvent(rerevved::gpu::guest_d3d::ShadowRecordEvent::Clear);        \
            if (!rerevved::gpu::guest_d3d::ClearConsumeRequested()) [[likely]]                                          \
                rerevved::gpu::guest_d3d::CountCensusOriginal(                                                          \
                    rerevved::gpu::guest_d3d::CensusEntry::Clear,                                                       \
                    rerevved::gpu::guest_d3d::CensusCause::Off);                                                        \
            else if (rerevved::gpu::completion::detail::ConsumeGuestClear(                                              \
                         ctx,                                                                                           \
                         rerevved::gpu::guest_d3d::DeveloperRecorderActive())) [[unlikely]]                             \
            {                                                                                                           \
                ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ClearConsumed);                                    \
                return;                                                                                                 \
            }                                                                                                           \
        }                                                                                                               \
        if constexpr (rerevved::gpu::guest_d3d::SetPredicationConsumeEntry(0x##address))                                \
        {                                                                                                               \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::SetPredicationEnter);                                  \
            rerevved::gpu::guest_d3d::CountCensusEnter(rerevved::gpu::guest_d3d::CensusEntry::SetPredication);          \
            if (!rerevved::gpu::guest_d3d::SetPredicationConsumeRequested()) [[likely]]                                 \
                rerevved::gpu::guest_d3d::CountCensusOriginal(                                                          \
                    rerevved::gpu::guest_d3d::CensusEntry::SetPredication,                                              \
                    rerevved::gpu::guest_d3d::CensusCause::Off);                                                        \
            else if (rerevved::gpu::guest_d3d::ConsumeSetPredication(                                                   \
                         ctx,                                                                                           \
                         rerevved::gpu::guest_d3d::RingStubsReady(ctx.r3.u32),                                          \
                         rerevved::gpu::guest_d3d::DeveloperRecorderActive())) [[unlikely]]                             \
            {                                                                                                           \
                ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::SetPredicationConsumed);                           \
                return;                                                                                                 \
            }                                                                                                           \
        }                                                                                                               \
        if constexpr (rerevved::gpu::guest_d3d::ClearConsumeEntry(0x##address))                                         \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::ClearOriginal);                                        \
        if constexpr (rerevved::gpu::guest_d3d::SetPredicationConsumeEntry(0x##address))                                \
            ownedState.Note(rerevved::gpu::guest_d3d::OwnedPath::SetPredicationOriginal);                               \
        [[maybe_unused]] const auto setPredicationExit =                                                                \
            rerevved::gpu::guest_d3d::ObserveSetPredicationExit<0x##address>(ctx);                                      \
        setPredicationCall.Original();                                                                                  \
        __imp__sub_##address(ctx, base);                                                                                \
    }
#define GUEST_API_HOOK_Route(address)
#define GUEST_API_HOOK_Raw(address)
#define GUEST_API_HOOK_RouteLeaf(address) \
    static_assert(rerevved::gpu::guest_d3d::LeafSetterHook(0x##address), "unmarked leaf setter");
#if REREVVED_HOOK_LEAF_SETTERS
#define GUEST_API_HOOK_CensusLeaf(address) GUEST_API_HOOK_Census(address)
#else
#define GUEST_API_HOOK_CensusLeaf(address) \
    static_assert(rerevved::gpu::guest_d3d::LeafSetterUnhooked(0x##address), "unmarked leaf setter");
#endif
#define GUEST_API_ENTRY(address, role, name, hook) GUEST_API_HOOK_##hook(address)
#include "guest_api_entries.inc"
#undef GUEST_API_ENTRY
#undef GUEST_API_HOOK_CensusLeaf
#undef GUEST_API_HOOK_RouteLeaf
#undef GUEST_API_HOOK_Raw
#undef GUEST_API_HOOK_Route
#undef GUEST_API_HOOK_Census
