from __future__ import annotations

import re
import tomllib
import unittest
from collections import deque
from pathlib import Path

from generated_scan import WindowCollector, chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]
CONFIG = ROOT / "config/raging_barbarians_hooks.toml"
SOURCE = ROOT / "src/raging_barbarians_hooks.cpp"

NAMES = (
    "ApplyRagingBarbariansFecundity",
    "ApplyRagingBarbariansAggression",
)
HOOK_CALLS = {name: re.compile(rf"^\s*{name}\(ctx\.") for name in NAMES}
# Native sites of the departure comparison (0x82CC1308) and the unit creation
# call (return address 0x82D15AB4), found by their generated labels.
SITES = {
    "departure": ("loc_82CC12FC:", 60),
    "creation": ("ctx.lr = 0x82D15AB4;", 12),
}


def scan_generated(paths):
    counts = dict.fromkeys((*NAMES, *SITES), 0)
    collector = WindowCollector()
    for lines in chunk_lines(paths):
        previous: deque[str] = deque(maxlen=40)
        for line in lines:
            collector.advance(line)
            if "RagingBarbarians" in line:
                for name, call in HOOK_CALLS.items():
                    if call.search(line):
                        counts[name] += 1
                        collector.start(name, [*previous, line], 40)
            for site, (anchor, after) in SITES.items():
                if line.strip() == anchor:
                    counts[site] += 1
                    collector.start(site, [line], after)
            previous.append(line)
        collector.end_chunk()
    return counts, collector.windows


