"""Synthetic checks for the native shader pack assembler."""

import contextlib
import copy
import hashlib
import importlib
import importlib.util
import io
import json
import os
import struct
import subprocess
import tempfile
import tomllib
import unittest
import unittest.mock
from pathlib import Path
from types import SimpleNamespace

SCRIPTS = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ASSEMBLE = load(
    "assemble_native_shader_pack", SCRIPTS / "assemble-native-shader-pack.py"
)
EXTRACT = ASSEMBLE.EXTRACT
FIXTURES = load(
    "extract_fixtures", Path(__file__).with_name("test_extract_native_shaders.py")
)
HEADER = SCRIPTS / "native-shader-adapter" / "shader_common.h"

VS_BODY = (
    "\toPos.xy += g_HalfPixelOffset * oPos.w;\n"
    "\tDEFINE_SHARED_CONSTANTS();\n"
    "\tout float4 oTexCoord15 : TEXCOORD15)\n"
)
PS_BODY = "".join(f"\tin float4 iTexCoord{i} : TEXCOORD{i},\n" for i in range(16))
# The stage interfaces the SPIR-V source check reads: all sixteen interpolators
# and the adapter's buffer bindings (the shared header holds the textures).
SPIRV_BUFFERS = (
    "cbuffer {name}ShaderConstants : register(b{slot}, space4)\n{{\n}};\n"
    "cbuffer SharedConstants : register(b2, space4)\n"
    "{{\n\tDEFINE_SHARED_CONSTANTS();\n}};\n"
)
SPIRV_VS = (
    SPIRV_BUFFERS.format(name="Vertex", slot=0)
    + "void main(\n\tout float4 oPos : SV_Position,\n"
    + "".join(f"\tout float4 oTexCoord{i} : TEXCOORD{i},\n" for i in range(15))
    + "\tout float4 oTexCoord15 : TEXCOORD15)\n{\n"
    + "\toPos.xy += g_HalfPixelOffset * oPos.w;\n}\n"
)
SPIRV_PS = (
    SPIRV_BUFFERS.format(name="Pixel", slot=1)
    + "void main(\n"
    + "".join(f"\tin float4 iTexCoord{i} : TEXCOORD{i},\n" for i in range(16))
    + "\tout float4 oC0 : SV_Target0)\n{\n}\n"
)
# An ALU word 0 with its export bit set, the form a linkage list names.
EXPORT_ALU = (0x11119111, 0x22222222, 0x33333333)


def sha(data):
    return hashlib.sha256(data).hexdigest()


class FakeToolchain:
    """Stands in for the adapter and DXC: metadata from the container, bytes from text."""

    def __init__(
        self,
        textures=None,
        fail_translate=(),
        fail_compile=(),
        tweak=None,
        bad_artifact=None,
        message="unsupported 1D texture fetch",
        spirv=False,
        fail_spirv=(),
        bad_spirv=(),
        pinned=True,
        validator_changes=False,
    ):
        self.spirv = spirv
        self.validator_changes = validator_changes
        self.pinned = pinned
        self.fail_spirv = set(fail_spirv)
        self.bad_spirv = set(bad_spirv)
        self.textures = textures or {}
        self.fail_translate = set(fail_translate)
        self.fail_compile = set(fail_compile)
        self.tweak = tweak or {}
        self.bad_artifact = bad_artifact or {}
        self.message = message
        self.digests = {
            "adapter": "a" * 64,
            "dxc": "b" * 64,
            "dxcompiler": "c" * 64,
            "dxil": "d" * 64,
            "header": "e" * 64,
        }

    def validator_unchanged(self):
        return not self.validator_changes

    def spirv_identity(self):
        return {
            "sha256": "f" * 64,
            "version": "fake spirv-val",
            "pinned_by_expected_digest": self.pinned,
        }

    def compiler_identity(self):
        return "fake-dxc"

    def common_text(self):
        return HEADER.read_bytes()

    def translate(self, container, hlsl, metadata, log):
        blob = Path(container).read_bytes()
        digest = sha(blob)
        if digest in self.fail_translate:
            raise ASSEMBLE.Failed(self.message)
        parsed = EXTRACT.parse_container(blob, 0, len(blob))
        kind = parsed["stage"]
        record = parsed["stage_record"]
        meta = record["metadata"]
        common = self.common_text()
        body = (VS_BODY if kind == "vs" else PS_BODY) + f"// {digest}\n"
        if self.spirv:
            body = (SPIRV_VS if kind == "vs" else SPIRV_PS) + f"// {digest}\n"
        Path(hlsl).write_bytes(common + body.encode("ascii"))
        textures = self.textures.get(digest, [])
        document = {
            "schema_version": 1,
            "control_abi_version": 1,
            "stage": kind,
            "stage_header": meta["header"],
            "interpolators": [dict(item) for item in meta["interpolators"]],
            "vertex_elements": [dict(item) for item in meta.get("vertex_elements", [])],
            "linkage_lists": [item["words"] for item in meta.get("linkage_lists", [])],
            "literals": None,
            "textures": textures,
            "register_lod": {
                "zero_descriptor_bias_slots": [],
                "effective_ps_c0_x_bits": None,
            },
            "uses_loops": False,
        }
        definitions = record["definitions"]
        if definitions is not None:
            document["literals"] = {
                "header": definitions["header"],
                "float": [
                    {"register": item["register_index"], "values": item["values"]}
                    for item in definitions["float"]
                ],
                "int4": [
                    {
                        "register": item["register_index"],
                        "values": item["values"],
                        "extra_word": item["extra_word"],
                    }
                    for item in definitions["int4"]
                ],
                "trailing_words": definitions["trailing_words"],
            }
        if kind == "ps":
            document["inputs"] = [
                (item["word"] >> 8) & 15 for item in meta["interpolators"]
            ]
            document["outputs"] = {
                "color_targets": [0],
                "depth": False,
                "alpha_test_applicable": True,
                "supported_alpha_functions": [4, 6],
            }
        else:
            document["vertex_texture_fetch"] = False
            document["fetch_destination_registers"] = [0]
            document["fetch_sites"] = [
                {
                    "slot": item["address"],
                    "destination_register": 0,
                    "mini_fetch": False,
                    "predicated": False,
                    "predicate_condition": 0,
                }
                for item in meta["vertex_elements"]
            ]
            document["export_sites"] = [{"slot": 2, "original_destination": 0}]
        document.update(self.tweak.get(digest, {}))
        Path(metadata).write_text(json.dumps(document), encoding="ascii")

    def compile(self, stage, source, artifact, prefix, output_format="dxil"):
        text = Path(source).read_text(encoding="ascii")
        artifact = Path(artifact)
        if output_format == "spirv":
            if any(digest in text for digest in self.fail_spirv):
                raise ASSEMBLE.Failed("synthetic validation error")
            empty = any(digest in text for digest in self.bad_spirv)
            tag = sha(text.encode("ascii")).encode("ascii")
            artifact.write_bytes(b"" if empty else b"SPV!" + tag)
            ASSEMBLE.check_artifact(artifact)
            return
        if any(digest in text for digest in self.fail_compile):
            raise ASSEMBLE.Failed("synthetic compile error")
        mode = next(
            (m for digest, m in self.bad_artifact.items() if digest in text), None
        )
        if mode == "empty":
            artifact.write_bytes(b"")
        elif mode == "big":
            artifact.write_bytes(bytes(ASSEMBLE.OBJECT_BOUND + 1))
        elif mode != "none":
            artifact.write_bytes(b"DXIL" + sha(text.encode("ascii")).encode("ascii"))
        ASSEMBLE.check_artifact(artifact)


class Blob:
    """A synthetic container shaped like the harness test helpers' shaders."""

    def __init__(self, stage, alu, floats):
        self.stage = stage
        self.data, self.layout = FIXTURES.build_container(
            stage=stage, alu_words=alu, floats=floats, lists=(0x1002,)
        )
        parsed = EXTRACT.parse_container(self.data, 0, len(self.data))
        self.microcode = parsed["code"]
        self.words = parsed["stage_record"]["microcode_word_sha256"]

    def container(self):
        return self.data, self.layout

    def code(self):
        return list(struct.unpack(f">{len(self.microcode) // 4}I", self.microcode))

    def raw(self):
        return self.microcode

    def word_sha(self):
        return self.words


def harness():
    """The checker tests' harness folder writer; that module imports the extractor
    tests, so it is loaded when first used."""
    return importlib.import_module("test_check_generated_shader_coverage")


def base_sources_sha256(corpus):
    return ASSEMBLE.checker_module().base_sources_sha256(corpus["sources"])


def words_list(words):
    return [f"0x{word:08X}" for word in words]


class Workspace:
    """A temp folder, synthetic containers, their extracted corpus and its families.

    The corpus also holds one generated source: a harness run that captured the
    vs0 and ps0 containers in generation and the ps1 container at boot.
    second_run adds a run that captures vs0 and ps0 again and then reuses them
    in another descriptor; it also holds ps1 at boot unless second_boot is off.
    run_mode adds a run mode run that holds ps1 at boot and vs1 and ps0 in the
    run phase, so omitting vs1 leaves a stage only the run phase supplies.
    boot_name names the container the direct runs hold at boot; ps0 makes it
    one of the generation containers too.
    """

    def __init__(
        self,
        test,
        omit=(),
        second_run=False,
        second_boot=True,
        run_mode=False,
        boot_name="ps1",
    ):
        self.temp = tempfile.TemporaryDirectory()
        test.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.fx = self.root / "fx"
        self.fx.mkdir()
        self.blobs = {}
        self.shaders = {}
        for name, kind, alu, floats in (
            (
                "vs0",
                "vs",
                ((0x11119111, 0x22222222, 0x33333333),),
                ((0xFC, (1, 2, 3, 4)),),
            ),
            (
                "vs1",
                "vs",
                ((0x11119111, 0x22222223, 0x33333333),),
                ((0xFD, (5, 6, 7, 8)),),
            ),
            (
                "ps0",
                "ps",
                ((0x11111111, 0x22222222, 0x33333333),),
                ((0x100, (9, 9, 9, 9)),),
            ),
            (
                "ps1",
                "ps",
                ((0x11111112, 0x22222222, 0x33333333),),
                ((0x101, (8, 8, 8, 8)),),
            ),
        ):
            self.shaders[name] = Blob(kind, alu, floats)
            blob = self.shaders[name].data
            self.blobs[name] = blob
            if name not in omit:
                (self.fx / f"{name}.fxobj").write_bytes(blob)
        (self.root / "image.bin").write_bytes(bytes(64))
        self.gen_words = (1, 0, 0, 0)
        self.gen_run = self.root / "gen"
        pairing = harness().one_pass(
            harness().Own(self.shaders["vs0"]), harness().Own(self.shaders["ps0"])
        )
        harness().write_run(
            self.gen_run,
            [harness().descriptor(self.gen_words, pairing)],
            boot=[self.shaders[boot_name]],
        )
        self.run_specs = [f"gen={self.gen_run}"]
        self.second_words = [(2, 0, 0, 0), (3, 0, 0, 0)]
        if second_run:
            self.second_run = self.root / "gen2"
            h = harness()
            vs0, ps0 = self.shaders["vs0"], self.shaders["ps0"]
            h.write_run(
                self.second_run,
                [
                    h.descriptor(
                        self.second_words[0], h.one_pass(h.Own(vs0), h.Own(ps0))
                    ),
                    h.descriptor(
                        self.second_words[1], h.one_pass(h.Reuse(vs0), h.Reuse(ps0))
                    ),
                ],
                boot=[self.shaders[boot_name]] if second_boot else [],
            )
            self.run_specs.append(f"gen2={self.second_run}")
        if run_mode:
            self.mode_run = self.root / "rm"
            harness().write_run_mode(
                self.mode_run,
                boot=[self.shaders["ps1"]],
                run=[self.shaders["vs1"], self.shaders["ps0"]],
                creates=[
                    ("boot", self.shaders["ps1"], (0,)),
                    ("run", self.shaders["vs1"], (1,)),
                ],
            )
            self.run_specs.append(f"rm={self.mode_run}")
        out = self.root / "extracted"
        generated = []
        for spec in self.run_specs:
            generated += ["--generated-run", spec]
        with contextlib.redirect_stdout(io.StringIO()):
            code = EXTRACT.main(
                [
                    "--fxobj-dir",
                    str(self.fx),
                    "--image",
                    str(self.root / "image.bin"),
                    *generated,
                    "--output",
                    str(out),
                    "--expected-fxobj",
                    "",
                    "--expected-fpk",
                    "",
                ]
            )
        test.assertEqual(code, 1)
        self.corpus = json.loads((out / "corpus.json").read_text(encoding="ascii"))
        self.corpus["summary"]["coverage_complete"] = True
        self.corpus["summary"]["coverage_evaluated"] = True
        self.words = {}
        self.ids = {}
        for name, blob in self.blobs.items():
            parsed = EXTRACT.parse_container(blob, 0, len(blob))
            self.words[name] = parsed["stage_record"]["microcode_word_sha256"]
            self.ids[name] = parsed["stage_record"]["identity"]
        self.shas = {name: sha(blob) for name, blob in self.blobs.items()}
        self.textures = {
            self.shas["ps0"]: [{"slot": 0, "dimension": "2d"}],
            self.shas["ps1"]: [
                {"slot": 0, "dimension": "2d"},
                {"slot": 1, "dimension": "cube"},
            ],
        }
        self.corpus["coverage"] = [
            {
                "stage": "vs" if name.startswith("vs") else "ps",
                "status": "exact",
                "pack_word_sha256": self.words[name],
                "corpus_identities": [self.ids[name]],
                "locators": ["native-panel-shaders-x/p/stage.ucode.be.bin"],
            }
            for name in sorted(self.words)
        ]
        self.families = {"schema_version": 1, "families": []}
        for name in ASSEMBLE.CLOSED_FAMILIES:
            self.families["families"].append(
                {
                    "name": name,
                    "contract": f"{name}.corpus.v1",
                    "pairs": [self.pair(self.words["vs0"], self.words["ps0"])],
                }
            )
        self.families["families"].append(
            {
                "name": "scene",
                "contract": "scene.corpus.v1",
                "membership": "corpus",
            }
        )
        records = [s for s in self.corpus["sources"] if s["kind"] == "generated"]
        self.closure_runs = [
            {
                "label": record["name"],
                "manifest_sha256": record["manifest_sha256"],
                "summary_sha256": record["summary_sha256"],
            }
            for record in records
        ]

        def witness(run, words, capture):
            return {
                "run": run,
                "words": words_list(words),
                "pass": 0,
                "capture": capture,
            }

        found = {
            "vs0": [witness("gen", self.gen_words, 1)],
            "ps0": [witness("gen", self.gen_words, 2)],
        }
        if second_run:
            first = 1 if second_boot else 0
            for name, capture in (("vs0", first), ("ps0", first + 1)):
                found[name] += [
                    witness("gen2", self.second_words[0], capture),
                    witness("gen2", self.second_words[1], capture),
                ]
        self.closure_stages = [
            {
                "stage": self.shaders[name].stage,
                "container_sha256": self.shas[name],
                "microcode_word_sha256": self.words[name],
                "witnesses": found[name],
            }
            for name in ("vs0", "ps0")
        ]
        held = [("gen", 0)] + ([("gen2", 0)] if second_run and second_boot else [])
        if run_mode:
            held.append(("rm", 0))
        self.closure_run_phase = [
            {
                "stage": self.shaders[name].stage,
                "container_sha256": self.shas[name],
                "microcode_word_sha256": self.words[name],
                "captures": [
                    {
                        "run": "rm",
                        "capture": capture,
                        "entry_function": "8257EE38",
                        "caller": "0x8254B608",
                    }
                ],
                "runs": ["rm"],
                "witnessed": True,
            }
            for name, capture in (("vs1", 1), ("ps0", 2))
            if run_mode
        ]
        self.closure_boot = [
            {
                "stage": "ps",
                "container_sha256": self.shas[boot_name],
                "microcode_word_sha256": self.words[boot_name],
                "captures": [
                    {
                        "run": run,
                        "capture": capture,
                        "family": "error_shader",
                        "entry_function": "8257EE38",
                    }
                    for run, capture in held
                ],
                "runs": [run for run, _ in held],
                "witnessed": len(held) == len(records),
            }
        ]
        self.descriptors = self.root / "descriptors.json"
        self.descriptors.write_bytes(b'{"schema": 1, "descriptors": []}')
        self.inventory = self.root / "inventory.json"
        self.inventory.write_bytes(b'{"schema": 1, "members": []}')
        self.closure = self.write_closure("closure.json")
        self.counter = 0

    def closure_doc(self, **override):
        doc = {
            "schema": "generated-closure.v3",
            "complete": True,
            "gates": {
                "positive": True,
                "pairing": True,
                "negative": True,
                "closure": True,
            },
            "corpus_sha256": "0" * 64,
            "base_sources_sha256": base_sources_sha256(self.corpus),
            "descriptors_sha256": sha(self.descriptors.read_bytes()),
            "inventory_sha256": sha(self.inventory.read_bytes()),
            "runs": self.closure_runs,
            "diagnostic_runs": [],
            "stages": self.closure_stages,
            "boot": self.closure_boot,
            "boot_rejected": [],
            "run_phase": self.closure_run_phase,
            "run_phase_rejected": [],
        }
        doc.update(override)
        return doc

    def write_closure(self, name, **override):
        path = self.root / name
        path.write_text(json.dumps(self.closure_doc(**override)), encoding="ascii")
        return path

    @staticmethod
    def pair(vertex, pixel):
        return {"vertex": vertex, "pixel": pixel, "catalog": "synthetic", "entry": "e"}

    def write_proofs(self, name, entries, corpus=None, **override):
        """A vertex-proofs.v1 file for `corpus`, with the vertex stages it examined."""
        doc = {
            "schema": "vertex-proofs.v1",
            "corpus_sha256": sha(json.dumps(corpus or self.corpus).encode("ascii")),
            "vertex_stages": sorted(
                s["identity"]
                for s in (corpus or self.corpus)["stages"]
                if s["stage"] == "vs"
            ),
        }
        doc.update(override)
        lines = [f"{key} = {json.dumps(value)}" for key, value in doc.items()]
        for entry in entries:
            lines += ["", "[[proofs]]"]
            lines += [f"{key} = {json.dumps(value)}" for key, value in entry.items()]
        path = self.root / name
        path.write_text("\n".join(lines) + "\n", encoding="ascii")
        return str(path)

    def run(self, toolchain=None, corpus=None, families=None, **extra):
        self.counter += 1
        base = self.root / f"run{self.counter}"
        base.mkdir()
        corpus_path = base / "corpus.json"
        corpus_path.write_text(
            json.dumps(corpus or self.corpus), encoding="ascii", newline="\n"
        )
        families_path = base / "families.json"
        families_path.write_text(
            json.dumps(families or self.families), encoding="ascii", newline="\n"
        )
        closure = extra["closure"] if "closure" in extra else str(self.closure)
        runs = extra.get("generated_run", self.run_specs)
        args = SimpleNamespace(
            corpus=str(corpus_path),
            output=str(base / "out"),
            families=str(families_path),
            fxobj_dir=str(self.fx),
            image=str(self.root / "image.bin"),
            fpk=[],
            dispositions=extra.get("dispositions"),
            closure=closure,
            descriptors=extra.get("descriptors", str(self.descriptors)),
            inventory=extra.get("inventory", str(self.inventory)),
            generated_run=runs,
            vertex_proofs=extra.get("vertex_proofs"),
            jobs=extra.get("jobs", 2),
            output_format=extra.get("output_format", "dxil"),
        )
        report, passed = ASSEMBLE.Assembly(
            args, toolchain or FakeToolchain(self.textures)
        ).run()
        return Path(args.output), report, passed


