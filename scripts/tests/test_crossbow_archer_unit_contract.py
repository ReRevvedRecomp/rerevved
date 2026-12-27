from __future__ import annotations

import re
import tomllib
import unittest
from pathlib import Path

from generated_scan import chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]

# (address, register, native instruction the hook follows)
SCAN_ENDS = [
    (0x82CD01A8, "r9", "addi r9,r10,5846"),
    (0x82CFE8CC, "r11", "addi r11,r27,5689"),
    (0x82D0A6E0, "r9", "addi r9,r7,5702"),
    (0x82D1596C, "r8", "addi r8,r25,5846"),
    (0x82E137F4, "r11", "addi r11,r29,5700"),
]
BELOW_BOUND = [
    (0x82D09BA4, "r28", "cmpwi cr6,r28,38"),
    (0x82DE7B5C, "r9", "cmpwi cr6,r9,31"),
    (0x82DE7CC8, "r9", "cmpwi cr6,r9,31"),
    (0x82DEA660, "r11", "cmpwi cr6,r11,31"),
    (0x821BC84C, "r9", "cmpwi cr6,r9,31"),
    (0x82DEE198, "r9", "cmpwi cr6,r9,31"),
    (0x82DFC964, "r11", "cmpwi cr6,r11,31"),
    (0x82E009F8, "r7", "cmpwi cr6,r7,31"),
    (0x82E0C164, "r8", "cmpwi cr6,r8,31"),
    (0x82CF6FEC, "r7", "cmpwi cr6,r7,31"),
    (0x82D14CF0, "r9", "cmpwi cr6,r9,31"),
    (0x82DEB3C4, "r8", "cmpwi cr6,r8,31"),
    (0x82DEB68C, "r11", "cmpwi cr6,r11,31"),
    (0x82DEBDB8, "r10", "cmpwi cr6,r10,31"),
]
UNIQUE_BOUNDS = [
    (0x82D72FD8, "r30", "cmplwi cr6,r30,38"),
    (0x82D783C8, "r27", "cmplwi cr6,r27,38"),
]
UNIQUE_LISTS = [
    (0x82D72F18, "r30", "cmplw cr6,r3,r30"),
    (0x82D782E4, "r27", "cmplw cr6,r3,r27"),
]
COUNT_READS = [
    (0x82CE67CC, ["r8", "r9", "r27"], "lwzx r8,r9,r22"),
    (0x82CE6878, ["r5", "r11", "r27"], "lwzx r5,r11,r22"),
    (0x82CE6C38, ["r9", "r10", "r27"], "lwzx r9,r10,r22"),
    (0x82D275E4, ["r10", "r3", "r31"], "lwzx r10,r3,r11"),
]

HOOKS = [
    {
        "address": 0x82D25184,
        "name": "ApplyCrossbowArcherUnitCount",
        "registers": ["r10"],
        "after_instruction": True,
    },
    *(
        {
            "address": address,
            "name": "ExtendCrossbowArcherScanEnd",
            "registers": [register],
            "after_instruction": True,
        }
        for address, register, _ in SCAN_ENDS
    ),
    *(
        {
            "address": address,
            "name": "MatchCrossbowArcherBelowBound",
            "registers": [register, "cr6"],
            "after_instruction": True,
        }
        for address, register, _ in BELOW_BOUND
    ),
    {
        "address": 0x82D129E8,
        "name": "ClearCrossbowArcherCounts",
        "registers": [],
    },
    {
        "address": 0x82D12DF4,
        "name": "CountCrossbowArcherUnit",
        "registers": ["r4", "r23"],
        "jump_address_on_true": 0x82D12E0C,
    },
    *(
        {
            "address": address,
            "name": "ServeCrossbowArcherCount",
            "registers": registers,
            "after_instruction": True,
        }
        for address, registers, _ in COUNT_READS
    ),
    {
        "address": 0x82CEF170,
        "name": "SelectCrossbowArcherIdentity",
        "registers": ["r3", "r4"],
        "return_on_true": True,
    },
    {
        "address": 0x821BBC98,
        "name": "ApplyCrossbowArcherIcon",
        "registers": ["r31", "r4"],
    },
    *(
        {
            "address": address,
            "name": "VisitCrossbowArcherUniqueUnit",
            "registers": [register, "cr6"],
            "after_instruction": True,
        }
        for address, register, _ in UNIQUE_BOUNDS
    ),
    *(
        {
            "address": address,
            "name": "ListChuKoNuUniqueUnit",
            "registers": [register, "r3", "cr6"],
            "after_instruction": True,
        }
        for address, register, _ in UNIQUE_LISTS
    ),
]
HOOK_NAMES = sorted({hook["name"] for hook in HOOKS})
HOOK_CALL = re.compile(
    r"^\s*(?:if \()?(" + "|".join(HOOK_NAMES) + r")\((ctx\.[^)]*)?\)"
)

