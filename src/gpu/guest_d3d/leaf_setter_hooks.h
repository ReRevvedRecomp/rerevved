#pragma once

#include "guest_api_census.h"

#include <cstdint>

// The leaf D3D setters call nothing but register save/restore stubs, so no stop check, wait or ring write
// is reachable inside them; they are unhooked by default and REREVVED_HOOK_LEAF_SETTERS=1 hooks them for
// diagnostics. The preprocessor cannot ask a constexpr, so each CensusLeaf and RouteLeaf row static_asserts this predicate.
#ifndef REREVVED_HOOK_LEAF_SETTERS
#define REREVVED_HOOK_LEAF_SETTERS 0
#endif

namespace rerevved::gpu::guest_d3d
{

inline constexpr bool kHookLeafSetters = REREVVED_HOOK_LEAF_SETTERS != 0;

constexpr bool LeafSetterHook(std::uint32_t address) noexcept
{
    const auto entry = FindGuestApiEntry(address);
    return entry.has_value() && entry->leaf;
}

constexpr bool LeafSetterUnhooked(std::uint32_t address) noexcept
{
    return !kHookLeafSetters && LeafSetterHook(address);
}

} // namespace rerevved::gpu::guest_d3d
