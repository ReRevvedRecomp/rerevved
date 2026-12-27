"""Executable checks for the title-owned raw shader adapter."""

from __future__ import annotations

import hashlib
import itertools
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TITLE_ROOT = Path(__file__).resolve().parents[2]
ADAPTER_ROOT = TITLE_ROOT / "scripts" / "native-shader-adapter"
DEFAULT_EXECUTABLE = (
    TITLE_ROOT / "out" / "build" / "native-shader-adapter" / "cmake" / "raw_adapter.exe"
)
EXECUTABLE = Path(os.environ.get("NATIVE_SHADER_ADAPTER", DEFAULT_EXECUTABLE))
COMMON_HEADER = ADAPTER_ROOT / "shader_common.h"
BUILD_SCRIPT = ADAPTER_ROOT / "build_adapter.py"

PIXEL_WORDS = [
    0x00000000,
    0x2001C400,
    0x22000005,
    0x00000018,
    0x00000000,
    0x00000000,
    0x10080001,
    0x2F1FFFFB,
    0x00004000,
    0xA8878000,
    0x00C0C000,
    0x02FFFF00,
    0x4E4A0006,
    0x95A570DE,
    0x30B52E1D,
]
SUCCESSIVE_WORDS = [
    0x00000000,
    0x4001C400,
    0x22000055,
    0x00000018,
    0x00000000,
    0x00000000,
    0x10080001,
    0x2F1FFFFB,
    0x00004000,
    0x04000038,
    0x00000000,
    0x00000000,
    0x10080021,
    0x2F1FFFFB,
    0x00004000,
]


CUBE_WORDS = [
    0x01016001,
    0x10071800,
    0x28000000,
    0x0C000018,
    0x00000000,
    0x00000000,
    0xC80F0001,
    0x00A6CD00,
    0xD2000000,
    0x4C400100,
    0x000000C6,
    0x20000081,
    0xC8030001,
    0x0000C66C,
    0xCB010100,
    0xC4082021,
    0x2F1FF688,
    0x0000C000,
    0xC80F0003,
    0x00000000,
    0x8F020100,
    0xC8078000,
    0x00006CB1,
    0x8B030202,
]


def _pack_control_flow(instructions: list[int]) -> list[int]:
    """Packs 48-bit control-flow instructions two per three words."""
    if len(instructions) % 2:
        instructions = instructions + [0]
    words: list[int] = []
    for first, second in zip(instructions[::2], instructions[1::2]):
        words += [
            first & 0xFFFFFFFF,
            ((first >> 32) & 0xFFFF) | ((second & 0xFFFF) << 16),
            second >> 16,
        ]
    return words


def _exec(address: int, count: int = 1, sequence: int = 0, opcode: int = 1) -> int:
    return (opcode << 44) | (sequence << 16) | (count << 12) | address


SCALAR_SETP = [29 << 26, 0, 0]
SETP_CLR = [33 << 26, 0, 0]
VECTOR_DOT = [0xC80F0001, 0x00E4E4E4, 0x0F000000]
RELATIVE_DOT = [0xC80F0001, 0x80E4E4E4, 0x0F000000]


def _jump(target: int, condition: int) -> int:
    return (11 << 44) | (condition << 42) | (1 << 14) | target


def _diamond_words(
    writer_in_then: bool,
    register_lod: bool = True,
    same_condition: bool = False,
    outside_entry: bool = False,
) -> list[int]:
    # p0 = setp; if (!p0) goto 4; then; if (p0) goto 5; 4: cond_pred_exec
    # else; 5: setter and fetch; exec_end. An outside entry adds a jump from
    # before the diamond into its then-branch.
    lead = [_jump(3, 1)] if outside_entry else []
    shift = len(lead)
    flow = [
        _exec(4),
        *lead,
        _jump(4 + shift, 0),
        _exec(5),
        _jump(5 + shift, 0 if same_condition else 1),
        _exec(6, opcode=5),
        _exec(7, 2, 0b0101),
        _exec(9, opcode=2),
    ]
    then = SCALAR_SETP if writer_in_then else VECTOR_DOT
    fetch = PIXEL_WORDS[6:9]
    if not register_lod:
        # Two implicit-LOD fetches replace the setter and register LOD fetch.
        fetch = [fetch[0], fetch[1] & ~(1 << 29), fetch[2]]
    instructions = [
        SCALAR_SETP,
        then,
        VECTOR_DOT,
        PIXEL_WORDS[3:6] if register_lod else fetch,
        fetch,
        VECTOR_DOT,
    ]
    return _pack_control_flow(flow) + [w for i in instructions for w in i]


def _loop_words(
    nested: bool = False,
    end_extra: int = 0,
    start_opcode: int = 7,
    start_extra: int = 0,
    skip_target: int | None = None,
    body_target: int | None = None,
) -> list[int]:
    def loop(opcode: int, index: int, address: int, extra: int = 0) -> int:
        return (opcode << 44) | (index << 16) | address | extra

    if body_target is not None or skip_target is not None:
        # Two body clauses; the canonical targets are skip 5 and body 2.
        flow = [
            _exec(3),
            loop(
                start_opcode, 16, 5 if skip_target is None else skip_target, start_extra
            ),
            _exec(4),
            _exec(5),
            loop(8, 16, 2 if body_target is None else body_target, end_extra),
            _exec(6, opcode=2),
        ]
        instructions = [VECTOR_DOT, VECTOR_DOT, RELATIVE_DOT, VECTOR_DOT]
        return _pack_control_flow(flow) + [w for i in instructions for w in i]
    if nested:
        flow = [
            _exec(4),
            loop(start_opcode, 16, 6),
            loop(7, 17, 5),
            _exec(5),
            loop(8, 17, 3, end_extra),
            loop(8, 16, 2),
            _exec(6, opcode=2),
            0,
        ]
    else:
        flow = [
            _exec(3),
            loop(start_opcode, 16, 4, start_extra),
            _exec(4),
            loop(8, 16, 2, end_extra),
            _exec(5, opcode=2),
            0,
        ]
    instructions = [VECTOR_DOT, RELATIVE_DOT, VECTOR_DOT]
    return _pack_control_flow(flow) + [w for i in instructions for w in i]


