#pragma once

#include "native_frame_assembler.h"
#include "solid_draw_adapter.h"

#include <optional>

namespace rerevved::gpu::guest_d3d
{

std::optional<NativeDrawReplayScissor> SceneQuadCoverage(const NativeDrawReplayRecipe& draw);

// Catalog hash of guest VS F65866A40B248418 after the family links and fetch-patches it.
// The catalog entry names it `vertex_hash`.
inline constexpr std::uint64_t kSceneCompositeVertexHash = 0x96DCE6C1AB07E076ULL;

inline constexpr std::uint64_t kPackSceneCompositeVertexHash = 0xE640B7B733755D21ULL;

// Fog key 62663883, VS F65866A4/PS F6CF41BE.
std::optional<NativeDrawReplayScissor> SceneCompositeCoverage(const NativeDrawReplayRecipe& draw);

// Honors G+0x293C alpha-test and alpha-to-mask state; the recipe omits those fields.
NativeFrameDrawCoverage MakeSceneDrawCoverage(ReadMemory read);

std::optional<NativeFrameDrawCover> SceneDrawCoverageWords(const NativeDrawReplayRecipe& draw, std::uint32_t g, const GuestWordReader& read);

} // namespace rerevved::gpu::guest_d3d
