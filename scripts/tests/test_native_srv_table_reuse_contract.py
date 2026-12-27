"""Static contract for the default-on native SRV table reuse option."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NATIVE_CPP = (ROOT / "src" / "gpu" / "d3d12" / "native_renderer_d3d12.cpp").read_text(
    encoding="ascii"
)


class NativeSrvTableReuseContractTests(unittest.TestCase):
    def test_cvar_is_default_on_and_init_only(self) -> None:
        match = re.search(
            r"REXCVAR_DEFINE_BOOL\(native_srv_table_reuse,\s*true,[^\n]*\n"
            r"\s*\.lifecycle\(rex::cvar::Lifecycle::kInitOnly\);",
            NATIVE_CPP,
        )
        self.assertIsNotNone(match)


if __name__ == "__main__":
    unittest.main()
