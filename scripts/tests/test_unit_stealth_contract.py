from __future__ import annotations

import re
import tomllib
import unittest
from collections import deque
from pathlib import Path

from generated_scan import chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]

HOOKS = [
    {
        "address": 0x82D12AD0,
        "name": "ApplyUnitStealthVisibility",
        "registers": ["r29"],
    },
    {
        "address": 0x82CF5EE0,
        "name": "HideUnitStealthCursorTarget",
        "registers": ["r14", "r21", "r22"],
        "jump_address_on_true": 0x82CF61A0,
    },
]

VISIBILITY_ANCHOR = (
    "loc_82D12AD0:\n"
    "\t// lwz r31,112(r1)\n"
    "\tctx.r31.u64 = REX_LOAD_U32(ctx.r1.u32 + 112);\n"
)
VISIBILITY_WINDOW = (
    "loc_82D12AD0:\n"
    "\t// lwz r31,112(r1)\n"
    "\tApplyUnitStealthVisibility(ctx.r29);\n"
    "\tctx.r31.u64 = REX_LOAD_U32(ctx.r1.u32 + 112);\n"
)
CURSOR_ANCHOR = (
    "loc_82CF5EE0:\n"
    "\t// lwz r3,-4128(r27)\n"
    "\tctx.r3.u64 = REX_LOAD_U32(ctx.r27.u32 + -4128);\n"
)
CURSOR_WINDOW = (
    "loc_82CF5EE0:\n"
    "\t// lwz r3,-4128(r27)\n"
    "\tif (HideUnitStealthCursorTarget(ctx.r14, ctx.r21, ctx.r22)) {\n"
    "\t\tgoto loc_82CF61A0;\n"
    "\t}\n"
    "\telse {\n"
    "\t}\n"
    "\tctx.r3.u64 = REX_LOAD_U32(ctx.r27.u32 + -4128);\n"
)
CURSOR_TARGET = "loc_82CF61A0:\n\t// li r3,13\n\tctx.r3.s64 = 13;\n"
HOOK_CALL = re.compile(
    r"^\s*(?:if \()?(ApplyUnitStealthVisibility|HideUnitStealthCursorTarget)\(ctx\."
)


def scan_generated(paths):
    found = {"hook": [], "native": [], "target": []}
    for lines in chunk_lines(paths):
        previous: deque[str] = deque(maxlen=2)
        for index, line in enumerate(lines):
            if HOOK_CALL.search(line):
                length = 6 if "Hide" in line else 2
                found["hook"].append(
                    "".join([*previous, line, *lines[index + 1 : index + length]])
                )
            elif line in ("loc_82D12AD0:\n", "loc_82CF5EE0:\n"):
                found["native"].append("".join(lines[index : index + 3]))
            elif line == "loc_82CF61A0:\n":
                found["target"].append("".join(lines[index : index + 3]))
            previous.append(line)
    return found


def all_hook_addresses() -> list[int]:
    addresses = []
    for path in sorted((ROOT / "config").glob("*.toml")):
        config = tomllib.loads(path.read_text(encoding="utf-8"))
        addresses += [hook["address"] for hook in config.get("midasm_hook", [])]
    return addresses


class UnitStealthContractTests(unittest.TestCase):
    def test_hook_entries_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/unit_stealth_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count("config/unit_stealth_hooks.toml"),
            1,
        )

    def test_one_hook_per_address(self) -> None:
        addresses = all_hook_addresses()
        for hook in HOOKS:
            self.assertEqual(addresses.count(hook["address"]), 1)
        # The movement hook is shared with the unique unit rules.
        self.assertEqual(addresses.count(0x82CF2198), 1)

    def test_bridge_defines_both_hooks_once_and_gates_on_the_rule(self) -> None:
        source = (ROOT / "src/unit_stealth_hooks.cpp").read_text(encoding="utf-8")
        self.assertEqual(
            len(re.findall(r"(?m)^void ApplyUnitStealthVisibility\(", source)), 1
        )
        self.assertEqual(
            len(re.findall(r"(?m)^bool HideUnitStealthCursorTarget\(", source)), 1
        )
        self.assertEqual(source.count("unit_stealth::IsEnabled()"), 2)
        self.assertEqual(source.count("unit_stealth::ApplyVisibilityMask("), 1)
        self.assertEqual(source.count("unit_stealth::HidesTileFromCursor("), 1)
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)

    def test_movement_bonus_follows_the_unique_unit_logic(self) -> None:
        source = (ROOT / "src/unit_movement_rules_hooks.cpp").read_text(
            encoding="utf-8"
        )
        body = source.split("void ApplyUnitMovementBase(", 1)[1]
        self.assertEqual(source.count("unit_stealth::MovementBonus("), 1)
        self.assertLess(
            body.index("applyUniqueUnitMovement("),
            body.index("unit_stealth::MovementBonus("),
        )
        helper = source.split("void applyUniqueUnitMovement(", 1)[1].split(
            "} // namespace", 1
        )[0]
        self.assertNotIn("unit_stealth", helper)

    def test_kind_is_bound_after_shore_ship_attack(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn(
            '{ "unit_stealth", { "units", "detectors", "movement" } }', schema
        )
        names = re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)
        self.assertEqual(
            names[names.index("shore_ship_attack") + 1 :][:2],
            ["unit_stealth", "naval_air_rank"],
        )
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<unit_stealth::Rule>", bundle)
        stages = bundle.split("std::tuple<Stage<TerrainYieldRule>", 1)[1].split(
            " stages;", 1
        )[0]
        self.assertLess(
            stages.index("Stage<shore_ship_attack::Rule>"),
            stages.index("Stage<unit_stealth::Rule>"),
        )
        self.assertLess(
            stages.index("Stage<unit_stealth::Rule>"),
            stages.index("Stage<naval_air_rank::Rule>"),
        )

    def test_generated_hooks_wrap_displaced_instructions_once(self) -> None:
        chunks, found = scan_once("unit_stealth", scan_generated)
        if not chunks:
            self.skipTest("generated guest code is not present")
        self.assertEqual(found["target"], [CURSOR_TARGET])
        if found["hook"]:
            self.assertEqual(
                sorted(found["hook"]), sorted([VISIBILITY_WINDOW, CURSOR_WINDOW])
            )
        else:
            self.assertEqual(
                sorted(found["native"]), sorted([VISIBILITY_ANCHOR, CURSOR_ANCHOR])
            )
            self.skipTest("unit stealth hooks have not been generated")


if __name__ == "__main__":
    unittest.main()
