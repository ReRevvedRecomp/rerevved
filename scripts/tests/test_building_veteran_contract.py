from __future__ import annotations

import re
import tomllib
import unittest
from collections import deque
from pathlib import Path

from generated_scan import chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]

HOOK = {
    "address": 0x82D15B48,
    "name": "ApplyBuildingVeteranRank",
    "registers": ["r10", "r25", "r5"],
}

HOOK_CALL = "\tApplyBuildingVeteranRank(ctx.r10, ctx.r25, ctx.r5);\n"
STORE = "\tREX_STORE_U8(ctx.r30.u32 + ctx.r29.u32, ctx.r10.u8);\n"
NATIVE_WINDOW = (
    "loc_82D15B2C:\n"
    "\t// rlwinm r11,r26,8,0,23\n"
    "\tctx.r11.u64 = __builtin_rotateleft64(ctx.r26.u32 | (ctx.r26.u64 << 32), 8) & 0xFFFFFF00;\n"
    "\t// lwz r28,156(r1)\n"
    "\tctx.r28.u64 = REX_LOAD_U32(ctx.r1.u32 + 156);\n"
    "\t// lbzx r9,r31,r9\n"
    "\tctx.r9.u64 = REX_LOAD_U8(ctx.r31.u32 + ctx.r9.u32);\n"
    "\t// mr r4,r25\n"
    "\tctx.r4.u64 = ctx.r25.u64;\n"
    "\t// add r8,r11,r27\n"
    "\tctx.r8.u64 = ctx.r11.u64 + ctx.r27.u64;\n"
    "\t// addi r29,r28,5\n"
    "\tctx.r29.s64 = ctx.r28.s64 + 5;\n"
    "\t// mulli r30,r8,84\n"
    "\tctx.r30.s64 = static_cast<int64_t>(ctx.r8.u64 * static_cast<uint64_t>(84));\n"
    "\t// stbx r10,r30,r29\n" + STORE
)
HOOKED_WINDOW = NATIVE_WINDOW.replace(STORE, HOOK_CALL + STORE)
# The two native arms that set the rank, then the shared store.
RANK_ARMS = (
    "loc_82D15B20:\n"
    "\t// li r10,1\n"
    "\tctx.r10.s64 = 1;\n"
    "\t// b 0x82d15b2c\n"
    "\tgoto loc_82D15B2C;\n"
    "loc_82D15B28:\n"
    "\t// li r10,2\n"
    "\tctx.r10.s64 = 2;\n"
    "loc_82D15B2C:\n"
)
CITY_WORD_LOAD = "\t// lwzx r5,r31,r7\n"
ALLOWED_TARGETS = {"loc_82D15B20", "loc_82D15B28"}
STORE_LINE = STORE.strip()
WRITE_R5 = re.compile(r"ctx\.r5\.\w+\s*=[^=]|\bbl\b|sub_[0-9A-F]{8}\(")


def scan_generated(paths):
    found = {"window": [], "arms": [], "segment": [], "calls": 0, "entries": 0}
    for lines in chunk_lines(paths):
        recent: deque[str] = deque(maxlen=160)
        for index, line in enumerate(lines):
            if line == "loc_82D15B2C:\n":
                window = []
                for text in lines[index:]:
                    window.append(text)
                    if text.strip() == STORE_LINE:
                        break
                found["window"].append("".join(window))
                found["arms"].append("".join(lines[index - 8 : index + 1]))
                history = list(recent)
                start = max(
                    i for i, text in enumerate(history) if text == CITY_WORD_LOAD
                )
                found["segment"].append("".join(history[start + 2 :]))
            if line.strip().startswith("ApplyBuildingVeteranRank("):
                found["calls"] += 1
            if "goto loc_82D15B2C;" in line:
                found["entries"] += 1
            recent.append(line)
    return found


def all_hook_addresses() -> list[int]:
    addresses = []
    for path in sorted((ROOT / "config").glob("*.toml")):
        config = tomllib.loads(path.read_text(encoding="utf-8"))
        addresses += [hook["address"] for hook in config.get("midasm_hook", [])]
    return addresses


class BuildingVeteranContractTests(unittest.TestCase):
    def test_hook_entry_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/building_veteran_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": [HOOK]})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/building_veteran_hooks.toml"
            ),
            1,
        )

    def test_one_hook_per_address(self) -> None:
        addresses = all_hook_addresses()
        self.assertEqual(addresses.count(HOOK["address"]), 1)
        # The creation grant hook follows the rank store and keeps its own site.
        self.assertEqual(addresses.count(0x82D15B84), 1)

    def test_bridge_defines_the_hook_once_and_leaves_native_without_a_rule(
        self,
    ) -> None:
        source = (ROOT / "src/building_veteran_hooks.cpp").read_text(encoding="utf-8")
        self.assertEqual(
            len(re.findall(r"(?m)^void ApplyBuildingVeteranRank\(", source)), 1
        )
        self.assertEqual(source.count("building_veteran::EffectiveMasks()"), 1)
        self.assertEqual(source.count("building_veteran::VeteranRank("), 1)
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)
        body = source.split("void ApplyBuildingVeteranRank(", 1)[1]
        self.assertLess(body.index("return;"), body.index("VeteranRank("))

    def test_kind_is_bound_in_schema_order(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn('{ "building_veteran", { "building", "class" } }', schema)
        names = re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)
        self.assertEqual(
            names[18:21],
            ["era_unit_ability", "building_veteran", "civilization_starting_building"],
        )
        self.assertIn("case 19:", host)
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<building_veteran::Rule>", bundle)
        stages = bundle.split("std::tuple<Stage<TerrainYieldRule>", 1)[1].split(
            " stages;", 1
        )[0]
        self.assertTrue(
            stages.endswith(
                "Stage<building_veteran::Rule>, Stage<civilization_bonus::Rule>>"
            )
        )
        self.assertLess(
            stages.index("Stage<crossbow_archer_unit::Rule>"),
            stages.index("Stage<building_veteran::Rule>"),
        )

    def test_harbor_is_the_only_building_token(self) -> None:
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        table = bundle.split("constexpr Token veteranBuildings[] = {", 1)[1].split(
            "};", 1
        )[0]
        self.assertEqual(
            re.findall(r'\{ "([a-z_]+)", (\d+) \}', table), [("harbor", "13")]
        )
        header = (ROOT / "src/building_veteran_rules.h").read_text(encoding="utf-8")
        self.assertIn("constexpr uint32_t kHarborBit", header)
        self.assertIn("1u << 13;", header)

    def test_generated_hook_wraps_the_rank_store_once(self) -> None:
        chunks, found = scan_once("building_veteran", scan_generated)
        if not chunks:
            self.skipTest("generated guest code is not present")
        self.assertEqual(len(found["window"]), 1)
        self.assertEqual(found["arms"], [RANK_ARMS])
        self.assertEqual(found["entries"], 1)
        self.assertEqual(len(found["segment"]), 1)
        segment = found["segment"][0]
        self.assertNotRegex(segment, WRITE_R5)
        self.assertEqual(
            set(re.findall(r"goto (loc_[0-9A-F]{8});", segment)),
            ALLOWED_TARGETS | {"loc_82D15B2C"},
        )
        if found["calls"]:
            self.assertEqual(found["calls"], 1)
            self.assertEqual(found["window"], [HOOKED_WINDOW])
        else:
            self.assertEqual(found["window"], [NATIVE_WINDOW])
            self.skipTest("building veteran hook has not been generated")


if __name__ == "__main__":
    unittest.main()
