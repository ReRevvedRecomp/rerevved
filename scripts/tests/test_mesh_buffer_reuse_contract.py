from __future__ import annotations

import re
import tomllib
import unittest
from pathlib import Path

from generated_scan import chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]

HOOKS = [
    {
        "address": 0x82E10C74,
        "name": "RecordFurMeshUpdate",
        "registers": ["r3"],
    },
    {
        "address": 0x8250D2F0,
        "name": "ReuseMeshBuffers",
        "registers": ["r19", "r22", "r31"],
        "jump_address_on_true": 0x8250D5C0,
    },
]

# The update hook precedes the copy of the fur object out of r3.
UPDATE_SITE = re.compile(
    r"\t// mr r31,r3\n\tRecordFurMeshUpdate\(ctx\.r3\);\n\tctx\.r31\.u64 = ctx\.r3\.u64;\n",
)
# The reuse hook follows the force and buffer tests and precedes the
# static-data test, whose return it shares.
REUSE_SITE = re.compile(
    r"\t// beq cr6,0x8250d300\n"
    r"\tif \(ctx\.cr6\.eq\) goto loc_8250D300;\n"
    r"\t// lhz r11,52\(r22\)\n"
    r"\tif \(ReuseMeshBuffers\(ctx\.r19, ctx\.r22, ctx\.r31\)\) \{\s*"
    r"goto loc_8250D5C0;\s*\}\s*else \{\s*\}\n"
    r"\tctx\.r11\.u64 = REX_LOAD_U16\(ctx\.r22\.u32 \+ 52\);\n",
)
STATIC_RETURN = "loc_8250D5C0:\n\t// li r3,1\n"


def scan_generated(paths):
    text = []
    for lines in chunk_lines(paths):
        for index, line in enumerate(lines):
            if (
                "RecordFurMeshUpdate" in line
                or "ReuseMeshBuffers" in line
                or line == "loc_8250D5C0:\n"
            ):
                text.append("".join(lines[max(index - 3, 0) : index + 6]))
    return "\n".join(text)


class MeshBufferReuseContractTests(unittest.TestCase):
    def test_hook_table_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/mesh_buffer_reuse_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/mesh_buffer_reuse_hooks.toml"
            ),
            1,
        )

    def test_one_hook_per_address(self) -> None:
        addresses = []
        for path in sorted((ROOT / "config").glob("*.toml")):
            config = tomllib.loads(path.read_text(encoding="utf-8"))
            addresses += [hook["address"] for hook in config.get("midasm_hook", [])]
        for hook in HOOKS:
            self.assertEqual(addresses.count(hook["address"]), 1)

    def test_bridge_defines_each_hook_once(self) -> None:
        source = (ROOT / "src/mesh_buffer_reuse_hooks.cpp").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"(?m)^void RecordFurMeshUpdate\(", source)), 1)
        self.assertEqual(len(re.findall(r"(?m)^bool ReuseMeshBuffers\(", source)), 1)
        self.assertIn(
            'REXCVAR_DEFINE_BOOL(mesh_buffer_reuse, true, "ReRevved",', source
        )

    def test_generated_hook_sites_when_available(self) -> None:
        paths, generated = scan_once("mesh_buffer_reuse", scan_generated)
        if not paths:
            self.skipTest("generated sources are not available")
        self.assertEqual(len(UPDATE_SITE.findall(generated)), 1)
        self.assertEqual(len(REUSE_SITE.findall(generated)), 1)
        self.assertIn(STATIC_RETURN, generated)


if __name__ == "__main__":
    unittest.main()
