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
        "address": 0x82D2C480,
        "name": "ApplyNavalCityAttackSelectedGate",
        "registers": ["r3", "r30", "r24", "r23"],
    },
    {
        "address": 0x82CC0000,
        "name": "ApplyNavalCityAttackAiGate",
        "registers": ["r3", "r20", "r22", "r21"],
    },
    {
        "address": 0x82CF6620,
        "name": "ApplyNavalCityAttackCursorGate",
        "registers": ["r3", "r22", "r29", "r14", "r31"],
    },
    {
        "address": 0x82D2CDFC,
        "name": "RefuseNavalCityAttackMove",
        "registers": ["r3", "r4", "r5"],
        "jump_address_on_true": 0x82D2D2E0,
    },
    {
        "address": 0x82CDA200,
        "name": "ApplyNavalCityAttackSupport",
        "registers": ["r1", "r21"],
    },
    {
        "address": 0x82CDB000,
        "name": "SkipNavalCityAttackCoreHalving",
        "registers": ["r1"],
        "jump_address_on_true": 0x82CDB050,
    },
]

EXPECTED_WINDOWS = {
    "ApplyNavalCityAttackSelectedGate": (
        "\t// bl 0x82cf0268\n"
        "\tctx.lr = 0x82D2C480;\n"
        "\tsub_82CF0268(ctx, base);\n"
        "\t// mr r25,r3\n"
        "\tApplyNavalCityAttackSelectedGate(ctx.r3, ctx.r30, ctx.r24, ctx.r23);\n"
        "\tctx.r25.u64 = ctx.r3.u64;\n"
    ),
    "ApplyNavalCityAttackAiGate": (
        "\t// bl 0x82cf0268\n"
        "\tctx.lr = 0x82CC0000;\n"
        "\tsub_82CF0268(ctx, base);\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tApplyNavalCityAttackAiGate(ctx.r3, ctx.r20, ctx.r22, ctx.r21);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
    ),
    "ApplyNavalCityAttackCursorGate": (
        "\t// bl 0x82cf0268\n"
        "\tctx.lr = 0x82CF6620;\n"
        "\tsub_82CF0268(ctx, base);\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tApplyNavalCityAttackCursorGate(ctx.r3, ctx.r22, ctx.r29, ctx.r14, ctx.r31);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
    ),
    "RefuseNavalCityAttackMove": (
        "\t// lwz r7,-21248(r11)\n"
        "\tif (RefuseNavalCityAttackMove(ctx.r3, ctx.r4, ctx.r5)) {\n"
        "\t\tgoto loc_82D2D2E0;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.r7.u64 = REX_LOAD_U32(ctx.r11.u32 + -21248);\n"
    ),
    "ApplyNavalCityAttackSupport": (
        "loc_82CDA200:\n"
        "\t// lwz r24,152(r1)\n"
        "\tApplyNavalCityAttackSupport(ctx.r1, ctx.r21);\n"
        "\tctx.r24.u64 = REX_LOAD_U32(ctx.r1.u32 + 152);\n"
    ),
    "SkipNavalCityAttackCoreHalving": (
        "\t// lis r11,-31979\n"
        "\tif (SkipNavalCityAttackCoreHalving(ctx.r1)) {\n"
        "\t\tgoto loc_82CDB050;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.r11.s64 = -2095775744;\n"
    ),
}

HOOK_NAMES = tuple(EXPECTED_WINDOWS)
HOOK_CALL = re.compile(r"^\s*(?:if \()?(" + "|".join(HOOK_NAMES) + r")\(ctx\.")
WINDOW_LINES_BEFORE = {
    "RefuseNavalCityAttackMove": 1,
    "ApplyNavalCityAttackSelectedGate": 4,
    "ApplyNavalCityAttackAiGate": 4,
    "ApplyNavalCityAttackCursorGate": 4,
    "ApplyNavalCityAttackSupport": 2,
    "SkipNavalCityAttackCoreHalving": 1,
}
WINDOW_LINES_AFTER = {
    "RefuseNavalCityAttackMove": 5,
    "ApplyNavalCityAttackSelectedGate": 1,
    "ApplyNavalCityAttackAiGate": 1,
    "ApplyNavalCityAttackCursorGate": 1,
    "ApplyNavalCityAttackSupport": 1,
    "SkipNavalCityAttackCoreHalving": 5,
}


def scan_generated(paths):
    windows: dict[str, list[str]] = {name: [] for name in HOOK_NAMES}
    for lines in chunk_lines(paths):
        previous: deque[str] = deque(maxlen=max(WINDOW_LINES_BEFORE.values()))
        for index, line in enumerate(lines):
            match = HOOK_CALL.search(line)
            if match:
                name = match.group(1)
                before = list(previous)[-WINDOW_LINES_BEFORE[name] :]
                after = lines[index + 1 : index + 1 + WINDOW_LINES_AFTER[name]]
                windows[name].append("".join([*before, line, *after]))
            previous.append(line)
    return windows


class NavalCityAttackContractTests(unittest.TestCase):
    def test_hook_entries_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/naval_city_attack_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/naval_city_attack_hooks.toml"
            ),
            1,
        )

    def test_bridge_defines_every_hook_once(self) -> None:
        source = (ROOT / "src/naval_city_attack_hooks.cpp").read_text(encoding="utf-8")
        for hook in HOOKS:
            returns = "bool" if "jump_address_on_true" in hook else "void"
            self.assertEqual(
                len(re.findall(rf"(?m)^{returns} {hook['name']}\(", source)), 1
            )
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)
        self.assertEqual(source.count("naval_city_attack::IsEnabled()"), 3)
        self.assertEqual(source.count("NoteGateForced("), 1)
        self.assertEqual(source.count("ClearGateForced()"), 1)

    def test_kind_is_bound_in_schema_order(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn('{ "naval_city_attack", {} }', schema)
        self.assertEqual(
            re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)[11],
            "naval_city_attack",
        )
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<naval_city_attack::Rule>", bundle)

    def test_generated_hooks_wrap_displaced_instruction_once(self) -> None:
        chunks, windows = scan_once("naval_city_attack", scan_generated)
        if not chunks or not any(windows.values()):
            self.skipTest("naval city attack hooks have not been generated")
        for name, expected in EXPECTED_WINDOWS.items():
            with self.subTest(hook=name):
                self.assertEqual(len(windows[name]), 1)
                self.assertEqual(windows[name][0], expected)


if __name__ == "__main__":
    unittest.main()
