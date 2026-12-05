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
        "address": 0x82CD8408,
        "name": "ApplyNavalAirRankAttackerGate",
        "registers": ["r5", "r11"],
    },
    {
        "address": 0x82CD8A78,
        "name": "ApplyNavalAirRankDefenderGate",
        "registers": ["r6", "r11"],
    },
    {
        "address": 0x82CD9274,
        "name": "SkipNavalAirRankAttackerVeteranAction",
        "registers": ["r31"],
        "jump_address_on_true": 0x82CD9278,
    },
    {
        "address": 0x82CD95CC,
        "name": "SkipNavalAirRankDefenderVeteranAction",
        "registers": ["r22"],
        "jump_address_on_true": 0x82CD95D0,
    },
]

EXPECTED_WINDOWS = {
    "ApplyNavalAirRankAttackerGate": (
        "\t// rlwinm r5,r6,0,29,30\n"
        "\tctx.r5.u64 = __builtin_rotateleft64(ctx.r6.u32 | (ctx.r6.u64 << 32), 0) & 0x6;\n"
        "\t// cmpwi cr6,r5,0\n"
        "\tApplyNavalAirRankAttackerGate(ctx.r5, ctx.r11);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r5.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd843c\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD843C;\n"
    ),
    "ApplyNavalAirRankDefenderGate": (
        "\t// rlwinm r6,r7,0,29,30\n"
        "\tctx.r6.u64 = __builtin_rotateleft64(ctx.r7.u32 | (ctx.r7.u64 << 32), 0) & 0x6;\n"
        "\t// cmpwi cr6,r6,0\n"
        "\tApplyNavalAirRankDefenderGate(ctx.r6, ctx.r11);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r6.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd8aac\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD8AAC;\n"
    ),
    "SkipNavalAirRankAttackerVeteranAction": (
        "\t// sthx r5,r31,r6\n"
        "\tif (SkipNavalAirRankAttackerVeteranAction(ctx.r31)) {\n"
        "\t\tgoto loc_82CD9278;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tREX_STORE_U16(ctx.r31.u32 + ctx.r6.u32, ctx.r5.u16);\n"
    ),
    "SkipNavalAirRankDefenderVeteranAction": (
        "\t// sthx r6,r22,r7\n"
        "\tif (SkipNavalAirRankDefenderVeteranAction(ctx.r22)) {\n"
        "\t\tgoto loc_82CD95D0;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tREX_STORE_U16(ctx.r22.u32 + ctx.r7.u32, ctx.r6.u16);\n"
    ),
}

HOOK_NAMES = tuple(EXPECTED_WINDOWS)
HOOK_CALL = re.compile(r"^\s*(?:if \()?(" + "|".join(HOOK_NAMES) + r")\(ctx\.")
WINDOW_LINES_BEFORE = {
    "ApplyNavalAirRankAttackerGate": 3,
    "ApplyNavalAirRankDefenderGate": 3,
    "SkipNavalAirRankAttackerVeteranAction": 1,
    "SkipNavalAirRankDefenderVeteranAction": 1,
}
WINDOW_LINES_AFTER = {
    "ApplyNavalAirRankAttackerGate": 3,
    "ApplyNavalAirRankDefenderGate": 3,
    "SkipNavalAirRankAttackerVeteranAction": 5,
    "SkipNavalAirRankDefenderVeteranAction": 5,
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


class NavalAirRankContractTests(unittest.TestCase):
    def test_hook_entries_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/naval_air_rank_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/naval_air_rank_hooks.toml"
            ),
            1,
        )

    def test_bridge_defines_every_hook_once(self) -> None:
        source = (ROOT / "src/naval_air_rank_hooks.cpp").read_text(encoding="utf-8")
        for hook in HOOKS:
            returns = "bool" if "jump_address_on_true" in hook else "void"
            self.assertEqual(
                len(re.findall(rf"(?m)^{returns} {hook['name']}\(", source)), 1
            )
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)
        self.assertEqual(source.count("IsEnabled()"), 3)

    def test_kind_is_bound_in_schema_order(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn('{ "naval_air_rank", {} }', schema)
        self.assertEqual(
            re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)[-2],
            "naval_air_rank",
        )
        self.assertIn("case 12:", host)
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<naval_air_rank::Rule>", bundle)

    def test_generated_hooks_wrap_displaced_instruction_once(self) -> None:
        chunks, windows = scan_once("naval_air_rank", scan_generated)
        if not chunks or not any(windows.values()):
            self.skipTest("naval air rank hooks have not been generated")
        for name, expected in EXPECTED_WINDOWS.items():
            with self.subTest(hook=name):
                self.assertEqual(len(windows[name]), 1)
                self.assertEqual(windows[name][0], expected)


if __name__ == "__main__":
    unittest.main()
