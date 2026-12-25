#pragma once

// The 3D leader figure of a custom civilization in the leader scenes. A
// civilization with its own figure names a stem no retail leader uses, and the
// manifest lookup maps that stem to the figure's manifest in a mod archive.
// Every other civilization keeps the stand-in leader.

#include "custom_civilization_definition.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <rex/ppc.h>

namespace rerevved::custom_civilization_figure
{

// Whether a registered mod archive holds the file.
using HasEntry = std::function<bool(std::string_view)>;

std::string Manifest(std::string_view figure);

// The figure the civilization shows, or empty for the stand-in: `leader_figure`
// is set and a registered archive holds its manifest.
std::string_view AppliedFigure(const custom_civilization::Definition& definition, const HasEntry& hasEntry);

// The manifest of a stem that is one of the applied figures; nullopt for any other stem.
std::optional<std::string> ManifestForStem(std::string_view stem, std::span<const std::string_view> figures);

} // namespace rerevved::custom_civilization_figure

void CivProbeLeaderStem(PPCRegister& civilization, PPCRegister& stem);
