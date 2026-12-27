"""ALU table sync tests, on synthetic SDK source text."""

import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))
from sync_ucode_alu_tables import SOURCE, main, render  # noqa: E402

SOURCE_TEXT = """#include <x>
namespace rex::graphics::ucode {

const AluScalarOpcodeInfo kAluScalarOpcodeInfos[64] = {
    {"adds", 1, true, kAluOpChangedStateNone},
};

const AluVectorOpcodeInfo kAluVectorOpcodeInfos[32] = {
    {"add", {0b1111, 0b1111}, kAluOpChangedStateNone},
};

}  // namespace rex::graphics::ucode
"""


class SyncTests(unittest.TestCase):
    def test_render_copies_both_tables_verbatim(self) -> None:
        text = render(SOURCE_TEXT)
        self.assertIn('{"adds", 1, true, kAluOpChangedStateNone},', text)
        self.assertIn('{"add", {0b1111, 0b1111}, kAluOpChangedStateNone},', text)
        self.assertNotIn("#include", text)

    def test_missing_table_fails(self) -> None:
        with self.assertRaises(ValueError):
            render(SOURCE_TEXT.replace("kAluVectorOpcodeInfos", "kOther"))

    def test_check_detects_drift(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            sdk = Path(directory) / "sdk"
            (sdk / SOURCE).parent.mkdir(parents=True)
            (sdk / SOURCE).write_text(SOURCE_TEXT, encoding="utf-8")
            output = Path(directory) / "tables.inc"
            self.assertEqual(main(["--sdk", str(sdk), "--output", str(output)]), 0)
            self.assertEqual(
                main(["--sdk", str(sdk), "--output", str(output), "--check"]), 0
            )
            (sdk / SOURCE).write_text(
                SOURCE_TEXT.replace('"add", {0b1111', '"add", {0b0111'),
                encoding="utf-8",
            )
            with self.assertRaises(SystemExit):
                main(["--sdk", str(sdk), "--output", str(output), "--check"])


if __name__ == "__main__":
    unittest.main()
