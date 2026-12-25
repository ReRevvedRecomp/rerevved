#include "custom_civilization_figure.h"

#include <algorithm>

namespace rerevved::custom_civilization_figure
{

std::string Manifest(std::string_view figure)
{
    return std::string(figure) + ".xml";
}

std::string_view AppliedFigure(const custom_civilization::Definition& definition, const HasEntry& hasEntry)
{
    if (definition.leaderFigure.empty() || !hasEntry(Manifest(definition.leaderFigure)))
    {
        return {};
    }
    return definition.leaderFigure;
}

std::optional<std::string> ManifestForStem(std::string_view stem, std::span<const std::string_view> figures)
{
    if (stem.empty() || std::ranges::find(figures, stem) == figures.end())
    {
        return std::nullopt;
    }
    return Manifest(stem);
}

} // namespace rerevved::custom_civilization_figure