class RagingBarbariansContractTests(unittest.TestCase):
    def test_native_hook_boundaries(self):
        hooks = tomllib.loads(CONFIG.read_text(encoding="utf-8"))["midasm_hook"]
        self.assertEqual(
            hooks,
            [
                {
                    "address": 0x82D153E4,
                    "name": "ApplyRagingBarbariansFecundity",
                    "registers": ["r10", "r31", "r24"],
                },
                {
                    "address": 0x82CB3F44,
                    "name": "ApplyRagingBarbariansAggression",
                    "registers": ["r11", "r3"],
                },
            ],
        )

    def test_consumer_only_write(self):
        source = SOURCE.read_text(encoding="utf-8")
        self.assertNotIn("REX_STORE_", source)
        self.assertNotIn("TranslateVirtual<uint8_t*>", source)
        self.assertNotIn("0x830E8FD0", source)
        self.assertEqual(
            re.findall(r"\b(\w+)\.s64\s*=", source), ["fecundity", "aggression"]
        )

    def test_title_setting_and_freeze_ingress(self):
        settings = (ROOT / "src/raging_barbarians_settings.cpp").read_text(
            encoding="utf-8"
        )
        overlay = (ROOT / "src/overlay_settings.cpp").read_text(encoding="utf-8")
        self.assertIn(
            'REXCVAR_DEFINE_BOOL(raging_barbarians, false, "ReRevved",', settings
        )
        self.assertEqual(settings.count("REXCVAR_GET(raging_barbarians)"), 1)
        freeze, evaluate = settings.split("Evaluation Evaluate(", 1)
        self.assertIn(
            "frozenEnabled.store(!standardRules && REXCVAR_GET(raging_barbarians)",
            freeze,
        )
        self.assertNotIn("REXCVAR_GET", evaluate)
        self.assertIn("enabled ? 2 : nativeValue", evaluate)
        self.assertIn(
            '{ "", { "combat_speed", "unit_movement", "resources", "raging_barbarians", "one_city_challenge", "domination_min_turns", "turn_limit", "starting_era", "technology_cost_multiplier", "ai_civilizations", "always_at_war" } }',
            overlay,
        )
        self.assertIn('{ "raging_barbarians", Audience::kPlayer }', overlay)
        self.assertIn('{ "raging_barbarians", "Raging Barbarians" }', overlay)
        runtime = (ROOT / "src/start_resources_runtime.cpp").read_text(encoding="utf-8")
        setup = runtime.split("void RunNativeNewGameSetup(", 1)[1].split(
            "} // namespace", 1
        )[0]
        freeze = "gameplay_session::ApplyNewGame(snapshot, network, mode)"
        self.assertEqual(setup.count(freeze), 1)
        self.assertLess(
            setup.index(freeze),
            setup.rindex("__imp__sub_82D25170(context, base)"),
        )
        session = (ROOT / "src/gameplay_session_settings.cpp").read_text(
            encoding="utf-8"
        )
        self.assertIn(
            "raging_barbarians::RestoreForGame(!standardRules && settings.ragingBarbarians)",
            session,
        )
        self.assertIn("REX_HOOK_RAW(sub_82D25170)", runtime)
        hooks = (ROOT / "src/ai_civilizations_hooks.cpp").read_text(encoding="utf-8")
        load = hooks.split("void ResetAiCivilizationsOnLoad()", 1)[1]
        self.assertEqual(load.count("FreezeRagingBarbariansForGame();"), 1)
        self.assertIn("removedMask.store(0);", load)
        config = tomllib.loads(
            (ROOT / "config/ai_civilizations_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertIn(
            {"address": 0x82D86674, "name": "ResetAiCivilizationsOnLoad"},
            config["midasm_hook"],
        )

    def test_no_rules_bundle_plumbing(self):
        for name in (
            "src/mod_script_rules.cpp",
            "src/rules_bundle.h",
            "src/rules_bundle.cpp",
            "tests/mod_script_rules_test.cpp",
            "docs/modding-api.md",
        ):
            self.assertNotIn(
                "raging_barbarians", (ROOT / name).read_text(encoding="utf-8")
            )

    def test_generated_preservation(self):
        generated, (counts, windows) = scan_once("raging_barbarians", scan_generated)
        if not generated:
            self.skipTest("generated guest code is not present")
        names = NAMES
        for name in names:
            self.assertLessEqual(
                counts[name], 1, f"{name} must occur once across all chunks"
            )
        self.assertEqual(counts, dict.fromkeys((*names, *SITES), 1))
        self.assertEqual(set(windows), {*names, *SITES})
        fecundity = windows[names[0]]
        self.assertIn(
            "ctx.r10.s64 = ctx.r11.s16;\n\t// lhzx r5,r31,r9\n\t"
            "ApplyRagingBarbariansFecundity(ctx.r10, ctx.r31, ctx.r24);\n\t"
            "ctx.r5.u64 = REX_LOAD_U16(ctx.r31.u32 + ctx.r9.u32);",
            fecundity,
        )
        self.assertIn("ctx.r4.s64 = ctx.r10.s64 + 1;", fecundity)
        aggression = windows[names[1]]
        self.assertIn("ctx.r11.u64 = REX_LOAD_U16(ctx.r11.u32 + -28720);", aggression)
        self.assertIn(
            "ctx.cr6.compare<int32_t>(ctx.r7.s32, ctx.r9.s32, ctx.xer);",
            aggression,
        )
        self.assertIn(
            "if (!ctx.cr6.eq) goto loc_82CB3F5C;\n\t// extsh r10,r11\n\t"
            "ApplyRagingBarbariansAggression(ctx.r11, ctx.r3);\n\t"
            "ctx.r10.s64 = ctx.r11.s16;",
            aggression,
        )
        self.assertIn("ctx.cr6.compare<int32_t>(ctx.r10.s32, 0, ctx.xer);", aggression)
        self.assertIn("ctx.r3.s64 = 99;", aggression)
        self.assertIn(
            "ctx.cr6.compare<int32_t>(ctx.r7.s32, ctx.r10.s32, ctx.xer);",
            aggression,
        )
        self.assertIn("if (!ctx.cr6.eq) goto loc_82CB3F78;", aggression)
        self.assertIn("ctx.r11.s64 = ctx.r11.s16;", aggression)
        self.assertIn(
            "ctx.r3.u64 = static_cast<uint64_t>(3) - ctx.r11.u64;", aggression
        )
        self.assertIn("__restgprlr_16(ctx, base);\n\treturn;", aggression)
        departure = windows["departure"]
        # 0x82CC1308 is the label's fourth instruction: the byte compare.
        instructions = re.findall(r"^\t// (.+)$", departure, re.M)
        self.assertEqual(instructions[3], "cmpw cr6,r9,r3")
        self.assertIn(
            "ctx.r9.u64 = REX_LOAD_U8(ctx.r10.u32 + ctx.r11.u32);\n\t"
            "// cmpw cr6,r9,r3\n\t"
            "ctx.cr6.compare<int32_t>(ctx.r9.s32, ctx.r3.s32, ctx.xer);",
            departure,
        )
        self.assertIn("if (!ctx.cr6.gt) goto loc_82CC1320;", departure)
        self.assertIn(
            "ctx.r10.u64 = REX_LOAD_U8(ctx.r20.u32 + ctx.r11.u32);", departure
        )
        self.assertIn("if (ctx.cr6.eq) goto loc_82CC1424;", departure)
        self.assertIn(
            "REX_STORE_U16(ctx.r20.u32 + ctx.r8.u32, ctx.r11.u16);", departure
        )
        creation = windows["creation"]
        self.assertIn(
            "ctx.lr = 0x82D15AB4;\n\tsub_82D11750(ctx, base);\n\t"
            "// mr r27,r3\n\tctx.r27.u64 = ctx.r3.u64;",
            creation,
        )
        self.assertIn("ctx.cr6.compare<int32_t>(ctx.r27.s32, -1, ctx.xer);", creation)
        self.assertIn("if (ctx.cr6.eq) goto loc_82D16388;", creation)


if __name__ == "__main__":
    unittest.main()