class NativeShaderAdapterTest(unittest.TestCase):
    def test_manifest_matches_owned_inputs(self) -> None:
        manifest = json.loads(
            (ADAPTER_ROOT / "manifest.json").read_text(encoding="ascii")
        )
        for key in (
            "lod_patch",
            "write_mask_patch",
            "exec_gate_patch",
            "lod_flow_patch",
            "loop_patch",
            "container_patch",
            "shared_header",
        ):
            with self.subTest(input=key):
                item = manifest[key]
                self.assertEqual(
                    item["sha256"],
                    hashlib.sha256(
                        (ADAPTER_ROOT / item["file"]).read_bytes()
                    ).hexdigest(),
                )

    def _run(
        self,
        shader_type: str,
        words: list[int],
        registers: list[int] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], str]:
        if not EXECUTABLE.is_file():
            self.skipTest(f"fresh adapter executable is missing: {EXECUTABLE}")
        with tempfile.TemporaryDirectory(prefix="native-shader-adapter-") as directory:
            root = Path(directory)
            (root / "words.le").write_bytes(struct.pack(f"<{len(words)}I", *words))
            if registers is None:
                registers = [0] * 0x5003
            self.assertEqual(len(registers), 0x5003)
            (root / "registers.le").write_bytes(
                struct.pack(f"<{len(registers)}I", *registers)
            )
            result = subprocess.run(
                [
                    str(EXECUTABLE),
                    "--raw",
                    shader_type,
                    str(root / "words.le"),
                    str(root / "registers.le"),
                    str(root / "output.hlsl"),
                    str(COMMON_HEADER),
                    "adapter-test",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            output = (
                (root / "output.hlsl").read_text(encoding="utf-8")
                if result.returncode == 0
                else ""
            )
            return result, output

    def test_builder_rejects_existing_roots_before_writing(self) -> None:
        with tempfile.TemporaryDirectory(
            prefix="native-shader-adapter-builder-"
        ) as directory:
            tmp_path = Path(directory)
            self._test_builder_rejects_existing_roots_before_writing(tmp_path)

    def _test_builder_rejects_existing_roots_before_writing(
        self, tmp_path: Path
    ) -> None:
        existing_build = tmp_path / "existing-build"
        existing_build.mkdir()
        build_marker = existing_build / "marker"
        build_marker.write_bytes(b"keep-build")
        result = subprocess.run(
            [
                os.fspath(Path(sys.executable)),
                os.fspath(BUILD_SCRIPT),
                "--source-repo",
                os.fspath(TITLE_ROOT),
                "--build-root",
                os.fspath(existing_build),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("build root must be fresh", result.stderr)
        self.assertEqual(build_marker.read_bytes(), b"keep-build")

        fresh_build = tmp_path / "fresh-build"
        existing_diagnostics = tmp_path / "existing-diagnostics"
        existing_diagnostics.mkdir()
        diagnostics_marker = existing_diagnostics / "marker"
        diagnostics_marker.write_bytes(b"keep-diagnostics")
        result = subprocess.run(
            [
                os.fspath(Path(sys.executable)),
                os.fspath(BUILD_SCRIPT),
                "--source-repo",
                os.fspath(TITLE_ROOT),
                "--build-root",
                os.fspath(fresh_build),
                "--diagnostics-root",
                os.fspath(existing_diagnostics),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("diagnostics root must be fresh", result.stderr)
        self.assertEqual(diagnostics_marker.read_bytes(), b"keep-diagnostics")
        self.assertFalse(fresh_build.exists())

    def test_canonical_cube_register_lod_restores_direction(self) -> None:
        registers = [0] * 0x5003
        registers[0x4400] = 0x3FC00000
        result, output = self._run("ps", CUBE_WORDS.copy(), registers)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("registerLod = r0.w;", output)
        self.assertIn("r1.xyzw = cube(r0.xyzz, cubeMapData);", output)
        self.assertIn(
            "tfetchCubeRegisterLod(s0_TextureCubeDescriptorIndex, s0_SamplerDescriptorIndex, r1.yxw, cubeMapData, registerLod)",
            output,
        )
        self.assertIn(
            "SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], cubeMapData.cubeMapDirections[(uint)texCoord.z], registerLod)",
            output,
        )
        self.assertIn("register(t0, space2)", output)

    def test_cube_register_lod_rejects_manipulated_chain(self) -> None:
        registers = [0] * 0x5003
        registers[0x4400] = 0x3FC00000
        for position, bit in ((7, 1 << 16), (9, 1 << 20), (12, 1 << 18), (15, 1 << 26)):
            with self.subTest(position=position):
                words = CUBE_WORDS.copy()
                words[position] ^= bit
                result, _ = self._run("ps", words, registers)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("canonical chain", result.stderr)

    def test_cube_register_lod_rejects_noncanonical_constant(self) -> None:
        result, _ = self._run("ps", CUBE_WORDS.copy())
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("canonical chain", result.stderr)

    def test_cube_register_lod_rejects_an_extra_cube_operation(self) -> None:
        registers = [0] * 0x5003
        registers[0x4400] = 0x3FC00000
        words = CUBE_WORDS.copy()
        words[18:21] = words[6:9]
        result, _ = self._run("ps", words, registers)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cube operation bound", result.stderr)

    def test_supported_register_lod_emits_dynamic_scalar_swizzle(self) -> None:
        result, output = self._run("ps", PIXEL_WORDS.copy())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("registerLod = r0.x;", output)
        self.assertIn("r0.x = tfetch2DRegisterLod(", output)
        self.assertIn(", float2(0, 0), registerLod).w;", output)

    def test_successive_setters_and_non_x_swizzle_follow_execution_order(self) -> None:
        result, output = self._run("ps", SUCCESSIVE_WORDS.copy())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("registerLod = r0.x;", output)
        self.assertIn("registerLod = r1.y;", output)
        self.assertLess(
            output.index("registerLod = r0.x;"),
            output.index("registerLod = r1.y;"),
        )
        self.assertEqual(output.count("tfetch2DRegisterLod("), 3)

    def test_predicated_setter_updates_only_executing_pixels(self) -> None:
        # The SDK translator writes the LOD temp under the setter's predicate,
        # so a predicated setter keeps the earlier value elsewhere.
        for condition, gate in ((0, r"if \(!p0\)"), (1, r"if \(p0\)")):
            with self.subTest(condition=condition):
                words = SUCCESSIVE_WORDS.copy()
                words[10] |= 1 << 31
                words[11] |= condition << 31
                result, output = self._run("ps", words)
                self.assertEqual(result.returncode, 0, result.stderr)
                body = output[output.index("registerLod = r0.x;") :]
                self.assertRegex(body, gate + r"\s*\{\s*registerLod = r1\.y;\s*\}")

    def test_computed_plus_register_lod_scales_gradients(self) -> None:
        words = PIXEL_WORDS.copy()
        words[7] |= 1 << 28
        result, output = self._run("ps", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("r0.x = tfetch2DComputedRegisterLod(", output)
        self.assertIn("ddx_coarse(texCoord) * scale", output)

    def test_proven_predicated_diamond_keeps_a_dominating_setter(self) -> None:
        result, output = self._run("ps", _diamond_words(writer_in_then=False))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("switch (pc)", output)
        self.assertRegex(output, r"if \(p0\)\s*\{[^}]*\}\s*else\s*\{")
        self.assertIn("\n\tregisterLod = r0.x;", output)
        # A predicate writer in the then-branch breaks the proof.
        result, _ = self._run("ps", _diamond_words(writer_in_then=True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(
            "unsupported pixel register LOD: unstructured control flow", result.stderr
        )

    def test_predicated_clause_gates_its_whole_body_on_entry_p0(self) -> None:
        # As the SDK's DxbcShaderTranslator, a cexec_pred clause tests p0 once
        # on entry and skips its whole body: p0 = true; cexec_pred !p0
        # { setp_clr; set_lod 4 } must not clear p0 for a later !p0 setter.
        flow = [_exec(2, 2, 0b0100), _exec(4, 2, 0b0100, opcode=5)]
        flow += [_exec(6, 1, 0b01), _exec(7, 1, 0b01, opcode=2)]
        later = SUCCESSIVE_WORDS[9:12]
        later[1] |= 1 << 31
        instructions = [SCALAR_SETP, PIXEL_WORDS[3:6], SETP_CLR]
        instructions += [SUCCESSIVE_WORDS[9:12], later, PIXEL_WORDS[6:9]]
        words = _pack_control_flow(flow) + [w for i in instructions for w in i]
        result, output = self._run("ps", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        body = output[output.index("registerLod = r0.x;") :]
        self.assertRegex(
            body,
            r"^\s*registerLod = r0\.x;\s*if \(!p0\)\s*\{\s*p0 = [^}]*"
            r"registerLod = r1\.y;\s*\}\s*if \(!p0\)\s*\{\s*registerLod = r1\.y;\s*\}",
        )

    def test_skipped_predicated_clause_writes_no_registers(self) -> None:
        # r1 = ...; p0 = setp; cexec_pred p0 { r1 = dot }; set_lod r1.y: the
        # setter must read the dot result only where the clause ran.
        flow = [_exec(2), _exec(3, opcode=5) | (1 << 42)]
        flow += [_exec(4, 2, 0b0101, opcode=2), 0]
        instructions = [SCALAR_SETP, VECTOR_DOT, SUCCESSIVE_WORDS[9:12]]
        instructions.append(PIXEL_WORDS[6:9])
        words = _pack_control_flow(flow) + [w for i in instructions for w in i]
        result, output = self._run("ps", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(
            output,
            r"if \(p0\)\s*\{\s*r1\.xyzw = dot\([^;]*;\s*\}\s*registerLod = r1\.y;",
        )

    def test_conditional_end_returns_only_when_its_clause_runs(self) -> None:
        # As the SDK's ProcessExecInstructionEnd, a cexec_pred_end clause
        # breaks out only inside its gate: set_lod 0; cexec_pred_end p0
        # { @p0 set_lod 4 }; fetch must still reach the fetch.
        setter = SUCCESSIVE_WORDS[9:12]
        setter[1] |= 1 << 31
        setter[2] |= 1 << 31
        flow = [_exec(2, 2, 0b0100), _exec(4, 1, 0b01, opcode=6) | (1 << 42)]
        flow += [_exec(5, 1, 0b01, opcode=2), 0]
        instructions = [SCALAR_SETP, PIXEL_WORDS[3:6], setter, PIXEL_WORDS[6:9]]
        words = _pack_control_flow(flow) + [w for i in instructions for w in i]
        result, output = self._run("ps", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(
            output,
            r"if \(p0\)\s*\{\s*if \(p0\)\s*\{\s*registerLod = r1\.y;\s*\}"
            r"[^}]*clip\([^}]*\}\s*return;\s*\}\s*r0\.x = tfetch2DRegisterLod\(",
        )

    def test_shader_ending_in_a_conditional_end_keeps_its_epilogue(self) -> None:
        # The SDK completes the shader after its main loop, so the alpha test
        # still runs where a final cexece or cexec_pred_end clause is skipped.
        for name, end in (
            ("cexec_pred_end", _exec(4, opcode=6) | (1 << 42)),
            ("cexece", _exec(4, opcode=4)),
        ):
            flow = [_exec(1, 3, 0b010100), end]
            instructions = [SCALAR_SETP, PIXEL_WORDS[3:6], PIXEL_WORDS[6:9]]
            instructions.append(VECTOR_DOT)
            words = _pack_control_flow(flow) + [w for i in instructions for w in i]
            with self.subTest(end=name):
                result, output = self._run("ps", words)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output.count("clip(oC0.w - g_AlphaThreshold);"), 2)
                tail = output[output.rindex("return;") :]
                self.assertRegex(tail, r"return;\s*\}\s*\[branch\][^}]*clip\(")

    def test_unproven_diamonds_are_rejected(self) -> None:
        for name, words in (
            ("same-condition jumps", _diamond_words(False, same_condition=True)),
            ("an outside entry", _diamond_words(False, outside_entry=True)),
        ):
            with self.subTest(case=name):
                result, _ = self._run("ps", words)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "unsupported pixel register LOD: unstructured control flow",
                    result.stderr,
                )

    def test_computed_register_lod_refuses_base_mips_and_nested_fetches(self) -> None:
        words = PIXEL_WORDS.copy()
        words[7] = (words[7] | (1 << 28)) & ~(3 << 16) | (2 << 16)
        result, _ = self._run("ps", words)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unsupported pixel register LOD: computed mode", result.stderr)
        # A setter dominates a fetch inside a predicated jump's branch; only
        # the computed form refuses there.
        flow = [_exec(2, 2, 0b0100), _jump(3, 0), _exec(4, 1, 0b01)]
        flow += [_exec(5, opcode=2)]
        for computed in (False, True):
            fetch = PIXEL_WORDS[6:9]
            fetch[1] |= int(computed) << 28
            instructions = [SCALAR_SETP, PIXEL_WORDS[3:6], fetch, VECTOR_DOT]
            nested = _pack_control_flow(flow) + [w for i in instructions for w in i]
            with self.subTest(computed=computed):
                result, output = self._run("ps", nested)
                if computed:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(
                        "unsupported pixel register LOD: computed mode", result.stderr
                    )
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn("tfetch2DRegisterLod(", output)

    def test_diamond_without_register_lod_keeps_upstream_flow(self) -> None:
        # Previously admitted shaders must translate byte for byte as before.
        result, output = self._run(
            "ps", _diamond_words(writer_in_then=False, register_lod=False)
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("switch (pc)", output)
        self.assertNotIn("registerLod", output.split("CubeMapData)0;")[-1])

    def test_loops_read_their_constants_at_draw_time(self) -> None:
        # The SDK's DxbcShaderTranslator reads each loop constant from its
        # bool/loop buffer, so the snapshot's loop words never reach the HLSL.
        outputs = []
        for word in (0, 0x00FF0302):
            registers = [0] * 0x5003
            registers[0x4908 + 16] = word
            result, output = self._run("ps", _loop_words(), registers)
            self.assertEqual(result.returncode, 0, result.stderr)
            outputs.append(output)
        self.assertEqual(outputs[0], outputs[1])
        output = outputs[0]
        self.assertIn("uint4 g_LoopConstantsArr[8] : packoffset(c21);", output)
        self.assertIn(
            "#define g_LoopConstants(i) (g_LoopConstantsArr[(i) / 4][(i) % 4])", output
        )
        self.assertIn("int aL0 = aL;", output)
        self.assertIn("uint loopConstant0 = g_LoopConstants(16);", output)
        self.assertIn("aL = int((loopConstant0 >> 8) & 0xFFu);", output)
        self.assertIn(
            "[loop] for (uint loopCount0 = loopConstant0 & 0xFFu; loopCount0 != 0u; "
            "--loopCount0, aL += asint(loopConstant0 << 8) >> 24)",
            output,
        )
        self.assertIn("aL = aL0;", output)
        self.assertIn("c(0 + aL)", output)

    def test_repeat_loops_keep_the_outer_counter(self) -> None:
        result, output = self._run("ps", _loop_words(start_extra=1 << 13))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("int aL0 = aL;", output)
        self.assertIn("uint loopConstant0 = g_LoopConstants(16);", output)
        self.assertNotIn("aL = int((loopConstant0", output)
        self.assertIn("aL = aL0;", output)

    def test_loops_with_noncanonical_targets_are_rejected(self) -> None:
        result, _ = self._run("ps", _loop_words(skip_target=5, body_target=2))
        self.assertEqual(result.returncode, 0, result.stderr)
        # A back edge into the body's second clause or a skip short of the
        # loop end would run other clauses than the structured loop.
        for name, words in (
            ("back edge inside the body", _loop_words(body_target=3)),
            ("skip before the loop end", _loop_words(skip_target=4)),
        ):
            with self.subTest(case=name):
                result, _ = self._run("ps", words)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "unsupported raw loop: noncanonical targets", result.stderr
                )

    def test_loop_free_shaders_declare_no_loop_constants(self) -> None:
        result, output = self._run("ps", PIXEL_WORDS.copy())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("g_LoopConstants", output)

    def test_nested_loops_restore_the_outer_counter(self) -> None:
        result, output = self._run("ps", _loop_words(nested=True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertLess(output.index("int aL0 = aL;"), output.index("int aL1 = aL;"))
        self.assertLess(output.index("aL = aL1;"), output.index("aL = aL0;"))
        self.assertIn("uint loopConstant1 = g_LoopConstants(17);", output)

    def test_unproven_loops_and_calls_are_rejected(self) -> None:
        cases = [
            (
                "predicated break",
                _loop_words(end_extra=1 << 21),
                "unsupported raw loop: predicated break",
            ),
            ("call", _loop_words(start_opcode=9), "raw adapter has no verified calls"),
        ]
        for name, words, message in cases:
            with self.subTest(case=name):
                result, _ = self._run("ps", words)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)

    def test_ordinary_implicit_sampling_stays_on_existing_helper(self) -> None:
        words = PIXEL_WORDS.copy()
        words[2] = (words[2] & ~0xFFF) | 0x4
        words[7] &= ~(1 << 29)
        result, output = self._run("ps", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("r0.x = tfetch2D(", output)
        self.assertNotIn("r0.x = tfetch2DRegisterLod(", output)

    def test_descriptor_lod_bias_snapshot_is_rejected(self) -> None:
        for bias in (1, 0x3FF):
            with self.subTest(bias=bias):
                registers = [0] * 0x5003
                registers[0x4800 + 6 * 0 + 4] = bias << 12
                result, _ = self._run("ps", PIXEL_WORDS.copy(), registers)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("descriptor bias", result.stderr)

    def test_relative_fetch_source_or_destination_is_rejected(self) -> None:
        for relative_bit in (11, 18):
            with self.subTest(relative_bit=relative_bit):
                words = PIXEL_WORDS.copy()
                words[6] |= 1 << relative_bit
                result, _ = self._run("ps", words)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("relative fetch", result.stderr)

    def test_vertex_guarded_route_stays_unchanged(self) -> None:
        words = PIXEL_WORDS.copy()
        words[2] = (words[2] & ~0xFFF) | 0x1
        words[3:9] = [0, 0, 0, 0, 0, 0]
        result, output = self._run("vs", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("in float4 iTexCoord0 : TEXCOORD0", output)
        self.assertIn("sintTexcoord(g_SintTexcoords", output)
        self.assertNotIn(" = tfetch2DRegisterLod(", output)

    def test_vertex_fetch_without_written_components_emits_constants_only(
        self,
    ) -> None:
        # VS 2565EED4's r2 fetch: X and Y keep, Z and W zero, in bits 0..11 of
        # the fetch's second word.
        words = PIXEL_WORDS.copy()
        words[2] = (words[2] & ~0xFFF) | 0x1
        words[3:9] = [0, 0, 0, 0, 0, 0]
        words[4] = 0x93F
        result, output = self._run("vs", words)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("sintTexcoord(g_SintTexcoords", output)
        self.assertRegex(output, r"r\d+\.z = 0\.0;")
        self.assertRegex(output, r"r\d+\.w = 0\.0;")
        self.assertNotRegex(output, r"r\d+\. =")

    def test_unsupported_pixel_register_lod_modes_are_rejected(self) -> None:
        cases = [
            (
                "missing setter",
                lambda words: words.__setitem__(2, (words[2] & ~0xFFF) | 0x4),
                "no preceding dominating setter",
            ),
            (
                "relative setter",
                lambda words: words.__setitem__(3, words[3] | (1 << 11)),
                "relative setter",
            ),
            (
                "only a predicated setter",
                lambda words: words.__setitem__(4, words[4] | (1 << 31)),
                "no preceding dominating setter",
            ),
            (
                "predicated fetch",
                lambda words: words.__setitem__(7, words[7] | (1 << 31)),
                "predicated fetch",
            ),
            (
                "gradient mode",
                lambda words: words.__setitem__(8, words[8] | 1),
                "computed or gradient mode",
            ),
            (
                "lod bias",
                lambda words: words.__setitem__(8, words[8] | (1 << 2)),
                "bias or offset",
            ),
            (
                "other dimension",
                lambda words: words.__setitem__(8, (words[8] & ~(3 << 14)) | (2 << 14)),
                "texture dimension",
            ),
            (
                "setter only in a conditional clause",
                lambda words: words.__setitem__(2, (words[2] & 0x0FFFFFFF) | (3 << 28)),
                "no preceding dominating setter",
            ),
            (
                "gradient instruction",
                lambda words: words.__setitem__(3, 25),
                "gradients",
            ),
        ]
        for name, mutate, message in cases:
            with self.subTest(mode=name):
                words = PIXEL_WORDS.copy()
                mutate(words)
                result, _ = self._run("ps", words)
                self.assertNotEqual(result.returncode, 0, name)
                self.assertIn(message, result.stderr, (name, result.stderr))

    def test_vertex_register_lod_is_rejected(self) -> None:
        words = PIXEL_WORDS.copy()
        words[2] = (words[2] & ~0xFFF) | 0x5
        words[3] = 1
        words[4] |= 1 << 29
        words[6] = 0
        result, _ = self._run("vs", words)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unsupported vertex register LOD", result.stderr)


VERTEX_FETCH = [0x00000000, 0x00000688, 0x00000000]
POSITION_EXPORT = [0xC80F803E, 0x00E4E4E4, 0x0F000000]


def _export(register: int) -> list[int]:
    return [0xC80F8000 | register, 0x00E4E4E4, 0x0F000000]


def _brace_block(text: str, start: int) -> str:
    """Returns the braced block that opens at text[start], braces included."""
    depth = 0
    for index in range(start, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    raise AssertionError("unbalanced braces")


def _big_endian(words: list[int]) -> bytes:
    return b"".join(struct.pack(">I", word & 0xFFFFFFFF) for word in words)


def _container(
    words: list[int],
    pixel: bool,
    *,
    interpolators: list[int] | None = None,
    elements: list[int] | None = None,
    lists: list[list[int]] | None = None,
    outputs: int = 0,
    floats: list[tuple[int, list[int]]] | None = None,
    ints: list[tuple[int, list[int], int]] | None = None,
) -> bytes:
    """Builds a shader container: header, optional definitions, stage metadata."""
    interpolators = interpolators or []
    microcode = _big_endian(words)
    physical = bytearray(microcode)
    definitions = b""
    if floats or ints:
        table: list[int] = []
        for register, values in floats or []:
            table += [(register << 16) | len(values), len(physical)]
            physical += _big_endian(values)
        table.append(0)
        for register, values, extra in ints or []:
            table += [(register << 16) | len(values), *values, extra]
        table.append(0)
        definitions = _big_endian([0, 0, 0, 0, len(table) * 4]) + _big_endian(table)
    stage = [0, len(microcode), 0, 0, 0, len(interpolators) << 5]
    if pixel:
        stage += [0, outputs, *interpolators]
    else:
        elements = elements or []
        stage += [0, len(elements), 0, *elements, *interpolators]
        for entries in lists or []:
            stage += entries
    stage_bytes = _big_endian(stage)
    stage_offset = 36 + len(definitions)
    header = [
        0x102A1100 if pixel else 0x102A1101,
        stage_offset + len(stage_bytes),
        len(physical),
        0,
        0,
        36 if definitions else 0,
        stage_offset,
        0,
        0,
    ]
    return _big_endian(header) + definitions + stage_bytes + bytes(physical)


def _vertex_words(*instructions: list[int], flow: int | None = None) -> list[int]:
    # One exec_end clause: slot 0 holds the control flow, the clause starts at
    # slot 1 and its first instruction is the vertex fetch.
    count = len(instructions)
    clause = _exec(1, count, 0b01, opcode=2) if flow is None else flow
    return _pack_control_flow([clause]) + [w for item in instructions for w in item]


class ContainerModeTest(unittest.TestCase):
    def _run(
        self, data: bytes, *, existing_output: bool = False
    ) -> tuple[subprocess.CompletedProcess[str], str, dict | None]:
        if not EXECUTABLE.is_file():
            self.skipTest(f"fresh adapter executable is missing: {EXECUTABLE}")
        with tempfile.TemporaryDirectory(
            prefix="native-shader-container-"
        ) as directory:
            root = Path(directory)
            (root / "container.bin").write_bytes(data)
            if existing_output:
                (root / "output.hlsl").write_bytes(b"keep")
            result = subprocess.run(
                [
                    str(EXECUTABLE),
                    "--container",
                    str(root / "container.bin"),
                    str(root / "output.hlsl"),
                    str(COMMON_HEADER),
                    str(root / "metadata.json"),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            if result.returncode:
                self.assertFalse((root / "metadata.json").exists())
                if not existing_output:
                    self.assertFalse((root / "output.hlsl").exists())
                return result, "", None
            return (
                result,
                (root / "output.hlsl").read_text(encoding="utf-8"),
                json.loads((root / "metadata.json").read_text(encoding="ascii")),
            )

    def _vertex(self) -> bytes:
        words = _vertex_words(VERTEX_FETCH, POSITION_EXPORT, _export(1))
        return _container(
            words,
            False,
            interpolators=[0x00000101],
            elements=[0x1],
            lists=[[3 | 0x1000]],
        )

    def test_register_lod_requirements_replace_the_snapshot_read(self) -> None:
        result, output, metadata = self._run(_container(PIXEL_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["stage"], "ps")
        self.assertEqual(metadata["register_lod"]["zero_descriptor_bias_slots"], [0])
        self.assertIsNone(metadata["register_lod"]["effective_ps_c0_x_bits"])
        self.assertEqual(
            metadata["textures"],
            [{"slot": 0, "dimension": "2d"}],
        )
        self.assertIn("tfetch2DRegisterLod(", output)
        self.assertNotIn("registers", output)

    def test_cube_chain_records_the_effective_c0_requirement(self) -> None:
        result, _, metadata = self._run(_container(CUBE_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["register_lod"]["effective_ps_c0_x_bits"], 0x3FC00000)
        self.assertEqual(metadata["textures"][0]["dimension"], "cube")
        self.assertEqual(metadata["outputs"]["color_targets"], [0])
        self.assertTrue(metadata["outputs"]["alpha_test_applicable"])
        words = CUBE_WORDS.copy()
        words[7] ^= 1 << 16
        result, _, _ = self._run(_container(words, True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("canonical chain", result.stderr)

    def test_pixel_output_controls_are_runtime_state(self) -> None:
        result, output, _ = self._run(_container(CUBE_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        for fragment in (
            "uint4 g_PixelControl : packoffset(c31);",
            "float4 g_PixelOutputControl : packoffset(c32);",
            "switch (g_AlphaFunction)",
            "oC0.xy *= g_ColorOutputScale;",
            "oCoverage = g_PixelControl.z;",
            "generatedPixelParameter(iPos, iFace)",
        ):
            self.assertIn(fragment, output)

    def test_literals_are_reported_with_exact_values(self) -> None:
        data = _container(
            PIXEL_WORDS.copy(),
            True,
            floats=[(256, [0x3FC00000, 0, 0x40000000, 0x3F800000])],
            ints=[(2, [5, 6, 7, 8], 9)],
        )
        result, _, metadata = self._run(data)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        literals = metadata["literals"]
        self.assertEqual(
            literals["float"],
            [
                {
                    "register": 256,
                    "stage_register": 0,
                    "dwords": 4,
                    "physical_offset": len(PIXEL_WORDS) * 4,
                    "values": [0x3FC00000, 0, 0x40000000, 0x3F800000],
                    "positions": [[0, 0], [0, 1], [0, 2], [0, 3]],
                }
            ],
        )
        self.assertEqual(
            literals["int4"], [{"register": 2, "values": [5, 6, 7, 8], "extra_word": 9}]
        )
        result, _, metadata = self._run(_container(PIXEL_WORDS.copy(), True))
        assert metadata is not None
        self.assertIsNone(metadata["literals"])

    def test_vertex_sites_read_draw_time_controls(self) -> None:
        result, output, metadata = self._run(self._vertex())
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(
            metadata["fetch_sites"],
            [
                {
                    "index": 0,
                    "slot": 1,
                    "destination_register": 0,
                    "has_record": True,
                    "mini_fetch": False,
                    "predicated": False,
                    "predicate_condition": 0,
                    "words": VERTEX_FETCH,
                }
            ],
        )
        self.assertEqual(metadata["fetch_destination_registers"], [0])
        self.assertEqual(
            metadata["export_sites"],
            [{"index": 0, "slot": 3, "record": 0, "original_destination": 1}],
        )
        for fragment in (
            "uint4 g_FetchControlArr[16] : packoffset(c33);",
            "uint4 g_ExportControlArr[8] : packoffset(c49);",
            "const uint4 fetchControl = g_FetchControl(0);",
            "switch (fetchControl.z)",
            "case 0u: r0 = fetchWrite(r0, fetchValue, fetchControl.y); break;",
            "if (g_ExportEnabled(0))",
            "switch (g_ExportDestination(0))",
            "oPos.xy += g_HalfPixelOffset * oPos.w;",
        ):
            self.assertIn(fragment, output)
        # A disabled export skips the whole instruction, including its read.
        self.assertLess(
            output.index("if (g_ExportEnabled(0))"),
            output.index("float4 exportValue0 = 0.0;"),
        )
        self.assertNotIn("g_PixelControl", output)

    def test_fetch_swizzle_keeps_zero_and_one_at_draw_time(self) -> None:
        result, output, _ = self._run(self._vertex())
        self.assertEqual(result.returncode, 0, result.stderr)
        for fragment in (
            "const uint component = (dstSwizzle >> (i * 3)) & 7u;",
            "else if (component == 4u)",
            "result[i] = 0.0;",
            "result[i] = 1.0;",
        ):
            self.assertIn(fragment, output)

    def test_vertex_prologue_loads_the_host_vertex_index_into_r0_x(self) -> None:
        # DxbcShaderTranslator::StartVertexShader_LoadVertexIndex zeroes every
        # register and writes only r0.x, as the float of the offset, masked and
        # clamped index. The host draw already applies those steps to the
        # indices it submits, so the shader converts SV_VertexID alone.
        result, output, _ = self._run(self._vertex())
        self.assertEqual(result.returncode, 0, result.stderr)
        signature = (
            "\tin uint iVertexId : SV_VertexID,\n\tin float4 iTexCoord0 : TEXCOORD0,\n"
        )
        self.assertIn("void main(\n" + signature, output)
        load = "\tr0.x = float(iVertexId);\n"
        self.assertEqual(output.count(load), 1)
        self.assertEqual(output.count("iVertexId"), 2)
        self.assertGreater(output.index(load), output.index("\tfloat4 r63 = 0.0;\n"))
        self.assertLess(output.index(load), output.index("const uint4 fetchControl"))
        self.assertEqual(output.count("\tfloat4 r0 = 0.0;\n"), 1)
        for step in ("g_VertexIndex", "0xFFFFFF", "asuint(", "min(", "max("):
            self.assertNotIn(
                step, output[output.index("void main(") : output.index(load)]
            )

    def test_pixel_stage_has_no_vertex_index(self) -> None:
        result, output, _ = self._run(_container(PIXEL_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("iVertexId", output)
        self.assertNotIn("SV_VertexID", output)

    def test_container_mode_needs_no_register_file(self) -> None:
        for data in (self._vertex(), _container(PIXEL_WORDS.copy(), True)):
            result, output, _ = self._run(data)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("0x4800", output)
            self.assertNotIn("rawRegisters", output)

    def test_unsupported_instructions_are_reported_not_approximated(self) -> None:
        memexport = _vertex_words(VERTEX_FETCH, POSITION_EXPORT, _export(32))
        result, _, _ = self._run(_container(memexport, False, elements=[0x1]))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unsupported container export register 32", result.stderr)

        relative = VERTEX_FETCH.copy()
        relative[0] |= 1 << 11
        result, _, _ = self._run(
            _container(_vertex_words(relative, POSITION_EXPORT), False, elements=[0x1])
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("relative register", result.stderr)

    def test_linkage_must_name_an_executed_export(self) -> None:
        words = _vertex_words(VERTEX_FETCH, POSITION_EXPORT, VECTOR_DOT)
        data = _container(
            words,
            False,
            interpolators=[0x00000101],
            elements=[0x1],
            lists=[[3 | 0x1000]],
        )
        result, _, _ = self._run(data)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not an executed interpolator export", result.stderr)

    def test_staging_never_touches_an_existing_file(self) -> None:
        data = self._vertex()
        existing = {
            "output.hlsl.partial": b"keep hlsl",
            "metadata.json.partial": b"keep metadata",
        }
        result, root = self._run_paths(data, "output.hlsl", "metadata.json", existing)
        self.assertEqual(result.returncode, 0, result.stderr)
        for name, content in existing.items():
            self.assertEqual((root / name).read_bytes(), content)
        self.assertEqual(
            sorted(path.name for path in root.iterdir()),
            sorted(["container.bin", "metadata.json", "output.hlsl", *existing]),
        )
        # A failed run removes only its own staging files.
        result, root = self._run_paths(
            data, "output.hlsl", "missing/metadata.json", existing
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(
            sorted(path.name for path in root.iterdir()),
            sorted(["container.bin", *existing]),
        )
        for name, content in existing.items():
            self.assertEqual((root / name).read_bytes(), content)

    def _weights_words(self, dimension: int = 1) -> list[int]:
        # Destination x takes the first computed weight.
        words = self._ordinary_pixel_words()
        words[6] = (words[6] & ~31) | 19
        words[7] &= ~7
        words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
        return words

    def test_get_weights_is_refused_for_3d_and_cube(self) -> None:
        def weights(dimension: int) -> bytes:
            return _container(self._weights_words(dimension), True)

        result, output, metadata = self._run(weights(1))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("getWeights2D(", output)
        for dimension in (2, 3):
            with self.subTest(dimension=dimension):
                result, _, _ = self._run(weights(dimension))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("get-weights for 3D or cube", result.stderr)

    def _run_paths(
        self,
        data: bytes,
        hlsl: str,
        metadata: str,
        existing: dict[str, bytes] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], Path]:
        if not EXECUTABLE.is_file():
            self.skipTest(f"fresh adapter executable is missing: {EXECUTABLE}")
        directory = tempfile.TemporaryDirectory(prefix="native-shader-paths-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        (root / "container.bin").write_bytes(data)
        for name, content in (existing or {}).items():
            (root / name).write_bytes(content)
        result = subprocess.run(
            [
                str(EXECUTABLE),
                "--container",
                str(root / "container.bin"),
                str(root / hlsl),
                str(COMMON_HEADER),
                str(root / metadata),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        return result, root

    def test_outputs_are_published_together_or_not_at_all(self) -> None:
        data = self._vertex()
        result, root = self._run_paths(data, "same.out", "same.out")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must be distinct", result.stderr)
        self.assertEqual(
            sorted(path.name for path in root.iterdir()), ["container.bin"]
        )
        result, root = self._run_paths(data, "SAME.out", "same.OUT")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must be distinct", result.stderr)
        # A metadata path that cannot be written must not leave the HLSL behind.
        result, root = self._run_paths(data, "output.hlsl", "missing/metadata.json")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(
            sorted(path.name for path in root.iterdir()), ["container.bin"]
        )
        result, root = self._run_paths(data, "output.hlsl", "metadata.json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            sorted(path.name for path in root.iterdir()),
            ["container.bin", "metadata.json", "output.hlsl"],
        )

    @staticmethod
    def _ordinary_pixel_words() -> list[int]:
        words = PIXEL_WORDS.copy()
        words[2] = (words[2] & ~0xFFF) | 0x4
        words[7] &= ~(1 << 29)
        words[7] |= 1 << 28
        return words

    def test_unmodeled_texture_fetch_controls_are_refused_by_name(self) -> None:
        result, _, metadata = self._run(_container(self._ordinary_pixel_words(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["register_lod"]["zero_descriptor_bias_slots"], [])
        cases = [
            ("source relative", 6, 1 << 11, "relative addressing"),
            ("destination relative", 6, 1 << 18, "relative addressing"),
            ("instruction lod bias", 8, 1 << 2, "instruction LOD bias"),
            ("register gradients", 8, 1, "register gradients"),
            ("unnormalized coordinates", 6, 1 << 25, "unnormalized coordinates"),
        ]
        for name, index, bit, message in cases:
            with self.subTest(control=name):
                words = self._ordinary_pixel_words()
                words[index] |= bit
                result, _, _ = self._run(_container(words, True))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)

    @staticmethod
    def _two_fetches(first_dimension: int, second_dimension: int) -> list[int]:
        fetch = [0x10080001, 0x1F1FFFFB, 0x00004000]
        first = fetch.copy()
        first[2] = (first[2] & ~(3 << 14)) | (first_dimension << 14)
        second = fetch.copy()
        second[2] = (second[2] & ~(3 << 14)) | (second_dimension << 14)
        second[0] |= 1 << 12
        flow = _pack_control_flow([_exec(1, 2, 0b0101, opcode=2)])
        return flow + first + second

    def test_one_slot_with_two_dimensions_is_refused(self) -> None:
        result, _, metadata = self._run(_container(self._two_fetches(1, 1), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 0, "dimension": "2d"}])
        result, _, _ = self._run(_container(self._two_fetches(1, 3), True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("conflicting texture dimensions for slot 0", result.stderr)

    def _one_d_pixel_words(self) -> list[int]:
        words = self._ordinary_pixel_words()
        words[8] &= ~(3 << 14)
        return words

    def test_plain_1d_pixel_fetch_samples_the_2d_helper_one_texel_high(self) -> None:
        words = self._one_d_pixel_words()
        words[6] |= 3 << 20
        # Source swizzle zw: only the first component is read. Offsets x 3 and
        # y 5: only the first reaches the sample.
        words[6] = (words[6] & ~(63 << 26)) | (0xE << 26)
        words[8] |= (3 << 16) | (5 << 21)
        result, output, metadata = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 3, "dimension": "1d"}])
        [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
        self.assertEqual(
            fetch.strip(),
            "r0.x = tfetch2D(s3_Texture2DDescriptorIndex, "
            "s3_SamplerDescriptorIndex, float2(r0.z, 0.0), "
            "float2(1.50146484375, 0.0)).w;",
        )
        self.assertNotIn("1DDescriptorIndex", output)

    def test_2d_fetch_emission_keeps_both_components(self) -> None:
        words = self._ordinary_pixel_words()
        words[8] |= (3 << 16) | (5 << 21)
        result, output, metadata = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 0, "dimension": "2d"}])
        [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
        self.assertEqual(
            fetch.strip(),
            "r0.x = tfetch2D(s0_Texture2DDescriptorIndex, "
            "s0_SamplerDescriptorIndex, r0.xy, "
            "float2(1.50146484375, 2.50146484375)).w;",
        )

    def test_1d_fetch_emits_the_sampling_of_a_2d_fetch(self) -> None:
        # Only the coordinate and offset arguments may differ; an extra
        # argument on either side leaves the call unmatched.
        tail = r", float2\([^(),]+, [^(),]+\)\)\.w;"
        calls = (
            re.compile(r"SamplerDescriptorIndex, float2\([^(),]+, 0\.0\)" + tail),
            re.compile(r"SamplerDescriptorIndex, [^(),]+" + tail),
        )
        outputs = []
        for dimension in (0, 1):
            words = self._ordinary_pixel_words()
            words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
            result, output, _ = self._run(_container(words, True))
            self.assertEqual(result.returncode, 0, result.stderr)
            [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
            if dimension == 1:
                self.assertEqual(fetch.count("SamplerDescriptorIndex"), 1)
            outputs.append(
                "\n".join(
                    calls[dimension].sub("<args>", line) for line in output.splitlines()
                )
            )
            self.assertIn("<args>", outputs[-1])
        self.assertEqual(outputs[0], outputs[1])

    def test_pixel_fetches_add_the_sdk_rounding_offset(self) -> None:
        # The SDK adds 1.5 / 1024 texel to every sampled fetch offset, and the
        # sample divides the offset by the texture size in both dimensions.
        for dimension, expected in (
            (1, "float2(0.00146484375, 0.00146484375)).w;"),
            (0, "float2(0.00146484375, 0.0)).w;"),
        ):
            with self.subTest(dimension=dimension):
                words = self._ordinary_pixel_words()
                words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
                result, output, _ = self._run(_container(words, True))
                self.assertEqual(result.returncode, 0, result.stderr)
                [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
                self.assertTrue(fetch.strip().endswith(expected), fetch)
        # Negative offsets: x -8 and y -0.5 texel.
        words = self._ordinary_pixel_words()
        words[8] |= (16 << 16) | (31 << 21)
        result, output, _ = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("float2(-7.99853515625, -0.49853515625)).w;", output)

    def test_register_lod_helpers_add_the_sdk_rounding_offset(self) -> None:
        result, output, _ = self._run(_container(PIXEL_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "r0.x = tfetch2DRegisterLod(s0_Texture2DDescriptorIndex, "
            "s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.00146484375, 0.00146484375), registerLod).w;",
            output,
        )
        words = PIXEL_WORDS.copy()
        words[7] |= 1 << 28
        result, output, _ = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "r0.x = tfetch2DComputedRegisterLod(s0_Texture2DDescriptorIndex, "
            "s0_SamplerDescriptorIndex, r0.xy, "
            "float2(0.00146484375, 0.00146484375), registerLod).w;",
            output,
        )

    def _vertex_texture_fetch(self, offsets: int) -> tuple[str, str]:
        texture = [0x10080001, 0x0F1FFFFB, 0x00004000 | offsets]
        words = _vertex_words(
            VERTEX_FETCH,
            texture,
            POSITION_EXPORT,
            flow=_exec(1, 3, 0b0101, opcode=2),
        )
        result, output, _ = self._run(_container(words, False, elements=[0x1]))
        self.assertEqual(result.returncode, 0, result.stderr)
        [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
        return fetch.strip(), output

    def test_vertex_2d_fetch_adds_the_sdk_rounding_offset(self) -> None:
        # The SDK's offset does not depend on the stage.
        for name, offsets, expected in (
            ("zero", 0, "float2(0.00146484375, 0.00146484375)).w;"),
            (
                "nonzero",
                (3 << 16) | (5 << 21),
                "float2(1.50146484375, 2.50146484375)).w;",
            ),
        ):
            with self.subTest(offset=name):
                fetch, _ = self._vertex_texture_fetch(offsets)
                self.assertTrue(fetch.endswith(expected), fetch)

    def test_cube_fetch_passes_the_sdk_offset_with_an_unrounded_face_offset(
        self,
    ) -> None:
        # The SDK rounds the face coordinate offsets only; the face offset is
        # added to the face index as it is.
        for name, offsets, expected in (
            ("zero", 0, "float3(0.00146484375, 0.00146484375, 0)"),
            (
                "nonzero",
                (3 << 16) | (5 << 21) | (29 << 26),
                "float3(1.50146484375, 2.50146484375, -1.5)",
            ),
        ):
            with self.subTest(offset=name):
                words = self._ordinary_pixel_words()
                words[8] |= (3 << 14) | offsets
                result, output, metadata = self._run(_container(words, True))
                self.assertEqual(result.returncode, 0, result.stderr)
                assert metadata is not None
                self.assertEqual(
                    metadata["textures"], [{"slot": 0, "dimension": "cube"}]
                )
                [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
                self.assertEqual(
                    fetch.strip(),
                    "r0.x = tfetchCube(s0_TextureCubeDescriptorIndex, "
                    f"s0_SamplerDescriptorIndex, r0.xyx, cubeMapData, {expected}).w;",
                )

    def test_cube_register_lod_fetch_passes_the_sdk_offset(self) -> None:
        result, output, _ = self._run(_container(CUBE_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "tfetchCubeRegisterLod(s0_TextureCubeDescriptorIndex, "
            "s0_SamplerDescriptorIndex, r1.yxw, cubeMapData, "
            "float3(0.00146484375, 0.00146484375, 0), registerLod)",
            output,
        )

    def test_cube_helpers_take_the_offset_the_translator_passes(self) -> None:
        # The emitted call's arity and offset argument must match a declaration
        # in the shared header, so dropping the offset from either side fails.
        header = COMMON_HEADER.read_text(encoding="ascii")
        plain = self._ordinary_pixel_words()
        plain[8] |= 3 << 14
        for name, words in (
            ("tfetchCube", plain),
            ("tfetchCubeRegisterLod", CUBE_WORDS.copy()),
        ):
            with self.subTest(helper=name):
                result, output, _ = self._run(_container(words, True))
                self.assertEqual(result.returncode, 0, result.stderr)
                [call] = re.findall(rf"= {name}\((.*)\)\.\w+;", output)
                arguments = re.split(r",\s*(?![^()]*\))", call)
                self.assertTrue(arguments[4].startswith("float3("), call)
                [declaration] = [
                    parameters
                    for parameters in re.findall(rf"float4 {name}\(([^)]*)\)", header)
                    if len(parameters.split(",")) == len(arguments)
                ]
                self.assertEqual(
                    declaration.split(",")[4].strip(), "float3 offset", declaration
                )

    def test_cube_register_lod_with_an_instruction_offset_is_refused(self) -> None:
        words = CUBE_WORDS.copy()
        words[17] |= 3 << 16
        result, _, _ = self._run(_container(words, True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("bias or offset", result.stderr)

    def test_vertex_cube_fetches_are_refused(self) -> None:
        texture = [0x10080001, 0x0F1FFFFB, 0x0000C000 | (3 << 16)]
        words = _vertex_words(
            VERTEX_FETCH,
            texture,
            POSITION_EXPORT,
            flow=_exec(1, 3, 0b0101, opcode=2),
        )
        result, _, _ = self._run(_container(words, False, elements=[0x1]))
        self.assertIn("unsupported vertex texture sampling mode", result.stderr)

    def test_pixel_2d_get_weights_adds_the_sdk_rounding_offset(self) -> None:
        # The SDK computes offset + 1.5 / 1024 - 0.5 and getWeights2D subtracts
        # the 0.5, so the call passes offset + 1.5 / 1024.
        for name, offsets, expected in (
            ("zero", 0, "float2(0.00146484375, 0.00146484375)"),
            ("nonzero", (3 << 16) | (5 << 21), "float2(1.50146484375, 2.50146484375)"),
        ):
            with self.subTest(offset=name):
                words = self._weights_words()
                words[8] |= offsets
                result, output, _ = self._run(_container(words, True))
                self.assertEqual(result.returncode, 0, result.stderr)
                [fetch] = [
                    line for line in output.splitlines() if " = getWeights" in line
                ]
                self.assertEqual(
                    fetch.strip(),
                    "r0.x = getWeights2D(s0_Texture2DDescriptorIndex, "
                    f"s0_SamplerDescriptorIndex, r0.xy, {expected}).x;",
                )

    def test_get_weights_has_no_sampler_or_lod_refusals(self) -> None:
        # The SDK computes weights arithmetically, without a sampler or LOD.
        words = self._weights_words()
        words[7] = (words[7] & ~(1 << 28) & ~(0xFF << 12)) | (1 << 12)
        result, _, _ = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_vertex_get_weights_is_refused(self) -> None:
        words = self._weights_words()
        flow = _exec(1, 3, 0b0101, opcode=2)
        words = _vertex_words(VERTEX_FETCH, words[6:9], POSITION_EXPORT, flow=flow)
        result, _, _ = self._run(_container(words, False, elements=[0x1]))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unsupported vertex texture sampling mode", result.stderr)

    def test_get_weights_with_no_computed_destination_is_refused(self) -> None:
        # Only x and y are computed for 2D get-weights: a destination of
        # constants, or of z or w, samples nothing in the SDK.
        constants = 4 | (5 << 3) | (7 << 6) | (4 << 9)
        for name, swizzle in (
            ("constants", constants),
            ("w", 3 | (7 << 3) | (7 << 6) | (7 << 9)),
            ("z", 2 | (7 << 3) | (7 << 6) | (7 << 9)),
        ):
            with self.subTest(destination=name):
                words = self._weights_words()
                words[7] = (words[7] & ~0xFFF) | swizzle
                result, _, _ = self._run(_container(words, True))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "unsupported container texture fetch: constant-only destination",
                    result.stderr,
                )
        words = self._weights_words()
        words[7] = (words[7] & ~0xFFF) | 1 | (7 << 3) | (7 << 6) | (7 << 9)
        result, output, _ = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("r0.x = getWeights2D(", output)

    def test_3d_fetch_emits_no_offset(self) -> None:
        # A 3D fetch is admitted and keeps its emission: no offset argument.
        words = self._ordinary_pixel_words()
        words[8] = (words[8] & ~(3 << 14)) | (2 << 14)
        words[8] |= (3 << 16) | (5 << 21)
        result, output, metadata = self._run(_container(words, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 0, "dimension": "3d"}])
        [fetch] = [line for line in output.splitlines() if " = tfetch" in line]
        self.assertEqual(
            fetch.strip(),
            "r0.x = tfetch3D(s0_Texture3DDescriptorIndex, "
            "s0_SamplerDescriptorIndex, r0.xyx).w;",
        )

    def test_a_stage_without_fetches_has_no_rounding_offset(self) -> None:
        flow = _pack_control_flow([_exec(1, 1, 0, opcode=2)])
        result, output, _ = self._run(_container(flow + VECTOR_DOT, True))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn(" = tfetch", output)
        self.assertNotIn("0.00146484375", output.split("void main(")[-1])
        result, output, _ = self._run(self._vertex())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("0.00146484375", output.split("void main(")[-1])

    def test_fetch_filter_overrides_are_refused(self) -> None:
        overrides = (
            ("mag", 12, 3, range(3)),
            ("min", 14, 3, range(3)),
            ("mip", 16, 3, range(2)),
            ("aniso", 18, 7, range(7)),
        )
        for dimension in (1, 0):
            for name, shift, limit, values in overrides:
                for value in values:
                    with self.subTest(dimension=dimension, field=name, value=value):
                        words = self._ordinary_pixel_words()
                        words[7] = (words[7] & ~(limit << shift)) | (value << shift)
                        words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
                        result, _, _ = self._run(_container(words, True))
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(
                            "unsupported container texture fetch: filter override",
                            result.stderr,
                        )

    def test_pixel_fetch_with_an_explicit_lod_is_refused(self) -> None:
        # The computed-LOD flag clear, or computed with the base map mip
        # filter, samples at an explicit LOD in the SDK.
        for dimension in (1, 0):
            for name, change in (
                ("computed LOD clear", lambda word: word & ~(1 << 28)),
                ("base map mip", lambda word: (word & ~(3 << 16)) | (2 << 16)),
            ):
                with self.subTest(dimension=dimension, case=name):
                    words = self._ordinary_pixel_words()
                    words[7] = change(words[7])
                    words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
                    result, _, _ = self._run(_container(words, True))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(
                        "unsupported container texture fetch: "
                        "explicit LOD without register LOD",
                        result.stderr,
                    )
        # A register LOD fetch is not covered by this refusal.
        result, _, _ = self._run(_container(PIXEL_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_fetch_with_only_constant_destinations_is_refused(self) -> None:
        # Destination swizzle: zero, one, keep, zero.
        constants = 4 | (5 << 3) | (7 << 6) | (4 << 9)
        for dimension in (1, 0):
            with self.subTest(dimension=dimension):
                words = self._ordinary_pixel_words()
                words[7] = (words[7] & ~0xFFF) | constants
                words[8] = (words[8] & ~(3 << 14)) | (dimension << 14)
                result, _, _ = self._run(_container(words, True))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "unsupported container texture fetch: constant-only destination",
                    result.stderr,
                )
                # One fetched component keeps the fetch.
                words[7] = (words[7] & ~0xFFF) | (constants & ~7) | 3
                result, output, _ = self._run(_container(words, True))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("r0.x = tfetch2D(", output)

    def test_1d_is_refused_where_only_a_2d_emitter_exists(self) -> None:
        def weights() -> list[int]:
            words = self._one_d_pixel_words()
            words[6] = (words[6] & ~31) | 19
            return words

        def register_lod() -> list[int]:
            words = PIXEL_WORDS.copy()
            words[8] &= ~(3 << 14)
            return words

        def vertex_fetch(dimension: int) -> list[int]:
            texture = [0x10080001, 0x0F1FFFFB, 0x00004000]
            texture[2] = (texture[2] & ~(3 << 14)) | (dimension << 14)
            return _vertex_words(
                VERTEX_FETCH,
                texture,
                POSITION_EXPORT,
                flow=_exec(1, 3, 0b0101, opcode=2),
            )

        for name, data in (
            ("get-weights", _container(weights(), True)),
            ("register LOD", _container(register_lod(), True)),
            ("vertex stage", _container(vertex_fetch(0), False, elements=[0x1])),
        ):
            with self.subTest(use=name):
                result, _, _ = self._run(data)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "unsupported container texture dimension: 1D", result.stderr
                )
        result, _, metadata = self._run(
            _container(vertex_fetch(1), False, elements=[0x1])
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 0, "dimension": "2d"}])

    def test_1d_fetch_controls_are_refused_as_for_2d(self) -> None:
        cases = [
            ("source relative", 6, 1 << 11, "relative addressing"),
            ("destination relative", 6, 1 << 18, "relative addressing"),
            ("instruction lod bias", 8, 1 << 2, "instruction LOD bias"),
            ("register gradients", 8, 1, "register gradients"),
            ("unnormalized coordinates", 6, 1 << 25, "unnormalized coordinates"),
        ]
        for name, index, bit, message in cases:
            with self.subTest(control=name):
                words = self._one_d_pixel_words()
                words[index] |= bit
                result, _, _ = self._run(_container(words, True))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)

    def test_one_slot_fetched_as_1d_and_2d_is_refused(self) -> None:
        result, _, metadata = self._run(_container(self._two_fetches(0, 0), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["textures"], [{"slot": 0, "dimension": "1d"}])
        for first, second in ((0, 1), (1, 0)):
            with self.subTest(first=first, second=second):
                result, _, _ = self._run(
                    _container(self._two_fetches(first, second), True)
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    "conflicting texture dimensions for slot 0", result.stderr
                )

    def test_pixel_inputs_are_the_declared_interpolator_registers(self) -> None:
        data = _container(
            self._ordinary_pixel_words(), True, interpolators=[0x501, 0x201, 0x501]
        )
        result, _, metadata = self._run(data)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["inputs"], [2, 5])

    def test_only_verified_alpha_comparisons_are_emitted(self) -> None:
        result, output, metadata = self._run(_container(CUBE_WORDS.copy(), True))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["outputs"]["supported_alpha_functions"], [4, 6])
        self.assertIn("bool alphaPass = false;", output)
        for function, comparison in ((4, ">"), (6, ">=")):
            self.assertIn(
                f"case {function}u: alphaPass = oC0.w {comparison} g_AlphaThreshold;",
                output,
            )
        for function in (0, 1, 2, 3, 5, 7):
            self.assertNotIn(f"case {function}u: alphaPass", output)

    def test_literal_positions_are_stage_relative_and_per_component(self) -> None:
        words = self._ordinary_pixel_words()
        data = _container(
            words,
            True,
            floats=[(508, [1, 2, 3, 4, 5, 6]), (510, [7])],
        )
        result, _, metadata = self._run(data)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        records = metadata["literals"]["float"]
        self.assertEqual([item["register"] for item in records], [508, 510])
        self.assertEqual([item["stage_register"] for item in records], [252, 254])
        self.assertEqual(
            records[0]["positions"],
            [[252, 0], [252, 1], [252, 2], [252, 3], [253, 0], [253, 1]],
        )
        self.assertEqual(records[1]["positions"], [[254, 0]])
        vertex = _container(
            _vertex_words(VERTEX_FETCH, POSITION_EXPORT),
            False,
            elements=[0x1],
            floats=[(254, [1, 2, 3, 4, 5, 6, 7, 8])],
        )
        result, _, metadata = self._run(vertex)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["literals"]["float"][0]["stage_register"], 254)

    def test_literal_records_outside_their_stage_are_refused(self) -> None:
        pixel_words = self._ordinary_pixel_words()
        vertex_words = _vertex_words(VERTEX_FETCH, POSITION_EXPORT)
        cases = [
            ("pixel at unified 0", pixel_words, True, [(0, [1, 2, 3, 4])]),
            ("pixel at 255", pixel_words, True, [(255, [1])]),
            ("pixel past the file", pixel_words, True, [(508, [0] * 20)]),
            ("vertex at 256", vertex_words, False, [(256, [1])]),
            ("vertex crossing 256", vertex_words, False, [(254, [0] * 12)]),
            ("zero dwords", pixel_words, True, [(300, [])]),
        ]
        for name, words, pixel, floats in cases:
            with self.subTest(case=name):
                result, _, _ = self._run(
                    _container(
                        words,
                        pixel,
                        elements=None if pixel else [0x1],
                        floats=floats,
                    )
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("container:", result.stderr)

    def test_control_flow_targets_follow_the_extractor_rules(self) -> None:
        def pixel_with(cf: int) -> bytes:
            flow = _pack_control_flow([cf, _exec(1, 1, 0, opcode=2)])
            return _container(flow + VECTOR_DOT, True)

        # Two control-flow instructions precede the clause, so the end is 2.
        for name, cf, valid in (
            ("jump past the end", _jump(3, 0), False),
            ("jump to the end", _jump(2, 0), True),
            ("call to the end", (9 << 44) | 2, False),
            ("call to an instruction", (9 << 44) | 1, True),
            ("loop past the end", (7 << 44) | 3, False),
            ("loop end to the end", (8 << 44) | 2, False),
        ):
            with self.subTest(case=name):
                result, _, _ = self._run(pixel_with(cf))
                if valid:
                    self.assertNotIn("control-flow target", result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("control-flow target", result.stderr)

    def _site_cases(self, output: str, marker: str) -> list[list[int]]:
        cases = []
        position = 0
        while (position := output.find(marker, position)) >= 0:
            block = _brace_block(output, output.index("{", position))
            cases.append([int(item) for item in re.findall(r"case (\d+)u:", block)])
            position += len(marker)
        return cases

    def test_reordered_fetches_stay_within_every_site_switch(self) -> None:
        # The guest sort and coalesce patch moves whole fetch instructions
        # between sites, so the draw sets site k's controls from whichever
        # instruction landed there: its destination and its original attribute.
        fetches = [
            [0x00000000, 0x00000688, 0x00000000],
            [0x00001000, 0x00000688, 0x00000000],
            [0x00002000, 0x00000688, 0x00000000],
        ]
        # The clause covers the three fetches and the export.
        words = _vertex_words(
            *fetches, POSITION_EXPORT, flow=_exec(1, 4, 0b00010101, opcode=2)
        )
        data = _container(words, False, elements=[1, 2, 3])
        result, output, metadata = self._run(data)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        sites = metadata["fetch_sites"]
        self.assertEqual([site["destination_register"] for site in sites], [0, 1, 2])
        destinations = self._site_cases(output, "switch (fetchControl.x & 63u)")
        attributes = self._site_cases(output, "switch (fetchControl.z)")
        self.assertEqual(destinations, [[0, 1, 2]] * 3)
        self.assertEqual(attributes, [[0, 1, 2]] * 3)
        for control in range(3):
            self.assertEqual(
                output.count(f"const uint4 fetchControl = g_FetchControl({control});"),
                1,
            )
        for order in itertools.permutations(range(3)):
            for site, moved in enumerate(order):
                destination = sites[moved]["destination_register"]
                self.assertIn(destination, destinations[site])
                self.assertIn(moved, attributes[site])

    def test_fetch_predicates_come_from_controls_inside_the_clause_gate(self) -> None:
        plain = [0x00000000, 0x00000688, 0x00000000]
        predicated = [0x00001000, 0x00000688 | (1 << 31), 1 << 31]
        flow = _pack_control_flow(
            [_exec(1, 2, 0b0101, opcode=5) | (1 << 42), _exec(3, 1, 0, opcode=2)]
        )
        words = flow + plain + predicated + POSITION_EXPORT
        result, output, metadata = self._run(_container(words, False, elements=[1, 2]))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(
            [
                (site["predicated"], site["predicate_condition"])
                for site in metadata["fetch_sites"]
            ],
            [(False, 0), (True, 1)],
        )
        gate = _brace_block(output, output.index("if (p0)\n"))
        self.assertEqual(gate.count("const uint4 fetchControl"), 2)
        self.assertNotIn("fetchControl", output.replace(gate, ""))
        test = "(fetchControl.x & 0x100u) == 0u || (((fetchControl.x >> 9) & 1u) != 0u) == p0"
        self.assertEqual(gate.count(test), 2)
        # The instruction's own predicate fields never become HLSL conditions.
        self.assertNotIn("if (!p0)\n\t\t{\n\t\t\tr1", output)

    def test_mini_fetches_are_their_own_sites_with_their_own_controls(self) -> None:
        full = [0x00000000, 0x00000688, 0x00000000]
        mini = [0x00001000, 0x00000688 | (1 << 30), 0x00000000]
        words = _vertex_words(
            full, mini, POSITION_EXPORT, flow=_exec(1, 3, 0b000101, opcode=2)
        )
        result, output, metadata = self._run(_container(words, False, elements=[1, 2]))
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(
            [
                (site["index"], site["mini_fetch"], site["destination_register"])
                for site in metadata["fetch_sites"]
            ],
            [(0, False, 0), (1, True, 1)],
        )
        self.assertIn("g_FetchControl(0)", output)
        self.assertIn("g_FetchControl(1)", output)
        # Stride and offset are the draw's decode of the preceding full fetch;
        # the shader only consumes the attribute the control names.
        self.assertNotIn("stride", output[output.index("void main") :])

    def test_a_disabled_export_skips_the_whole_instruction_and_its_side_effects(
        self,
    ) -> None:
        # The guest no-op (C8000000 / 0 / 02000000) retains ps, writes no
        # register and leaves p0 alone, so a disabled export must too.
        side_effects = [
            (2 << 26) | 0x8001 | (0xF << 16) | (1 << 20),
            0x00E4E4E4,
            20 << 24,
        ]
        later = [0xC80F0002, 0x00E4E4E4, 0x0F000000]
        words = _vertex_words(
            VERTEX_FETCH,
            POSITION_EXPORT,
            side_effects,
            later,
            flow=_exec(1, 4, 0b0001, opcode=2),
        )
        data = _container(
            words,
            False,
            interpolators=[0x00000101],
            elements=[0x1],
            lists=[[3 | 0x1000]],
        )
        result, output, metadata = self._run(data)
        self.assertEqual(result.returncode, 0, result.stderr)
        assert metadata is not None
        self.assertEqual(metadata["export_sites"][0]["slot"], 3)
        header = output.index("if (g_ExportEnabled(0))")
        gate = _brace_block(output, output.index("{", header))
        self.assertIn("p0 = ", gate)
        self.assertIn("ps = ", gate)
        self.assertEqual(gate.count("exportValue0.x = 1.0;"), 1)
        outside = output.replace(gate, "")
        self.assertNotIn("p0 = ", outside.split("g_ExportEnabled(0)")[1])
        self.assertNotIn("ps = ", outside.split("g_ExportEnabled(0)")[1])
        # The unlisted instruction after the export is not gated.
        self.assertIn("r2.xyzw = dot(", outside)
        self.assertNotIn("r2.xyzw", gate)
        # The position export is not a linkage site and is never gated.
        self.assertIn("oPos.xyzw = dot(", outside)
        self.assertEqual(output.count("if (g_ExportEnabled("), 1)

    def test_malformed_extents_are_rejected_before_any_output(self) -> None:
        good = self._vertex()
        for length in (0, 4, 35, 36, len(good) - 1):
            with self.subTest(length=length):
                result, _, _ = self._run(good[:length])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("container:", result.stderr)

        def patch(index: int, value: int, data: bytes = good) -> bytes:
            changed = bytearray(data)
            changed[index * 4 : index * 4 + 4] = struct.pack(">I", value)
            return bytes(changed)

        stage_offset = struct.unpack(">I", good[24:28])[0]
        meta = stage_offset // 4
        cases = {
            "flags": patch(0, 0x12345678),
            "virtual size": patch(1, struct.unpack(">I", good[4:8])[0] + 4),
            "physical size": patch(2, struct.unpack(">I", good[8:12])[0] + 4),
            "constant table offset": patch(4, 0xFFFFFFF0),
            "definition table offset": patch(5, 0xFFFFFFF0),
            "stage offset": patch(6, 0xFFFFFFFC),
            "microcode misaligned": patch(meta + 1, 10),
            "microcode extent": patch(meta + 0, 0x10000),
            "interpolator count": patch(meta + 5, 31 << 5),
            "element count": patch(meta + 7, 0x7FFFFFFF),
            "skipped words": patch(meta + 6, 0x7FFFFFFF),
            "linkage slot": patch(meta + 9 + 2, 0x1FFF),
        }
        for name, data in cases.items():
            with self.subTest(case=name):
                result, _, _ = self._run(data)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("container:", result.stderr)

    def test_existing_outputs_are_preserved(self) -> None:
        result, _, _ = self._run(self._vertex(), existing_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must be fresh", result.stderr)


if __name__ == "__main__":
    unittest.main()