# The generated call, the instruction comment before it, and the line after it.
EXPECTED_CALLS = {
    "ApplyCrossbowArcherUnitCount": [
        ("// li r10,38", "ApplyCrossbowArcherUnitCount(ctx.r10);")
    ],
    "ExtendCrossbowArcherScanEnd": [
        (f"// {text}", f"ExtendCrossbowArcherScanEnd(ctx.{register});")
        for _, register, text in SCAN_ENDS
    ],
    "MatchCrossbowArcherBelowBound": [
        (f"// {text}", f"MatchCrossbowArcherBelowBound(ctx.{register}, ctx.cr6);")
        for _, register, text in BELOW_BOUND
    ],
    "ServeCrossbowArcherCount": [
        (
            f"// {text}",
            f"ServeCrossbowArcherCount({', '.join('ctx.' + r for r in registers)});",
        )
        for _, registers, text in COUNT_READS
    ],
    "VisitCrossbowArcherUniqueUnit": [
        (f"// {text}", f"VisitCrossbowArcherUniqueUnit(ctx.{register}, ctx.cr6);")
        for _, register, text in UNIQUE_BOUNDS
    ],
    "ListChuKoNuUniqueUnit": [
        (f"// {text}", f"ListChuKoNuUniqueUnit(ctx.{register}, ctx.r3, ctx.cr6);")
        for _, register, text in UNIQUE_LISTS
    ],
    "ApplyCrossbowArcherIcon": [
        ("// mr r3,r29", "ApplyCrossbowArcherIcon(ctx.r31, ctx.r4);")
    ],
}


def scan_generated(paths):
    calls: dict[str, list[tuple[str, str]]] = {name: [] for name in HOOK_NAMES}
    for lines in chunk_lines(paths):
        for index, line in enumerate(lines):
            match = HOOK_CALL.search(line)
            if not match:
                continue
            call = line.strip().removeprefix("if (")
            call = call.removesuffix(") {").removesuffix(";") + ";"
            calls[match.group(1)].append((index, call, lines))
    result: dict[str, list[tuple[str, str]]] = {}
    for name, found in calls.items():
        result[name] = []
        for index, call, lines in found:
            # An after-instruction hook follows the instruction's own statement, so the
            # comment is the nearest earlier "//" line that is not the hook's own.
            comment = next(
                (
                    lines[i].strip()
                    for i in range(index - 1, index - 6, -1)
                    if lines[i].strip().startswith("//")
                ),
                "",
            )
            result[name].append(
                (comment, call.removesuffix(";") + ";", lines[index : index + 8])
            )
    return result


class CrossbowArcherUnitContractTests(unittest.TestCase):
    def test_hook_entries_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/crossbow_archer_unit_hooks.toml").read_text(
                encoding="utf-8"
            )
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        addresses = [hook["address"] for hook in HOOKS]
        self.assertEqual(len(addresses), len(set(addresses)))
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/crossbow_archer_unit_hooks.toml"
            ),
            1,
        )

    def test_bridge_defines_every_hook_once(self) -> None:
        source = (ROOT / "src/crossbow_archer_unit_hooks.cpp").read_text(
            encoding="utf-8"
        )
        for name in HOOK_NAMES:
            returns = (
                "bool"
                if name in ("CountCrossbowArcherUnit", "SelectCrossbowArcherIdentity")
                else "void"
            )
            self.assertEqual(
                len(re.findall(rf"(?m)^{returns} {name}\(", source)), 1, name
            )
        self.assertEqual(
            len(re.findall(r"(?m)^REX_HOOK_RAW\(sub_82CFD210\)", source)), 1
        )

    def test_kind_is_bound_in_schema_order(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn(
            '{ "crossbow_archer_unit", { "attack", "defense", "production" } }', schema
        )
        self.assertEqual(
            re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)[17],
            "crossbow_archer_unit",
        )
        self.assertIn("case 17:", host)
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<crossbow_archer_unit::Rule>", bundle)
        self.assertTrue(
            bundle.split("stages;", 1)[0]
            .rstrip()
            .endswith(
                "Stage<crossbow_archer_unit::Rule>, Stage<building_veteran::Rule>, Stage<civilization_bonus::Rule>>"
            )
        )

    def test_added_type_keeps_the_dense_catalog_count(self) -> None:
        ids = (ROOT / "api/game_ids.h").read_text(encoding="utf-8")
        self.assertRegex(ids, r"UNIT_TYPE_COUNT\s*=\s*29,")
        self.assertRegex(ids, r"UNIT_TYPE_CROSSBOW_ARCHER\s*=\s*38,")

    def test_generated_hooks_follow_their_native_instruction_once(self) -> None:
        chunks, calls = scan_once("crossbow_archer_unit", scan_generated)
        if not chunks or not any(calls.values()):
            self.skipTest("crossbow archer hooks have not been generated")
        for name, expected in EXPECTED_CALLS.items():
            with self.subTest(hook=name):
                found = [(comment, call) for comment, call, _ in calls[name]]
                self.assertEqual(sorted(found), sorted(expected))
        self.assertEqual(len(calls["ClearCrossbowArcherCounts"]), 1)
        self.assertEqual(calls["ClearCrossbowArcherCounts"][0][0], "// bl 0x827f7bb0")
        self.assertEqual(
            calls["ClearCrossbowArcherCounts"][0][1], "ClearCrossbowArcherCounts();"
        )

    def test_conditional_hooks_branch_to_the_native_continuation(self) -> None:
        chunks, calls = scan_once("crossbow_archer_unit", scan_generated)
        if not chunks or not any(calls.values()):
            self.skipTest("crossbow archer hooks have not been generated")
        count = calls["CountCrossbowArcherUnit"]
        self.assertEqual(len(count), 1)
        window = "".join(count[0][2])
        self.assertEqual(count[0][0], "// lwzx r6,r9,r20")
        self.assertIn("goto loc_82D12E0C;", window)
        self.assertIn("ctx.r6.u64 = REX_LOAD_U32(ctx.r9.u32 + ctx.r20.u32);", window)
        select = calls["SelectCrossbowArcherIdentity"]
        self.assertEqual(len(select), 1)
        window = "".join(select[0][2])
        self.assertIn(
            "if (SelectCrossbowArcherIdentity(ctx.r3, ctx.r4)) {\n\t\treturn;", window
        )


if __name__ == "__main__":
    unittest.main()
