# Mod APIs

ReRevved provides a [Lua rules contract](#lua-rules-contract-1) and C ABIs for
native mods. Use [Mods](mods.md) to install or enable a package; this page is
for authors integrating with the title.

Native mods resolve functions from the running title, check the matching ABI
version, and exchange fixed-width caller-owned data. Public values do not
expose guest pointers, guest addresses, or borrowed strings.

## Public headers

| Header | Contract |
|---|---|
| [`game_ids.h`](../api/game_ids.h) | Shared civilization, unit type, unit identity, and display-form IDs. |
| [`gameplay_state.h`](../api/gameplay_state.h) | Read-only snapshot of gameplay availability and the active player. |
| [`nation_select_text.h`](../api/nation_select_text.h) | Civilization information screen text replacements. |
| [`unit_catalog.h`](../api/unit_catalog.h) | Static unit definitions and unit identity resolution for each civilization. |
| [`terrain_yield_rules.h`](../api/terrain_yield_rules.h) | Registration and evaluation of additive terrain yield rules. |
| [`unit_movement_rules.h`](../api/unit_movement_rules.h) | Register and evaluate rules that add to base movement for a selected unit identity. |
| [`unit_production_cost_rules.h`](../api/unit_production_cost_rules.h) | Register and evaluate additive production cost percentages for a selected unit identity. |
| [`unit_combat_rules.h`](../api/unit_combat_rules.h) | Register and evaluate Forest attack and defense percentages for a selected unit identity. |
| [`unit_effect_rules.h`](../api/unit_effect_rules.h) | Register and evaluate named effects applied when a unit is created. |
| [`unique_unit_rules.h`](../api/unique_unit_rules.h) | Registration and evaluation of Unique Unit base attack and defense rules. |
| [`unique_era_abilities.h`](../api/unique_era_abilities.h) | Registration and evaluation of supported Unique Era Ability replacements. |
| [`building_effect_rules.h`](../api/building_effect_rules.h) | Registration, readiness query, and stateless preview of the Chinese Library Gold addition. |
| [`wonder_effect_rules.h`](../api/wonder_effect_rules.h) | Registration, readiness query, and stateless preview of Stonehenge effects. The Religion grant registers live rules; the Culture replacement is unavailable. |

The headers define the authoritative layouts, version constants, result codes,
function-pointer types, and size rules. An incompatible layout change requires
a new ABI version. Existing semantic IDs are never reassigned.

## Using an API

1. Include the exact public header from the title revision you target.
2. Resolve the function that reports the ABI version and the required entry
   points from the host process.
3. Reject a missing function or unsupported ABI version before making another call.
4. Initialize each request or result structure exactly as its header requires,
   including `structSize` where present.
5. Handle the declared result codes. Do not inspect guest memory or assume an undocumented field.

Related documentation:

- [Making mods](https://github.com/ReRevvedRecomp/rerevved-mods/blob/main/docs/making-mods.md) - source, manifest, build, and package layout
- [SDK mod system](https://github.com/ReRevvedRecomp/rerevved-sdk/blob/main/docs/mod-system.md) - reusable plugin loading and lifecycle

Game-specific IDs and behavior remain in this repository.

## Lua rules contract 1

Lua packages use `manifest_version = 2` and a payload such as:

```toml
[payload]
kind = "lua"
entry = "main.lua"
api = "rerevved.rules"
api_version = 1
requires = ["terrain_yield"]
```

`requires` declares every kind the script can return. Unused declarations are
allowed. The title advertises all twenty-five kinds below.

The SDK executes the source once at module launch, before guest execution.
Return exactly one plain table with exactly `provider_id` and `rules`:

```lua
return {
    provider_id = "example.hills",
    rules = {
        {
            id = "hills-production", kind = "terrain_yield",
            terrain = "hill", component = "production",
            operation = "add", value = 1,
        },
    },
}
```

`rules` is a dense array with integer keys 1 through n and 1 to 256 records.
Each record has string `id` and `kind`, plus exactly these fields:

| Kind | Additional required fields |
|---|---|
| `terrain_yield` | `terrain`, `component`, `operation`, `value` |
| `unit_combat` | `civilization`, `base_unit_type`, `identity`, `terrain`, `property`, `percentage_delta` |
| `unique_unit_scalar` | `civilization`, `base_unit_type`, `identity`, `property`, `operation`, `value` |
| `unit_movement` | `civilization`, `base_unit_type`, `identity`, `value` |
| `unit_effect` | `civilization`, `base_unit_type`, `identity`, `effect` |
| `unit_production_cost` | `civilization`, `base_unit_type`, `identity`, `percentage_delta` |
| `era_technology_ability` | `civilization`, `unlock_era`, `technology` |
| `nation_select_text` | `surface`, `text`, and the surface selectors below |
| `building_yield` | `civilization`, `building`, `yield`, `amount` |
| `wonder_completion_technology` | `wonder`, `technology` |
| `city_founding_unit` | `unit`, `upgrades` (array) |
| `naval_city_attack` | none |
| `shore_ship_attack` | `units` (array) |
| `unit_stealth` | `units` (array), `detectors` (array), `movement` |
| `naval_air_rank` | optional `classes` (array) |
| `naval_air_upgrade` | `class`, `slot`, `name`, `moniker`, `description`, `icon`, `effect`, `amount`; optional `against` |
| `unit_body` | `identity`, `body` |
| `crossbow_archer_unit` | `attack`, `defense`, `production`, optional `body` |
| `era_unit_ability` | `civilization`, `unlock_era`, `ability` |
| `building_veteran` | `building`, `class` |
| `civilization_starting_building` | `civilization`, `building` |
| `civilization_terrain_yield` | `civilization`, `unlock_era`, `terrain`, `component`, `operation`, `value` |
| `civilization_building_cost` | `civilization`, `unlock_era`, `building`, `percentage_delta` |
| `civilization_unit_scalar` | `civilization`, `unlock_era`, `unit`, `property`, `operation`, `value` |
| `civilization_technology` | `civilization`, `unlock_era`, `technology` |

Text surface `unique_unit` requires `civilization`, `base_unit_type`,
`identity`, and `display_form = "unit"`. Surface `era_ability` requires
`civilization`, `unlock_era`, and `ability`. Fields from the other surface
are rejected. The title supplies all unused native selectors and reserved
fields. Text is authored by the script; cost edits need a matching accurate
description and title readback.

Contract 1 accepts only the following tokens and valid native selector
combinations:

| Field | Tokens |
|---|---|
| `civilization` | `china` for `building_yield`; `aztec`, `roman`, `greek`, `mongolian`, `chinese` for other kinds; the package ID of a civilization package for the `civilization_` kinds |
| `base_unit_type` | `warrior`, `knights`, `horsemen`, `phalanx`, `archer` |
| `identity` | `jaguar_warrior`, `cataphract`, `keshik`, `hoplite`, `chu_ko_nu` |
| `terrain` | `hill`, `forest`; combat accepts only `forest`; `plains`, `forest` for `civilization_terrain_yield` |
| `component` | `production`; `production`, `food` for `civilization_terrain_yield` |
| `operation` | `add` |
| Combat `property` | `attack`, `defense` |
| Scalar `property` | `base_attack`, `base_defense` |
| `civilization_unit_scalar` `property` | `defense`, `attack` |
| Unit `effect` | `creation_loyalty` |
| `building`, `yield` | `library`, `gold` respectively; `building` is `temple`, `market` for the `civilization_` kinds |
| `wonder` | `stonehenge` |
| `technology` | `religion` for `wonder_completion_technology`; `horseback_riding` for `era_technology_ability`; `railroad` for `civilization_technology` |
| `unit`, `upgrades` entries | `militia`, `loyalty` respectively; `unit` is `riflemen` for `civilization_unit_scalar` |
| `units` entries | `warrior`, `legion`, `archer`, `riflemen`, `modern_infantry`, `horsemen`, `knights`, `tank`, `phalanx`, `catapult`, `cannon`, `artillery` |
| `unit_stealth` `units`, `detectors` entries | the `units` tokens above, `submarine`, `battleship` |
| `building_veteran` `building`, `class` | `harbor`; `ship`, `plane` respectively |
| `unlock_era` | `ancient`; `ancient`, `medieval`, `industrial`, `modern` for the `civilization_` kinds |
| `ability` | `archers_plus_one_attack` for `era_unit_ability`; `knowledge_of_horseback_riding`, `archers_plus_one_attack` for text |
| `surface` | `unique_unit`, `era_ability` |
| `display_form` | `unit` |

All fields are strings except the `upgrades`, `units`, `detectors`, and `classes` arrays and
numeric `value`, `percentage_delta`, `amount`, `attack`, `defense`, `production`,
`movement`, and `slot`. Numbers must be finite, exactly integral signed 32-bit values;
integral floats are accepted.
Numeric strings and fractions are rejected. Percentage deltas are percentage
points, and native domain validation still applies.

`building_yield` adds its signed `amount` to final city Gold for Chinese-owned
Libraries, preserving native Science. Its amount follows the
[V2 amount rules](#v2-amounts).
The conventional Library amount is 1, and zero is accepted.
`wonder_completion_technology` grants Religion on a new Stonehenge completion,
preserving native Culture. It has no `amount` field. Both kinds map to existing
native V2 effect requests with the bundle's provider ID and zeroed reserved
fields; the Wonder request uses native amount 0.

`era_technology_ability` replaces the selected civilization's era ability with
the native ability that grants Horseback Riding. Its Nation Select text uses
surface `era_ability` and `ability = "knowledge_of_horseback_riding"`.
`era_unit_ability` replaces the selected civilization's era ability with the
title-owned ability that adds 1 attack to Archers and Crossbow Archers. Its
Nation Select text uses surface `era_ability` and
`ability = "archers_plus_one_attack"`. A rule for China's Ancient cell removes
the native +1 population for new cities, because that cell no longer holds it.
The bonus needs the owner's era to reach the cell, applies once however many
cells hold it, and never applies to the barbarian player, to other unit types
or to a base attack of zero. It adds to the base attack after any
`unique_unit_scalar` rule, so a Crossbow Archer with a base attack of 3 reads
4. Replays follow the same rules as `era_technology_ability`. Unit Catalog
definitions stay static and do not include the bonus.
`city_founding_unit` requires exactly `upgrades = {"loyalty"}` and grants one
Militia on an admitted founding. These parameter values are the complete
supported set; unsupported values report the field and its supported values.

### Crossbow Archer unit

The title always adds unit type 38, the Crossbow Archer, to the game's unit
definitions. It cannot be built until a rule publishes it. `crossbow_archer_unit`
makes it buildable for every civilization and sets its strength and cost:

| Field | Meaning |
|---|---|
| `attack`, `defense` | Base strength, 0 to 127 |
| `production` | Production cost, a multiple of 5 from 5 to 635 |
| `body` | Optional body manifest, in the [`unit_body`](#unit-bodies-and-mod-archives) name format |

The unit is an Archer with these values and, when `body` names a manifest in a
registered mod archive, that body for every civilization. It needs Engineering, which also
retires the Archer, and Mass Production retires it along with the Riflemen.
Only one rule may publish the unit; an identical republish is accepted and any
other rule conflicts. Without the rule the Archer is
unchanged and nothing can build type 38.

China's type 38 is named "Chu Ko Nu"; other civilizations show "Crossbow
Archer". A `unit_body` rule with `identity = "chu_ko_nu"` gives China's unit
a body of its own in place of `body`. While a rule publishes the unit, the
leader screen lists the Chu Ko Nu among China's unique units. The kinds that
edit unit statistics have no token for type 38, and the `chu_ko_nu` identity
selects type 38 rather than the Archer.

Type 38 shows the Archer's icon unless a mod archive holds
`unit_crossbow_archer.dds`, an image in the format of the
[package icons](#package-icons). Every Crossbow Archer and Chu Ko Nu icon then
shows it.
The [runtime notes](rexglue-runtime.md#crossbow-archer-unit) record the hooks.

### Unit bodies and mod archives

`unit_body` names the body manifest the game loads for one unit identity, such
as `identity = "chu_ko_nu"` with `body = "chu_ko_nu.xml"`. `body` is ASCII
letters, digits and underscores followed by `.xml`, at most 63 characters.
Two rules naming different bodies for one identity conflict.

The manifest and the files it names travel in the mod's own archive,
`mods/<id>/content/dlc.fpk`, a version 6 FPK. The game finds archive entries
by bare name, so each entry needs a name no game file and no other package
uses. The title registers the archive at startup, and applies a `unit_body`
rule only when a registered mod archive holds the named manifest. A mod
whose archive was not registered at startup therefore changes the body on
the next launch.
[Package icons](#package-icons) lists when an archive is refused.
The [runtime notes](rexglue-runtime.md#unit-body-name) record the hook and
what was observed.

Provider and rule IDs are 1 to 63 ASCII bytes, start with a lowercase letter
or digit, and then contain only lowercase letters, digits, `.`, `_`, or `-`.
Text is 1 to 255 printable ASCII bytes. Strings are never coerced, trimmed,
or truncated and cannot contain embedded NUL. Unknown fields, non-string
record keys, array holes, and undeclared returned kinds are rejected. The SDK
also rejects metatables, cycles, and non-data return values.

Publication is all-or-nothing per package across all affected native registries.
A rejected package leaves earlier bundles intact. Identical normalized replay
is idempotent; a changed request under the same domain, provider, and rule ID
fails. Native registry ordering and composition determine evaluation.

Diagnostics distinguish `schema`, `support`, and `publish` failures. Schema
errors identify the rule index, ID, and field when available, for example
`rules[1] hills-production: field value: expected integer, got string`.
Publication errors include the native result code and state that no rules from
the bundle were published. Unsupported kinds or an API/version mismatch report
`support`. The SDK adds the package and entry filename to the host diagnostic.

After schema validation and before any publication, the host queries V2
support for every effect domain in the bundle. A failed or unavailable support
query rejects the whole bundle at `support`. Building and Wonder effect records
then publish with the bundle's other rules. Earlier packages remain intact.
An advertised Lua binding or a successful
stateless preview does not imply that effect registration is available.

## City founding unit rule

The `city_founding_unit` kind in `rerevved.rules` version 1 enables one extra
ordinary Militia (native type 7) with Loyalty for each admitted successful
founding. It defaults off when no rule is published. Declare
`requires = ["city_founding_unit"]` in version 2 of the Lua payload manifest and
return:

```lua
return {
    provider_id = "example.city-founding-unit",
    rules = {
        {
            id = "city-founding-unit", kind = "city_founding_unit",
            unit = "militia", upgrades = {"loyalty"},
        },
    },
}
```

This kind accepts one provider/rule identity. Identical normalized replay is
idempotent; another identity rejects the entire bundle. Only `unit = "militia"`
and the dense one-element array `upgrades = {"loyalty"}` are supported.
An empty array, duplicate upgrades, or another unit or upgrade is rejected.
Omitting the rule preserves native founding behavior.

The hook at `0x82D1A314` admits saved CityCreate return PCs `0x82CE03AC`
(command founding) and `0x82CBC040` (AI founding), then validates the live
city, actual owner and coordinates. Barbarian owners are excluded. The
inventoried capture and setup callers fail this whitelist; deserialization
does not enter either admitted origin. Native and scenario defenders remain
in addition to the extra unit. A guard blocks recursive or overlapping grants
for the same active founding, without persisting state for city slots across saves
or later invocations.

Creation calls native `0x82D11750(owner, 7, x, y)` once. Result `-1` fails;
slot zero is valid. The returned record must retain its owner, type, slot,
coordinates and object back-pointer. Only that unit's big-endian upgrade word
at `+0x10` receives Loyalty bit `0x8`; rank and movement are unchanged.
Failures log and are never retried.

The public implementation is in [city_founding_unit_hooks.cpp](../src/city_founding_unit_hooks.cpp)
and [city_founding_unit_rules.cpp](../src/city_founding_unit_rules.cpp), with hook
locations in
[city_effect_hooks.toml](../config/city_effect_hooks.toml). Universal
human/AI event delivery and durable
replay exclusion are unproved. Tests in the running title must establish the
lifetimes of the creator, model, and manager. They must verify one extra unit on
each founding route and that capture, setup, and load paths are excluded. They
must also verify Loyalty defense and retention across save/load, and
presentation after the grant. Multiplayer authority and synchronization require
separate validation.

## Naval city attack rule

The `naval_city_attack` kind in `rerevved.rules` version 1 lets ships attack
enemy cities. It has no fields beyond `id` and `kind`. Declare
`requires = ["naval_city_attack"]` in the Lua payload manifest and return:

```lua
return {
    provider_id = "example.naval-city-attack",
    rules = {
        { id = "naval-city-attack", kind = "naval_city_attack" },
    },
}
```

While at least one such rule is published, the behavior is on. Several
provider and rule identities may coexist; identical normalized replay is
idempotent. With no rule, or while Standard Rules suspend mod rules, the game
is exactly native.

Native `sub_82CF0268` returns 0 for a ship aimed at any land tile. Two hooks
override that result to 1 at its callers: the selected-unit command path
(`0x82D2C480`, before the displaced `mr r25,r3`) and the AI direction filter in
`sub_82CBF570` (`0x82CC0000`, before the displaced `cmpwi cr6,r3,0`). The
override applies only when the native result is 0 and all of these hold:

- the actor's definition flag word has bit `0x2` (ships, types 19 to 23) and
  the actor is not a Galley (type 20);
- the target tile has the city flag `0x1` and not `0x8000`;
- the tile owner differs from the acting player, and both are below the native
  active player count (word `0x82F700AC`) that the occupant lookup scans;
- at least one live unit owned by the tile owner stands on the tile, and no live
  unit of another player does. Every record the native lookup scans in every active
  player block is read; an unreadable record keeps the native result.

A non-city land tile is never admitted. The native war, treaty and allied-city
tests after the helper stay in force.

The cursor classifier `sub_82CF5D30` calls the same helper and selects the
blocked cursor on 0. A hook there (`0x82CF6620`, before the displaced
`cmpwi cr6,r3,0`) applies the same test, so the cursor over an admitted city is
not the blocked one. It marks no unit.

As a safeguard, another hook before the displaced `lwz r7,-21248(r11)` at
`0x82D2CDFC` refuses the selected-unit Move 17 submit of a ship the gate hook
admitted on the same pass. It releases the busy bit, the budget, the pending
command and any selection that names the unit, as a refused command must, and
resumes at the handler's consumed-command return `0x82D2D2E0`. The gate is forced
only when every word that release writes is writable, and a marked unit is refused
even if the rule has been withdrawn since; a write that still fails is skipped. A ship is never
moved onto the city tile by this rule.

For an attacking ship against a unit on a city tile, two strength changes apply
inside the combat resolver, so the AI evaluation modes see the same values as
the battle. The attacker core is not halved, and the attacker side receives no
naval support. The defender side stays native.

Native code gives a winning ship no landfall: `sub_82CD7A60` returns 0 for it,
and `0x82D2CBD0` refuses a ship entering an empty foreign city, so no hook
covers either and a city cannot be captured by a ship.

The hooks are in [naval_city_attack_hooks.toml](../config/naval_city_attack_hooks.toml)
and [naval_city_attack_hooks.cpp](../src/naval_city_attack_hooks.cpp); the
decisions are pure functions in
[naval_city_attack_rules.cpp](../src/naval_city_attack_rules.cpp). A ship
attacking an enemy city, with the cursor no longer blocked over it, was observed
in the running title. Use by the AI and the Galley refusal are unverified.

## Shore ship attack rule

The `shore_ship_attack` kind in `rerevved.rules` version 1 lets selected land
units attack an adjacent enemy ship at sea, from land or while carried aboard a
ship, at half attack strength. Declare `requires = ["shore_ship_attack"]` in the
Lua payload manifest and return:

```lua
return {
    provider_id = "example.shore-ship-attack",
    rules = {
        {
            id = "shore-ship-attack", kind = "shore_ship_attack",
            units = { "archer", "catapult", "cannon", "artillery", "riflemen", "modern_infantry" },
        },
    },
}
```

`units` is a dense array of 1 to 12 distinct tokens. An empty, repeated, or
unknown entry is rejected at `schema`; the diagnostic names the field and the
supported values. Each token selects one native unit type: `warrior` 6,
`legion` 8, `archer` 9, `riflemen` 10, `modern_infantry` 11, `horsemen` 12,
`knights` 13, `tank` 14, `phalanx` 15, `catapult` 16, `cannon` 17, and
`artillery` 18. A Unique Unit keeps its base type and follows its base token.

While at least one such rule is published, the behavior is on. Several provider
and rule identities may coexist, and the selected units are the union of every
published rule. Identical normalized replay is idempotent; a changed request under
the same provider and rule ID is a conflict. With no rule, or while Standard
Rules suspend mod rules, the game is exactly native.

Native `sub_82CF0268` returns 0 for a land unit aimed at a sea tile. The naval
city attack hooks at its three callers override that result to 1: the
selected-unit command path (`0x82D2C480`), the AI direction filter (`0x82CC0000`),
and the cursor classifier (`0x82CF6620`). ReXGlue allows one hook per address,
so the shore decision runs in those hooks when the naval decision leaves the
result native. The override applies only when the native result is 0 and all
of these hold:

- the actor is a live unit of the player its offset names, its type is selected,
  and its definition flag word has neither bit `0x2` (ship) nor `0x4` (air);
- the target is one of the eight tiles around the actor, with x wrapping at the
  map width, since the cursor classifier also asks about distant tiles;
- the target tile is in range and not on the first or last row, which the
  native helper refuses; it is Sea and has neither the city flag `0x1` nor
  `0x8000`;
- the active player count (word `0x82F700AC`) is 1 to 8, and a read of every
  record in every active player block finds the live units on the target tile
  owned by one player other than the actor, at least one of them a ship. A record
  the native lookup counts outside its owner's block, or an unreadable record,
  keeps the native result.

The selected-unit override marks the unit the same way the naval rule does, so
the Move 17 refusal at `0x82D2CDFC` releases the command and the unit never walks
onto water. The gate is forced only when every word that release writes is writable.

The native attack check `sub_82CF3398(attacker player, slot, defender player,
slot)` refuses a ship defender to an attacker whose definition has neither bit
`0x2` nor `0x4`, which blocks the cursor, the command and AI evaluation. A hook at
its entry (`0x82CF33A4`) records the attacker, and a hook at the ship test
(`0x82CF3554`, before the displaced `rlwinm r10,r9,0,29,30`) resumes at
`0x82CF3560` when the attacker is a live selected unit and the defender is a
live ship of another player on a Sea tile. Adjacency and the target tile are
left to the gate above.

The resolver multiplies the attacker's core attack by its percent scalar at
`0x82CDB390` and stores the product as the weighted attack at frame `+156`. A hook
before that store (`0x82CDB394`, displaced `stw r26,156(r1)`) halves `r26`,
truncating toward zero. Halving the product rather than the core keeps a core
of 1 from reaching 0. The hook applies when the frame's attacker (words at
`+1572` and `+1580`) is a live selected unit and its defender (`+1596` and
`+1604`) is a live unit of another player on a Sea tile. A passenger counts as
well as a ship, because the native defender choice can pick a passenger over
its ship. The hook also appends `Ship Attack -50%` to the attack text at `+336`
when the line fits in the first 160 bytes. The evaluation modes read the same
word, and the adjustments the resolver applies afterwards are unchanged.

The native support scan runs only for an attacker on a non-Sea tile, so among
fights against a ship it would apply to a shore attack alone, and it adds its
amounts after the halving. A hook at `0x82CDA204`, after both amounts are scaled
and before the displaced `lwz r26,1572(r1)`, zeroes the attacker amount `r21`
and the defender amount `r20` under the same frame test, so no fight against a
unit at sea receives naval support.

After a win, native `sub_82CD7A60` can advance the attacker onto the defeated
tile. A hook at `0x82CD9904`, before the displaced `lwz r11,144(r1)`, skips the
advance by resuming at the `li r3,0` return `0x82CD9960`. It applies only while
the rule is on, the frame word at `+156` is the tile flag plane `0x8312A608`, the
attacker is neither a ship nor an aircraft, and the target tile index at `+220` is
a Sea tile of the map. Apart from the halving, combat stays native; the loser dies.

The overrides are dispatched from
[naval_city_attack_hooks.cpp](../src/naval_city_attack_hooks.cpp); the attack
check, support, halving and advance hooks are in
[shore_ship_attack_hooks.toml](../config/shore_ship_attack_hooks.toml) and the
decisions are pure functions in
[shore_ship_attack_rules.cpp](../src/shore_ship_attack_rules.cpp). A human attack
was observed in the running title. Use by the AI is unverified.

## Unit stealth rule

The `unit_stealth` kind in `rerevved.rules` version 1 hides selected unit types
from the other players and adds base movement to them. Declare
`requires = ["unit_stealth"]` in the Lua payload manifest and return:

```lua
return {
    provider_id = "example.submarine-stealth",
    rules = {
        {
            id = "submarine-stealth", kind = "unit_stealth",
            units = { "submarine" },
            detectors = { "battleship" },
            movement = 1,
        },
    },
}
```

`units` is a dense array of 1 to 14 distinct tokens and `detectors` a dense array
of 0 to 14 distinct tokens. An empty `units`, a repeated or unknown entry, a
missing field, or a `movement` outside 0 to 3 is rejected at `schema`; the
diagnostic names the field, and for an unknown entry the supported values. The
tokens are the
`shore_ship_attack` tokens plus `submarine` 19 and `battleship` 23. A Unique Unit
keeps its base type and follows its base token. `movement` is added to the base
movement of every listed unit type.

While at least one such rule is published, the behavior is on. Several provider
and rule identities may coexist. The hidden types and the detector types are the
union of every published rule, and the movement for a type is the largest
`movement` among the rules that list it. Identical normalized replay is
idempotent; a changed request under the same provider and rule ID is a conflict.
With no rule, or while Standard Rules suspend mod rules, the game is exactly
native.

A unit of a listed type is hidden. Player `p` detects a hidden unit `U` of owner
`o`, `p != o`, when any of these holds, with x wrapping at the map width:

- `p` has a live unit within one tile of `U`;
- `p` has a live unit of a detector type within two tiles of `U`;
- a tile within one tile of `U`, including its own, has the city flag `0x1` in
  the tile flag plane `0x8312A608` and the territory owner byte in plane
  `0x830E8790` equal to `p`.

A live unit has an owner byte equal to its player block and a clear top bit in the
state word at `+0xC`. A failed memory read keeps the native result. The masks
change at the next native visibility rebuild after a rule is published or
removed.

The visibility rebuild `sub_82D11AD8` stores each unit's visible-to-players
halfword at unit `+0x18`. Its first pass stores the owner's initial mask from
`0x830E9060 + 2 * owner`; the second pass adds the tile visibility and both
store paths reach `0x82D12AD0`. A hook there (displaced
`lwz r31,112(r1)`, register `r29` is the address of the halfword) runs for a
live hidden unit and clears bit `p` when the native mask has it, the owner's
initial mask does not, `p` is not the owner, and `p` does not detect the unit. It
never sets a bit.

The cursor classifier `sub_82CF5D30` reaches `0x82CF5EE0` for a tile whose
occupant owner differs from the cursor player and that has a city or a unit. A
hook there (displaced `lwz r3,-4128(r27)`, registers `r14` tile x, `r21` tile y,
`r22` cursor player) resumes at the no-visible-enemy return `0x82CF61A0` when the
tile has no city flag and at least one live unit stands on it, every live unit
there is hidden, is not the cursor player's, and has bit `r22` clear in its
`+0x18` halfword. The units on the tile are found by reading every record of
every active player block (word `0x82F700AC`); a record the native lookup counts
outside its owner's block keeps the native result.

The movement hook `ApplyUnitMovementBase` at `0x82CF2198` (displaced
`addi r1,r1,160` on the ordinary return) first applies the unique unit movement
rules to the native value and then adds the stealth movement of the unit type.

The decisions are pure functions in
[unit_stealth_rules.cpp](../src/unit_stealth_rules.cpp); the hooks are in
[unit_stealth_hooks.cpp](../src/unit_stealth_hooks.cpp),
[unit_stealth_hooks.toml](../config/unit_stealth_hooks.toml) and
[unit_movement_rules_hooks.cpp](../src/unit_movement_rules_hooks.cpp).

The AI reads the unit table directly and is unaffected. The unit marker, the
tile unit list and the minimap were not traced and may still show a hidden unit.
The movement bonus is added only on the ordinary return, like the unique unit
movement rules.

## Building veteran rule

The `building_veteran` kind in `rerevved.rules` version 1 makes a ship or aircraft
that a city finishes producing start at Veteran rank when the city holds a named
building. It follows the way the native Barracks code sets Veteran rank, for the
unit class and building the rule names. Declare
`requires = ["building_veteran"]` in the Lua payload manifest and return:

```lua
return {
    provider_id = "example.harbor-veteran",
    rules = {
        {
            id = "harbor-veteran", kind = "building_veteran",
            building = "harbor", class = "ship",
        },
    },
}
```

Both fields are required strings. `building` accepts `harbor`. `class` accepts
`ship` (types 19 to 23) or `plane` (Bomber 25 and Fighter 26). Any other value,
including `library`, a non-string value or a missing field, is rejected at
`schema`; the diagnostic names the field and the supported values. The building
tokens are table rows, so another building is one new row and one building word
bit.

While at least one such rule is published, the behavior is on. Several provider
and rule identities may coexist, for example one rule for ships and one for
planes. The building bits are the union of the rules of each class, so a ship
rule never affects planes. Identical normalized replay is idempotent; a changed
request under the same provider and rule ID is a conflict. With no rule, or while
Standard Rules suspend mod rules, the game is exactly native.

When a city completes a unit whose type is in the rule's class and the city has the
rule's building, the unit starts at rank 2 if its native starting rank is lower.
A rank that is already 2 or higher, a land unit, a unit of the other class, ICBM
(type 27) and every city without the building stay native. The rule does not
require the `naval_air_rank` rule, which governs rank gained in combat.

The city production completion path reaches the unit creation function
`sub_82D11750` and then loads the city building word at city `+0x10`. Bit `0x2`
of that word is the Barracks, item ID 101; the word holds bit `n` for the building
with item ID `100 + n`, so the Harbor, item ID 113, is bit `0x2000`. A city with
the Barracks takes the Veteran arm, which loads rank 2. The other arm loads rank
1, or rank 2 when a second native condition holds. Both arms reach `0x82D15B2C`,
which stores the rank byte at `+5` of the new unit record with `stbx r10,r30,r29`
at `0x82D15B48`. The path has no unit type test, so the Barracks gives rank 2 to
any produced unit.

A hook at `0x82D15B48` (displaced `stbx r10,r30,r29`; `r10` the rank, `r25` the
produced unit type, `r5` the city building word) raises `r10` to 2 under the
conditions above. Neither arm writes `r5` between its load and the store. The hook
is in [building_veteran_hooks.toml](../config/building_veteran_hooks.toml) and
[building_veteran_hooks.cpp](../src/building_veteran_hooks.cpp); the decision is a
pure function in [building_veteran_rules.cpp](../src/building_veteran_rules.cpp).
The creation grant hook at `0x82D15B84` and the native steps after the store see
the stored rank. At `0x82D15BE8` native code clamps the rank to 2 for a unit whose
definition flag word (`0x82F700D8 + 148 * type + 0x50`) has bit `0x2` or `0x4`, so
a ship or aircraft never starts above Veteran on this path.

The Harbor bit comes from the building completion writer `sub_82D02090`, which
sets the bit `1 << building` in the city word at `+0x10` for the building index
that the city production code passes as its item ID minus 100, and from the
building definition table at `0x82F71FD8`, where item ID 113 is the Harbor. This
is a static read of the generated code and the table. The rule was not observed in
the running title. Units that do not come from this completion path, such as
captured or scripted units and units created by other native code, are not
changed. Whether the AI's production reaches the path is unverified, and
so is the model animation or rank display of a ship or aircraft that starts at
Veteran.

## Naval and air rank rule

The `naval_air_rank` kind in `rerevved.rules` version 1 lets ships, Bomber and
Fighter earn Veteran rank from combat. The optional `classes` field is a
dense array of one or two distinct strings from `"ship"` (types 19 to 23) and
`"plane"` (Bomber and Fighter). Without it the rule covers both classes. An
unknown string, an empty array, a duplicate or a value that is not an array is
rejected. Declare `requires = ["naval_air_rank"]` in the Lua payload manifest and return:

```lua
return {
    provider_id = "example.naval-air-rank",
    rules = {
        { id = "naval-air-rank", kind = "naval_air_rank" },
    },
}
```

Rank is on for a class while at least one published rule covers it, so rules
from several providers union their classes. For example,
`{ id = "ships", kind = "naval_air_rank", classes = { "ship" } }` turns rank on
for ships and leaves Bomber and Fighter native. Several provider and rule
identities may coexist; identical normalized replay is idempotent. With no rule, or while Standard Rules suspend mod rules, the game
is exactly native.

Natively the combat result function computes a rank-gain flag that is 0 for any
unit whose definition flag word (`0x82F700D8 + 148 * type + 0x50`) has bit `0x2`
or `0x4`, so those units never gain rank. Two hooks clear that test, one for
the attacker (`0x82CD8408`, before the displaced `cmpwi cr6,r5,0`) and one for
the defender (`0x82CD8A78`, before the displaced `cmpwi cr6,r6,0`). The test
passes only for unit types 19 to 23 (ships), 25 (Bomber) and 26 (Fighter), and
only while rank is on for the type's class. ICBM
(type 27) also has bit `0x4` and stays native, as does every other type. The
other conditions of the gate stay in force: the Militia exclusion, a nonzero
attack value and the win-count conditions.

These units stop at Veteran. When a unit already at Veteran passes the gate
again, native code raises the rank, calls the special-upgrade eligibility
function `0x82CEFF98`, which fails for flagged types, and writes the previous
rank back and clears the result word. The later presentation code reads only
that cleared word, so no Elite message, upgrade choice or other Elite effect
starts. No hook covers this step.

The Veteran arm of each side stores unit action 2, which starts the Veteran
animation. The action updater `0x82D5FFC8` selects clip 69 without a unit type
test and has no timeout when the unit's model lacks that clip. Galleon, Cruiser
and Battleship carry it and play it natively. Submarine and Galley do not, so a
hook at the clip choice (`0x82D6252C`, r29 the clip) plays their dance clip 61
instead. Bomber and Fighter carry neither clip, and the same hook plays their
fidget clip 2. The hook acts for a type only while rank is on for its class. The rank, the advisor message and the other effects of the arm
stay native.

The hooks are in [naval_air_rank_hooks.toml](../config/naval_air_rank_hooks.toml)
and [naval_air_rank_hooks.cpp](../src/naval_air_rank_hooks.cpp); the decisions
are pure functions in
[naval_air_rank_rules.cpp](../src/naval_air_rank_rules.cpp). A Battleship was
observed gaining rank and playing its clip in the running title. The rest is
static evidence: whether air attacks reach the combat result function is
unverified, and the clips the other models carry are read from the unit
manifests, not observed playing.

## Naval and air upgrade rule

The `naval_air_upgrade` kind in `rerevved.rules` version 1 publishes an Elite
upgrade that ships (types 19 to 23) or aircraft (Bomber 25, Fighter 26) can
choose through the native upgrade prompt. It extends the
[naval and air rank rule](#naval-and-air-rank-rule): the upgrade rules of a class
have effect only while a `naval_air_rank` rule covers that class, because the
units never reach Elite without it. With rank on for ships only, ship upgrade
rules work and plane upgrade rules do nothing, and the reverse for planes. Declare `requires = ["naval_air_upgrade", "naval_air_rank"]`
and return, for example:

```lua
return {
    provider_id = "example.naval-air-upgrade",
    rules = {
        { id = "naval-air-rank", kind = "naval_air_rank" },
        {
            id = "ship-broadside", kind = "naval_air_upgrade",
            class = "ship", slot = 0,
            name = "Broadside", moniker = "Broadside",
            description = "Stronger guns against cities.",
            icon = "blitz", effect = "attack_percent", amount = 25,
            against = "city",
        },
        {
            id = "plane-afterburner", kind = "naval_air_upgrade",
            class = "plane", slot = 0,
            name = "Afterburner", moniker = "Swift",
            description = "One more tile.",
            icon = "example_afterburner", effect = "movement", amount = 1,
        },
    },
}
```

| Field | Value |
|---|---|
| `class` | `ship` or `plane` |
| `slot` | integer 0 to 5; the unit word at `+0x10` holds the upgrade in bit `9 + slot` |
| `name`, `moniker`, `description` | printable ASCII of 1 to 24, 1 to 24 and 1 to 100 bytes |
| `icon` | one of the nine native keys: `blitz`, `infiltration`, `guerilla`, `loyalty`, `engineer`, `leadership`, `march`, `medic`, `scout`. Any other value of 1 to 23 lowercase letters, digits or underscores is a [package icon](#package-icons) key. |
| `effect` | `attack_percent`, `defense_percent`, `movement`, `naval_support_percent` or `capture_percent` |
| `amount` | integer -1000 to 1000; 1 to 100 for `capture_percent` |
| `against` | `city`, `ship`, `air`, `land` or `any` |

`against` is required for `attack_percent` and `defense_percent` and rejected
for `movement`, `naval_support_percent` and `capture_percent`. `defense_percent`
cannot target `city`. `capture_percent` requires `class = "ship"`. There is one rule per class and slot; a second rule for the same class
and slot is rejected when the registries commit, and the whole bundle stays
unpublished. The title stores and exposes these fields in a lock-free snapshot
(`rerevved::naval_air_upgrade::Current()` and `Active()`).

### Package icons

A native key selects one of the nine retail icons. Any other valid `icon` value
is a package key `k`. The prompt then shows the image in the entry
`upgrade_<k>.dds` of the package's `content/dlc.fpk`, so `example_afterburner` asks
for `upgrade_example_afterburner.dds`. The entry is a DDS image of 128 x 128 pixels in
32 bit A8R8G8B8 with no mip levels, the format of the retail icons.

A missing entry shows the option without an icon and logs one warning per key.
Entry names are global across packages, so start every key with the package's
own short name.

The title registers a mod's `content/dlc.fpk` at startup only, and only for a
mod whose script was accepted, so a mod enabled during a session shows its
package icons after a restart. A mod whose script is rejected contributes no
archive. The archive may not hold scenario files. It is refused, and the log
names the first entry, when it repeats an entry of an earlier package or a
retail file name, whether from the base game or from retail downloadable
content. File names compare without case, and an entry whose archive lookup
hash (a CRC-32 of the lowercased name) equals a retail file's is refused too.
The retail file stays in use.

### Effects

A unit holds slot `s` of its class when bit `9 + s` of its unit word is set and
a rule is published for that class and slot. Bits with no published rule, units
of other types, and the no-rule or suspended state leave every number native.
Several held rules of one effect add.

| Effect | What `amount` does |
|---|---|
| `movement` | Adds `amount` to the unit's movement byte (record `+2`) when command 22 grants the upgrade and on each turn refill. The byte counts thirds of a tile: the refill stores three times the type's base movement and the native March upgrade adds 3 at the same two places. The result is clamped to 0 to 127; a byte already above 127 is left alone. |
| `attack_percent` | Adds `amount` percentage points to the holder's attack percent while it attacks an opponent that matches `against`. |
| `defense_percent` | Adds `amount` percentage points to the holder's defense percent while it defends against an attacker that matches `against`. |
| `naval_support_percent` | Scales the strength numerator of the holder when it is a candidate sea support ship by `100 + amount` percent, for either side of the battle. |
| `capture_percent` | When the holder attacks an enemy ship at sea, wins and the defender is retired, the holder's player gains one new ship of the defeated ship's type with `amount` percent chance. Several held rules add, capped at 100. |

`against` matches the opponent as follows: `ship` when its definition flags
include `0x2`, `air` for `0x4`, `land` when neither is set, `any` always, and
`city` when the defender's tile flag halfword has `0x1` set
(tile `X * 40 + Y` of the plane at `0x8312A608`). A land defender in a city
matches both `city` and `land`; a ship in a port matches both `city` and
`ship`. `city` applies to attacks only. An unreadable tile matches no city rule.

Native percent upgrades add whole percentage points (+50 or +100) to the value
the modifier functions `0x82CFC0A8` (attack) and `0x82CFBED0` (defense) return,
and the resolver adds that value to its running percent in `r16` or `r17`
(`add r31,r3,r16`, `add r29,r3,r17`). The hooks add `amount` to the returned
`r3` just before that add, so a published percent is one more native-sized
term. Each matching rule also appends a `<name> +<amount>%` line to that
side's combat text list (`r1 + 336` attack, `r1 + 592` defense, 256 bytes),
each line whole or not at all, leaving the last 96 bytes for the lines the
resolver appends afterwards. The support scan divides a
numerator of strength times rank factors by 2 or 4 and keeps the larger result;
the hook scales the numerator and truncates the product toward zero before the
native division. The `naval_city_attack` hook at `0x82CDA200` runs after the
scan and still zeroes the attacker's support against a city.

Every effect hook except the capture pair is in the combat resolver `0x82CD9970`
or the shared turn and grant code. The resolver stores its mode word at frame `+1588` and first reads
it after both percent sites and the support scan, so a call that only evaluates
a battle sees the same numbers as the battle.

The defender is chosen by `0x82D08948`, which scores each stack unit in
`0x82D06AA0` and calls the defense modifier with no attacker. That score knows
the attacker's unit type (`r20`, from the caller's `r5`; the resolver passes the
attacker's type) but not its unit. The hook at `0x82D06DCC` adds the holder's
`defense_percent` to the native percent the score reads, matching `against` on
the attacker type's definition flags, so a class-specific bonus influences the
choice when the type is known. When a caller passes -1 (the AI's own estimates
do), only `any` rules count, and class-specific defense bonuses apply in battle
but do not influence that estimate. The score and the battle are separate
computations: the battle's defender percent is added once, at `0x82CDAC18`.
A negative `defense_percent` lowers the score percent to no less than -99, so a
penalty cannot make a healthy unit score as no defender.

A capture is attempted after a battle resolved by `0x82CD7A60` in which the
attacker survives and the defender is retired, when all of these hold: a
`naval_air_rank` rule and a capture rule are published; the attacker is a ship
whose unit word holds a capture slot; the defender's definition flags include
`0x2`; the defender's tile is Sea (terrain byte plane `0x8312B288`, value 0, index
`40 * x + y`) and has no city flag; the two owners differ and both lie in 0 to 7;
and the roll passes. The roll is FNV-1a (32 bit, offset basis `0x811C9DC5`, prime
`0x01000193`) over seven values, in order, each fed as four big-endian bytes: the
turn word at `0x8312B8DC`, the attacker's player and slot, the defender's player
and slot, and the defender's tile x and y. The hash modulo 100 must be less than
the summed percent, so every peer and a reload agree and no host or native
random number is used.

The decision is recorded at the defender kill, while the defender's record and
tile are still readable. The ship is created when the handler returns to its
only caller, so the handler no longer uses unit state: native `0x82D11750(owner,
-type, x, y)` is called once with the attacker's owner, the negated defender
type and the attacker's tile, which is where the new ship appears. The creator
sends a nonnegative ship type through the port placement `0x82CF4C40`, which
picks a neighboring tile and adds a Militia for a Galley or Galleon; a negative
type is negated and takes the direct arm at `0x82D11784`. Claims are kept per
handler frame, so a battle dispatched before the handler returns keeps its own. Result `-1` fails, slot
zero is valid, and the returned record must keep its owner, type, slot,
coordinates and object back-pointer. The attacker must still be live, of its
recorded type, and the defender retired. The new ship has the creator's defaults:
no rank, no upgrades and no cargo. One line is logged on success and on failure;
a failure is never retried.

Limits: only a ship holding a capture upgrade captures; an AI ship receives its
upgrade by the [automatic pick](#automatic-pick). The cargo of the defeated ship
is lost as in native combat. No message is shown. Battles the resolver settles by killing the defender itself, without a
result record, and defenders lost to other causes are not captured.

A class with no published upgrade keeps the rank rule behavior and stops at
Veteran. With no rule published, or while Standard Rules suspend mod rules,
every hook below leaves native state untouched. ICBM (type 27) and the land
units stay native.

The native flow is: the combat result function `0x82CD7A60` raises the rank to
3 and calls the eligibility function `0x82CEFF98`; the Elite arm of the viewer's
unit then opens the upgrade prompt `0x82CF45D8`, whose choice is submitted as
command 22 and granted in `0x82CDDF08`. The hooks are:

| Address | Displaced instruction | Registers | Jump target | Purpose |
|---|---|---|---|---|
| `0x82CF0034` | `addi r10,r7,1` | r6 unit offset | `0x82CF0064` | Eligibility fails when the unit holds every published slot, so the prompt never opens empty |
| `0x82CF0058` | `cmpwi cr6,r3,0` | r3 flags, r6 type | none | Eligibility passes for a class with a published rule |
| `0x82CD9134` | `cmpwi cr6,r10,0` | r10 flags, r31 unit offset | none | Attacker Elite message |
| `0x82CD949C` | `cmpwi cr6,r7,0` | r7 flags, r22 unit offset | none | Defender Elite message |
| `0x82CD91F4` | `cmpwi cr6,r4,0` | r4 flags, r31 unit offset | none | Attacker popup guard |
| `0x82CD957C` | `cmpwi cr6,r5,0` | r5 flags, r22 unit offset | none | Defender popup guard |
| `0x82CF479C` | `cmpwi cr6,r31,6` | r31 index, r18 player, r17 slot, r25 tries, r27 held bits | none | Prompt candidate pick from the class's published slots; ends the loop once every slot is held or offered |
| `0x82CF4730` | `cmpwi cr6,r29,9` | r29 index, r27 mask, r18 player, r17 slot | `0x82CF46C8` | "Current Upgrades" list of held bits 9 to 14 |
| `0x82CF4950` | `addi r1,r1,304` | r1 | none | Prompt return clears the class state |
| `0x82E69324` | `lwz r3,0(r21)` | r5 text, r10 token descriptor, r24 argument cursor | none | `@POWERUP`, `@POWERUPMONIKER` and `@POWERUPEFFECT` for index 9 to 14 |
| `0x821BCBB4` | `cmplwi cr6,r30,8` | r30 index, r4 key | `0x821BCC60` | Icon key for index 9 to 14 |
| `0x82DECA1C` | `cmplwi cr6,r31,9` | r31 bit, r30 unit offset | `0x82DEC940` | Unit panel loop covers held bits 9 to 14 |
| `0x82DEC978` | `bgt cr6,0x82deca04` | r31 bit, r30 unit offset, r4 label, r26 card ordinal, r1 frame | `0x82DEC9FC` | Unit panel label; records a package icon for the card |
| `0x82CDABC4` | `add r31,r3,r16` | r3 native attack percent, r26 and r29 attacker, r25 and r30 defender | none | `attack_percent` |
| `0x82CDAC18` | `add r29,r3,r17` | r3 native defense percent, r25 and r30 defender, r26 and r29 attacker | none | `defense_percent` |
| `0x82CDA0D4` | `divw r11,r14,r6` | r14 numerator, r30 player, r29 slot | none | `naval_support_percent`, attacker side |
| `0x82CDA190` | `divw r11,r14,r5` | r14 numerator, r30 player, r29 slot | none | `naval_support_percent`, defender side |
| `0x82CE0764` | `addi r11,r28,12` | r30 unit offset, r29 upgrade index | none | `movement` at the grant, after the native March add |
| `0x82D208C4` | `lwzx r10,r31,r22` | r31 unit offset | none | `movement` at the turn refill, after the native March add |
| `0x82D06DCC` | `addi r11,r31,28` | r3 native defense percent, r25 and r22 candidate defender, r20 attacker type | none | `defense_percent` in the defender choice score |
| `0x82CF4AB8` | `cmpwi cr6,r30,9` | r30 bit, r29 unit offset | `0x82CF4AC4` | Unit name takes the moniker of the first held published bit |
| `0x82CD8934` | `bl 0x82D02390` | r3 defender player, r4 defender slot, r22 attacker unit offset, r1 handler frame | none | `capture_percent`: the decision at the defender kill in `0x82CD7A60` |
| `0x82CDFAF0` | `beq cr6,0x82CE16AC` | r1 caller frame, r13 thread pointer | none | `capture_percent`: the ship is created after the handler returns to `0x82CDDF08`, whatever the handler returned |
| `0x82CD85E4` | `cmpwi cr6,r3,0` | r3 eligibility, r16 unit offset | none | Automatic pick for the unit of the first rank block in `0x82CD7A60` |
| `0x82CD8BD0` | `cmpwi cr6,r3,0` | r3 eligibility, r22 unit offset | none | Automatic pick for the unit of the second rank block |

The prompt hooks note the class of the unit on the calling thread and the
return hook clears it. The text and icon hooks answer only while that class is
set, so any other expansion of the same tokens stays native. The one exception
is the unit name builder `0x82CF4990`: its hook notes the class for the single
moniker token of the name it builds. The pick hook
visits the class's published slots in rotation, so every slot comes up within
six tries, and the native loop skips a held bit. When every published slot is
held or already offered, the hook raises the loop's try counter to its limit of
100 so the loop ends on that try and the prompt shows the rows it has; fewer
than two rows is a native outcome, since that loop always ends by the try limit
when fewer than two candidates qualify. Every guest read is bounds
checked and falls back to native behavior.

The unit card movie `GFX_UnitStack.gfx` attaches `"upgrade" + label` from ten
embedded symbols and loads no icon file for an upgrade, so a package key draws
nothing there. The label hook records the unit's card ordinal, the label's
position and the key. An override of the panel event handler `0x82DECB20`
runs the native handler, which fills the label arrays and invokes
`this.unitPanel.LoadUnitStack`, and then for each record calls the native
invoke `0x82C7C2E8` on
`this.unitPanel.unitGroup.unit<n>.upgradePanel` for `createEmptyMovieClip`
(`packageIcon<position>`, depth 1000 plus the position) and `loadMovie` with
`ObjectIcons\UPGRADE_<key>.dds`, and sets `_x`, `_y`, `_xscale` and `_yscale`
through `0x82C7B9A8` so the 128-pixel icon covers the 24-unit cell a native
icon fills.

The Elite arm itself stores no unit action. The grant in `0x82CDDF08` stores
action 2 at `0x82CE07A4` for a unit the viewer sees; that is the same Veteran
animation request the rank rule handles, so the same clip choice applies. The attacker
and defender Elite arms run only for units of the viewer's player
(`0x82CD8FD0` and `0x82CD9374`), and the prompt is the only submitter of
command 22 found in the generated code. An AI unit that reaches rank 3 therefore gets no
native upgrade choice, as for every native type.

The percent hooks sit after the native modifier calls return, one instruction
past the Forest percent hooks of `unit_rules_hooks.toml`, which keep their
sites. The grant label `0x82CE0764` is reached by one branch and by fallthrough;
the refill label `0x82D208C4` likewise.

The hooks are in
[naval_air_upgrade_hooks.toml](../config/naval_air_upgrade_hooks.toml) and
[naval_air_upgrade_hooks.cpp](../src/naval_air_upgrade_hooks.cpp); the
decisions are pure functions in
[naval_air_upgrade_rules.cpp](../src/naval_air_upgrade_rules.cpp). Observed in
the running title on a Battleship: the prompt with package icons, the grant, an
attack percent with its combat text line, the package icon on the unit card and
the unit name with its moniker. The rest is static evidence. The bytes of the
native icon keys, the unit panel's capacity for six labels, the assumption that
the prompt is built and returns on one thread, and the plane, Submarine and
Galley clips are unverified. So are the
movement byte's sign convention (the clamp to 127 assumes it may be read as
signed), and whether a unit created already holding a bit gets its movement
before the first refill.

### Automatic pick

A ship or plane of a player whose bit is clear in the human mask at
`0x8312E608` receives one upgrade when it reaches Elite. The rank blocks of
`0x82CD7A60` run for every player, and each calls the eligibility function
`0x82CEFF98` once the rank is 3. The hooks at `0x82CD85E4` and `0x82CD8BD0`
follow that call. When it returned nonzero, the unit is at rank 3 and its class
has a published slot the unit does not hold, the hook applies what the native
grant at `0x82CE0710` applies, straight to the unit record and without a
command. Rank 3 becomes 2, bit `9 + slot` of the word at `+0x10` is set, and the
`movement` effect is added by the code the grant hook at `0x82CE0764` calls.
Human-owned units, land units, units that hold every published slot, classes
with nothing published and players outside 0 to 7 are left as they were.

The slot comes from the unheld published slots of the class, in ascending order.
FNV-1a (the capture roll's offset basis and prime, four big-endian bytes per
value) over the turn word at `0x8312B8DC`, the player, the unit slot and the
unit's current upgrade word, modulo their count, indexes that list. Every input
is shared game state, so each peer of a network game applies the same pick.

The evidence is a static read of the generated code: `r16` and `r22` hold the
record offset of the unit whose player and slot the eligibility call receives,
the hooks write only to that record, and `r31` is reloaded from the frame before
any later use. No AI promotion has been observed in the running title. A local
player whose human bit is clear would get the pick in place of the prompt,
because the prompt arm then reads rank 2; whether such a player exists is
unverified.

## Civilization bonus rules

The five `civilization_` kinds of `rerevved.rules` version 1 give the custom
civilizations their bonuses. Up to three civilization packages are loaded, as
IDs 17 to 19 in load order. Further enabled civilization packages are ignored.
A civilization package keeps its `[content]` table and adds a `[payload]`
table. Declare the kinds the script returns in `requires`. `rules.lua` returns:

```lua
return {
    provider_id = "canada",
    rules = {
        {
            id = "forest-food", kind = "civilization_terrain_yield",
            civilization = "canada", unlock_era = "ancient",
            terrain = "forest", component = "food",
            operation = "add", value = 1,
        },
    },
}
```

`civilization` is the ID of a content package of kind `civilization`. It has 1
to 63 lowercase letters, digits and single hyphens, with no hyphen at either
end. A rule applies only while that package is one of the loaded custom
civilizations, and then only to players of that civilization. A rule that names
another package is valid and has no effect. Packages load at launch, so a rule
set published before its package loads starts to apply when the package does.
With no rule published, or while Standard Rules suspends mod rules, a custom
civilization gains no further bonus effects. A building or technology already
granted stays in the game.

In a single-player game without a scenario, the loaded custom civilizations
can also go to AI players at new game. The rules then apply to them as they do
to the human. The `custom_civilization_ai` setting, read at the next new game,
selects the policy. `0` never. `1` is the default: each loaded civilization
joins the native draw as one more equal candidate. `2` places every loaded
civilization in the first AI slots. An AI never receives the civilization the
human plays or one another player already holds. In the same games, the
human's Random row draws among the retail and loaded civilizations as equals.
The small leader portrait of the definition also stands for the leader on the
victory status, statistics, save book and game-over panels. The large one
stands for the winner on the game-over and save and load screens.

A rule with `unlock_era` applies from that era on. An era below Ancient counts
as Ancient. Rules of one kind compose:

| Kind | Effect |
|---|---|
| `civilization_starting_building` | The civilization's first city starts with the building. |
| `civilization_terrain_yield` | Adds `value` (1 to 10) to the tile's Food or Production on Plains or Forest, as `terrain` and `component` name. Values add. |
| `civilization_building_cost` | Lowers the building's cost by `percentage_delta` (-90 to -1) percentage points. Deltas add and the total stops at -90. The discount truncates toward zero, so a Market at -50 costs half of a cost of zero or more, rounded up. |
| `civilization_unit_scalar` | Adds `value` (1 to 10) to the unit's Defense or Attack, as `property` names. A unit with no base Attack stays at zero. Values add. |
| `civilization_technology` | Grants the technology when the game makes its era technology grants for a player whose era has reached `unlock_era`, unless the player has it. A rule enabled after that point waits for the next such grant. |

The tokens are `temple`, `market`, `plains`, `forest`, `production`, `food`,
`add`, `riflemen`, `defense`, `attack` and `railroad`, with the era tokens
above. Unsupported values report this set. The ability text of the
civilization comes from its definition file and does not change with the rules.

## Civilization greeting music

A civilization package may hold two optional MP3 files beside
`civilization.toml`. `music.mp3` plays when the player first meets the leader.
`music_short.mp3` plays at later contacts. With only `music.mp3`, it serves
both. `music_short.mp3` alone is ignored. Without `music.mp3`, the package
plays the American greeting music as before.

Loading the package fails, naming the file, when a file is empty or larger than
71136 bytes. That is the size of the largest retail leader greeting,
`FranceMusic.mp3`. It also fails when a file is not whole MPEG audio Layer 3
frames. The file must start with a frame header, so an ID3 tag fails, and
nothing may follow the last complete frame. The retail greetings are 22050 Hz
stereo MP3s of about 3 to 9 seconds.

## Civilization leader figure

A civilization package may name its own 3D leader figure with the optional key
`leader_figure` in `civilization.toml`. The value is the file stem of the
figure's leader manifest: 1 to 31 lower-case letters, digits and underscores,
such as `can_macdonald`. Loading the package fails, naming the key, for any
other value.

The figure applies when an enabled mod holds `<leader_figure>.xml` in its
content archive, `mods/<id>/content/dlc.fpk`. The selection screen and the
diplomacy scene then load that manifest instead of the stand-in leader. Without
the key, or when no enabled mod's archive holds the manifest, the civilization
keeps the stand-in, Lincoln. The log names which applies for each civilization.

The manifest and the files it names are loaded like those of a retail leader.
The CSV file beside the manifest, `<leader_figure>.csv`, holds its sound
markers. A figure stem must differ from every retail leader's stem.

## Civilization dialogue

For a voiced figure, place the MP3 files under `voice/` in the civilization
folder and include the sound marker CSV beside the figure XML inside
`content/dlc.fpk`. Declare the bank in `civilization.toml`.

```toml
[voice]
stem = "can92vox"
code = "CAN92"
entries = [1, 10, 20]
```

Each entry selects a numbered clip. For entry 1 the file is
`voice/can92vox1.mp3`, the sound is `SND_CAN92_VOX_1` and the CSV event is
`AS3D_CAN92_VOX_1`. Use a distinct stem and code for each civilization.
The title adds the sound and 3D script records in memory. Leave the game
archives unchanged. Greeting music uses separate files and events.

## Civilization win achievement

A civilization package may opt into the supplied win portrait with this exact
table in `civilization.toml`:

```toml
[achievements]
win = "achievement_win.dds"
```

The file must be beside `civilization.toml` and must be an uncompressed
A8R8G8B8 DDS containing exactly a 128 by 128 image. The title registers the
`We the North` achievement (15G) for the stable package ID `canada`. It awards
only for a non-network victory by the local human playing that package; an AI
winner, another civilization, or a missing opt-in does not qualify. The
portrait is addressed as `civ:canada/achievement_win.dds` by the achievement
icon provider.

## Building and Wonder effects

[`building_effect_rules.h`](../api/building_effect_rules.h) and
[`wonder_effect_rules.h`](../api/wonder_effect_rules.h) each provide a version
function, a support query, registration, and a stateless preview. The two
domains version independently. The Lua kinds `building_yield` and
`wonder_completion_technology` publish through their V2 entry points.

| Effect | Behavior |
|---|---|
| `BUILDING_EFFECT_CHINESE_LIBRARY_FIXED_GOLD` | A Library in a Chinese-owned city adds the rule amount (1 in V1) to the city's final Gold, after native modifiers and overrides. Native Science is unchanged. Existing Libraries qualify. |
| `WONDER_EFFECT_STONEHENGE_RELIGION` | When Stonehenge newly completes, the completing city's owner acquires ordinary Religion once if it does not already have it. Every native Stonehenge effect, including Culture, is unchanged. |
| `WONDER_EFFECT_STONEHENGE_RELIGION_CULTURE` | Not implemented. A valid registration returns `ERR_UNAVAILABLE` (-14), retains nothing, and changes no guest state. The ID stays reserved; treat it as an inactive effect. |

Activation, loading, transfer, reset, owner synchronization, and repeated
yield calculation are not a new completion, so no Religion grant is retroactive. Acquired Religion is ordinary
saved technology state and remains after the package is removed. Ongoing
effects follow the current city owner. Loadout changes and package removal
take effect after a restart. The effects expose no guest item numbers, table
slots, or callbacks.

### Effect requests and registration

Resolve the domain's version function and every required entry point before
use. Each request sets `structSize` to at least the declared size, zeroes its
reserved fields, and supplies provider and rule IDs of 1 to 63 bytes followed
by NUL. IDs start with a lowercase ASCII letter or digit and contain only
lowercase ASCII letters, digits, `.`, `_`, or `-`. The host validates IDs before reporting an unavailable
effect and retains no request bytes.

Support and preview outputs need at least 32 bytes. A null output returns
`ERR_INVALID_ARGUMENT`. The host clears the smaller of `outSize` and its own
output size, checks the output size before the inputs, and leaves any later
bytes untouched. On success, `structSize` reports the producer's size. Inputs
and outputs must not overlap. Support and preview calls are stateless,
thread-safe, and independent of gameplay availability. These APIs accept no
live handles.

Both support queries report `runtimeAvailable = 1`. Support is not a
reservation or an activation guarantee, so always check the registration
result.

A rule's identity is its provider and rule ID within its domain; V1 and V2
share that identity. Registering an identical normalized request again
returns `OK` without retaining a duplicate. A different request under a
retained identity returns `ERR_CONFLICT` (-12) and leaves the registry
unchanged. Library rules with distinct identities add their amounts in any
registration order. A request that would move the sum outside the signed
32-bit range returns `ERR_INVALID_ARGUMENT` and retains nothing. Religion rules
do not add together: any number of them grants Religion at most once per
completion. Registration is thread-safe, and retained rules last for the
process.

### V2 amounts

The independently versioned V2 entry points are:

| Building | Wonder |
|---|---|
| `BuildingEffectRulesV2AbiVersion` | `WonderEffectRulesV2AbiVersion` |
| `GetBuildingEffectSupportV2` | `GetWonderEffectSupportV2` |
| `RegisterBuildingEffectRuleV2` | `RegisterWonderEffectRuleV2` |
| `PreviewBuildingEffectV2` | `PreviewWonderEffectV2` |

Both V2 version functions return 2; the V1 functions and layouts are
unchanged. V2 uses the same effect IDs. A V1 request equals the V2 request with
amount 1 for the Library and amount 0 for Stonehenge.

`BuildingEffectRuleV2` and `WonderEffectRuleV2` are 160 bytes: `structSize`,
two 64-byte ID arrays, `effect`, a signed 32-bit `amount`, and five zeroed
reserved fields. The 32-byte V2 support records hold `structSize`,
`runtimeAvailable`, signed `minAmount` and `maxAmount`, and four zeroed
reserved fields. Building support reports `INT32_MIN` through `INT32_MAX`.
Wonder support reports 0 through 0, because the Religion grant has no amount;
any other Religion amount returns `ERR_INVALID_ARGUMENT`.

The Library amount is a flat addition to final Gold and may be positive, zero,
or negative; zero adds nothing. Amounts never undo acquired Religion or yields
already credited.

### Effect previews

Previews evaluate hypothetical inputs supplied by the caller. They have no
side effects: they do not register rules, detect completion, credit yields,
change caches, or acquire technology. A successful preview does not show that
an effect is live. V1 and V2 previews share the same query and result records.

- The Library preview takes the owner's civilization, Library presence, and
  final native Gold and Science. It adds the amount to Gold only for a
  Chinese-owned Library and returns Science unchanged.
- The Religion preview takes Stonehenge presence, new-completion and
  Religion-owned flags (each exactly 0 or 1), and native Culture. It returns
  Culture unchanged, reports `PREVIEW_MATCHED`, and reports Religion grant
  intent only for a new completion when Religion is not owned.
- The unavailable Culture replacement still previews: it adds the amount (5 in
  V1) to Culture that the caller has already reduced by the native Stonehenge
  effects, and reports replacement and Religion intent. Any signed 32-bit
  amount validates; zero or negative amounts keep that intent.

Yields use the signed 16-bit range; out-of-range input returns
`ERR_INVALID_ARGUMENT`. Addition is checked in a wider type and never wraps or
clamps. An overflowing result returns success with `PREVIEW_MATCHED` and
`PREVIEW_OVERFLOW`, keeps the supplied yields, and reports no Wonder grant or
replacement intent. The Religion grant adds no Culture and cannot overflow.

### Library Gold hooks

[building_effect_rules_hooks.cpp](../src/building_effect_rules_hooks.cpp) adds
the summed amount N of the retained Library rules in two places in city update
`0x82D13978`. Both run on the guest main thread.

| Phase | Hook | Effect for a matching city |
|---|---|---|
| Cache | Before `0x82D1537C`, after native overrides and before the mode -1 exit | Modes -1 and 0 set the signed 16-bit Gold cache at city `+0x46` to its native value plus N. Mode 0 also adds N to the owner's Gold aggregate (`0x830EE388 + owner*0x28 + 0x0C`), which native code accumulated earlier in the same call. Other modes are unchanged. |
| Credit | Before the reserve store `0x82D15610` | Adds N to the stored value, the old reserve plus native credit Gold, for the owner's reserve `0x830ED544 + owner*4`. The native credit input at stack `+0x7C` is unchanged. |

A city matches when its owner index is a valid player, the live owner byte at
city `+0x00` equals the owner used for the aggregate and reserve rows, that
player's civilization at `0x830ECD28 + owner*4` is Chinese (6), and the Library
flag (`0x20` of the word at city `+0x10`) is set. Each phase re-reads these
inputs. A city whose owner bytes at `+0x00` and `+0x01` both equal the excluded
player word `0x82F700B0` never matches, because native code zeroes its credit
after the cache phase. Native Science and the Science aggregate are never
written.

Before writing anything, the cache phase checks the 16-bit cache, the 32-bit
aggregate in mode 0, and the reserve sum the credit will need. Any overflow or
unreadable input leaves that call native. In mode 0 it records N for the same
call's credit phase, keyed by the guest stack frame, so a later registry change
cannot split one call's display and credit. The credit phase rechecks the
32-bit sum; if the reserve changed so that the check fails, that call's credit
stays native while its cache and aggregate keep N. Neither phase wraps or
clamps.

N is added for each executed mode 0 credit, not once per city per turn. The
turn loop can make more than one mode 0 call for a city, and a cached turn path
can skip the credit; native Gold follows the same cadence. Ownership changes
take effect at the next call. The city Gold total is recomputed through mode -1
when read, so it includes N.

### Stonehenge Religion hooks

[wonder_effect_rules_hooks.cpp](../src/wonder_effect_rules_hooks.cpp) hooks
city update `0x82D13978` before `0x82D16344`, right after the guarded call at
`0x82D16340` to the Wonder claim helper `0x82D16BA0` returns. Native code
reaches that call only after sufficient production, an unclaimed slot, and
eligibility checks, so it marks a new production claim. A claim from any
origin that reaches this edge qualifies.
It runs on the guest thread executing city update. At the hook, `r27` holds the
normalized Wonder index and `r23` holds the city index.

The hook grants Religion only when all of these hold:

- A Religion grant rule is retained.
- The Wonder index is 3, Stonehenge, and the city index is in [0, 128).
- The Stonehenge claim city word `0x830E5164` equals that city, and the claim
  owner word `0x830E5160` equals the signed live owner byte at
  `0x8314FE28 + city*0xBC`.
- The owner is nonnegative, below the signed player count `0x82F700AC`, below
  32, and not the excluded player `0x82F700B0`.
- Every guarded guest read succeeds.

Otherwise the call stays native. When the gates hold, the hook checks that its
registers belong to the current guest thread, then runs guest code through the
SDK dispatcher's trap entry, which saves and restores the interrupted register
state. The availability query `0x82CEF6A8(19, owner)` runs first. Only a result
of exactly 0 continues to the ordinary acquisition
`0x82D09208(owner, 19, city, 5, 1)`: Religion 19, the completing city, the
generic Wonder reward source 5, and state fan-out phase 1. A nested hook hit
does nothing, and no host registry lock is held across these calls. The grant
adds no separate Religion message.

A human player's ordinary new completion without Religion acquired Religion
once, with native Culture and completion presentation unchanged. Completion
with Religion already owned, capture or transfer, save/load after the grant,
AI completion and strategy, hurry, scenario and network ingress, and
multiplayer replication are unverified. Whether the excluded player can reach
this edge is unproved; that owner stays native. If a restored claim slot reads
-1 while a city has enough production invested, Stonehenge can complete
natively again and the hook treats it as a new claim; the availability query
still prevents a second acquisition. There is no recovery policy for corrupted
claim state.

## Supported boundaries

- Gameplay state is a read-only snapshot. Validity bits identify meaningful fields.
- The unit catalog is static and does not enumerate live game objects.
- Unit movement rules add signed values to the completed native result on the
  ordinary `EffectiveUnitMovementLookup` return path. They match civilization,
  base type, and the accepted Unit Catalog identity. The special return,
  movement budget and command cost, AI, and presentation coverage are unproved.
- Unit production cost rules add signed percentage points to the native 100
  percent cost for an accepted civilization, base type, and Unit Catalog
  identity. The title applies the resulting positive percentage to its shared
  scalar for effective unit cost after native discounts. Static code establishes
  that the recovered code that uses unit costs for completion, rush, network
  state, and AI uses this helper. A Windows x64 runtime check confirmed that an
  Aztec Jaguar rule of -50 percentage points changed its displayed production
  cost from 10 to 5 and made a +2 Production queue report three turns.
  Completion, rush application, AI, network, save, and multiplayer behavior
  remain unproved.
- Unit combat rules add signed percentage points to the native attack or defense
  accumulator for an accepted civilization, base type, Unit Catalog identity,
  semantic Forest terrain, and ATTACK or DEFENSE property. ABI 2 accepts only
  Forest. The attack callback joins the native modifier call at `0x82CDABBC`
  using the initialized `r16` accumulator, and defense joins at `0x82CDAC10`
  using `r17`; native call ordering and Guerilla behavior remain in the guest
  path. A nonzero rule also appends `Woodsman {signed}%` to the native
  attack text buffer at `r1+336` or defense buffer at `r1+592` when the full
  256-byte guest range, existing NUL, and formatted line fit checks succeed.
  Checked evaluation and accumulator arithmetic preserve native fallback. The
  Jaguar Woodsman +50% Forest attack and defense bonus passed bounded gameplay
  acceptance. Combat promotions, AI, network, save, scenario, and multiplayer
  paths remain outside that accepted boundary.
- Unit effect rules use ABI 3 and expose the Veteran grant at creation plus
  the nine named native special upgrade effects: Blitz, Infiltration, Guerilla,
  Loyalty, Engineer, Leadership, March, Medic, and Scout. They match
  civilization, base type, and the accepted Unit Catalog identity. Veteran
  raises a lower creation rank to level two and preserves a higher native rank;
  the named special effects report a grant while preserving the queried native
  rank. At creation, the title ORs granted special upgrades into the native upgrade word
  without spending rank; March also adds one movement point. The Veteran path
  preserves the native `+0x3C` gate, UEA 50 route, and saturation at a maximum of two.
  A Windows x64 runtime check confirmed that a newly created Jaguar Warrior
  received and displayed a registered Guerilla grant. Guerilla combat behavior
  and runtime coverage for the other named effects, combat promotion, AI, save,
  scenario, multiplayer, and persistence remain unproved.
- Unique Unit rules compose at the documented boundary for base stats before the
  title applies its native modifiers.
- Unique Era Ability rules cover only the IDs and effects documented by that ABI.
- Nation Select Text rules replace complete printable ASCII fields on the
  civilization information screen. ABI 2 supports leader, civilization, and
  trait fields for each civilization; the four global era labels; rows selected
  by civilization and effective ability; the global Unique Unit heading; and
  Unique Unit rows selected by civilization and identity. Multiple matching rules
  preserve native text.
- The title selects the main menu logo internally. At startup the title
  asks the SDK resolver for `file-data/GFX_MainMenu_logo.dds`, validates the
  selected package payload as the supported legacy 1024x256 A8R8G8B8 DDS, and
  applies it at the opener for type 11. An invalid or unavailable payload
  keeps the original asset. There is no public ABI for overriding asset
  files or general API for replacing assets.

These interfaces do not provide raw access to guest memory, save modification,
runtime event scripting, or a general API for live objects.
