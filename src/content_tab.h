#pragma once

// Content sections and the Gameplay section edit one saved load order; content
// packages come first.

#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/system/mod_catalog.h>

namespace rerevved::content_tab
{

inline bool IsContent(const rex::system::ModPackage& package)
{
    return !package.content_kind.empty();
}

struct Order
{
    std::vector<std::string> content;
    // Includes IDs the catalog does not hold.
    std::vector<std::string> packages;
};

inline Order SplitOrder(std::span<const std::string> order, const rex::system::ModCatalog& catalog)
{
    Order split;
    for (const auto& id : order)
    {
        const auto* package = catalog.Find(id);
        (package && IsContent(*package) ? split.content : split.packages).push_back(id);
    }
    return split;
}

inline std::vector<std::string> JoinOrder(std::span<const std::string> content, std::span<const std::string> packages)
{
    std::vector<std::string> order(content.begin(), content.end());
    order.insert(order.end(), packages.begin(), packages.end());
    return order;
}

inline std::vector<std::string> OfKind(std::span<const std::string> content, const rex::system::ModCatalog& catalog, std::string_view kind)
{
    std::vector<std::string> ids;
    for (const auto& id : content)
    {
        const auto* package = catalog.Find(id);
        if (package && package->content_kind == kind)
            ids.push_back(id);
    }
    return ids;
}

} // namespace rerevved::content_tab
