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
        "address": 0x82CD9904,
        "name": "SkipShoreShipAttackAdvance",
        "registers": ["r1", "r22"],
        "jump_address_on_true": 0x82CD9960,
    },
    {
        "address": 0x82CF33A4,
        "name": "NoteShoreShipAttackChecker",
        "registers": ["r3", "r4"],
    },
    {
        "address": 0x82CF3554,
        "name": "AllowShoreShipAttackTarget",
        "registers": ["r30"],
        "jump_address_on_true": 0x82CF3560,
    },
    {
        "address": 0x82CDB394,
        "name": "HalveShoreShipAttacker",
        "registers": ["r1", "r26"],
    },
    {
        "address": 0x82CDA204,
        "name": "ClearShoreShipAttackSupport",
        "registers": ["r1", "r21", "r20"],
    },
]

HOOK_NAME = "SkipShoreShipAttackAdvance"
HOOK_WINDOW = (
    "loc_82CD9904:\n"
    "\t// lwz r11,144(r1)\n"
    "\tif (SkipShoreShipAttackAdvance(ctx.r1, ctx.r22)) {\n"
    "\t\tgoto loc_82CD9960;\n"
    "\t}\n"
    "\telse {\n"
    "\t}\n"
    "\tctx.r11.u64 = REX_LOAD_U32(ctx.r1.u32 + 144);\n"
)
# The generated code before the hook was added.
NATIVE_ANCHOR = (
    "loc_82CD9904:\n"
    "\t// lwz r11,144(r1)\n"
    "\tctx.r11.u64 = REX_LOAD_U32(ctx.r1.u32 + 144);\n"
)
NATIVE_TARGET = "loc_82CD9960:\n\t// li r3,0\n\tctx.r3.s64 = 0;\n"
HOOK_CALL = re.compile(r"^\s*(?:if \()?" + HOOK_NAME + r"\(ctx\.")


def scan_generated(paths):
    found = {"hook": [], "native": [], "target": []}
    for lines in chunk_lines(paths):
        previous: deque[str] = deque(maxlen=2)
        for index, line in enumerate(lines):
            if HOOK_CALL.search(line):
                found["hook"].append(
                    "".join([*previous, line, *lines[index + 1 : index + 6]])
                )
            elif line == "loc_82CD9904:\n":
                found["native"].append("".join(lines[index : index + 3]))
            elif line == "loc_82CD9960:\n":
                found["target"].append("".join(lines[index : index + 3]))
            previous.append(line)
    return found


def all_hook_addresses() -> list[int]:
    addresses = []
    for path in sorted((ROOT / "config").glob("*.toml")):
        config = tomllib.loads(path.read_text(encoding="utf-8"))
        addresses += [hook["address"] for hook in config.get("midasm_hook", [])]
    return addresses


class ShoreShipAttackContractTests(unittest.TestCase):
    def test_hook_entry_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/shore_ship_attack_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/shore_ship_attack_hooks.toml"
            ),
            1,
        )

    def test_one_hook_per_address(self) -> None:
        # The naval hooks own the gate callers.
        addresses = all_hook_addresses()
        for hook in HOOKS:
            self.assertEqual(addresses.count(hook["address"]), 1)
        for address in (0x82D2C480, 0x82CC0000, 0x82CF6620, 0x82D2CDFC):
            self.assertEqual(addresses.count(address), 1)

    def test_bridge_dispatches_gate_after_naval_and_defines_the_guard(self) -> None:
        source = (ROOT / "src/naval_city_attack_hooks.cpp").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(rf"(?m)^bool {HOOK_NAME}\(", source)), 1)
        self.assertEqual(source.count("rerevved::shore_ship_attack::IsEnabled()"), 5)
        self.assertEqual(source.count("shore_ship_attack::FrameHalvesAttacker("), 2)
        self.assertEqual(source.count("shore_ship_attack::AllowsShipTarget("), 1)
        self.assertEqual(source.count("shore_ship_attack::GateResult("), 1)
        self.assertEqual(source.count("shore_ship_attack::SkipAdvance("), 1)
        gate = source.split("bool overrideGate(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(
            gate.index("naval_city_attack::GateResult("),
            gate.index("shore_ship_attack::GateResult("),
        )
        # The shore decision reuses the naval marker that the Move refusal consumes.
        self.assertEqual(source.count("NoteGateForced("), 1)
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)

    def test_kind_is_bound_after_naval_city_attack(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn('{ "shore_ship_attack", { "units" } }', schema)
        names = re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)
        self.assertEqual(
            names[names.index("naval_city_attack") + 1], "shore_ship_attack"
        )
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<shore_ship_attack::Rule>", bundle)
        stages = bundle.split("std::tuple<Stage<TerrainYieldRule>", 1)[1].split(
            " stages;", 1
        )[0]
        self.assertLess(
            stages.index("Stage<naval_city_attack::Rule>"),
            stages.index("Stage<shore_ship_attack::Rule>"),
        )

    def test_generated_hook_wraps_displaced_instruction_once(self) -> None:
        chunks, found = scan_once("shore_ship_attack", scan_generated)
        if not chunks:
            self.skipTest("generated guest code is not present")
        self.assertEqual(len(found["target"]), 1)
        self.assertEqual(found["target"][0], NATIVE_TARGET)
        if found["hook"]:
            self.assertEqual(found["hook"], [HOOK_WINDOW])
        else:
            self.assertEqual(found["native"], [NATIVE_ANCHOR])
            self.skipTest("shore ship attack hook has not been generated")


if __name__ == "__main__":
    unittest.main()
