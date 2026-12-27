"""Static contract for the default-on native color RTV write cache."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NATIVE_CPP = (ROOT / "src" / "gpu" / "d3d12" / "native_renderer_d3d12.cpp").read_text(
    encoding="ascii"
)


class NativeRtvWriteCacheContractTests(unittest.TestCase):
    def test_cvar_is_default_on_and_init_only(self) -> None:
        match = re.search(
            r"REXCVAR_DEFINE_BOOL\(native_rtv_write_cache,\s*true,[^\n]*\n"
            r"\s*\.lifecycle\(rex::cvar::Lifecycle::kInitOnly\);",
            NATIVE_CPP,
        )
        self.assertIsNotNone(match)

    def test_color_slot_writes_go_through_the_cache(self) -> None:
        # Slots 0-3 of replayRtvHeap are written only by writeColorRtv and the
        # two slot-0 helpers; slot 4 (resolved) and 5 (gamma) are out of scope.
        writes = re.findall(r"CreateRenderTargetView\(([^,]+),", NATIVE_CPP)
        self.assertEqual(
            sorted(writes),
            sorted(
                [
                    "backBuffers[index].Get()",
                    "resource",
                    "stored->resource.Get()",
                    "target.Get()",
                    "replayResolvedTarget.Get()",
                    "replayGammaTarget.Get()",
                ]
            ),
        )


if __name__ == "__main__":
    unittest.main()