def tree(root):
    return {
        path.relative_to(root).as_posix(): path.read_bytes()
        for path in sorted(root.rglob("*"))
        if path.is_file()
    }


def failures(report, cause):
    return [
        item
        for group in report["blockers"].values()
        for items in group.values()
        for item in items
        if item["cause"] == cause
    ]


def independent_pack_digest(root, stage_ids, family_names):
    """The C++ fixture's expectedPackDigest, read back from the files."""
    files = ["pack.toml"] + [f"stages/{i}/stage.toml" for i in stage_ids]
    files += [f"{name}/family.toml" for name in family_names]
    manifest = ""
    for name in files:
        stored = "pack.candidate.toml" if name == "pack.toml" else name
        manifest += f"{name} {sha((root / stored).read_bytes())}\n"
    return sha(manifest.encode("ascii"))


def admit(out):
    """Writes the admission result the C++ check would write for a candidate."""
    candidate = out / "candidate"
    identity = tomllib.loads(
        (candidate / "identity.candidate.toml").read_text(encoding="ascii")
    )
    lines = ['result = "passed"'] + [f'{k} = "{v}"' for k, v in identity.items()]
    (candidate / ASSEMBLE.RESULT_NAME).write_text("\n".join(lines) + "\n")
    return candidate


class AssembleTests(unittest.TestCase):
    def setUp(self):
        self.work = Workspace(self)

    def passing(self):
        out, report, passed = self.work.run()
        self.assertTrue(passed, report["blockers"])
        return out, report

    def test_passing_run_writes_a_candidate_and_publishes_nothing(self):
        out, report = self.passing()
        candidate = out / "candidate"
        self.assertFalse((candidate / "pack.toml").exists())
        self.assertFalse((out / "receipt.json").exists())
        self.assertTrue((candidate / "pack.candidate.toml").is_file())
        identity = tomllib.loads(
            (candidate / "identity.candidate.toml").read_text(encoding="ascii")
        )
        self.assertEqual(identity["adapter_sha256"], "a" * 64)
        self.assertEqual(identity["compiler"], "fake-dxc")
        self.assertEqual(
            identity["corpus_sha256"],
            sha((out.parent / "corpus.json").read_bytes()),
        )
        pack = tomllib.loads(
            (candidate / "pack.candidate.toml").read_text(encoding="ascii")
        )
        self.assertEqual(pack["families"], sorted(ASSEMBLE.FAMILY_NAMES))
        self.assertEqual(pack["stages"], sorted(self.work.ids.values()))
        self.assertEqual(report["counts"]["written"], 4)
        self.assertEqual(
            list(report["blockers"]),
            list(ASSEMBLE.CAUSES),
        )
        self.assertIn(
            "re-derives every closure witness", report["closure_completeness"]
        )
        stage = tomllib.loads(
            (candidate / "stages" / self.work.ids["vs0"] / "stage.toml").read_text(
                encoding="ascii"
            )
        )
        self.assertEqual(stage["word_sha256"], self.work.words["vs0"])
        self.assertIn("reconstruction", stage)
        for variant in stage["variants"]:
            self.assertTrue(
                (candidate / "objects" / f"{variant['dxil']}.dxil").is_file()
            )
        self.assertTrue(
            (candidate / "objects" / f"{stage['code_sha256']}.ucode.be.bin").is_file()
        )

    def admitted(self, out, **override):
        """Writes the admission result the C++ check would write for a candidate."""
        candidate = out / "candidate"
        identity = tomllib.loads(
            (candidate / "identity.candidate.toml").read_text(encoding="ascii")
        )
        identity.update(override)
        lines = ['result = "passed"'] + [f'{k} = "{v}"' for k, v in identity.items()]
        (candidate / ASSEMBLE.RESULT_NAME).write_text("\n".join(lines) + "\n")
        return candidate

    def test_promotion_needs_a_current_admission_result(self):
        out, report = self.passing()
        candidate = out / "candidate"
        with self.assertRaisesRegex(ValueError, "no admission result"):
            ASSEMBLE.promote(candidate)
        self.admitted(out, pack_digest="0" * 64)
        with self.assertRaisesRegex(ValueError, "stale"):
            ASSEMBLE.promote(candidate)
        self.admitted(out, compiler="another-compiler")
        with self.assertRaisesRegex(ValueError, "differs in compiler"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())
        self.admitted(out)
        ASSEMBLE.promote(candidate)
        receipt = json.loads((out / "receipt.json").read_text(encoding="ascii"))
        self.assertEqual(receipt["pack_digest"], report["candidate_pack_digest"])
        self.assertEqual(
            (candidate / "pack.toml").read_bytes(),
            (candidate / "pack.candidate.toml").read_bytes(),
        )
        with self.assertRaisesRegex(ValueError, "already published"):
            ASSEMBLE.promote(candidate)

    def test_promotion_refuses_a_stage_manifest_changed_after_admission(self):
        out, _ = self.passing()
        candidate = self.admitted(out)
        stage = candidate / "stages" / self.work.ids["vs0"] / "stage.toml"
        stage.write_text(stage.read_text(encoding="ascii") + "\n# edited\n")
        with self.assertRaisesRegex(ValueError, "stale"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())
        self.assertFalse((out / "receipt.json").exists())

    def test_promotion_refuses_a_line_ending_change_after_admission(self):
        out, _ = self.passing()
        candidate = self.admitted(out)
        stage = candidate / "stages" / self.work.ids["vs0"] / "stage.toml"
        stage.write_bytes(stage.read_bytes().replace(b"\n", b"\r\n"))
        with self.assertRaisesRegex(ValueError, "stale"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())

    def test_promotion_refuses_a_failed_assembly(self):
        out, _, passed = self.work.run(closure=None)
        self.assertFalse(passed)
        candidate = self.admitted(out)
        with self.assertRaisesRegex(ValueError, "gates did not pass"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())

    def test_promotion_parses_its_report_without_repeated_keys(self):
        out, _ = self.passing()
        candidate = self.admitted(out)
        path = out / "report.json"
        text = path.read_text(encoding="ascii")
        path.write_text(
            text.replace("{", '{"assembler_gates_passed": false, ', 1),
            encoding="ascii",
        )
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())
        self.assertFalse((out / "receipt.json").exists())

    def test_promotion_refuses_a_repeated_key_in_the_admission_result(self):
        out, _ = self.passing()
        candidate = self.admitted(out)
        path = candidate / ASSEMBLE.RESULT_NAME
        path.write_text('result = "failed"\n' + path.read_text(), encoding="ascii")
        with self.assertRaises(ValueError):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())

    def test_a_recursion_error_is_an_input_error_in_both_modes(self):
        errors = io.StringIO()
        with (
            contextlib.redirect_stderr(errors),
            unittest.mock.patch.object(ASSEMBLE, "promote", side_effect=RecursionError),
        ):
            self.assertEqual(ASSEMBLE.main(["--promote", "somewhere"]), 2)
        self.assertIn("error:", errors.getvalue())
        argv = ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
        errors = io.StringIO()
        with (
            contextlib.redirect_stderr(errors),
            unittest.mock.patch.object(ASSEMBLE, "Toolchain"),
            unittest.mock.patch.object(
                ASSEMBLE, "Assembly", side_effect=RecursionError
            ),
        ):
            self.assertEqual(ASSEMBLE.main(argv), 2)
        self.assertIn("error:", errors.getvalue())

    def test_promote_mode_needs_no_assembly_arguments(self):
        args = ASSEMBLE.parse_args(["--promote", "somewhere"])
        self.assertEqual(args.promote, "somewhere")
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            ASSEMBLE.parse_args([])

    def test_candidate_identity_is_written_when_gates_fail(self):
        out, report, passed = self.work.run(closure=None)
        self.assertFalse(passed)
        candidate = out / "candidate"
        self.assertFalse((candidate / "pack.toml").exists())
        self.assertFalse((out / "receipt.json").exists())
        identity = tomllib.loads(
            (candidate / "identity.candidate.toml").read_text(encoding="ascii")
        )
        self.assertEqual(identity["pack_digest"], report["candidate_pack_digest"])

    def test_pack_digest_matches_the_loader_formula(self):
        out, report = self.passing()
        candidate = out / "candidate"
        names = sorted(ASSEMBLE.FAMILY_NAMES)
        self.assertEqual(
            report["candidate_pack_digest"],
            independent_pack_digest(candidate, sorted(self.work.ids.values()), names),
        )
        identity = tomllib.loads(
            (candidate / "identity.candidate.toml").read_text(encoding="ascii")
        )
        self.assertEqual(identity["pack_digest"], report["candidate_pack_digest"])
        # The digest covers each manifest's path and bytes, in index order.
        self.assertEqual(
            ASSEMBLE.pack_digest(
                "p", [("stages/a/stage.toml", "s")], [("x/family.toml", "f")]
            ),
            sha(
                f"pack.toml {sha(b'p')}\nstages/a/stage.toml {sha(b's')}\n"
                f"x/family.toml {sha(b'f')}\n".encode("ascii")
            ),
        )

    def test_output_is_deterministic_across_roots_and_input_order(self):
        first, report, _ = self.work.run()
        families = copy.deepcopy(self.work.families)
        families["families"].reverse()
        for family in families["families"]:
            family.get("pairs", []).reverse()
        second, other, _ = self.work.run(families=families, jobs=1)
        self.assertEqual(tree(first / "candidate"), tree(second / "candidate"))
        self.assertEqual(
            report["candidate_pack_digest"], other["candidate_pack_digest"]
        )
        self.assertNotIn(
            str(first), (first / "candidate" / "pack.candidate.toml").read_text()
        )

    def test_missing_artifact_withholds_publication(self):
        toolchain = FakeToolchain(
            self.work.textures, fail_compile={self.work.shas["ps0"]}
        )
        out, report, passed = self.work.run(toolchain)
        self.assertFalse(passed)
        self.assertFalse((out / "candidate" / "pack.toml").exists())
        self.assertFalse((out / "receipt.json").exists())
        broken = failures(report, "translation")
        self.assertTrue(broken)
        self.assertEqual({item["stage"] for item in broken}, {self.work.ids["ps0"]})
        self.assertEqual(broken[0]["reason"], "synthetic compile error")
        self.assertFalse((out / "candidate" / "stages" / self.work.ids["ps0"]).exists())
        self.assertTrue((out / "report.json").is_file())

    def test_compiler_without_a_usable_artifact_is_a_stage_failure(self):
        for mode, reason in (
            ("none", "artifact_missing"),
            ("empty", "artifact_empty"),
            ("big", "artifact_oversized"),
        ):
            toolchain = FakeToolchain(
                self.work.textures, bad_artifact={self.work.shas["ps1"]: mode}
            )
            out, report, passed = self.work.run(toolchain)
            self.assertFalse(passed)
            self.assertTrue((out / "report.json").is_file())
            broken = failures(report, "translation")
            self.assertEqual({item["reason"] for item in broken}, {reason})
            self.assertEqual({item["stage"] for item in broken}, {self.work.ids["ps1"]})
            self.assertFalse((out / "candidate" / "pack.toml").exists())

    def test_real_toolchain_checks_the_adapter_and_compiler_outputs(self):
        toolchain = object.__new__(ASSEMBLE.Toolchain)
        toolchain.adapter = toolchain.header = Path("unused")
        toolchain.tools = {}
        folder = self.work.root / "tools"
        folder.mkdir()
        hlsl, metadata = folder / "s.hlsl", folder / "m.json"
        with unittest.mock.patch.object(ASSEMBLE, "run_tool"):
            with self.assertRaises(ASSEMBLE.Failed) as caught:
                toolchain.translate(folder / "c.bin", hlsl, metadata, folder / "log")
        self.assertEqual(caught.exception.reason, "adapter_output_missing")
        artifact = folder / "a.dxil"
        for write, reason in (
            (None, "artifact_missing"),
            (b"", "artifact_empty"),
            (bytes(ASSEMBLE.OBJECT_BOUND + 1), "artifact_oversized"),
        ):

            def compiler(tools, stage, source, target, fmt, prefix, write=write):
                if write is not None:
                    target.write_bytes(write)

            with unittest.mock.patch.object(
                ASSEMBLE.BUILD, "compile_artifact", compiler
            ):
                with self.assertRaises(ASSEMBLE.Failed) as caught:
                    toolchain.compile("ps", folder / "s.hlsl", artifact, "p")
            self.assertEqual(caught.exception.reason, reason)

    def test_translation_failure_keeps_stage_id_and_reason(self):
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs1"]}
        )
        out, report, passed = self.work.run(toolchain)
        self.assertFalse(passed)
        [item] = failures(report, "translation")
        self.assertEqual(item["stage"], self.work.ids["vs1"])
        self.assertEqual(item["reason"], "unsupported 1D texture fetch")
        self.assertEqual(report["counts"]["written"], 3)
        self.assertEqual(report["counts"]["translated"], 3)

    def test_unresolved_and_miskinded_family_references_block(self):
        families = copy.deepcopy(self.work.families)
        panel = next(f for f in families["families"] if f["name"] == "panel")
        panel["pairs"] = [
            self.work.pair(self.work.words["vs0"], "0" * 64),
            self.work.pair(self.work.words["ps0"], self.work.words["ps1"]),
            self.work.pair(self.work.words["vs1"], self.work.words["vs0"]),
        ]
        out, report, passed = self.work.run(families=families)
        self.assertFalse(passed)
        self.assertFalse((out / "candidate" / "pack.toml").exists())
        [absent] = failures(report, "stage_absent")
        self.assertEqual(absent["reason"], "pixel_absent")
        kinded = failures(report, "pair_unproven")
        self.assertEqual(
            [item["reason"] for item in kinded],
            ["vertex_mis_kinded", "pixel_mis_kinded"],
        )
        self.assertEqual(report["blocker_counts"]["stage_absent"], {"panel": 1})
        self.assertEqual(report["blocker_counts"]["pair_unproven"], {"panel": 2})
        self.assertEqual(report["families"]["panel"]["pairs"], 0)

    def test_harvest_only_digest_stays_unresolved(self):
        digest = sha(b"harvested words with no corpus stage")
        corpus = copy.deepcopy(self.work.corpus)
        corpus["coverage"].append(
            {
                "stage": "ps",
                "status": "unresolved",
                "reason": "no_candidate",
                "pack_word_sha256": digest,
                "locators": ["native-label-shaders-x/p/ps.ucode.be.bin"],
            }
        )
        families = copy.deepcopy(self.work.families)
        label = next(f for f in families["families"] if f["name"] == "label")
        label["pairs"] = [self.work.pair(self.work.words["vs0"], digest)]
        out, report, passed = self.work.run(corpus=corpus, families=families)
        self.assertFalse(passed)
        [item] = failures(report, "pair_unproven")
        self.assertEqual(item["reason"], "pixel_identity_unproven")
        self.assertEqual(item["pixel"], digest)
        self.assertEqual(item["endpoints"][0]["candidates"], 0)
        self.assertEqual(report["families"]["label"]["pairs"], 0)
        self.assertFalse((out / "candidate" / "label").exists())

    def test_candidate_vertex_mapping_is_not_an_identity(self):
        guessed = sha(b"a patched vertex word digest")
        corpus = copy.deepcopy(self.work.corpus)
        corpus["coverage"].append(
            {
                "stage": "vs",
                "status": "vertex_difference_only",
                "pack_word_sha256": guessed,
                "candidate_identities": [self.work.ids["vs1"]],
                "candidate_count": 98,
                "locators": ["native-leader-shaders-x/p/vs.ucode.be.bin"],
            }
        )
        families = copy.deepcopy(self.work.families)
        leader = next(f for f in families["families"] if f["name"] == "leader")
        leader["pairs"] = [self.work.pair(guessed, self.work.words["ps0"])]
        out, report, passed = self.work.run(corpus=corpus, families=families)
        self.assertFalse(passed)
        [item] = failures(report, "pair_unproven")
        self.assertEqual(item["reason"], "vertex_identity_unproven")
        self.assertEqual(item["endpoints"][0]["candidates"], 98)
        self.assertEqual(report["families"]["leader"]["blocked_pairs"], 1)
        self.assertFalse((out / "candidate" / "leader").exists())

    def proof_run(self, entry=None, status="proven", **kwargs):
        """A leader pair whose vertex digest only a proof can name."""
        patched = sha(b"a patched vertex word digest")
        corpus = copy.deepcopy(self.work.corpus)
        corpus["coverage"].append(
            {
                "stage": "vs",
                "status": "vertex_difference_only",
                "pack_word_sha256": patched,
                "candidate_identities": [self.work.ids["vs1"]],
                "candidate_count": 3,
                "locators": ["native-leader-shaders-x/p/vs.ucode.be.bin"],
            }
        )
        families = copy.deepcopy(self.work.families)
        leader = next(f for f in families["families"] if f["name"] == "leader")
        leader["pairs"] = [self.work.pair(patched, self.work.words["ps0"])]
        record = {
            "catalog": "synthetic",
            "entry": "e",
            "catalog_vertex_sha256": patched,
            "catalog_pixel_sha256": self.work.words["ps0"],
            "status": status,
        }
        if status == "proven":
            record.update(stage=self.work.ids["vs1"], match="Reconstructed")
        else:
            record.update(
                reason="no_resolving_candidate", detail="no_corpus_candidate=2"
            )
        record.update(entry or {})
        proofs = self.work.write_proofs(
            f"proofs-{self.work.counter}.toml", [record], corpus=corpus, **kwargs
        )
        return self.work.run(corpus=corpus, families=families, vertex_proofs=proofs)

    def test_vertex_proof_resolves_a_non_exact_vertex(self):
        out, report, passed = self.proof_run()
        self.assertTrue(passed, report["blockers"])
        self.assertEqual(report["families"]["leader"]["pairs"], 1)
        family = tomllib.loads(
            (out / "candidate" / "leader" / "family.toml").read_text(encoding="ascii")
        )
        self.assertEqual(
            family["pairs"],
            [{"vertex": self.work.ids["vs1"], "pixel": self.work.ids["ps0"]}],
        )
        proofs = next(out.parent.parent.glob("proofs-*.toml"))
        self.assertEqual(
            report["inputs"]["vertex_proofs_sha256"], sha(proofs.read_bytes())
        )

    def test_vertex_proof_refusals_keep_the_pair_blocked(self):
        for status, reason in (
            ("unresolved", "no_resolving_candidate"),
            ("ambiguous", "ambiguous_candidates"),
            ("missing_input", "missing_input"),
        ):
            with self.subTest(status):
                out, report, passed = self.proof_run(
                    {"reason": reason, "candidates": ["a" * 64, "b" * 64]}, status
                )
                self.assertFalse(passed)
                [item] = failures(report, "pair_unproven")
                [why] = item["endpoints"]
                self.assertEqual(why["reason"], f"vertex_{reason}")
                self.assertEqual(why["detail"], "no_corpus_candidate=2")
                self.assertEqual(why["candidates"], 2)
                self.assertFalse((out / "candidate" / "leader").exists())

    def test_vertex_proof_needs_its_corpus_and_schema(self):
        for override in ({"schema": "vertex-proofs.v0"}, {"corpus_sha256": "0" * 64}):
            with self.subTest(override):
                with self.assertRaises(ValueError):
                    self.proof_run(**override)

    def test_vertex_proof_entry_must_fit_the_pair_and_the_assembly(self):
        for reason, entry, kwargs, cause in (
            (
                "vertex_proof_mismatch",
                {"catalog_vertex_sha256": "1" * 64},
                {},
                "pair_unproven",
            ),
            ("vertex_absent", {"stage": self.work.ids["ps0"]}, {}, "stage_absent"),
            ("vertex_absent", {"stage": "2" * 64}, {}, "stage_absent"),
            (
                "vertex_proof_mismatch",
                {"catalog_pixel_sha256": "1" * 64},
                {},
                "pair_unproven",
            ),
            (
                "vertex_proof_stale",
                None,
                {"vertex_stages": [self.work.ids["vs0"]]},
                "pair_unproven",
            ),
        ):
            with self.subTest(reason, entry=entry):
                _, report, passed = self.proof_run(entry, **kwargs)
                self.assertFalse(passed)
                [item] = failures(report, cause)
                self.assertEqual(item["endpoints"][0]["reason"], reason)

    def test_vertex_proof_of_a_failed_stage_is_counted_with_the_stage(self):
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs1"]}
        )
        patched = sha(b"a patched vertex word digest")
        corpus = copy.deepcopy(self.work.corpus)
        families = copy.deepcopy(self.work.families)
        leader = next(f for f in families["families"] if f["name"] == "leader")
        leader["pairs"] = [self.work.pair(patched, self.work.words["ps0"])]
        proofs = self.work.write_proofs(
            "failed-stage.toml",
            [
                {
                    "catalog": "synthetic",
                    "entry": "e",
                    "catalog_vertex_sha256": patched,
                    "catalog_pixel_sha256": self.work.words["ps0"],
                    "status": "proven",
                    "stage": self.work.ids["vs1"],
                    "match": "Reconstructed",
                }
            ],
        )
        _, report, passed = self.work.run(
            toolchain, corpus=corpus, families=families, vertex_proofs=proofs
        )
        self.assertFalse(passed)
        self.assertEqual(failures(report, "pair_unproven"), [])
        self.assertEqual(report["families"]["leader"]["dropped_for_stage_failure"], 1)

    def test_vertex_proof_examines_every_corpus_vertex_stage(self):
        # A vertex stage that failed translation is still a corpus stage the proof must have examined.
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs0"]}
        )
        patched = sha(b"a patched vertex word digest")
        corpus = copy.deepcopy(self.work.corpus)
        families = copy.deepcopy(self.work.families)
        leader = next(f for f in families["families"] if f["name"] == "leader")
        leader["pairs"] = [self.work.pair(patched, self.work.words["ps0"])]
        entry = {
            "catalog": "synthetic",
            "entry": "e",
            "catalog_vertex_sha256": patched,
            "catalog_pixel_sha256": self.work.words["ps0"],
            "status": "proven",
            "stage": self.work.ids["vs1"],
            "match": "Reconstructed",
        }
        for examined, reason in (
            ([self.work.ids["vs1"]], "vertex_proof_stale"),
            ([self.work.ids["vs0"], self.work.ids["vs1"]], None),
        ):
            with self.subTest(examined=len(examined)):
                proofs = self.work.write_proofs(
                    "every.toml", [entry], vertex_stages=examined
                )
                _, report, _ = self.work.run(
                    toolchain, corpus=corpus, families=families, vertex_proofs=proofs
                )
                stale = [
                    why
                    for item in failures(report, "pair_unproven")
                    for why in item["endpoints"]
                    if why["reason"] == "vertex_proof_stale"
                ]
                self.assertEqual(bool(stale), reason is not None)

    def test_vertex_stages_list_every_corpus_vertex_stage(self):
        # A stage the translator refuses is still read from its verified container.
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs0"]}
        )
        out, report, _ = self.work.run(toolchain)
        path = out / "vertex-stages.json"
        document = json.loads(path.read_text(encoding="ascii"))
        self.assertEqual(document["missing"], [])
        self.assertEqual(document["corpus_sha256"], report["inputs"]["corpus_sha256"])
        self.assertEqual(
            [item["id"] for item in document["stages"]],
            sorted([self.work.ids["vs0"], self.work.ids["vs1"]]),
        )
        entry = next(i for i in document["stages"] if i["id"] == self.work.ids["vs0"])
        self.assertEqual(entry["word_sha256"], self.work.words["vs0"])
        self.assertEqual(len(bytes.fromhex(entry["code"])) % 12, 0)
        self.assertEqual(len(entry["header"]), 9)
        self.assertEqual(
            report["inputs"]["vertex_stages_sha256"], sha(path.read_bytes())
        )

    def exact_proof(self, stage):
        return {
            "catalog": "synthetic",
            "entry": "e",
            "catalog_vertex_sha256": self.work.words["vs0"],
            "catalog_pixel_sha256": self.work.words["ps0"],
            "status": "proven",
            "stage": self.work.ids[stage],
            "match": "Reconstructed",
        }

    def test_exact_coverage_resolves_with_no_proof_or_an_agreeing_one(self):
        agreeing = self.work.write_proofs("exact.toml", [self.exact_proof("vs0")])
        for name, proofs in (("none", None), ("agreeing", agreeing)):
            with self.subTest(name):
                out, report, passed = self.work.run(vertex_proofs=proofs)
                self.assertTrue(passed, report["blockers"])
                family = tomllib.loads(
                    (out / "candidate" / "leader" / "family.toml").read_text(
                        encoding="ascii"
                    )
                )
                self.assertEqual(
                    family["pairs"],
                    [{"vertex": self.work.ids["vs0"], "pixel": self.work.ids["ps0"]}],
                )

    def test_a_proven_entry_naming_another_stage_than_an_exact_row_loses_the_pair(
        self,
    ):
        proofs = self.work.write_proofs("conflict.toml", [self.exact_proof("vs1")])
        out, report, passed = self.work.run(vertex_proofs=proofs)
        self.assertFalse(passed)
        lost = failures(report, "pair_unproven")
        self.assertIn("leader", {i.get("family") for i in lost})
        self.assertEqual({i["reason"] for i in lost}, {"vertex_proof_conflict"})
        self.assertEqual(report["families"]["leader"]["blocked_pairs"], 1)
        self.assertFalse((out / "candidate" / "leader").exists())

    def test_vertex_proof_entries_are_validated(self):
        base = {
            "catalog": "synthetic",
            "entry": "e",
            "catalog_vertex_sha256": "1" * 64,
            "catalog_pixel_sha256": "2" * 64,
            "status": "proven",
            "stage": self.work.ids["vs1"],
        }
        for name, entries in (
            ("repeated", [base, base]),
            ("no stage", [{k: v for k, v in base.items() if k != "stage"}]),
            ("bad status", [{**base, "status": "maybe"}]),
            ("no reason", [{**base, "status": "unresolved", "stage": "0" * 64}]),
            ("proven with a reason", [{**base, "reason": "missing_input"}]),
            (
                "refused with a stage",
                [{**base, "status": "ambiguous", "reason": "ambiguous_candidates"}],
            ),
            (
                "no pixel digest",
                [{k: v for k, v in base.items() if k != "catalog_pixel_sha256"}],
            ),
        ):
            with self.subTest(name):
                path = self.work.write_proofs("bad.toml", entries)
                with self.assertRaises(ValueError):
                    self.work.run(vertex_proofs=path)
        args = ASSEMBLE.parse_args(
            ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
            + ["--vertex-proofs", "p"]
        )
        self.assertEqual(args.vertex_proofs, "p")

    def test_pairs_are_counted_once(self):
        corpus = copy.deepcopy(self.work.corpus)
        corpus["coverage"] = [
            row
            for row in corpus["coverage"]
            if row["pack_word_sha256"] not in (self.work.words["vs0"],)
        ]
        corpus["coverage"].append(
            {
                "stage": "vs",
                "status": "other_difference",
                "pack_word_sha256": self.work.words["vs0"],
                "locators": ["native-panel-shaders-x/p/vs.ucode.be.bin"],
            }
        )
        out, report, passed = self.work.run(corpus=corpus)
        self.assertFalse(passed)
        unproven = failures(report, "pair_unproven")
        self.assertEqual(len(unproven), len(ASSEMBLE.CLOSED_FAMILIES))
        self.assertEqual(len(report["blockers"]["pair_unproven"]), 7)
        # A pair whose stage failed translation is counted by that stage alone.
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs0"]}
        )
        out, report, passed = self.work.run(toolchain)
        self.assertFalse(passed)
        self.assertEqual(len(failures(report, "translation")), 1)
        self.assertEqual(failures(report, "pair_unproven"), [])
        self.assertEqual(report["families"]["panel"]["dropped_for_stage_failure"], 1)
        self.assertEqual(report["families"]["panel"]["blocked_pairs"], 0)
        self.assertEqual(report["counts"]["failures"], 1)

    def test_non_exact_coverage_is_report_evidence_only(self):
        corpus = copy.deepcopy(self.work.corpus)
        corpus["summary"]["coverage_complete"] = False
        corpus["coverage"].append(
            {
                "stage": "ps",
                "status": "unresolved",
                "reason": "no_candidate",
                "locators": ["native-scene-shaders-x/p/ps.ucode.be.bin"],
                "pack_word_sha256": "4c914e0b" + "0" * 56,
            }
        )
        out, report, passed = self.work.run(corpus=corpus)
        self.assertTrue(passed, report["blockers"])
        evidence = report["coverage_evidence"]
        self.assertEqual(evidence["by_family"]["scene"], {"ps:unresolved": 1})
        self.assertEqual(list(evidence["gap_rows"]), ["Mode 2 skin pair PS"])
        self.assertTrue((out / "candidate" / "pack.candidate.toml").is_file())

    def test_panel_adapter_locators_count_under_the_panel_family(self):
        corpus = copy.deepcopy(self.work.corpus)
        corpus["summary"]["coverage_complete"] = False
        corpus["coverage"].append(
            {
                "stage": "vs",
                "status": "other_difference",
                "locators": ["native-guest-adapter-x/adapter/vs-patched.be.bin"],
                "pack_word_sha256": "5d" * 32,
            }
        )
        _, report, passed = self.work.run(corpus=corpus)
        self.assertTrue(passed, report["blockers"])
        by_family = report["coverage_evidence"]["by_family"]
        self.assertEqual(by_family["panel"]["vs:other_difference"], 1)
        self.assertNotIn("unknown", by_family)

    def closure_reasons(self, name, work=None, **override):
        work = work or self.work
        path = work.write_closure(name, **override)
        _, report, passed = work.run(closure=str(path))
        self.assertFalse(passed)
        return sorted(i["reason"] for i in failures(report, "closure"))

    def test_closure_input_is_a_gate(self):
        _, report, passed = self.work.run(closure=None)
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(item["reason"], "generated_closure_missing")
        self.assertEqual(report["blocker_counts"]["closure"], {item["reason"]: 1})
        # Summary flags alone never pass the gate.
        self.assertTrue(self.work.corpus["summary"]["coverage_complete"])
        self.assertEqual(
            self.closure_reasons("empty.json", stages=[]),
            ["generated_closure_missing"],
        )

    def test_a_corpus_without_generated_sources_still_needs_a_closure(self):
        corpus = copy.deepcopy(self.work.corpus)
        corpus["sources"] = [s for s in corpus["sources"] if s["kind"] != "generated"]
        for container in corpus["containers"]:
            container["occurrences"] = [
                o
                for o in container["occurrences"]
                if not o["source"].startswith("generated:")
            ]
        _, report, passed = self.work.run(corpus=corpus, closure=None, generated_run=[])
        self.assertFalse(passed)
        self.assertEqual(
            [i["reason"] for i in failures(report, "closure")],
            ["generated_closure_missing"],
        )

    def test_closure_needs_its_schema_and_completeness(self):
        for schema in ("generated-closure.v1", "generated-closure.v2"):
            with self.subTest(schema=schema):
                self.assertEqual(
                    self.closure_reasons("schema.json", schema=schema),
                    ["generated_closure_schema"],
                )
        failed = {**self.work.closure_doc()["gates"], "closure": False}
        self.assertEqual(
            self.closure_reasons("complete.json", complete=False, gates=failed),
            ["generated_closure_incomplete"],
        )
        for value in (False, None, "true", 1):
            with self.subTest(complete=value):
                self.assertEqual(
                    self.closure_reasons("complete.json", complete=value),
                    ["generated_closure_gates", "generated_closure_incomplete"],
                )
        doc = self.work.closure_doc()
        del doc["complete"]
        path = self.work.root / "no-complete.json"
        path.write_text(json.dumps(doc), encoding="ascii")
        _, report, passed = self.work.run(closure=str(path))
        self.assertFalse(passed)
        self.assertEqual(
            [i["reason"] for i in failures(report, "closure")],
            ["generated_closure_gates", "generated_closure_incomplete"],
        )

    def test_closure_gates_must_be_four_true_booleans_that_agree(self):
        gates = self.work.closure_doc()["gates"]
        for name, value in (
            ("a false gate", {**gates, "negative": False}),
            ("a missing gate", {k: v for k, v in gates.items() if k != "pairing"}),
            ("an extra gate", {**gates, "extra": True}),
            ("a string", {**gates, "closure": "true"}),
            ("a number", {**gates, "positive": 1}),
            ("absent", None),
            ("a list", [True, True, True, True]),
        ):
            with self.subTest(name):
                self.assertEqual(
                    self.closure_reasons("gates.json", gates=value),
                    ["generated_closure_gates"],
                )

    def test_closure_must_be_bound_to_the_base_sources_of_the_corpus(self):
        base = sorted(
            (s["id"], s["sha256"])
            for s in self.work.corpus["sources"]
            if s["kind"] != "generated"
        )
        text = "".join(f"{i} {d}\n" for i, d in base)
        expected = hashlib.sha256(text.encode("ascii")).hexdigest()
        self.assertEqual(self.work.closure_doc()["base_sources_sha256"], expected)
        _, report, passed = self.work.run()
        self.assertTrue(passed, report["blockers"])
        self.assertEqual(
            report["inputs"]["closure"],
            {
                "closure_base_corpus_sha256": "0" * 64,
                "closure_base_sources_sha256": expected,
                "corpus_base_sources_sha256": expected,
            },
        )
        for name, override in (
            ("another digest", {"base_sources_sha256": "0" * 64}),
            ("absent", {"base_sources_sha256": None}),
            ("no base corpus digest", {"corpus_sha256": "short"}),
        ):
            with self.subTest(name):
                reasons = self.closure_reasons("base.json", **override)
                self.assertEqual(
                    reasons,
                    ["generated_closure_entry"]
                    if "corpus_sha256" in override
                    else ["generated_closure_base_mismatch"],
                )
        corpus = copy.deepcopy(self.work.corpus)
        shipped = next(s for s in corpus["sources"] if s["kind"] == "fxobj")
        shipped["sha256"] = "9" * 64
        _, report, passed = self.work.run(corpus=corpus)
        self.assertFalse(passed)
        self.assertEqual(
            sorted(i["reason"] for i in failures(report, "closure")),
            ["base_source_digest_mismatch", "generated_closure_base_mismatch"],
        )
        self.assertEqual(
            report["inputs"]["closure"]["closure_base_sources_sha256"], expected
        )
        self.assertNotEqual(
            report["inputs"]["closure"]["corpus_base_sources_sha256"], expected
        )

    def test_a_changed_summary_cannot_pass_on_the_old_closure(self):
        corpus = copy.deepcopy(self.work.corpus)
        record = next(s for s in corpus["sources"] if s["kind"] == "generated")
        summary = self.work.gen_run / "summary.json"
        original = summary.read_bytes()
        summary.write_bytes(original + b" ")
        try:
            record["summary_sha256"] = sha(summary.read_bytes())
            _, report, passed = self.work.run(corpus=corpus)
        finally:
            summary.write_bytes(original)
        self.assertFalse(passed)
        self.assertEqual(
            [i["reason"] for i in failures(report, "closure")],
            ["generated_closure_runs_mismatch"],
        )

    def test_closure_runs_must_be_the_generated_sources_of_the_corpus(self):
        run = self.work.closure_runs[0]
        for name, runs in (
            ("renamed", [{**run, "label": "other"}]),
            ("another manifest", [{**run, "manifest_sha256": "0" * 64}]),
            ("another summary", [{**run, "summary_sha256": "0" * 64}]),
            ("extra run", [run, {**run, "label": "second"}]),
            ("no run", []),
            ("repeated run", [run, run]),
        ):
            with self.subTest(name):
                reasons = self.closure_reasons("runs.json", runs=runs)
                self.assertIn("generated_closure_runs_mismatch", reasons)
        stray = self.closure_reasons(
            "extra-run.json", runs=[run, {**run, "label": "second"}]
        )
        self.assertEqual(stray, ["generated_closure_runs_mismatch"])
        no_summary = {k: v for k, v in run.items() if k != "summary_sha256"}
        for runs in (None, "gen", [{"label": "gen"}], [7], [no_summary]):
            with self.subTest(runs=runs):
                reasons = self.closure_reasons("malformed-runs.json", runs=runs)
                self.assertIn("generated_closure_entry", reasons)

    def test_generation_container_without_a_closure_stage_is_unwitnessed(self):
        stages = [s for s in self.work.closure_stages if s["stage"] != "vs"]
        _, report, passed = self.work.run(
            closure=str(self.work.write_closure("no-vs.json", stages=stages))
        )
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(item["reason"], "generated_closure_unwitnessed_stage")
        self.assertEqual(item["container"], self.work.shas["vs0"])

    def test_closure_stage_the_corpus_lacks_is_refused(self):
        ghost = {**self.work.closure_stages[0], "container_sha256": "f" * 64}
        # vs1 is in the corpus, but only through a shipped source.
        shipped = {**self.work.closure_stages[0]}
        shipped["container_sha256"] = self.work.shas["vs1"]
        for name, extra in (("absent", ghost), ("shipped only", shipped)):
            with self.subTest(name):
                stages = self.work.closure_stages + [extra]
                self.assertEqual(
                    self.closure_reasons("extra-stage.json", stages=stages),
                    ["generated_closure_stage_unknown"],
                )

    def test_boot_container_must_be_witnessed_in_every_run(self):
        [entry] = self.work.closure_boot
        for name, boot, expected in (
            ("no boot list entry", [], ["generated_closure_unwitnessed_boot"]),
            (
                "a flag the run contradicts",
                [{**entry, "witnessed": False}],
                ["generated_closure_boot_witness"],
            ),
            (
                "another container",
                [{**entry, "container_sha256": "e" * 64}],
                [
                    "generated_closure_boot_unknown",
                    "generated_closure_unwitnessed_boot",
                ],
            ),
        ):
            with self.subTest(name):
                self.assertEqual(self.closure_reasons("boot.json", boot=boot), expected)
        self.assertEqual(
            self.closure_reasons("no-boot-key.json", boot=None),
            ["generated_closure_entry", "generated_closure_unwitnessed_boot"],
        )

    def mode_work(self, **options):
        return Workspace(self, omit=("vs1",), run_mode=True, **options)

    def test_a_run_mode_run_publishes_a_stage_only_the_run_phase_holds(self):
        work = self.mode_work()
        record = next(s for s in work.corpus["sources"] if s["name"] == "rm")
        self.assertEqual(record["mode"], "run")
        self.assertEqual(record["captures"]["run"], 2)
        vs1 = [
            o
            for c in work.corpus["containers"]
            if c["sha256"] == work.shas["vs1"]
            for o in c["occurrences"]
        ]
        self.assertEqual(
            [(o["source"], o["phase"]) for o in vs1], [("generated:rm", "run")]
        )
        out, report, passed = work.run()
        self.assertTrue(passed, report["blockers"])
        self.assertEqual(report["counts"]["written"], 4)
        self.assertTrue(
            (out / "candidate" / "stages" / work.ids["vs1"] / "stage.toml").is_file()
        )

    def test_a_run_mode_boot_container_joins_the_boot_list(self):
        work = self.mode_work()
        [entry] = work.closure_boot
        self.assertEqual((entry["runs"], entry["witnessed"]), (["gen", "rm"], True))
        self.assertIn(
            "generated_closure_boot_witness",
            self.closure_reasons(
                "boot.json", work, boot=[{**entry, "runs": ["gen"], "witnessed": False}]
            ),
        )

    def test_run_phase_containers_need_witnessed_closure_entries(self):
        work = self.mode_work()
        first, second = work.closure_run_phase
        for name, entries, expected in (
            (
                "one entry left out",
                [second],
                ["generated_closure_unwitnessed_run"],
            ),
            (
                "no entries",
                [],
                ["generated_closure_unwitnessed_run"] * 2,
            ),
            (
                "a flag the run contradicts",
                [{**first, "witnessed": False}, second],
                ["generated_closure_run_witness"],
            ),
            (
                "a run left out",
                [{**first, "runs": []}, second],
                ["generated_closure_run_witness"],
            ),
            (
                "another capture",
                [
                    {**first, "captures": [{**first["captures"][0], "capture": 2}]},
                    second,
                ],
                ["generated_closure_run_witness"],
            ),
            (
                "another caller",
                [
                    {**first, "captures": [{**first["captures"][0], "caller": "0x1"}]},
                    second,
                ],
                ["generated_closure_run_witness"],
            ),
            (
                "another container",
                [{**first, "container_sha256": "e" * 64}, second],
                [
                    "generated_closure_run_unknown",
                    "generated_closure_unwitnessed_run",
                ],
            ),
            (
                "a repeated entry",
                [first, second, first],
                ["generated_closure_duplicate"],
            ),
        ):
            with self.subTest(name):
                self.assertEqual(
                    self.closure_reasons("run.json", work, run_phase=entries),
                    expected,
                )
        self.assertEqual(
            self.closure_reasons("no-run-key.json", work, run_phase=None),
            [
                "generated_closure_entry",
                "generated_closure_unwitnessed_run",
                "generated_closure_unwitnessed_run",
            ],
        )

    def test_run_phase_rejections_must_be_the_runs(self):
        work = self.mode_work()
        for name, value in (
            ("an invented rejection", [{"run": "rm", "capture": 1}]),
            ("absent", None),
        ):
            with self.subTest(name):
                self.assertEqual(
                    self.closure_reasons(
                        "rejected.json", work, run_phase_rejected=value
                    ),
                    ["generated_closure_entry"],
                )

    def test_a_run_phase_container_left_out_of_the_corpus_is_a_blocker(self):
        work = self.mode_work()
        corpus = self.without(work, "vs1")
        self.assertEqual(
            self.closure_failures(work, corpus),
            [
                "generated_corpus_lacks_run",
                "generated_occurrence_missing",
                "generated_stage_unreferenced",
            ],
        )

    def test_a_corpus_container_no_run_phase_capture_holds_is_a_blocker(self):
        work = self.mode_work()
        corpus = copy.deepcopy(work.corpus)
        for container in corpus["containers"]:
            if container["sha256"] == work.shas["ps1"]:
                container["occurrences"].append(
                    {
                        "source": "generated:rm",
                        "capture_index": 0,
                        "phase": "run",
                        "stage": "ps",
                        "entry_function": "8257EE38",
                        "caller": "0x8254B608",
                    }
                )
        self.assertEqual(
            self.closure_failures(work, corpus),
            [
                "generated_corpus_extra_run",
                "generated_occurrence_mismatch",
                "generated_source_unverified",
            ],
        )

    def test_a_run_mode_run_is_re_read_and_verified(self):
        work = self.mode_work()
        capture = work.mode_run / "capture" / "0001-run-vs.container.bin"
        original = capture.read_bytes()
        capture.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        _, report, passed = work.run()
        capture.write_bytes(original)
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(item["reason"], "generated_source_unverified")
        self.assertIn("container SHA-256 differs", item["detail"])
        summary = work.mode_run / "summary.json"
        text = summary.read_text(encoding="ascii")
        summary.write_text(text.replace('"completed"', '"failed"'), encoding="ascii")
        _, report, passed = work.run()
        summary.write_text(text, encoding="ascii")
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertIn("the run is not clean (result=failed)", item["detail"])
        _, report, passed = work.run()
        self.assertTrue(passed, report["blockers"])

    def test_a_run_mode_run_without_its_folder_is_a_blocker(self):
        work = self.mode_work()
        _, report, passed = work.run(generated_run=work.run_specs[:1])
        self.assertFalse(passed)
        self.assertIn(
            ("generated_run_missing", "generated:rm"),
            [(i["reason"], i["source"]) for i in failures(report, "closure")],
        )

    def test_closure_witnesses_must_resolve_to_corpus_captures(self):
        good = self.work.closure_stages[0]["witnesses"][0]
        for name, witnesses in (
            ("other capture", [{**good, "capture": 2}]),
            ("other words", [{**good, "words": words_list((9, 0, 0, 0))}]),
            ("other pass", [{**good, "pass": 1}]),
            ("short words", [{**good, "words": good["words"][:3]}]),
            ("a mixed list", [good, {**good, "capture": 2}]),
            ("capture out of range", [{**good, "capture": 99}]),
            ("run not in the closure", [{**good, "run": "other"}]),
            ("boolean capture", [{**good, "capture": True}]),
            ("not an object", ["gen#1"]),
            ("empty", []),
            ("not a list", None),
        ):
            with self.subTest(name):
                stages = copy.deepcopy(self.work.closure_stages)
                stages[0]["witnesses"] = witnesses
                self.assertEqual(
                    self.closure_reasons("witness.json", stages=stages),
                    ["generated_closure_witness"],
                )

    def test_malformed_closure_entries_are_refused(self):
        first = self.work.closure_stages[0]
        for name, entry in (
            ("not an object", "vs"),
            ("no digest", {k: v for k, v in first.items() if k != "container_sha256"}),
            ("short digest", {**first, "container_sha256": "ab"}),
            ("unknown stage", {**first, "stage": "gs"}),
        ):
            with self.subTest(name):
                stages = [entry, *self.work.closure_stages[1:]]
                reasons = self.closure_reasons("entry.json", stages=stages)
                self.assertIn("generated_closure_entry", reasons)
        wrong_kind = [{**first, "stage": "ps"}, *self.work.closure_stages[1:]]
        self.assertEqual(
            self.closure_reasons("kind.json", stages=wrong_kind),
            ["generated_closure_entry"],
        )
        repeated = self.work.closure_stages + self.work.closure_stages[:1]
        self.assertEqual(
            self.closure_reasons("repeat.json", stages=repeated),
            ["generated_closure_duplicate"],
        )
        boot = self.work.closure_boot * 2
        self.assertEqual(
            self.closure_reasons("repeat-boot.json", boot=boot),
            ["generated_closure_duplicate"],
        )

    def test_generated_sources_are_re_read_and_verified(self):
        _, report, passed = self.work.run(generated_run=[])
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(item["reason"], "generated_run_missing")
        self.assertEqual(item["source"], "generated:gen")
        folder = self.work.gen_run
        capture = folder / "capture" / "0001-generation-vs.container.bin"
        original = capture.read_bytes()
        capture.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        _, report, passed = self.work.run()
        capture.write_bytes(original)
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertIn("container SHA-256 differs", item["detail"])
        manifest = folder / "capture-manifest.json"
        text = manifest.read_text(encoding="ascii")
        manifest.write_text(text + " ", encoding="ascii")
        _, report, passed = self.work.run()
        manifest.write_text(text, encoding="ascii")
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertIn("source_digest_mismatch", item["detail"])
        _, report, passed = self.work.run()
        self.assertTrue(passed, report["blockers"])

    def test_every_generated_source_needs_its_run_even_without_occurrences(self):
        corpus = copy.deepcopy(self.work.corpus)
        for container in corpus["containers"]:
            container["occurrences"] = [
                o
                for o in container["occurrences"]
                if not o["source"].startswith("generated:")
            ]
        reasons = {
            i["reason"]
            for i in failures(
                self.work.run(corpus=corpus, generated_run=[])[1], "closure"
            )
        }
        self.assertIn("generated_run_missing", reasons)
        manifest = self.work.gen_run / "capture-manifest.json"
        text = manifest.read_text(encoding="ascii")
        manifest.write_text(text + " ", encoding="ascii")
        try:
            _, report, _ = self.work.run(corpus=corpus)
        finally:
            manifest.write_text(text, encoding="ascii")
        items = [
            i
            for i in failures(report, "closure")
            if i["reason"] == "generated_source_unverified"
        ]
        self.assertEqual([i["source"] for i in items], ["generated:gen"])
        self.assertIn("source_digest_mismatch", items[0]["detail"])

    def test_a_run_folder_without_a_corpus_source_is_refused(self):
        specs = [*self.work.run_specs, f"stray={self.work.gen_run}"]
        _, report, passed = self.work.run(generated_run=specs)
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(
            (item["reason"], item["source"]),
            ("generated_run_unknown", "generated:stray"),
        )

    def test_a_run_folder_may_not_reach_outside_itself(self):
        work = Workspace(self)
        capture = work.gen_run / "capture"
        elsewhere = work.root / "elsewhere"
        capture.rename(elsewhere)
        try:
            os.symlink(elsewhere, capture, target_is_directory=True)
        except (OSError, NotImplementedError):
            command = ["cmd", "/c", "mklink", "/J", str(capture), str(elsewhere)]
            if (
                os.name != "nt"
                or subprocess.run(command, capture_output=True).returncode
            ):
                self.skipTest("directory links are not available")
        self.addCleanup(os.rmdir, capture)
        _, report, passed = work.run()
        self.assertFalse(passed)
        [item] = failures(report, "closure")
        self.assertEqual(item["reason"], "generated_source_unverified")
        self.assertIn("path escapes its folder", item["detail"])

    def test_two_runs_with_a_reuse_pass_close_over_every_witness(self):
        work = Workspace(self, second_run=True)
        _, report, passed = work.run()
        self.assertTrue(passed, report["blockers"])
        [vs, _] = work.closure_stages
        self.assertEqual(
            [(w["run"], w["words"][0], w["capture"]) for w in vs["witnesses"]],
            [
                ("gen", "0x00000001", 1),
                ("gen2", "0x00000002", 1),
                ("gen2", "0x00000003", 1),
            ],
        )
        [boot] = work.closure_boot
        self.assertEqual((boot["runs"], boot["witnessed"]), (["gen", "gen2"], True))

    def test_a_witness_must_be_a_pass_that_returned_the_container(self):
        work = Workspace(self, second_run=True)
        for name, change in (
            ("reuse words of another descriptor", {"words": words_list((1, 0, 0, 0))}),
            ("a pass that does not exist", {"pass": 3}),
            ("a capture the pass did not return", {"capture": 2}),
            ("another run", {"run": "gen"}),
        ):
            with self.subTest(name):
                stages = copy.deepcopy(work.closure_stages)
                stages[0]["witnesses"][2].update(change)
                self.assertEqual(
                    self.closure_reasons("witness.json", work, stages=stages),
                    ["generated_closure_witness"],
                )
        stages = copy.deepcopy(work.closure_stages)
        stages[0]["microcode_word_sha256"] = "5" * 64
        self.assertEqual(
            self.closure_reasons("digest.json", work, stages=stages),
            ["generated_closure_witness"],
        )

    def test_a_boot_container_is_witnessed_only_when_every_run_holds_it(self):
        work = Workspace(self, second_run=True, second_boot=False)
        [entry] = work.closure_boot
        self.assertEqual((entry["runs"], entry["witnessed"]), (["gen"], False))
        self.assertEqual(
            self.closure_reasons("honest.json", work),
            ["generated_closure_unwitnessed_boot"],
        )
        forged = {**entry, "witnessed": True}
        reasons = self.closure_reasons("forged.json", work, boot=[forged])
        self.assertEqual(
            reasons,
            ["generated_closure_boot_witness", "generated_closure_unwitnessed_boot"],
        )
        full = Workspace(self, second_run=True)
        [entry] = full.closure_boot
        for name, change in (
            ("a run left out", {"runs": ["gen"]}),
            ("a capture left out", {"captures": entry["captures"][:1]}),
            ("another family", {"captures": [{**entry["captures"][0], "family": "x"}]}),
            ("witnessed false", {"witnessed": False}),
        ):
            with self.subTest(name):
                reasons = self.closure_reasons(
                    "boot.json", full, boot=[{**entry, **change}]
                )
                self.assertIn("generated_closure_boot_witness", reasons)

    @staticmethod
    def without(work, name, container=True, stage=True):
        """A corpus copy lacking a container and/or the stage that holds it."""
        corpus = copy.deepcopy(work.corpus)
        digest = work.shas[name]
        if container:
            corpus["containers"] = [
                c for c in corpus["containers"] if c["sha256"] != digest
            ]
        if stage:
            corpus["stages"] = [
                s for s in corpus["stages"] if digest not in s["container_sha256"]
            ]
        return corpus

    def closure_failures(self, work, corpus=None, **override):
        path = work.write_closure("variant.json", **override)
        _, report, passed = work.run(corpus=corpus, closure=str(path))
        self.assertFalse(passed)
        return sorted(i["reason"] for i in failures(report, "closure"))

    def test_a_boot_only_container_the_corpus_lacks_is_a_blocker(self):
        work = Workspace(self, omit=("ps1",))
        corpus = self.without(work, "ps1")
        self.assertEqual(
            self.closure_failures(work, corpus),
            [
                "generated_corpus_lacks_boot",
                "generated_occurrence_missing",
                "generated_stage_unreferenced",
            ],
        )
        self.assertEqual(
            self.closure_failures(work, corpus, boot=[]),
            [
                "generated_closure_unwitnessed_boot",
                "generated_corpus_lacks_boot",
                "generated_occurrence_missing",
                "generated_stage_unreferenced",
            ],
        )

    def test_a_generation_container_left_out_of_closure_and_corpus_is_a_blocker(self):
        work = Workspace(self, omit=("vs0",))
        corpus = self.without(work, "vs0")
        stages = [s for s in work.closure_stages if s["stage"] != "vs"]
        self.assertEqual(
            self.closure_failures(work, corpus, stages=stages),
            [
                "generated_closure_unwitnessed_stage",
                "generated_corpus_lacks_stage",
                "generated_occurrence_missing",
                "generated_stage_unreferenced",
            ],
        )

    def test_a_corpus_container_no_run_returned_is_a_blocker(self):
        work = Workspace(self)
        corpus = copy.deepcopy(work.corpus)
        digest = work.shas["vs1"]
        for container in corpus["containers"]:
            if container["sha256"] == digest:
                container["occurrences"].append(
                    {
                        "source": "generated:gen",
                        "capture_index": 1,
                        "phase": "generation",
                        "stage": "vs",
                        "descriptor_words": words_list(work.gen_words),
                        "pass_index": 0,
                    }
                )
        reasons = self.closure_failures(work, corpus)
        self.assertEqual(
            reasons,
            [
                "generated_corpus_extra_stage",
                "generated_occurrence_mismatch",
                "generated_source_unverified",
            ],
        )

    def test_a_generated_container_without_a_corpus_stage_is_a_blocker(self):
        for name, phase in (("ps1", "boot"), ("vs0", "generation")):
            with self.subTest(name):
                work = Workspace(self, omit=(name,))
                corpus = self.without(work, name, container=False)
                self.assertEqual(
                    self.closure_failures(work, corpus),
                    ["generated_stage_unreferenced"],
                )
        work = Workspace(self, omit=("ps1",))
        corpus = self.without(work, "ps1", container=False)
        for item in corpus["stages"]:
            if work.shas["vs0"] in item["container_sha256"]:
                item["container_sha256"].append(work.shas["ps1"])
        self.assertEqual(
            self.closure_failures(work, corpus), ["generated_stage_unreferenced"]
        )

    def test_a_container_held_at_boot_and_in_generation_is_unreferenced_once(self):
        work = Workspace(self, omit=("ps0",), boot_name="ps0")
        corpus = self.without(work, "ps0", container=False)
        self.assertEqual(
            self.closure_failures(work, corpus), ["generated_stage_unreferenced"]
        )

    def test_a_stage_witness_may_not_be_left_out_or_repeated(self):
        work = Workspace(self, second_run=True)
        stages = copy.deepcopy(work.closure_stages)
        stages[0]["witnesses"] = stages[0]["witnesses"][:2]
        self.assertEqual(
            self.closure_reasons("short.json", work, stages=stages),
            ["generated_closure_witness_omitted"],
        )
        stages = copy.deepcopy(work.closure_stages)
        stages[0]["witnesses"].append(stages[0]["witnesses"][0])
        self.assertEqual(
            self.closure_reasons("repeated.json", work, stages=stages),
            ["generated_closure_witness"],
        )

    def test_the_rejected_boot_list_must_equal_the_runs(self):
        invented = [
            {
                "run": "gen",
                "capture": 0,
                "stage": "ps",
                "family": "error_shader",
                "entry_function": "8257EE38",
                "reason": "bad_flags",
            }
        ]
        self.assertEqual(
            self.closure_reasons("rejected.json", boot_rejected=invented),
            ["generated_closure_entry"],
        )

    def test_a_rejected_compile_the_closure_lists_still_blocks(self):
        checker = ASSEMBLE.checker_module()
        listed = checker.closure_boot
        rejected = {"run": "gen", "capture": 0, "stage": "ps", "reason": "bad_flags"}
        with unittest.mock.patch.object(
            checker, "closure_boot", lambda runs: (listed(runs)[0], [rejected])
        ):
            self.assertEqual(
                self.closure_reasons("rejected.json", boot_rejected=[rejected]),
                ["generated_closure_compile_rejected"],
            )

    def reasons_of(self, name, doc, work=None):
        work = work or self.work
        path = work.root / name
        path.write_text(json.dumps(doc), encoding="ascii")
        _, report, passed = work.run(closure=str(path))
        self.assertFalse(passed)
        return sorted(i["reason"] for i in failures(report, "closure"))

    def test_closure_fields_are_validated_with_their_types(self):
        malformed = {
            "descriptors number": {"descriptors_sha256": 5},
            "inventory null": {"inventory_sha256": None},
            "inventory upper case": {"inventory_sha256": "A" * 64},
            "inventory short": {"inventory_sha256": "1" * 63},
            "diagnostic string": {"diagnostic_runs": "diag"},
            "diagnostic null": {"diagnostic_runs": None},
            "diagnostic entry null": {"diagnostic_runs": [None]},
            "diagnostic label": {
                "diagnostic_runs": [
                    {
                        "label": "",
                        "manifest_sha256": "1" * 64,
                        "summary_sha256": "2" * 64,
                    }
                ]
            },
            "diagnostic digest": {
                "diagnostic_runs": [
                    {"label": "d", "manifest_sha256": "zz", "summary_sha256": "2" * 64}
                ]
            },
            "diagnostic missing": {"diagnostic_runs": [{"label": "d"}]},
        }
        for name, override in malformed.items():
            with self.subTest(name):
                doc = self.work.closure_doc(**override)
                self.assertEqual(
                    self.reasons_of("fields.json", doc), ["generated_closure_entry"]
                )
        doc = self.work.closure_doc(
            descriptors_sha256=5, inventory_sha256=None, diagnostic_runs="diag"
        )
        self.assertEqual(
            self.reasons_of("all.json", doc), ["generated_closure_entry"] * 3
        )
        for key in ("descriptors_sha256", "inventory_sha256", "diagnostic_runs"):
            with self.subTest(missing=key):
                doc = self.work.closure_doc()
                del doc[key]
                self.assertEqual(
                    self.reasons_of("missing.json", doc), ["generated_closure_entry"]
                )

    def test_closure_must_match_the_supplied_enumeration(self):
        _, report, passed = self.work.run()
        self.assertEqual(failures(report, "closure"), [])
        changed = self.work.root / "changed.json"
        changed.write_bytes(b'{"schema": 1, "members": [1]}')
        cases = (
            ("descriptors", "generated_closure_descriptors_mismatch"),
            ("inventory", "generated_closure_inventory_mismatch"),
        )
        for name, reason in cases:
            with self.subTest(name):
                _, report, passed = self.work.run(**{name: str(changed)})
                self.assertFalse(passed)
                self.assertEqual(
                    [i["reason"] for i in failures(report, "closure")], [reason]
                )
            with self.subTest(f"unreadable {name}"):
                missing = str(self.work.root / "absent.json")
                _, report, passed = self.work.run(**{name: missing})
                self.assertFalse(passed)
                self.assertEqual(
                    [i["reason"] for i in failures(report, "closure")], [reason]
                )

    def test_closure_arguments_need_the_enumeration_files(self):
        base = ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
        both = ["--descriptors", "d.json", "--inventory", "i.json"]
        args = ASSEMBLE.parse_args(base + ["--closure", "x"] + both)
        self.assertEqual((args.descriptors, args.inventory), ("d.json", "i.json"))
        for given in (both[:2], both[2:], []):
            with self.subTest(given):
                with (
                    self.assertRaises(SystemExit),
                    contextlib.redirect_stderr(io.StringIO()) as err,
                ):
                    ASSEMBLE.parse_args(base + ["--closure", "x"] + given)
                self.assertIn("is required with --closure", err.getvalue())

    def test_a_well_formed_diagnostic_run_is_accepted(self):
        doc = self.work.closure_doc(
            diagnostic_runs=[
                {"label": "d", "manifest_sha256": "1" * 64, "summary_sha256": "2" * 64}
            ]
        )
        path = self.work.root / "diagnostic.json"
        path.write_text(json.dumps(doc), encoding="ascii")
        _, report, passed = self.work.run(closure=str(path))
        self.assertEqual(failures(report, "closure"), [])

    def test_deeply_nested_json_is_an_input_error(self):
        deep = "[" * 100000 + "]" * 100000
        path = self.work.root / "deep-closure.json"
        path.write_text(deep, encoding="ascii")
        with self.assertRaisesRegex(ValueError, "nested too deeply"):
            self.work.run(closure=str(path))
        for name, loader in (
            ("corpus.json", lambda p: ASSEMBLE.load_corpus(p)),
            ("families.json", lambda p: ASSEMBLE.load_json(p, "families")),
        ):
            nested = self.work.root / f"deep-{name}"
            nested.write_text(deep, encoding="ascii")
            with (
                self.subTest(name),
                self.assertRaisesRegex(ValueError, "nested too deeply"),
            ):
                loader(nested)

    def test_generated_occurrence_provenance_must_equal_the_run(self):
        work = Workspace(self)
        for name, key, value in (
            ("words", "descriptor_words", words_list((9, 0, 0, 0))),
            ("pass", "pass_index", 7),
            ("family", "family", "other_family"),
            ("entry function", "entry_function", "DEADBEEF"),
            ("stage", "stage", "ps"),
            ("index", "capture_index", 3),
        ):
            with self.subTest(name):
                corpus = copy.deepcopy(work.corpus)
                changed = False
                for container in corpus["containers"]:
                    for o in container["occurrences"]:
                        if o["source"] == "generated:gen" and key in o and not changed:
                            o[key] = "vs" if o[key] == "ps" else value
                            changed = True
                self.assertTrue(changed)
                reasons = set(self.closure_failures(work, corpus))
                self.assertLessEqual(
                    {"generated_occurrence_mismatch", "generated_occurrence_missing"},
                    reasons,
                )

    def test_shipped_sources_are_verified_before_the_binding_is_trusted(self):
        work = Workspace(self)
        image = work.root / "image.bin"
        original = image.read_bytes()
        image.write_bytes(original + b"\1")
        try:
            _, report, passed = work.run()
        finally:
            image.write_bytes(original)
        self.assertFalse(passed)
        self.assertEqual(
            [(i["reason"], i["source"]) for i in failures(report, "closure")],
            [("base_source_digest_mismatch", "image:image.bin")],
        )
        shipped = work.fx / "vs1.fxobj"
        held = shipped.read_bytes()
        shipped.unlink()
        try:
            _, report, passed = work.run()
        finally:
            shipped.write_bytes(held)
        self.assertFalse(passed)
        self.assertEqual(
            [(i["reason"], i["source"]) for i in failures(report, "closure")],
            [("base_source_missing", "fxobj:vs1.fxobj")],
        )

    def test_source_files_are_hashed_in_blocks(self):
        path = self.work.root / "big.bin"
        path.write_bytes(bytes(17 << 20))
        sources = ASSEMBLE.Sources(
            {"sources": []},
            SimpleNamespace(fxobj_dir=None, image=str(path), fpk=[], generated_run=[]),
        )
        with unittest.mock.patch.object(
            Path, "read_bytes", side_effect=AssertionError("read whole")
        ):
            digest = sources.digest("image:big.bin")
        self.assertEqual(digest, sha(bytes(17 << 20)))

    def test_json_inputs_may_not_repeat_a_key(self):
        doc = json.dumps(self.work.closure_doc())
        text = doc.replace('"complete": true', '"complete": false, "complete": true')
        self.assertNotEqual(text, doc)
        path = self.work.root / "repeated-complete.json"
        path.write_text(text, encoding="ascii")
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            self.work.run(closure=str(path))
        for name, loader in (
            ("corpus.json", lambda p: ASSEMBLE.load_corpus(p)),
            ("families.json", lambda p: ASSEMBLE.load_json(p, "families")),
        ):
            repeated = self.work.root / f"repeated-{name}"
            repeated.write_text(
                '{"schema_version": 1, "schema_version": 1}', encoding="ascii"
            )
            with (
                self.subTest(name),
                self.assertRaisesRegex(ValueError, "duplicate JSON key"),
            ):
                loader(repeated)

    def test_generated_run_arguments_are_labelled_once(self):
        args = ASSEMBLE.parse_args(
            ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
            + ["--generated-run", "x=one", "--generated-run", "two"]
        )
        self.assertEqual(args.generated_run, ["x=one", "two"])
        folder = self.work.gen_run
        with self.assertRaisesRegex(ValueError, "duplicate generated run label"):
            self.work.run(generated_run=[f"gen={folder}", f"gen={folder}"])

    def test_stages_only_a_generated_run_captured_translate_and_write(self):
        work = Workspace(self, omit=("vs0", "ps1"))
        sources = {
            o["source"]
            for c in work.corpus["containers"]
            if c["sha256"] in (work.shas["vs0"], work.shas["ps1"])
            for o in c["occurrences"]
        }
        self.assertEqual(sources, {"generated:gen"})
        out, report, passed = work.run()
        self.assertTrue(passed, report["blockers"])
        self.assertEqual(report["counts"]["written"], 4)
        for name in ("vs0", "ps1"):
            self.assertTrue(
                (out / "candidate" / "stages" / work.ids[name] / "stage.toml").is_file()
            )
        vertex = json.loads((out / "vertex-stages.json").read_text(encoding="ascii"))
        self.assertIn(work.ids["vs0"], [s["id"] for s in vertex["stages"]])
        _, report, passed = work.run(generated_run=[])
        self.assertFalse(passed)
        reasons = {i["reason"] for i in failures(report, "translation")}
        self.assertEqual(reasons, {"source_unavailable"})

    def test_invalid_adapter_metadata_is_a_recorded_stage_failure(self):
        class BadMetadata(FakeToolchain):
            def translate(self, container, hlsl, metadata, log):
                super().translate(container, hlsl, metadata, log)
                Path(metadata).write_text("{not json", encoding="ascii")

        out, report, passed = self.work.run(BadMetadata(self.work.textures))
        self.assertFalse(passed)
        self.assertTrue((out / "report.json").is_file())
        reasons = {i["reason"] for i in failures(report, "translation")}
        self.assertEqual(reasons, {"adapter_metadata_invalid"})

    def test_deeply_nested_adapter_metadata_is_a_recorded_stage_failure(self):
        class Nested(FakeToolchain):
            def translate(self, container, hlsl, metadata, log):
                super().translate(container, hlsl, metadata, log)
                Path(metadata).write_text("[" * 100000, encoding="ascii")

        out, report, passed = self.work.run(Nested(self.work.textures))
        self.assertFalse(passed)
        reasons = {i["reason"] for i in failures(report, "translation")}
        self.assertEqual(reasons, {"adapter_metadata_invalid"})

    def test_known_gaps_match_the_translators_messages(self):
        wmv = {
            "reason": "unsupported container export register 32",
            "sources": ["image:rerevved_image.bin"],
        }
        world = {
            "reason": "unsupported container texture dimension: 1D",
            "sources": ["fxobj:CivCon_WorldMap.fxobj"],
        }
        self.assertEqual(ASSEMBLE.gap_of(wmv), "WMV decoder bank")
        self.assertIsNone(ASSEMBLE.gap_of(world))
        self.assertEqual(
            ASSEMBLE.gap_of({"word_sha256": "4c914e0b" + "1" * 56}),
            "Mode 2 skin pair PS",
        )
        self.assertIsNone(ASSEMBLE.gap_of({**world, "sources": ["fxobj:Other.fxobj"]}))
        self.assertIsNone(ASSEMBLE.gap_of({**wmv, "reason": "export register 3"}))
        gaps = ({"name": "OneD", "reason_contains": "1D", "source_contains": "vs1"},)
        toolchain = FakeToolchain(
            self.work.textures,
            fail_translate={self.work.shas["vs1"]},
            message="unsupported container texture dimension: 1D",
        )
        with unittest.mock.patch.object(ASSEMBLE, "GAPS", gaps):
            _, report, _ = self.work.run(toolchain)
        self.assertEqual(report["known_gaps"], {"OneD": 1})
        [item] = failures(report, "translation")
        self.assertEqual(item["gap"], "OneD")

    def test_1d_slot_is_recorded_and_shares_the_2d_descriptor_space(self):
        ps0 = self.work.shas["ps0"]
        textures = {
            ps0: [{"slot": 0, "dimension": "1d"}],
            self.work.shas["ps1"]: [
                {"slot": 0, "dimension": "1d"},
                {"slot": 1, "dimension": "cube"},
            ],
        }
        compiled = []

        class Recording(FakeToolchain):
            def compile(self, stage, source, artifact, prefix):
                compiled.append(Path(source).read_text(encoding="ascii"))
                super().compile(stage, source, artifact, prefix)

        out, report, passed = self.work.run(Recording(textures))
        self.assertTrue(passed, report["blockers"])
        stage = tomllib.loads(
            (
                out / "candidate" / "stages" / self.work.ids["ps0"] / "stage.toml"
            ).read_text(encoding="ascii")
        )
        self.assertEqual(
            stage["requirements"]["textures"], [{"slot": 0, "dimension": "1d"}]
        )
        for variant in stage["variants"]:
            self.assertEqual(
                variant["texture_bindings"],
                [{"slot": 0, "descriptor_index": 0, "dimension": "1d"}],
            )
        sources = [text for text in compiled if ps0 in text]
        self.assertTrue(sources)
        for text in sources:
            self.assertIn("#define s0_Texture2DDescriptorIndex 0\n", text)
            self.assertNotIn("Texture1D", text)

    def test_changing_a_requirement_or_pair_changes_the_digest(self):
        _, base = self.passing()
        tweak = {self.work.shas["ps0"]: {"uses_loops": True}}
        _, changed, passed = self.work.run(
            FakeToolchain(self.work.textures, tweak=tweak)
        )
        self.assertTrue(passed)
        self.assertNotEqual(
            base["candidate_pack_digest"], changed["candidate_pack_digest"]
        )
        families = copy.deepcopy(self.work.families)
        mesh = next(f for f in families["families"] if f["name"] == "mesh")
        mesh["pairs"].append(
            self.work.pair(self.work.words["vs1"], self.work.words["ps1"])
        )
        _, paired, passed = self.work.run(families=families)
        self.assertTrue(passed)
        self.assertNotIn(
            paired["candidate_pack_digest"],
            (base["candidate_pack_digest"], changed["candidate_pack_digest"]),
        )

    def test_dispositions_are_the_only_exclusions(self):
        disposition = {
            "schema_version": 1,
            "exclusions": [
                {
                    "stage": self.work.ids["vs1"],
                    "reason": "never drawn",
                    "proof": "synthetic proof citation",
                }
            ],
        }
        path = self.work.root / "dispositions.json"
        path.write_text(json.dumps(disposition), encoding="ascii")
        toolchain = FakeToolchain(
            self.work.textures, fail_translate={self.work.shas["vs1"]}
        )
        out, report, passed = self.work.run(toolchain, dispositions=str(path))
        self.assertTrue(passed, report["blockers"])
        self.assertEqual(report["excluded"][0]["stage"], self.work.ids["vs1"])
        self.assertFalse((out / "candidate" / "stages" / self.work.ids["vs1"]).exists())
        pack = tomllib.loads(
            (out / "candidate" / "pack.candidate.toml").read_text(encoding="ascii")
        )
        self.assertNotIn(self.work.ids["vs1"], pack["stages"])
        # An excluded stage cannot be named by a pair.
        families = copy.deepcopy(self.work.families)
        mesh = next(f for f in families["families"] if f["name"] == "mesh")
        mesh["pairs"] = [self.work.pair(self.work.words["vs1"], self.work.words["ps0"])]
        _, report, passed = self.work.run(
            toolchain,
            families=families,
            dispositions=str(path),
        )
        self.assertFalse(passed)
        [item] = failures(report, "stage_absent")
        self.assertEqual(item["reason"], "vertex_excluded")
        # A disposition without proof is refused.
        disposition["exclusions"][0]["proof"] = ""
        path.write_text(json.dumps(disposition), encoding="ascii")
        with self.assertRaises(ValueError):
            self.work.run(dispositions=str(path))

    def test_admission_is_not_mirrored_in_the_assembler(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            ASSEMBLE.parse_args(
                ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
                + ["--refusals", "r"]
            )
        report = self.passing()[1]
        self.assertIn("admission check", report["publication"])
        self.assertNotIn("admission", report["blockers"])

    def test_family_lists_obey_the_loader_bounds(self):
        with unittest.mock.patch.object(ASSEMBLE, "LIST_BOUND", 3):
            out, report, passed = self.work.run()
        self.assertFalse(passed)
        [item] = failures(report, "family")
        self.assertEqual(item["reason"], "family_stage_list_exceeds_bound")
        self.assertEqual(item["family"], "scene")
        self.assertFalse((out / "candidate" / "scene").exists())
        families = copy.deepcopy(self.work.families)
        mesh = next(f for f in families["families"] if f["name"] == "mesh")
        mesh["pairs"].append(
            self.work.pair(self.work.words["vs1"], self.work.words["ps1"])
        )
        with unittest.mock.patch.object(ASSEMBLE, "LIST_BOUND", 1):
            out, report, passed = self.work.run(families=families)
        reasons = {i["reason"] for i in failures(report, "family")}
        self.assertEqual(
            reasons,
            {"family_stage_list_exceeds_bound", "family_pair_list_exceeds_bound"},
        )
        self.assertFalse((out / "candidate" / "mesh").exists())

    def test_manifest_files_obey_the_loader_bound(self):
        with unittest.mock.patch.object(ASSEMBLE, "MANIFEST_BOUND", 100):
            out, report, passed = self.work.run()
        self.assertFalse(passed)
        reasons = {i["reason"] for i in failures(report, "translation")}
        self.assertEqual(reasons, {"manifest_file_oversized"})
        self.assertEqual(report["counts"]["written"], 0)

    def test_loader_checks_refuse_bad_stage_records(self):
        _, report = self.passing()
        requirements = {
            "textures": [
                {"slot": 1, "dimension": "2d"},
                {"slot": 1, "dimension": "2d"},
            ],
            "zero_descriptor_bias_slots": [],
            "fetch_destination_registers": [0],
            "fetch_sites": [],
            "export_sites": [],
        }
        with self.assertRaises(ASSEMBLE.Failed):
            ASSEMBLE.check_requirements(requirements, "vs")
        requirements["textures"] = [{"slot": 1, "dimension": "1d"}]
        ASSEMBLE.check_requirements(requirements, "vs")
        requirements["textures"] = [{"slot": 1, "dimension": "4d"}]
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.check_requirements(requirements, "vs")
        self.assertIn("1d, 2d, 3d or cube", caught.exception.reason)
        requirements["textures"] = []
        requirements["fetch_sites"] = [
            {"slot": 3, "destination_register": 0},
            {"slot": 3, "destination_register": 0},
        ]
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.check_requirements(requirements, "vs")
        self.assertIn("listed twice", caught.exception.reason)

    def test_vertex_reconstruction_checks_fetch_and_linkage_sites(self):
        blob = self.work.blobs["vs0"]
        parsed = EXTRACT.parse_container(blob, 0, len(blob))
        record = parsed["stage_record"]
        reconstruction = ASSEMBLE.build_reconstruction(record)
        kinds = ASSEMBLE.kind_codes(parsed["decoded"])
        ASSEMBLE.check_reconstruction(reconstruction, parsed["code"], kinds)
        broken = copy.deepcopy(reconstruction)
        broken["fetch_records"] = [2]
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.check_reconstruction(broken, parsed["code"], kinds)
        self.assertEqual(caught.exception.reason, "corpus_stage_fetch_site_kind")
        broken = copy.deepcopy(reconstruction)
        broken["linkage_lists"] = [[0x1000]]
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.check_reconstruction(broken, parsed["code"], kinds)
        self.assertEqual(caught.exception.reason, "corpus_stage_linkage_site_kind")


class DualOutputTests(unittest.TestCase):
    """SPIR-V variants beside the DXIL ones, from the same translation."""

    def setUp(self):
        self.work = Workspace(self)

    def fake(self, **kwargs):
        return FakeToolchain(self.work.textures, spirv=True, **kwargs)

    def dual(self, **kwargs):
        return self.work.run(self.fake(**kwargs), output_format="dual")

    def stage_doc(self, out, name):
        path = out / "candidate" / "stages" / self.work.ids[name] / "stage.toml"
        return tomllib.loads(path.read_text(encoding="ascii"))

    def test_every_variant_carries_both_artifacts(self):
        out, report, passed = self.dual()
        self.assertTrue(passed, report["blockers"])
        objects = out / "candidate" / "objects"
        seen = {"vs": 0, "ps": 0}
        for name in ("vs0", "vs1", "ps0", "ps1"):
            doc = self.stage_doc(out, name)
            for variant in doc["variants"]:
                self.assertTrue((objects / f"{variant['dxil']}.dxil").is_file())
                spirv = (objects / f"{variant['spirv']}.spv").read_bytes()
                self.assertEqual(sha(spirv), variant["spirv"])
                seen[doc["stage"]] += 1
        counts = report["counts"]
        self.assertEqual(counts["spirv_variants_by_kind"], seen)
        self.assertEqual(counts["spirv_variants"], counts["variants"])

    def test_dxil_output_is_unchanged_by_the_spirv_variants(self):
        single, single_report, passed = self.work.run(self.fake())
        self.assertTrue(passed)
        dual, dual_report, passed = self.dual()
        self.assertTrue(passed)
        for name in ("vs0", "vs1", "ps0", "ps1"):
            before = self.stage_doc(single, name)
            after = self.stage_doc(dual, name)
            self.assertFalse(any("spirv" in item for item in before["variants"]))
            stripped = [
                {key: value for key, value in item.items() if key != "spirv"}
                for item in after["variants"]
            ]
            self.assertEqual(stripped, before["variants"])

        def dxil(out):
            folder = out / "candidate" / "objects"
            return {path.name: path.read_bytes() for path in folder.glob("*.dxil")}

        self.assertEqual(dxil(single), dxil(dual))
        self.assertNotIn("spirv_variants", single_report["counts"])

    def test_dual_assembly_is_deterministic(self):
        first, report, _ = self.dual()
        second, other, _ = self.work.run(self.fake(), output_format="dual", jobs=1)
        self.assertEqual(tree(first / "candidate"), tree(second / "candidate"))
        self.assertEqual(
            report["candidate_pack_digest"], other["candidate_pack_digest"]
        )

    def test_spirv_source_is_the_vulkan_variant_of_the_stage(self):
        common = HEADER.read_bytes()
        table = ASSEMBLE.union_table([])
        for kind, body in (("vs", SPIRV_VS), ("ps", SPIRV_PS)):
            raw = common + body.encode("ascii")
            args = (common, raw, kind, table, False, False, False, (0, 1))
            spirv = ASSEMBLE.variant_text(*args, "spirv")
            dxil = ASSEMBLE.variant_text(*args)
            self.assertIn("#if 0 // Raw adapter uses uniform buffers.", spirv)
            self.assertNotIn("#ifdef __spirv__", spirv)
            self.assertIn("#ifdef __spirv__", dxil)
            self.assertNotIn("vk::location", dxil)
            self.assertEqual(spirv.count("[[vk::location("), 16)
            if kind == "ps":
                self.assertIn("centroid in float4 iTexCoord1", spirv)

    def test_a_stage_the_spirv_edits_cannot_express_is_refused(self):
        common = HEADER.read_bytes()
        raw = common + b"void main(in float x : TEXCOORD0)\n{\n}\n"
        args = (common, raw, "ps", ASSEMBLE.union_table([]), False, False, False, ())
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.variant_text(*args, "spirv")
        self.assertEqual(caught.exception.reason, "spirv_source_unsupported")

    def test_a_variant_without_spirv_blocks_publication(self):
        ps0 = {self.work.shas["ps0"]}
        for kwargs, reason in (
            ({"fail_spirv": ps0}, "spirv: synthetic validation error"),
            ({"bad_spirv": ps0}, "spirv: artifact_empty"),
        ):
            out, report, passed = self.dual(**kwargs)
            self.assertFalse(passed)
            broken = failures(report, "translation")
            self.assertEqual({item["reason"] for item in broken}, {reason})
            self.assertEqual({item["stage"] for item in broken}, {self.work.ids["ps0"]})
            self.assertFalse(
                (out / "candidate" / "stages" / self.work.ids["ps0"]).exists()
            )
            self.assertFalse((out / "candidate" / "pack.toml").exists())
            self.assertEqual(report["counts"]["written"], 3)

    def test_dual_needs_the_pinned_validator(self):
        base = ["--corpus", "c", "--output", "o", "--adapter", "a", "--dxc-dir", "d"]
        dual = ["--output-format", "dual", "--spirv-val", "spirv-val.exe"]
        digest = "ab" * 32
        for extra in (
            ["--output-format", "dual"],
            ["--spirv-val", "spirv-val.exe"],
            dual,
            dual + ["--spirv-val-sha256", digest, "--allow-unvalidated-spirv-val"],
            ["--spirv-val-sha256", digest],
            ["--allow-unvalidated-spirv-val"],
        ):
            with (
                self.assertRaises(SystemExit),
                contextlib.redirect_stderr(io.StringIO()),
            ):
                ASSEMBLE.parse_args(base + extra)
        args = ASSEMBLE.parse_args(base + dual + ["--spirv-val-sha256", digest])
        self.assertEqual(args.output_format, "dual")
        args = ASSEMBLE.parse_args(base + dual + ["--allow-unvalidated-spirv-val"])
        self.assertTrue(args.allow_unvalidated_spirv_val)

    def test_validator_identity_is_pinned_or_marked_unvalidated(self):
        toolchain = object.__new__(ASSEMBLE.Toolchain)
        toolchain.digests = {"spirv_val": "c" * 64}
        toolchain.tools = {"spirv_val": Path("spirv-val.exe")}

        def completed(text, code=0):
            return subprocess.CompletedProcess([], code, text, "")

        with unittest.mock.patch.object(
            ASSEMBLE.subprocess, "run", return_value=completed("SPIRV-Tools v1\nx\n")
        ):
            pinned = toolchain.identify_validator("c" * 64, False)
            override = toolchain.identify_validator(None, True)
        self.assertEqual(
            pinned,
            {
                "sha256": "c" * 64,
                "version": "SPIRV-Tools v1",
                "pinned_by_expected_digest": True,
            },
        )
        self.assertFalse(override["pinned_by_expected_digest"])
        for expected, allow in (("d" * 64, False), (None, False), ("c" * 64, True)):
            with self.assertRaises(ValueError):
                toolchain.identify_validator(expected, allow)
        with unittest.mock.patch.object(
            ASSEMBLE.subprocess, "run", return_value=completed("", 1)
        ):
            self.assertEqual(
                toolchain.identify_validator(None, True)["version"], "unavailable"
            )

    def test_the_report_says_whether_the_validator_was_pinned(self):
        _, report, passed = self.dual()
        self.assertTrue(passed)
        self.assertTrue(report["spirv_validated"])
        self.assertEqual(report["spirv_validator"]["version"], "fake spirv-val")
        _, report, passed = self.work.run(
            FakeToolchain(self.work.textures, spirv=True, pinned=False),
            output_format="dual",
        )
        self.assertTrue(passed)
        self.assertFalse(report["spirv_validated"])
        _, report, _ = self.work.run(FakeToolchain(self.work.textures, spirv=True))
        self.assertNotIn("spirv_validated", report)
        self.assertNotIn("spirv_validator", report)

    def test_an_unvalidated_pack_is_not_promoted(self):
        out, report, passed = self.work.run(
            FakeToolchain(self.work.textures, spirv=True, pinned=False),
            output_format="dual",
        )
        self.assertTrue(passed)
        candidate = admit(out)
        with self.assertRaisesRegex(ValueError, "not validated"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())

    def test_promotion_checks_every_object_of_every_format(self):
        for victim, damage in (
            ("spv", "delete"),
            ("spv", "corrupt"),
            ("dxil", "delete"),
            ("dxil", "corrupt"),
            ("ucode.be.bin", "corrupt"),
        ):
            work = Workspace(self)
            out, _, passed = work.run(
                FakeToolchain(work.textures, spirv=True), output_format="dual"
            )
            self.assertTrue(passed)
            candidate = admit(out)
            target = sorted((candidate / "objects").glob(f"*.{victim}"))[0]
            if damage == "delete":
                target.unlink()
            else:
                target.write_bytes(target.read_bytes() + b"x")
            with self.assertRaisesRegex(
                ValueError, "object_missing" if damage == "delete" else "object_corrupt"
            ):
                ASSEMBLE.promote(candidate)
            self.assertFalse((candidate / "pack.toml").exists())
            self.assertFalse((out / "receipt.json").exists())
        out, _, _ = self.dual()
        ASSEMBLE.promote(admit(out))
        self.assertTrue((out / "receipt.json").is_file())

    def test_assembly_refuses_a_manifest_object_it_did_not_write(self):
        work = Workspace(self)
        real = ASSEMBLE.Assembly.write_candidate

        def lose_one(assembly):
            real(assembly)
            victim = sorted((assembly.output / "candidate" / "objects").glob("*.spv"))[
                0
            ]
            victim.unlink()

        with unittest.mock.patch.object(ASSEMBLE.Assembly, "write_candidate", lose_one):
            out, report, passed = work.run(
                FakeToolchain(work.textures, spirv=True), output_format="dual"
            )
        self.assertFalse(passed)
        self.assertEqual(
            {item["reason"] for item in failures(report, "variants")},
            {"object_missing"},
        )

    def test_promotion_needs_spirv_validated_to_be_exactly_true(self):
        for bad in ("missing", "true", 1, None, False, [True]):
            work = Workspace(self)
            out, _, passed = work.run(
                FakeToolchain(work.textures, spirv=True), output_format="dual"
            )
            self.assertTrue(passed)
            candidate = admit(out)
            path = out / "report.json"
            report = json.loads(path.read_text(encoding="ascii"))
            if bad == "missing":
                del report["spirv_validated"]
            else:
                report["spirv_validated"] = bad
            path.write_text(json.dumps(report), encoding="ascii")
            with self.assertRaisesRegex(ValueError, "not validated"):
                ASSEMBLE.promote(candidate)
            self.assertFalse((candidate / "pack.toml").exists())
        # A DXIL pack needs no validator verdict.
        out, _, _ = self.work.run(FakeToolchain(self.work.textures, spirv=True))
        ASSEMBLE.promote(admit(out))

    def test_an_object_must_be_a_file_inside_the_candidates_objects(self):
        out, _, _ = self.dual()
        candidate = admit(out)
        victim = sorted((candidate / "objects").glob("*.spv"))[0]
        outside = self.work.root / "outside.spv"
        outside.write_bytes(victim.read_bytes())
        victim.unlink()
        linked = unittest.mock.patch.object(
            Path, "is_symlink", lambda path: path == victim
        )
        try:
            os.symlink(outside, victim)
            linked = contextlib.nullcontext()
        except (OSError, NotImplementedError):
            victim.write_bytes(outside.read_bytes())  # no link right on this account
        with linked, self.assertRaisesRegex(ValueError, "object_outside_pack"):
            ASSEMBLE.promote(candidate)
        self.assertFalse((candidate / "pack.toml").exists())

    def test_manifest_object_names_must_be_digests(self):
        doc = (
            f'code_sha256 = "{"a" * 64}"\n[[variants]]\n'
            f'dxil = "{"b" * 64}"\nspirv = "../{"c" * 61}"\n'
        )
        root = self.work.root / "named" / "objects"
        root.mkdir(parents=True)
        (root / f"{'a' * 64}.ucode.be.bin").write_bytes(b"")
        problems = ASSEMBLE.object_problems(root.parent, {"s": doc})
        self.assertIn(("s", "object_name_invalid", f"../{'c' * 61}.spv"), problems)
        dotted = f'code_sha256 = "{"a" * 64}"\n[[variants]]\ndxil = "{"b" * 64}.x"\n'
        self.assertIn(
            ("s", "object_name_invalid", f"{'b' * 64}.x.dxil"),
            ASSEMBLE.object_problems(root.parent, {"s": dotted}),
        )
        self.assertIn(("s", "object_missing", f"{'b' * 64}.dxil"), problems)

    def test_validator_digest_is_case_insensitive_and_hex(self):
        toolchain = object.__new__(ASSEMBLE.Toolchain)
        toolchain.digests = {"spirv_val": "ab" * 32}
        toolchain.tools = {"spirv_val": Path("spirv-val.exe")}
        with unittest.mock.patch.object(
            ASSEMBLE.subprocess,
            "run",
            return_value=subprocess.CompletedProcess([], 0, "v1\n", ""),
        ):
            for expected in ("AB" * 32, " " + "aB" * 32 + "\n"):
                found = toolchain.identify_validator(expected, False)
                self.assertTrue(found["pinned_by_expected_digest"])
            for expected in ("zz" * 32, "ab" * 31):
                with self.assertRaises(ValueError):
                    toolchain.identify_validator(expected, False)

    def test_a_validator_replaced_during_the_run_fails_it(self):
        folder = self.work.root / "validator"
        folder.mkdir()
        tool = folder / "spirv-val.exe"
        tool.write_bytes(b"first")
        toolchain = object.__new__(ASSEMBLE.Toolchain)
        toolchain.tools = {"spirv_val": tool}
        toolchain.digests = {"spirv_val": sha(b"first")}
        self.assertTrue(toolchain.validator_unchanged())
        tool.write_bytes(b"second")
        self.assertFalse(toolchain.validator_unchanged())
        tool.unlink()
        self.assertFalse(toolchain.validator_unchanged())
        out, report, passed = self.dual(validator_changes=True)
        self.assertFalse(passed)
        self.assertFalse(report["spirv_validated"])
        self.assertEqual(
            {item["reason"] for item in failures(report, "translation")},
            {"spirv_validator_changed"},
        )
        self.assertFalse((out / "candidate" / "pack.toml").exists())

    def test_a_validator_failure_reports_the_validator_message(self):
        toolchain = object.__new__(ASSEMBLE.Toolchain)
        toolchain.tools = {}
        folder = self.work.root / "val"
        folder.mkdir()

        def compiler(tools, stage, source, target, fmt, prefix):
            target.with_name(f"{prefix}.compile.log").write_text("compiled\n")
            target.with_name(f"{prefix}.validation.log").write_text("error: bad id\n")
            raise subprocess.CalledProcessError(1, "spirv-val")

        with unittest.mock.patch.object(ASSEMBLE.BUILD, "compile_artifact", compiler):
            with self.assertRaises(ASSEMBLE.Failed) as caught:
                toolchain.compile(
                    "vs", folder / "s.hlsl", folder / "v.spv", "v", "spirv"
                )
        self.assertEqual(caught.exception.reason, "error: bad id")


class VariantTests(unittest.TestCase):
    def stage(self, kind, textures=(), header=None, inputs=(0, 1, 2)):
        requirements = {
            "textures": [{"slot": s, "dimension": d} for s, d in textures],
            "inputs": list(inputs),
        }
        return {
            "kind": kind,
            "requirements": requirements,
            "header": header or [0] * 9,
        }

    def plan(self, stages, **families):
        defaults = {"scene": False, "pairs": [], "stages": []}
        return ASSEMBLE.Plan(
            stages, {name: {**defaults, **item} for name, item in families.items()}
        )

    def test_pixel_variants_cover_each_context_and_the_center(self):
        ps = self.stage("ps", header=[0] * 8)
        vertex = {
            name: self.stage("vs", header=[0, 0, 0, word, 0, 0, 0, 0, 0])
            for name, word in (("a", 8), ("c", 4))
        }
        stages = {"p": ps, **vertex}
        pairs = [(name, "p") for name in vertex]
        plan = self.plan(stages, panel={"pairs": pairs, "stages": list(stages)})
        sets = sorted(spec["centroid"] for spec in plan.variants("p"))
        self.assertEqual(sets, [(), (0, 1, 2)])
        self.assertEqual({spec["table"] for spec in plan.variants("p")}, {()})

    def test_every_pixel_stage_carries_each_supported_signature(self):
        # Class 0 (every input), class 1 (none) and class 2 (its own pattern),
        # whatever the partners' context says.
        ps = self.stage("ps", header=[0, 0, 0, 0, 0, 0, 0b010 << 16, 0, 0])
        vs = self.stage("vs", header=[0, 0, 0, 4, 0, 0, 0, 0, 0])
        plan = self.plan(
            {"p": ps, "v": vs}, panel={"pairs": [("v", "p")], "stages": ["v", "p"]}
        )
        sets = [spec["centroid"] for spec in plan.variants("p")]
        self.assertEqual(sets, [(), (0, 1, 2), (0, 2)])

    def test_reserved_sample_control_fails_a_listed_pair_only(self):
        ps = self.stage("ps")
        vs = self.stage("vs", header=[0, 0, 0, 12, 0, 0, 0, 0, 0])
        listed = self.plan(
            {"p": ps, "v": vs}, panel={"pairs": [("v", "p")], "stages": ["v", "p"]}
        )
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            listed.variants("p")
        self.assertEqual(
            caught.exception.reason, "interpolator_sample_control_reserved"
        )
        scene = self.plan(
            {"p": ps, "v": vs}, scene={"scene": True, "stages": ["v", "p"]}
        )
        self.assertEqual([s["centroid"] for s in scene.variants("p")], [(), (0, 1, 2)])

    def test_vertex_wrappers_are_exclusive_and_family_driven(self):
        vs = self.stage("vs")
        ps = self.stage("ps", textures=[(0, "2d")])
        plan = self.plan(
            {"v": vs, "p": ps},
            movie={"pairs": [("v", "p")], "stages": ["v", "p"]},
            scene={"scene": True, "stages": ["v", "p"]},
        )
        flags = {(s["screen"], s["clip"]) for s in plan.variants("v")}
        self.assertEqual(flags, {(False, False), (False, True), (True, False)})
        self.assertNotIn((True, True), flags)
        panel = self.plan(
            {"v": vs, "p": ps}, panel={"pairs": [("v", "p")], "stages": ["v", "p"]}
        )
        self.assertEqual(
            {(s["screen"], s["clip"]) for s in panel.variants("v")}, {(False, False)}
        )

    def test_a_vertex_stage_has_its_own_table_beside_its_pair_tables(self):
        vs = self.stage("vs")
        ps = self.stage("ps", textures=[(0, "2d")])
        plan = self.plan(
            {"v": vs, "p": ps}, panel={"pairs": [("v", "p")], "stages": ["v", "p"]}
        )
        self.assertEqual(
            {s["table"] for s in plan.variants("v")}, {(), ((0, 0, "2d"),)}
        )
        # A pixel stage has no standalone table: it always draws with a vertex stage.
        self.assertEqual({s["table"] for s in plan.variants("p")}, {((0, 0, "2d"),)})

    def test_tables_are_pair_unions_with_ranked_descriptors(self):
        vs = self.stage("vs", textures=[(16, "2d")])
        ps = self.stage("ps", textures=[(2, "cube"), (0, "2d")])
        self.assertEqual(
            ASSEMBLE.union_table(
                vs["requirements"]["textures"], ps["requirements"]["textures"]
            ),
            ((0, 0, "2d"), (2, 1, "cube"), (16, 2, "2d")),
        )
        conflict = self.stage("ps", textures=[(16, "cube")])
        with self.assertRaises(ASSEMBLE.Failed):
            ASSEMBLE.union_table(
                vs["requirements"]["textures"], conflict["requirements"]["textures"]
            )
        one_d = self.stage("ps", textures=[(0, "1d"), (2, "cube")])
        self.assertEqual(
            ASSEMBLE.union_table(one_d["requirements"]["textures"]),
            ((0, 0, "1d"), (2, 1, "cube")),
        )
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            ASSEMBLE.union_table(
                vs["requirements"]["textures"],
                self.stage("ps", textures=[(16, "1d")])["requirements"]["textures"],
            )
        self.assertIn(
            "conflicting texture dimensions for slot 16", caught.exception.reason
        )
        # A listed pair with a conflict is a failure; a scene partner is skipped.
        plan = self.plan(
            {"v": vs, "p": conflict},
            panel={"pairs": [("v", "p")], "stages": ["v", "p"]},
        )
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            plan.variants("v")
        self.assertEqual(caught.exception.reason, "variant_texture_conflict")
        scene = self.plan(
            {"v": vs, "p": conflict}, scene={"scene": True, "stages": ["v", "p"]}
        )
        self.assertEqual({s["table"] for s in scene.variants("v")}, {((16, 0, "2d"),)})

    def test_variant_cap_is_a_named_failure(self):
        stages = {"v": self.stage("vs")}
        names = ["v"]
        for index in range(33):
            stages[f"p{index}"] = self.stage(
                "ps", textures=[(i, "2d") for i in range(index + 1)]
            )
            names.append(f"p{index}")
        plan = self.plan(stages, scene={"scene": True, "stages": names})
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            plan.variants("v")
        self.assertEqual(caught.exception.reason, "variant_cap_exceeded")
        self.assertIn("68 variants", caught.exception.detail)
        self.assertEqual(len(plan.variants("p0")), 2)

    def wrapper_plan(self, **extra):
        stages = {
            "v": self.stage("vs"),
            "pm": self.stage("ps", textures=[(0, "2d")]),
            "ps": self.stage("ps", textures=[(1, "2d")]),
            "pp": self.stage("ps", textures=[(2, "2d")]),
        }
        families = {
            "movie": {"pairs": [("v", "pm")], "stages": ["v", "pm"]},
            "scene": {"scene": True, "stages": ["v", "ps"]},
        }
        families.update(extra)
        return self.plan(stages, **families)

    def test_a_family_wrapper_applies_to_that_familys_tables_only(self):
        movie, scene = ((0, 0, "2d"),), ((1, 0, "2d"),)
        got = [
            (s["table"], s["screen"], s["clip"])
            for s in self.wrapper_plan().variants("v")
        ]
        self.assertEqual(
            got,
            [
                ((), False, False),
                ((), False, True),
                (movie, True, False),
                (scene, False, False),
                (scene, False, True),
            ],
        )

    def test_a_stage_only_in_a_wrapper_family_has_no_own_table(self):
        plan = self.plan(
            {"v": self.stage("vs"), "pm": self.stage("ps", textures=[(0, "2d")])},
            movie={"pairs": [("v", "pm")], "stages": ["v", "pm"]},
        )
        self.assertEqual(
            [(s["table"], s["screen"]) for s in plan.variants("v")],
            [(((0, 0, "2d"),), True)],
        )

    def test_a_stage_only_in_scene_keeps_every_table_and_both_wrappers(self):
        plan = self.plan(
            self.wrapper_plan().stages, scene={"scene": True, "stages": ["v", "ps"]}
        )
        got = [(s["table"], s["screen"], s["clip"]) for s in plan.variants("v")]
        self.assertEqual(
            got,
            [
                ((), False, False),
                ((), False, True),
                (((1, 0, "2d"),), False, False),
                (((1, 0, "2d"),), False, True),
            ],
        )

    def test_a_default_family_and_scene_keep_every_table_and_both_wrappers(self):
        plan = self.wrapper_plan(
            movie={"pairs": [], "stages": []},
            panel={"pairs": [("v", "pp")], "stages": ["v", "pp"]},
        )
        got = [(s["table"], s["screen"], s["clip"]) for s in plan.variants("v")]
        tables = [(), ((1, 0, "2d"),), ((2, 0, "2d"),)]
        self.assertEqual(
            got,
            [(table, False, clip) for table in tables for clip in (False, True)],
        )

    def test_variant_order_is_independent_of_family_order(self):
        forward = self.wrapper_plan()
        reverse = self.plan(
            forward.stages, **dict(reversed(list(forward.families.items())))
        )
        self.assertEqual(forward.variants("v"), reverse.variants("v"))
        self.assertEqual(len(forward.variants("v")), 5)

    def test_the_cap_applies_to_a_wrapper_familys_own_tables(self):
        stages = {"v": self.stage("vs")}
        pairs = []
        for index in range(ASSEMBLE.MAX_VARIANTS + 1):
            stages[f"p{index}"] = self.stage(
                "ps", textures=[(0, "2d"), (index + 1, "2d")]
            )
            pairs.append(("v", f"p{index}"))
        plan = self.plan(stages, movie={"pairs": pairs, "stages": ["v", *stages]})
        with self.assertRaises(ASSEMBLE.Failed) as caught:
            plan.variants("v")
        self.assertEqual(caught.exception.reason, "variant_cap_exceeded")

    def test_variant_cap_failure_is_reported_by_the_assembler(self):
        work = Workspace(self)
        out, report, passed = work.run()
        self.assertTrue(passed)
        with unittest.mock.patch.object(ASSEMBLE, "MAX_VARIANTS", 1):
            out, report, passed = work.run()
        self.assertFalse(passed)
        reasons = {item["reason"] for item in failures(report, "variants")}
        self.assertEqual(reasons, {"variant_cap_exceeded"})
        self.assertFalse((out / "candidate" / "pack.toml").exists())


class FamiliesFileTests(unittest.TestCase):
    def load(self):
        return json.loads(
            (SCRIPTS / "native-shader-families.json").read_text(encoding="ascii")
        )

    def test_tracked_families_file_is_valid(self):
        doc = self.load()
        ASSEMBLE.validate_families(doc)
        names = [family["name"] for family in doc["families"]]
        self.assertEqual(sorted(names), sorted(ASSEMBLE.FAMILY_NAMES))
        for family in doc["families"]:
            self.assertEqual(family["contract"], family["name"] + ".corpus.v1")

    def test_families_file_holds_identities_and_provenance_only(self):
        doc = self.load()
        self.assertEqual(set(doc), {"schema_version", "families"})
        for family in doc["families"]:
            self.assertLessEqual(
                set(family), {"name", "contract", "pairs", "membership"}
            )
            for pair in family.get("pairs", []):
                self.assertEqual(set(pair), {"vertex", "pixel", "catalog", "entry"})
                for key in ("catalog", "entry"):
                    self.assertNotRegex(pair[key], r"[\\/:]")

    def test_families_file_rejects_mixed_membership(self):
        pair = {"vertex": "0" * 64, "pixel": "1" * 64, "catalog": "c", "entry": "e"}
        doc = {
            "schema_version": 1,
            "families": [
                {
                    "name": "scene",
                    "contract": "scene.corpus.v1",
                    "membership": "corpus",
                    "pairs": [pair],
                }
            ],
        }
        with self.assertRaises(ValueError):
            ASSEMBLE.validate_families(doc)
        doc["families"][0] = {
            "name": "panel",
            "contract": "panel.corpus.v1",
            "pairs": [{"vertex": "0" * 64, "pixel": "1" * 64}],
        }
        with self.assertRaises(ValueError):
            ASSEMBLE.validate_families(doc)


if __name__ == "__main__":
    unittest.main()
