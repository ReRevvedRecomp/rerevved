-- The bonuses of the Canadians. Each applies to players of this package's
-- civilization from its era on; civilization.toml only describes them.
local civilization = "canada"

return {
    provider_id = "canada",
    rules = {
        {
            id = "starting-market", kind = "civilization_starting_building",
            civilization = civilization, building = "market",
        },
        {
            id = "forest-food", kind = "civilization_terrain_yield",
            civilization = civilization, unlock_era = "ancient",
            terrain = "forest", component = "food",
            operation = "add", value = 1,
        },
        {
            id = "temple-cost", kind = "civilization_building_cost",
            civilization = civilization, unlock_era = "medieval",
            building = "temple", percentage_delta = -50,
        },
        {
            id = "rifleman-attack", kind = "civilization_unit_scalar",
            civilization = civilization, unlock_era = "industrial",
            unit = "riflemen", property = "attack",
            operation = "add", value = 1,
        },
        {
            id = "railroad", kind = "civilization_technology",
            civilization = civilization, unlock_era = "modern",
            technology = "railroad",
        },
    },
}
