"""Synthetic checks for the generated shader coverage gates."""

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from typing import NamedTuple
from unittest import mock

from test_extract_native_shaders import build_code, build_container

SPEC = importlib.util.spec_from_file_location(
    "check_generated_shader_coverage",
    Path(__file__).resolve().parents[1] / "check-generated-shader-coverage.py",
)
CHECK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CHECK)

FAMILY = "famx"
VF0 = (0x1000, 0x20, 0x400)
VF1 = (0x2000, 0x20, 0x800)
VF2 = (0x3000, 0x20, 0xC00)
HRESULT_FAILED = 0x80004005
W1 = (1, 0, 0, 0)
W2 = (2, 0, 0, 0)
W3 = (3, 0, 0, 0)
NOT_ENUMERATED = (9, 0, 0, 0)


def alu(n):
    return ((0x10000000 + n, 0x20000000 + n, 0x30000000 + n),)


class Shader(NamedTuple):
    stage: str
    alu: tuple
    vfetch: tuple = VF0
    cf: int = 0

    def code(self):
        return build_code(self.stage, self.alu, self.cf, self.vfetch)

    def raw(self):
        code = self.code()
        return struct.pack(f">{len(code)}I", *code)

    def word_sha(self):
        code = self.code()
        return hashlib.sha256(struct.pack(f"<{len(code)}I", *code)).hexdigest()

    def container(self):
        return build_container(
            self.stage, alu_words=self.alu, second_cf=self.cf, vfetch=self.vfetch
        )

    def fetch(self, vfetch):
        return self._replace(vfetch=vfetch)


V1 = Shader("vs", alu(1))
V2 = Shader("vs", alu(2))
P1 = Shader("ps", alu(3))
P2 = Shader("ps", alu(4))
NP = Shader("ps", alu(5))
RP = Shader("ps", alu(9))
RP2 = Shader("ps", alu(10))
NV = Shader("vs", alu(6))
OUTSIDE_VS = Shader("vs", alu(7))
EXACT_PS = Shader("ps", alu(8))
STRANGER_VS = Shader("vs", alu(20))
STRANGER_PS = Shader("ps", alu(21))


def hexword(value):
    return f"0x{value:08X}"


def list_sha(digests):
    text = "".join(f"{d}\n" for d in sorted(digests))
    return hashlib.sha256(text.encode("ascii")).hexdigest()


class Own:
    """A stage compiled in its own capture."""

    def __init__(self, shader, earlier=None, **capture):
        self.shader = shader
        self.earlier = earlier
        self.capture = capture


class Reuse:
    """A stage that compiled nothing and matches an earlier container."""

    def __init__(self, shader, phases=("generation",)):
        self.shader = shader
        self.phases = phases


INVENTORY_TOTALS = {
    "files": 3,
    "NiTriShape": 2,
    "NiTriStrips": 1,
    "NiParticleSystem": 0,
    "NiMeshParticleSystem": 0,
}
ABSENT = "absent"
UNCAPTURED = "uncaptured"


def descriptor(words, *passes, status=None, failure=None, sources=None):
    return {
        "words": words,
        "passes": list(passes),
        "status": status,
        "failure": failure,
        "sources": sources,
    }


def one_pass(vs, ps, **extra):
    return {"vs": vs, "ps": ps, **extra}


def stage_row(returned, captures=(), reused=(), digest="", uncaptured=False):
    return {
        "returned": returned,
        "emit_calls": len(captures),
        "captures": list(captures),
        "capture_count": len(captures),
        "object_word_sha256": digest,
        "reused_capture": reused[0] if reused else -1,
        "reused_captures": list(reused),
        "reuse_source_ambiguous": False,
        "reuse_basis": "container_sha256" if reused else "",
        "uncaptured": uncaptured,
    }


def container_block(shader, file):
    data, layout = shader.container()
    return {
        "status": "ok",
        "length": len(data),
        "file": file,
        "layout_ok": True,
        "layout_reason": "",
        "stage": shader.stage,
        "header": [hexword(w) for w in struct.unpack(">9I", data[:36])],
        "extent": len(data),
        "microcode_offset": layout["code_offset"],
        "microcode_size": len(shader.code()) * 4,
        "container_sha256": hashlib.sha256(data).hexdigest(),
        "microcode_sha256": hashlib.sha256(shader.raw()).hexdigest(),
        "microcode_word_sha256": shader.word_sha(),
    }


def capture_record(index, phase, shader, desc, pass_index, over):
    data, _ = shader.container()
    complete = over.get("complete", True)
    stem = f"{index:04}-{phase}-{shader.stage}"
    record = {
        "index": index,
        "phase": phase,
        "family": "error_shader" if phase == "boot" else "",
        "entry_function": "8257EE38",
        "caller": "0x8254B608",
        "entry": over.get("entry", "Main"),
        "profile": over.get("profile", f"{shader.stage}_3_0"),
        "flags": over.get("flags", 0),
        "stage": shader.stage,
        "descriptor": desc,
        "pass": pass_index,
        "complete": complete,
        "incomplete_reason": "" if complete else "in_flight",
        "overlap_descriptor": over.get("overlap", -1),
        "concurrent_boot": False,
        "source_path": "",
        "hresult": hexword(over.get("hresult", 0)),
        "errors": "",
    }
    failed_compile = over.get("hresult", 0) >= 0x80000000
    if not complete or failed_compile:
        record["container"] = {"status": "empty", "length": 0, "file": ""}
        return record, None, stem
    record["container"] = container_block(shader, f"capture/{stem}.container.bin")
    return record, data, stem


def create_record(index, phase, shader, matches=()):
    """A run mode create: filed when no compile produced its container."""
    file = "" if matches else f"create/{index:04}-{shader.stage}.container.bin"
    return {
        "index": index,
        "phase": phase,
        "entry_function": "826945E8" if shader.stage == "vs" else "826944D8",
        "stage": shader.stage,
        "caller": "0x825584DC",
        "thread": 6,
        "pointer": "0x50240E60",
        "pointer_in_image": False,
        "image_offset": 0,
        "container": container_block(shader, file),
        "compile_match": {
            "basis": "container_sha256" if matches else "no_earlier_capture",
            "capture": matches[0] if matches else -1,
            "captures": list(matches),
            "source_ambiguous": False,
        },
        "complete": True,
    }


def write_run_mode(root, boot=(), run=(), creates=(), mutate=None, boot_last=False):
    """Write a run mode harness folder: boot and run captures, then creates.

    A capture is a shader or a (shader, overrides) pair; a create is
    (phase, shader, indices of the compiles that produced its container).
    boot_last puts the boot captures after the run ones, an order no harness
    run has.
    """
    root = Path(root)
    (root / "capture").mkdir(parents=True)
    captures, files = [], {}
    phases = (("boot", boot), ("run", run))
    for phase, items in phases[::-1] if boot_last else phases:
        for item in items:
            paired = isinstance(item, tuple) and isinstance(item[-1], dict)
            shader, over = item if paired else (item, {})
            record, data, stem = capture_record(
                len(captures), phase, shader, -1, -1, over
            )
            captures.append(record)
            if data is not None:
                files[f"capture/{stem}.container.bin"] = data
    rows = []
    for index, (phase, shader, matches) in enumerate(creates):
        rows.append(create_record(index, phase, shader, matches))
        if not matches:
            files[rows[-1]["container"]["file"]] = shader.container()[0]
    incomplete = sum(not c["complete"] for c in captures)
    manifest = {
        "schema": 2,
        "mode": "run",
        "totals": {
            "captures": len(captures),
            "boot": sum(c["phase"] == "boot" for c in captures),
            "generation": 0,
            "background": 0,
            "run": sum(c["phase"] == "run" for c in captures),
            "failed_compiles": sum(
                int(c["hresult"], 16) >= 0x80000000 for c in captures
            ),
            "incomplete": incomplete,
            "incomplete_reasons": {"in_flight": incomplete} if incomplete else {},
            "overlapped": 0,
            "concurrent_boot": 0,
            "late": 0,
            "uncaptured_stages": 0,
            "descriptors": 0,
        },
        "captures": captures,
        "descriptors": [],
        "creates": rows,
    }
    summary = {
        "schema": 1,
        "result": "completed",
        "exit_code": 0,
        "run": {
            "limit_seconds": 115,
            "point_reached": True,
            "compiles_before_point": len(list(boot)),
            "compiles": len(captures),
            "creates": len(rows),
            "late_compiles": 0,
            "late_creates": 0,
            "log_stub_calls": 0,
            "guest_log_calls": 0,
            "guest_log_tail": [],
        },
        "failures": [],
    }
    if mutate:
        mutate(manifest, summary)
    for name, data in files.items():
        target = root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    (root / "capture-manifest.json").write_text(json.dumps(manifest), encoding="ascii")
    (root / "summary.json").write_text(json.dumps(summary), encoding="ascii")
    return manifest, summary


def write_run(root, descriptors, boot=(), mutate=None):
    """Write a harness output folder; returns the manifest and summary."""
    root = Path(root)
    (root / "capture").mkdir(parents=True)
    captures, files, rows = [], {}, []

    def add(phase, shader, desc, pass_index, over=None):
        record, data, stem = capture_record(
            len(captures), phase, shader, desc, pass_index, over or {}
        )
        captures.append(record)
        if data is not None:
            files[f"{stem}.container.bin"] = data
        return record["index"]

    for shader in boot:
        add("boot", shader, -1, -1)
    for position, spec in enumerate(descriptors):
        owned, pass_rows = [], []
        for pass_index, pass_spec in enumerate(spec["passes"]):
            stages = {"gs": stage_row(False)}
            for name in ("vs", "ps"):
                item = pass_spec[name]
                if isinstance(item, Own):
                    listed = []
                    if item.earlier:
                        listed.append(
                            add("generation", item.earlier, position, pass_index)
                        )
                    listed.append(
                        add(
                            "generation",
                            item.shader,
                            position,
                            pass_index,
                            item.capture,
                        )
                    )
                    owned.extend(listed)
                    stages[name] = stage_row(
                        True, listed, digest=item.shader.word_sha()
                    )
                elif isinstance(item, Reuse):
                    reused = [
                        c["index"]
                        for c in captures
                        if c["phase"] in item.phases
                        and c["container"].get("microcode_word_sha256")
                        == item.shader.word_sha()
                    ]
                    stages[name] = stage_row(
                        True, reused=reused, digest=item.shader.word_sha()
                    )
                elif item == UNCAPTURED:
                    stages[name] = stage_row(True, uncaptured=True)
                else:
                    stages[name] = stage_row(False)
            skipped = pass_spec.get("skipped", False)
            pass_failure = pass_spec.get("failure")
            if pass_failure is None:
                missing = not (stages["vs"]["returned"] and stages["ps"]["returned"])
                pass_failure = (
                    f"pass {pass_index}: slot 21 returned no vertex shader object"
                    if missing and not skipped
                    else ""
                )
            pass_rows.append(
                {
                    "index": pass_index,
                    "skipped": skipped,
                    "failure": pass_failure,
                    "stages": stages,
                    "compose": pass_spec.get("compose", 0),
                }
            )
        words = spec["words"]
        bad = (
            any(p["failure"] for p in pass_rows)
            or any(s["uncaptured"] for p in pass_rows for s in p["stages"].values())
            or any(
                not captures[i]["complete"]
                or int(captures[i]["hresult"], 16) >= 0x80000000
                for i in owned
            )
        )
        status = spec["status"] or ("failed" if spec["failure"] or bad else "ok")
        failure = spec["failure"]
        if failure is None:
            failure = "" if status == "ok" else "descriptor failed"
        rows.append(
            {
                "index": position,
                "mode": "direct",
                "name": "NiStandardMaterialDescriptor",
                "words": [hexword(w) for w in words],
                "sources": spec["sources"]
                or ["words-" + "-".join(f"{w:08x}" for w in words)],
                "status": status,
                "failure": failure,
                "split_return": 0,
                "generated": True,
                "captures": owned,
                "capture_count": len(owned),
                "passes": pass_rows,
            }
        )
    stage_uses = [
        s for row in rows for p in row["passes"] for s in p["stages"].values()
    ]
    manifest = {
        "schema": 2,
        "mode": "direct",
        "totals": {
            "captures": len(captures),
            "boot": sum(c["phase"] == "boot" for c in captures),
            "generation": sum(c["phase"] == "generation" for c in captures),
            "background": 0,
            "failed_compiles": sum(
                int(c["hresult"], 16) >= 0x80000000 for c in captures
            ),
            "incomplete": sum(not c["complete"] for c in captures),
            "incomplete_reasons": {
                "in_flight": sum(not c["complete"] for c in captures)
            }
            if any(not c["complete"] for c in captures)
            else {},
            "overlapped": sum(c["overlap_descriptor"] >= 0 for c in captures),
            "concurrent_boot": 0,
            "late": 0,
            "uncaptured_stages": sum(s["uncaptured"] for s in stage_uses),
            "descriptors": len(rows),
        },
        "captures": captures,
        "descriptors": rows,
    }
    summary = {
        "schema": 1,
        "result": "completed",
        "exit_code": 0,
        "takeover": {
            "reached": True,
            "preconditions_hold": True,
            "compiles_before": len(list(boot)),
        },
        "descriptors": [
            {
                "name": f"words-{row['index']}",
                "reason": "Explicit descriptor words",
                "descriptor_index": row["index"],
                "duplicate": False,
                "generation_ok": row["status"] == "ok",
                "words": row["words"],
            }
            for row in rows
        ],
        "generation_mode": "direct",
        "lifetime": {},
        "library_state_after_batch": {},
        "failures": [],
    }
    if mutate:
        mutate(manifest, summary)
    for name, data in files.items():
        (root / "capture" / name).write_bytes(data)
    (root / "capture-manifest.json").write_text(json.dumps(manifest), encoding="ascii")
    (root / "summary.json").write_text(json.dumps(summary), encoding="ascii")
    return manifest, summary


def edit_json(path, change):
    path = Path(path)
    doc = json.loads(path.read_text(encoding="ascii"))
    change(doc)
    path.write_text(json.dumps(doc), encoding="ascii")


class World:
    """Corpus, fixtures, stage files and enumeration for a few pairs."""

    def __init__(
        self,
        base,
        dirs=None,
        status=None,
        enumerated=None,
        members=None,
        reclassified=(),
        containers=None,
    ):
        self.base = Path(base)
        self.dirs = dirs or {"a0": (V1, P1), "a1": (V1, P1), "b0": (V2, P2)}
        self.status = status or {}
        self.counter = 0
        root = self.stage_root = self.base / "sources"
        rows = {}

        def add(shader, status, locator):
            key = (shader.stage, shader.word_sha())
            row = rows.setdefault(
                key,
                {
                    "stage": shader.stage,
                    "status": status,
                    "pack_word_sha256": shader.word_sha(),
                    "locators": [],
                },
            )
            row["locators"].append(locator)
            parts = locator.split("/")
            if len(parts) in (2, 3) and parts[0] in (FAMILY, "other"):
                target = root.joinpath(*parts)
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(shader.raw())

        for name, (vs, ps) in self.dirs.items():
            add(
                vs,
                self.status.get(vs, "unresolved"),
                f"{FAMILY}/{name}/vs.ucode.be.bin",
            )
            add(
                ps,
                self.status.get(ps, "unresolved"),
                f"{FAMILY}/{name}/ps.ucode.be.bin",
            )
        add(NV, "vertex_difference_only", "other/vs.ucode.be.bin")
        add(NP, "other_difference", "other/ps.ucode.be.bin")
        for number, shader in enumerate(reclassified):
            add(shader, "other_difference", f"other/r{number}/ps.ucode.be.bin")
        add(OUTSIDE_VS, "unresolved", "other/d9/vs.ucode.be.bin")
        add(EXACT_PS, "exact", f"{FAMILY}/z0/ps.ucode.be.bin")
        self.rows = list(rows.values())
        corpus = json.dumps(
            {
                "coverage": self.rows,
                "containers": [
                    {"sha256": container_sha(shader)}
                    for shader in ([FILE_V] if containers is None else containers)
                ],
                "sources": [
                    {"kind": "fpk", "name": "Alpha.FPK", "sha256": "a" * 64},
                    {"kind": "fpk", "name": "Beta.FPK", "sha256": "b" * 64},
                    {"kind": "image", "name": "Pic.PNG", "sha256": "c" * 64},
                ],
                "inputs": {"inventory": {"expected_fpk": ["Alpha", "beta"]}},
            }
        ).encode("ascii")
        self.corpus = self.base / "corpus.json"
        self.corpus.write_bytes(corpus)

        positive = {
            stage: [
                r["pack_word_sha256"]
                for r in self.rows
                if r["stage"] == stage
                and r["status"] == "unresolved"
                and any(loc.startswith(FAMILY + "/") for loc in r["locators"])
            ]
            for stage in ("vs", "ps")
        }
        held = {shader.word_sha() for shader in reclassified}
        negative = {
            stage: [
                r["pack_word_sha256"]
                for r in self.rows
                if r["stage"] == stage
                and r["status"] == status
                and r["pack_word_sha256"] not in held
            ]
            for stage, status in (
                ("vs", "vertex_difference_only"),
                ("ps", "other_difference"),
            )
        }
        block = lambda d: {"count": len(d), "sorted_list_sha256": list_sha(d)}  # noqa: E731
        self.fixtures_doc = {
            "schema": 1,
            "corpus_sha256": hashlib.sha256(corpus).hexdigest(),
            "family": FAMILY,
            "positive": {s: block(positive[s]) for s in positive},
            "pairs": {
                "capture_directories": len(self.dirs),
                "distinct": len(set(self.dirs.values())),
            },
            "negative": {
                "vs": {"status": "vertex_difference_only", **block(negative["vs"])},
                "ps": {"status": "other_difference", **block(negative["ps"])},
            },
        }
        if held:
            self.fixtures_doc["reclassified"] = {
                "ps": {"status": "other_difference", "digests": sorted(held)}
            }
        self.fixtures = self.base / "fixtures.json"
        self.save_fixtures()
        words = enumerated if enumerated is not None else [W1, W2]
        self.descriptors = self.base / "descriptors.json"
        self.descriptors.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "descriptors": [
                        {
                            "words": [hexword(w) for w in item],
                            "sources": [f"nif:file{item[0]}.nif/geometry0"],
                            "bases": ["derived"],
                        }
                        for item in words
                    ],
                }
            ),
            encoding="ascii",
        )
        self.descriptor_count = len(words)
        self.inventory = self.base / "inventory.json"
        self.inventory_doc = {
            "schema": 1,
            "members": [
                {"disposition": d}
                for d in (members or ["named_material", "no_geometry"])
            ],
            "archives": [
                {"name": "ALPHA.FPK", "sha256": "a" * 64},
                {"name": "Beta.FPK", "sha256": "b" * 64},
            ],
            "totals": dict(INVENTORY_TOTALS),
            "closure": {"complete": True, "failing": {}},
        }
        self.save_inventory()

    def save_inventory(self):
        doc = dict(self.inventory_doc)
        if isinstance(doc.get("closure"), dict):
            bound = {
                "descriptors_sha256": hashlib.sha256(
                    self.descriptors.read_bytes()
                ).hexdigest(),
                "descriptor_count": self.descriptor_count,
                "expected_archives": ["Alpha", "Beta"],
                "archives_held": True,
                "expected_totals": dict(INVENTORY_TOTALS),
                "totals_held": True,
            }
            doc["closure"] = {**bound, **doc["closure"]}
        self.inventory.write_text(json.dumps(doc), encoding="ascii")

    def save_fixtures(self):
        self.fixtures.write_text(json.dumps(self.fixtures_doc), encoding="ascii")

    def run(self, label, descriptors, boot=(), mutate=None):
        return write_run(self.base / label, descriptors, boot, mutate)

    def run_mode(self, label, boot=(), run=(), creates=(), **options):
        return write_run_mode(self.base / label, boot, run, creates, **options)

    def happy(self, label="r0"):
        return self.run(
            label,
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )

    def argv(self, runs, diagnostic=(), out=None):
        self.counter += 1
        out = out or f"out{self.counter}"
        argv = [
            "--corpus", str(self.corpus),
            "--fixtures", str(self.fixtures),
            "--stage-root", str(self.stage_root),
            "--descriptors", str(self.descriptors),
            "--inventory", str(self.inventory),
        ]  # fmt: skip
        for item in runs:
            argv += ["--run", str(self.base / item)]
        for item in diagnostic:
            argv += ["--diagnostic-run", str(self.base / item)]
        return argv + ["--out", str(self.base / out)]

    def check(self, runs=("r0",), diagnostic=(), out=None):
        argv = self.argv(runs, diagnostic, out)
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = CHECK.main(argv)
        out_dir = Path(argv[-1])
        report = None
        if (out_dir / "coverage.json").exists():
            report = json.loads((out_dir / "coverage.json").read_text(encoding="ascii"))
        return code, report, stderr.getvalue(), out_dir


class WorldCase(unittest.TestCase):
    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.base = Path(holder.name)

    def world(self, **options):
        return World(self.base, **options)

    def link_directory(self, link, target):
        try:
            os.symlink(target, link, target_is_directory=True)
        except (OSError, NotImplementedError):
            command = ["cmd", "/c", "mklink", "/J", str(link), str(target)]
            if (
                os.name != "nt"
                or subprocess.run(command, capture_output=True).returncode
            ):
                self.skipTest("directory links are not available")
        self.addCleanup(os.rmdir, link)

    def passes(self, world, **runs):
        code, report, _, _ = world.check(**runs)
        self.assertEqual(code, 0)
        return report

    def failing(self, world, **runs):
        code, report, _, _ = world.check(**runs)
        self.assertEqual(code, 1)
        return report

    def unusable(self, world, message, **runs):
        code, report, stderr, out_dir = world.check(**runs)
        self.assertEqual(code, 2, stderr)
        self.assertIn(message, stderr)
        self.assertFalse(out_dir.exists())


def pass_defects(report):
    clause = report["closure"]["clauses"]["d_passes_returned_clean"]
    return [text for item in clause["defective"] for text in item["defects"]]


def failing_clauses(report):
    return [k for k, c in report["closure"]["clauses"].items() if not c["passed"]]


def uninspectable_at(report):
    return [
        (item["descriptor"], item["stage"])
        for item in report["negative"]["uninspectable"]
    ]


class GatePassTests(WorldCase):
    def test_all_gates_pass_and_kinds_are_reported_separately(self):
        world = self.world()
        world.happy()
        report = self.passes(world)
        self.assertEqual(
            report["verdict"],
            {
                "positive": True,
                "pairing": True,
                "negative": True,
                "closure": True,
                "passed": True,
            },
        )
        vs = report["positive"]["vs"]
        self.assertEqual(
            (vs["total"], vs["exact"], vs["equal_outside_vertex_fetch"], vs["missing"]),
            (2, 1, 1, 0),
        )
        ps = report["positive"]["ps"]
        self.assertEqual((ps["total"], ps["exact"], ps["missing"]), (2, 2, 0))
        self.assertEqual(
            report["pinned"],
            {
                "positive_vs": 2,
                "positive_ps": 2,
                "negative_vs": 1,
                "negative_ps": 1,
                "reclassified_ps": 0,
                "capture_directories": 3,
                "distinct_pairs": 2,
            },
        )
        self.assertEqual(report["pairing"]["paired"], 2)
        self.assertEqual(report["negative"]["hits"], [])
        self.assertEqual(report["fixture_conflicts"], [])

    def test_outside_fetch_match_names_the_differing_instruction(self):
        world = self.world()
        world.happy()
        report = self.passes(world)
        target = {t["digest"]: t for t in report["positive"]["vs"]["targets"]}[
            V2.word_sha()
        ]
        self.assertEqual(target["kind"], "equal_outside_vertex_fetch")
        self.assertEqual(target["exact_locations"], [])
        (candidate,) = target["outside_fetch_candidates"]
        self.assertEqual(candidate["digest"], V2.fetch(VF1).word_sha())
        self.assertEqual(candidate["slots"], [1])
        self.assertEqual(candidate["differing_dwords"], 2)
        self.assertEqual(candidate["fields"], ["dst_register", "offset"])
        self.assertEqual(
            candidate["locations"],
            [
                {
                    "run": "r0",
                    "descriptor": 1,
                    "words": "00000002:00000000:00000000:00000000",
                    "pass": 0,
                    "via": "capture",
                    "capture": 2,
                    "origin_descriptor": 1,
                    "origin_pass": 0,
                }
            ],
        )

    def test_pairs_report_descriptor_words_sources_pass_and_kinds(self):
        world = self.world()
        world.happy()
        report = self.passes(world)
        pairs = {p["vs"]: p for p in report["pairing"]["pairs"]}
        self.assertEqual(pairs[V1.word_sha()]["capture_directories"], ["a0", "a1"])
        (entry,) = pairs[V1.word_sha()]["passes"]
        self.assertEqual(
            entry,
            {
                "run": "r0",
                "descriptor": 0,
                "words": "00000001:00000000:00000000:00000000",
                "enumerated": True,
                "sources": ["nif:file1.nif/geometry0"],
                "bases": ["derived"],
                "pass": 0,
                "vs": {"kind": "exact", "via": "capture"},
                "ps": {"kind": "exact", "via": "capture"},
            },
        )
        (entry,) = pairs[V2.word_sha()]["passes"]
        self.assertEqual(
            entry["vs"], {"kind": "equal_outside_vertex_fetch", "via": "capture"}
        )
        self.assertEqual(entry["descriptor"], 1)

    def test_runs_in_either_order_give_identical_files(self):
        world = self.world()
        world.happy("r0")
        world.run(
            "r1",
            [descriptor(W3, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
        )
        world.descriptors.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "descriptors": [
                        {"words": [hexword(w) for w in item], "sources": []}
                        for item in (W1, W2, W3)
                    ],
                }
            ),
            encoding="ascii",
        )
        world.descriptor_count = 3
        world.save_inventory()
        outs = []
        for runs in (("r0", "r1"), ("r1", "r0"), ("r0", "r1")):
            code, _, _, out_dir = world.check(runs=runs)
            self.assertEqual(code, 0)
            outs.append(
                [(out_dir / n).read_bytes() for n in ("coverage.json", "coverage.md")]
            )
        self.assertEqual(outs[0], outs[1])
        self.assertEqual(outs[0], outs[2])

    def test_outputs_hold_no_paths_and_are_ascii(self):
        world = self.world()
        world.happy()
        _, _, _, out_dir = world.check()
        for name in ("coverage.json", "closure.json", "coverage.md"):
            text = (out_dir / name).read_bytes().decode("ascii")
            self.assertNotIn(str(self.base), text)
            self.assertNotIn(self.base.name, text)
        self.assertEqual(
            sorted(p.name for p in out_dir.iterdir()),
            ["closure.json", "coverage.json", "coverage.md"],
        )

    def test_explicit_run_label_replaces_the_folder_base_name(self):
        world = self.world()
        world.happy("r0")
        argv = world.argv(["r0"])
        index = argv.index("--run") + 1
        argv[index] = "labelled=" + argv[index]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(CHECK.main(argv), 0)
        report = json.loads(
            (Path(argv[-1]) / "coverage.json").read_text(encoding="ascii")
        )
        self.assertEqual([r["run"] for r in report["inputs"]["runs"]], ["labelled"])


class PositiveGateTests(WorldCase):
    def test_missing_ps_stage_is_listed_by_digest_and_directories(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        report = self.failing(world)
        self.assertFalse(report["verdict"]["positive"])
        missing = [
            t for t in report["positive"]["ps"]["targets"] if t["kind"] == "missing"
        ]
        self.assertEqual(
            [(t["digest"], t["capture_directories"]) for t in missing],
            [(P2.word_sha(), ["b0"])],
        )
        self.assertEqual(report["positive"]["ps"]["missing"], 1)

    def test_vs_differing_outside_vertex_fetch_is_missing(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(Shader("vs", alu(30), VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        vs = report["positive"]["vs"]
        self.assertEqual(
            (vs["exact"], vs["equal_outside_vertex_fetch"], vs["missing"]), (1, 0, 1)
        )
        self.assertFalse(report["pairing"]["passed"])

    def test_vs_with_other_control_flow_words_is_missing(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)._replace(cf=1)), Own(P2))),
            ],
        )
        vs = self.failing(world)["positive"]["vs"]
        self.assertEqual(vs["missing"], 1)

    def test_boot_captures_are_not_generated_stages(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
            boot=[P2],
        )
        report = self.failing(world)
        self.assertEqual(report["positive"]["ps"]["missing"], 1)
        self.assertEqual(report["inputs"]["runs"][0]["captures_by_phase"]["boot"], 1)

    def test_every_candidate_is_listed_when_matches_are_ambiguous(self):
        v1b = Shader("vs", alu(1), VF2)
        world = self.world(dirs={"a0": (V1, P1), "c0": (v1b, P2)})
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V1.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.passes(world)
        targets = {t["digest"]: t for t in report["positive"]["vs"]["targets"]}
        first = targets[V1.word_sha()]
        self.assertEqual(first["kind"], "exact")
        self.assertEqual(
            [c["digest"] for c in first["outside_fetch_candidates"]],
            [V1.fetch(VF1).word_sha()],
        )
        second = targets[v1b.word_sha()]
        self.assertEqual(
            sorted(c["digest"] for c in second["outside_fetch_candidates"]),
            sorted([V1.word_sha(), V1.fetch(VF1).word_sha()]),
        )
        self.assertTrue(second["multiple_outside_fetch_candidates"])
        multiple = {
            m["digest"]: [(t["target"], t["kind"]) for t in m["targets"]]
            for m in report["positive"]["generated_matching_multiple_targets"]
        }
        self.assertEqual(
            multiple[V1.fetch(VF1).word_sha()],
            sorted(
                [
                    (V1.word_sha(), "equal_outside_vertex_fetch"),
                    (v1b.word_sha(), "equal_outside_vertex_fetch"),
                ]
            ),
        )


class PairingGateTests(WorldCase):
    def test_stages_from_different_passes_do_not_pair(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(STRANGER_PS))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Own(STRANGER_VS), Own(P1))),
            ],
        )
        report = self.failing(world, runs=("r0",))
        self.assertFalse(report["pairing"]["passed"])
        self.assertTrue(report["positive"]["passed"])
        pair = {p["vs"]: p for p in report["pairing"]["pairs"]}[V1.word_sha()]
        self.assertFalse(pair["paired"])
        self.assertEqual(
            [(e["descriptor"], e["pass"], e["vs"]["kind"]) for e in pair["vs_alone"]],
            [(0, 0, "exact")],
        )
        self.assertEqual(
            [(e["descriptor"], e["pass"], e["ps"]["kind"]) for e in pair["ps_alone"]],
            [(2, 0, "exact")],
        )
        self.assertEqual(report["pairing"]["unpaired"], 1)

    def test_two_passes_of_one_descriptor_do_not_pair(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(STRANGER_PS)),
                    one_pass(Own(STRANGER_VS), Own(P1)),
                ),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        pair = {p["vs"]: p for p in report["pairing"]["pairs"]}[V1.word_sha()]
        self.assertFalse(pair["paired"])
        self.assertEqual([e["pass"] for e in pair["vs_alone"]], [0])
        self.assertEqual([e["pass"] for e in pair["ps_alone"]], [1])

    def test_container_reuse_satisfies_a_pair(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Reuse(V1), Reuse(P1))),
            ],
        )
        report = self.passes(world)
        pair = {p["vs"]: p for p in report["pairing"]["pairs"]}[V1.word_sha()]
        self.assertEqual(
            [(e["descriptor"], e["vs"]["via"], e["ps"]["via"]) for e in pair["passes"]],
            [(0, "capture", "capture"), (2, "reuse", "reuse")],
        )

    def test_a_pair_found_only_through_reuse_is_paired(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(STRANGER_PS))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Reuse(V1), Own(P1))),
            ],
        )
        report = self.passes(world)
        self.assertTrue(report["pairing"]["passed"])
        pair = {p["vs"]: p for p in report["pairing"]["pairs"]}[V1.word_sha()]
        self.assertEqual(
            [(e["descriptor"], e["vs"]["via"], e["ps"]["via"]) for e in pair["passes"]],
            [(2, "reuse", "capture")],
        )

    def test_pair_stage_in_another_run_does_not_pair(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(STRANGER_PS)))])
        world.run(
            "r1",
            [
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Own(STRANGER_VS), Own(P1))),
            ],
        )
        report = self.failing(world, runs=("r0", "r1"))
        pair = {p["vs"]: p for p in report["pairing"]["pairs"]}[V1.word_sha()]
        self.assertFalse(pair["paired"])
        self.assertEqual([e["run"] for e in pair["vs_alone"]], ["r0"])
        self.assertEqual([e["run"] for e in pair["ps_alone"]], ["r1"])


class NegativeGateTests(WorldCase):
    def descriptors(self, extra):
        return [
            descriptor(W1, one_pass(Own(V1), Own(P1))),
            descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            extra,
        ]

    def test_exact_negative_stage_fails_the_gate(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0", self.descriptors(descriptor(W3, one_pass(Own(STRANGER_VS), Own(NP))))
        )
        report = self.failing(world)
        self.assertFalse(report["verdict"]["negative"])
        self.assertTrue(report["verdict"]["positive"])
        (hit,) = report["negative"]["hits"]
        self.assertEqual((hit["kind"], hit["stage"]), ("exact", "ps"))
        self.assertEqual(hit["generated"], NP.word_sha())
        self.assertEqual(hit["negative"]["status"], "other_difference")
        self.assertEqual(hit["locations"][0]["descriptor"], 2)

    def test_negative_vs_equal_outside_vertex_fetch_fails_the_gate(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            self.descriptors(
                descriptor(W3, one_pass(Own(NV.fetch(VF1)), Own(STRANGER_PS)))
            ),
        )
        report = self.failing(world)
        (hit,) = report["negative"]["hits"]
        self.assertEqual(
            (hit["kind"], hit["stage"]), ("equal_outside_vertex_fetch", "vs")
        )
        self.assertEqual(hit["negative"]["digest"], NV.word_sha())
        self.assertEqual(hit["slots"], [1])

    def test_negative_vs_differing_outside_fetch_is_not_a_hit(self):
        world = self.world(enumerated=[W1, W2, W3])
        other = Shader("vs", alu(6), VF1, cf=1)
        world.run(
            "r0",
            self.descriptors(descriptor(W3, one_pass(Own(other), Own(STRANGER_PS)))),
        )
        report = self.passes(world)
        self.assertEqual(report["negative"]["hits"], [])

    def test_boot_capture_equal_to_a_negative_stage_is_not_a_hit(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[NP],
        )
        self.passes(world)

    def test_fixture_conflict_names_pair_and_negative_row(self):
        world = self.world(
            dirs={"a0": (V1, P1), "a1": (V1, P1), "b0": (V2, NP)},
            status={NP: "other_difference"},
        )
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(NP))),
            ],
        )
        report = self.failing(world)
        self.assertEqual(
            report["verdict"],
            {
                "positive": True,
                "pairing": True,
                "negative": False,
                "closure": True,
                "passed": False,
            },
        )
        (conflict,) = report["fixture_conflicts"]
        self.assertEqual(
            conflict["pair"],
            {"vs": V2.word_sha(), "ps": NP.word_sha(), "capture_directories": ["b0"]},
        )
        self.assertEqual((conflict["stage"], conflict["kind"]), ("ps", "exact"))
        self.assertEqual(conflict["negative"]["digest"], NP.word_sha())
        self.assertEqual(conflict["negative"]["status"], "other_difference")
        self.assertEqual(conflict["negative"]["locator_count"], 2)
        (hit,) = report["negative"]["hits"]
        self.assertEqual(hit["generated"], NP.word_sha())

    def test_fixture_conflict_without_the_stage_generated_leaves_negative_clean(self):
        world = self.world(
            dirs={"a0": (V1, P1), "b0": (V2, NP)}, status={NP: "other_difference"}
        )
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        report = self.failing(world)
        self.assertTrue(report["verdict"]["negative"])
        self.assertEqual(len(report["fixture_conflicts"]), 1)
        self.assertFalse(report["pairing"]["passed"])

    def test_pair_vs_equal_outside_fetch_to_a_negative_vs_is_a_conflict(self):
        world = self.world(dirs={"a0": (V1, P1), "b0": (NV.fetch(VF1), P2)})
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))])
        report = self.failing(world)
        (conflict,) = report["fixture_conflicts"]
        self.assertEqual(
            (conflict["stage"], conflict["kind"]), ("vs", "equal_outside_vertex_fetch")
        )
        self.assertEqual(conflict["negative"]["digest"], NV.word_sha())


class ReclassifiedTests(WorldCase):
    PAIRED = {"a0": (V1, P1), "a1": (V1, P1), "b0": (V2, RP)}

    def paired_world(self, **options):
        return self.world(
            dirs=self.PAIRED,
            status={RP: "other_difference"},
            reclassified=[RP],
            **options,
        )

    def descriptors(self, ps):
        return [
            descriptor(W1, one_pass(Own(V1), Own(P1))),
            descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(ps))),
        ]

    def test_generated_reclassified_row_passes_and_is_counted(self):
        world = self.paired_world()
        world.run("r0", self.descriptors(RP))
        report = self.passes(world)
        self.assertEqual(report["negative"]["hits"], [])
        self.assertEqual(report["fixture_conflicts"], [])
        self.assertEqual(report["pinned"]["negative_ps"], 1)
        self.assertEqual(report["pinned"]["reclassified_ps"], 1)
        block = report["positive"]["reclassified_ps"]
        self.assertEqual((block["total"], block["exact"], block["missing"]), (1, 1, 0))
        (target,) = block["targets"]
        self.assertEqual(target["digest"], RP.word_sha())
        self.assertEqual(target["status"], "other_difference")
        self.assertEqual(target["capture_directories"], ["b0"])
        self.assertEqual(target["exact_locations"][0]["descriptor"], 1)
        code, _, _, out = world.check(out="again")
        self.assertIn(
            "- reclassified ps: 1 exact, 0 missing of 1",
            (out / "coverage.md").read_text(encoding="ascii"),
        )

    def test_ordinary_negative_ps_still_fails_beside_a_reclassified_one(self):
        world = self.paired_world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            self.descriptors(RP)
            + [descriptor(W3, one_pass(Own(STRANGER_VS), Own(NP)))],
        )
        report = self.failing(world)
        self.assertFalse(report["verdict"]["negative"])
        self.assertTrue(report["verdict"]["positive"])
        (hit,) = report["negative"]["hits"]
        self.assertEqual(hit["generated"], NP.word_sha())

    def test_reclassified_row_no_descriptor_generates_fails_the_positive_gate(self):
        world = self.world(reclassified=[RP])
        world.happy()
        report = self.failing(world)
        self.assertFalse(report["verdict"]["positive"])
        self.assertTrue(report["verdict"]["negative"])
        self.assertTrue(report["verdict"]["pairing"])
        block = report["positive"]["reclassified_ps"]
        self.assertEqual((block["exact"], block["missing"]), (0, 1))
        self.assertEqual(block["targets"][0]["kind"], "missing")

    def test_reclassified_row_generated_only_by_an_unenumerated_descriptor_is_missing(
        self,
    ):
        world = self.world(reclassified=[RP], enumerated=[W1, W2])
        world.run(
            "r0",
            self.descriptors(P2)
            + [descriptor(W3, one_pass(Own(STRANGER_VS), Own(RP)))],
        )
        report = self.failing(world)
        self.assertEqual(report["positive"]["reclassified_ps"]["missing"], 1)
        self.assertFalse(report["verdict"]["positive"])

    def test_two_reclassified_rows_pass_and_are_counted(self):
        world = self.world(
            dirs={**self.PAIRED, "c0": (V1, RP2)},
            status={RP: "other_difference", RP2: "other_difference"},
            reclassified=[RP, RP2],
            enumerated=[W1, W2, W3],
        )
        world.run(
            "r0",
            self.descriptors(RP) + [descriptor(W3, one_pass(Own(V1), Own(RP2)))],
        )
        report = self.passes(world)
        self.assertEqual(report["pinned"]["reclassified_ps"], 2)
        block = report["positive"]["reclassified_ps"]
        self.assertEqual((block["total"], block["exact"], block["missing"]), (2, 2, 0))

    def test_run_mode_source_does_not_credit_a_reclassified_row(self):
        world = self.world(reclassified=[RP])
        world.happy()
        world.run_mode("m0", run=(RP,), creates=[("run", RP, (0,))])
        report = self.failing(world, runs=("r0", "m0"))
        self.assertFalse(report["verdict"]["positive"])
        self.assertEqual(report["positive"]["reclassified_ps"]["missing"], 1)

    def test_diagnostic_run_closes_a_reclassified_gap_without_passing_the_gate(self):
        world = self.world(reclassified=[RP])
        world.happy()
        world.run(
            "diag", [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(RP)))]
        )
        report = self.failing(world, diagnostic=("diag",))
        self.assertFalse(report["verdict"]["positive"])
        self.assertEqual(report["positive"]["reclassified_ps"]["missing"], 1)
        diagnostic = report["diagnostic"]
        (stage,) = diagnostic["stages"]
        self.assertEqual((stage["stage"], stage["digest"]), ("ps", RP.word_sha()))
        (found,) = stage["reproduced_by"]
        self.assertEqual(found["words"], "00000009:00000000:00000000:00000000")
        self.assertEqual(
            (diagnostic["stages_closed"], diagnostic["stages_open"]), (1, 0)
        )

    def test_reclassified_row_nothing_reproduces_stays_open_in_the_diagnostic(self):
        world = self.world(reclassified=[RP])
        world.happy()
        report = self.failing(world)
        self.assertEqual(report["diagnostic"]["stages_open"], 1)

    def test_damaged_reclassified_stage_file_is_refused(self):
        for name, damage in (
            ("differs", lambda path: path.write_bytes(P1.raw())),
            ("missing", lambda path: path.unlink()),
        ):
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base, reclassified=[RP])
                damage(world.stage_root / "other" / "r0" / "ps.ucode.be.bin")
                world.happy()
                self.unusable(world, "negative ps " + RP.word_sha())


class DiagnosticTests(WorldCase):
    def test_diagnostic_run_never_satisfies_a_gate(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        world.run(
            "diag", [descriptor(NOT_ENUMERATED, one_pass(Own(V2.fetch(VF2)), Own(P2)))]
        )
        report = self.failing(world, diagnostic=("diag",))
        self.assertEqual(report["positive"]["ps"]["missing"], 1)
        self.assertEqual(report["pairing"]["unpaired"], 1)
        self.assertTrue(report["closure"]["passed"])
        self.assertEqual(report["inputs"]["runs"][0]["run"], "r0")
        self.assertEqual(
            [r["run"] for r in report["inputs"]["diagnostic_runs"]], ["diag"]
        )

    def test_diagnostic_report_names_the_descriptor_that_would_close_the_gap(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        world.run(
            "diag", [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(P2)))]
        )
        report = self.failing(world, diagnostic=("diag",))
        diagnostic = report["diagnostic"]
        self.assertEqual(
            [(s["stage"], s["digest"]) for s in diagnostic["stages"]],
            [("ps", P2.word_sha())],
        )
        (found,) = diagnostic["stages"][0]["reproduced_by"]
        self.assertEqual(
            found,
            {
                "run": "diag",
                "descriptor": 0,
                "words": "00000009:00000000:00000000:00000000",
                "enumerated": False,
                "sources": [],
                "bases": [],
                "pass": 0,
                "kind": "exact",
            },
        )
        (pair,) = diagnostic["pairs"]
        self.assertEqual(pair["paired_by"], [])
        self.assertEqual(
            [e["words"] for e in pair["ps_alone"]],
            ["00000009:00000000:00000000:00000000"],
        )
        self.assertEqual(
            (diagnostic["stages_closed"], diagnostic["pairs_open"]), (1, 1)
        )

    def test_diagnostic_lines_in_the_markdown_carry_the_bases(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        world.run(
            "diag",
            [
                descriptor(W1, one_pass(Own(STRANGER_VS), Own(P2))),
                descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(P2))),
            ],
        )
        code, _, _, out = world.check(diagnostic=("diag",))
        self.assertEqual(code, 1)
        lines = (out / "coverage.md").read_text(encoding="ascii").splitlines()
        reproduced = [x for x in lines if "reproduced by" in x]
        self.assertTrue(reproduced)
        self.assertTrue(all("bases " in x for x in reproduced), reproduced)
        self.assertTrue(any("bases derived)" in x for x in reproduced), reproduced)
        self.assertTrue(any("bases none)" in x for x in reproduced), reproduced)

    def test_diagnostic_pair_closure_is_reported(self):
        world = self.world()
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))])
        world.run(
            "diag",
            [descriptor(NOT_ENUMERATED, one_pass(Own(V2.fetch(VF1)), Own(P2)))],
        )
        report = self.failing(world, diagnostic=("diag",))
        diagnostic = report["diagnostic"]
        self.assertEqual(diagnostic["stages_closed"], 2)
        (pair,) = diagnostic["pairs"]
        self.assertEqual([e["descriptor"] for e in pair["paired_by"]], [0])
        self.assertEqual(diagnostic["pairs_closed"], 1)

    def test_diagnostic_descriptors_do_not_fail_the_closure_gate(self):
        world = self.world()
        world.happy()
        world.run(
            "diag",
            [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
            mutate=lambda manifest, summary: summary.update(result="failed"),
        )
        report = self.passes(world, diagnostic=("diag",))
        self.assertTrue(report["closure"]["passed"])


class ClosureGateTests(WorldCase):
    def clause(self, report, name):
        return report["closure"]["clauses"][name]

    def only_failed(self, report, name):
        failed = [k for k, c in report["closure"]["clauses"].items() if not c["passed"]]
        self.assertEqual(failed, [name])
        self.assertFalse(report["verdict"]["closure"])

    def test_incomplete_enumerator_closure_fails_clause_a(self):
        world = self.world(members=["named_material", "unknown_mapping"])
        world.inventory_doc["closure"] = {
            "complete": False,
            "failing": {"decode_failed": 1, "unknown_mapping": 2},
        }
        world.save_inventory()
        world.happy()
        report = self.failing(world)
        self.only_failed(report, "a_inventory_complete")
        clause = self.clause(report, "a_inventory_complete")
        self.assertEqual(clause["failing"], {"decode_failed": 1, "unknown_mapping": 2})
        self.assertFalse(clause["complete"])
        self.assertEqual(clause["members"], 2)

    def test_closure_not_complete_without_failing_classes_fails_clause_a(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": False, "failing": {}}
        world.save_inventory()
        world.happy()
        report = self.failing(world)
        self.only_failed(report, "a_inventory_complete")
        self.assertEqual(self.clause(report, "a_inventory_complete")["failing"], {})

    def test_complete_closure_with_failing_classes_fails_clause_a(self):
        world = self.world()
        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {"word_mismatch": 1},
        }
        world.save_inventory()
        world.happy()
        report = self.failing(world)
        self.only_failed(report, "a_inventory_complete")
        self.assertEqual(
            self.clause(report, "a_inventory_complete")["failing"], {"word_mismatch": 1}
        )

    def test_complete_closure_passes_clause_a(self):
        world = self.world()
        world.happy()
        clause = self.clause(self.passes(world), "a_inventory_complete")
        self.assertEqual(
            clause,
            {
                "passed": True,
                "complete": True,
                "failing": {},
                "members": 2,
                "census_held": True,
                "totals_reconciled": True,
            },
        )

    def test_unrun_enumerated_descriptor_fails_clause_b(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.happy()
        report = self.failing(world)
        self.only_failed(report, "b_enumerated_run_once")
        (problem,) = self.clause(report, "b_enumerated_run_once")["problems"]
        self.assertEqual(
            problem,
            {
                "words": "00000003:00000000:00000000:00000000",
                "sources": ["nif:file3.nif/geometry0"],
                "problem": "missing",
            },
        )

    def test_descriptor_in_two_runs_fails_clause_b(self):
        world = self.world()
        world.happy("r0")
        world.run("r1", [descriptor(W1, one_pass(Own(V1), Own(P1)))])
        report = self.failing(world, runs=("r0", "r1"))
        self.only_failed(report, "b_enumerated_run_once")
        (problem,) = self.clause(report, "b_enumerated_run_once")["problems"]
        self.assertEqual(
            (problem["problem"], problem["rows"]), ("repeated", ["r0#0", "r1#0"])
        )

    def test_descriptor_twice_in_one_run_fails_clause_b(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        self.only_failed(report, "b_enumerated_run_once")

    def test_descriptor_status_not_ok_fails_clause_b(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    status="failed",
                    failure="slot 24 returned 1",
                ),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        self.only_failed(report, "b_enumerated_run_once")
        (problem,) = self.clause(report, "b_enumerated_run_once")["problems"]
        self.assertEqual((problem["problem"], problem["status"]), ("not_ok", "failed"))

    def test_descriptor_failure_text_fails_clause_b(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    status="failed",
                    failure="rejected",
                ),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        self.only_failed(report, "b_enumerated_run_once")
        (problem,) = self.clause(report, "b_enumerated_run_once")["problems"]
        self.assertTrue(problem["failure"])

    def test_ok_descriptor_without_passes_is_refused(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        self.unusable(world, "ok descriptor has no pass")

    def test_unenumerated_run_descriptor_fails_clause_c(self):
        world = self.world()
        world.happy()
        world.run(
            "r1",
            [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
        )
        report = self.failing(world, runs=("r0", "r1"))
        self.only_failed(report, "c_no_unenumerated_descriptor")
        self.assertEqual(
            self.clause(report, "c_no_unenumerated_descriptor")["descriptors"],
            [
                {
                    "run": "r1",
                    "descriptor": 0,
                    "words": "00000009:00000000:00000000:00000000",
                }
            ],
        )

    def defect_report(self, vs=None, ps=None, **extra):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(vs or Own(V1), ps or Own(P1), **extra)),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        return self.failing(world)

    def defects(self, report):
        (item,) = self.clause(report, "d_passes_returned_clean")["defective"]
        return item["defects"]

    def test_failed_hresult_fails_clause_d_and_e(self):
        report = self.defect_report(vs=Own(V1, hresult=HRESULT_FAILED))
        self.assertEqual(self.defects(report), ["capture 0 HRESULT 0x80004005"])
        self.assertFalse(self.clause(report, "e_totals_and_summaries")["passed"])
        self.assertFalse(report["positive"]["passed"])

    def test_wrong_entry_fails_clause_d(self):
        report = self.defect_report(ps=Own(P1, entry="main"))
        self.assertEqual(self.defects(report), ["capture 1 entry 'main'"])
        self.only_failed(report, "d_passes_returned_clean")

    def test_wrong_profile_fails_clause_d(self):
        report = self.defect_report(vs=Own(V1, profile="vs_2_0"))
        self.assertEqual(self.defects(report), ["capture 0 profile 'vs_2_0'"])
        self.only_failed(report, "d_passes_returned_clean")

    def test_nonzero_flags_fail_clause_d(self):
        report = self.defect_report(ps=Own(P1, flags=4))
        self.assertEqual(self.defects(report), ["capture 1 flags 4"])
        self.only_failed(report, "d_passes_returned_clean")

    def test_unreturned_stage_fails_clause_d(self):
        report = self.defect_report(vs=ABSENT)
        self.assertIn("vs not returned", self.defects(report))
        self.assertIn("vs has no capture or container reuse", self.defects(report))

    def test_uncaptured_stage_fails_clause_d_and_e(self):
        report = self.defect_report(ps=UNCAPTURED)
        self.assertEqual(
            self.defects(report),
            ["ps has no capture or container reuse", "ps uncaptured"],
        )
        self.assertIn(
            "uncaptured_stages=1",
            self.clause(report, "e_totals_and_summaries")["runs"][0]["issues"],
        )

    def test_skipped_pass_fails_clause_d(self):
        report = self.defect_report(vs=ABSENT, ps=ABSENT, skipped=True)
        self.assertIn("pass skipped", self.defects(report))
        self.only_failed(report, "d_passes_returned_clean")

    def test_failed_pass_fails_clause_d(self):
        report = self.defect_report(failure="program declined")
        self.assertEqual(self.defects(report), ["pass failed"])
        failed = [k for k, c in report["closure"]["clauses"].items() if not c["passed"]]
        self.assertEqual(failed, ["b_enumerated_run_once", "d_passes_returned_clean"])

    def test_incomplete_capture_fails_clause_d_and_e(self):
        report = self.defect_report(vs=Own(V1, complete=False))
        self.assertEqual(self.defects(report), ["capture 0 incomplete"])
        self.assertEqual(
            self.clause(report, "e_totals_and_summaries")["runs"],
            [{"run": "r0", "issues": ["incomplete=1"]}],
        )
        self.assertEqual(report["positive"]["vs"]["exact"], 0)

    def test_unclaimed_overlapped_capture_fails_clause_e(self):
        def mark(manifest, summary):
            manifest["captures"][0]["overlap_descriptor"] = 1
            manifest["totals"]["overlapped"] = 1

        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[V1],
            mutate=mark,
        )
        report = self.failing(world)
        self.only_failed(report, "e_totals_and_summaries")
        self.assertEqual(
            self.clause(report, "e_totals_and_summaries")["runs"][0]["issues"],
            ["overlapped=1"],
        )

    def edited_run(self, mutate):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            mutate=mutate,
        )
        return self.failing(world)

    def issues(self, report):
        self.only_failed(report, "e_totals_and_summaries")
        (item,) = self.clause(report, "e_totals_and_summaries")["runs"]
        return item["issues"]

    def test_late_entries_fail_clause_e(self):
        report = self.edited_run(lambda m, s: m["totals"].update(late=2))
        self.assertEqual(self.issues(report), ["late=2"])

    def test_incomplete_summary_result_fails_clause_e(self):
        report = self.edited_run(lambda m, s: s.update(result="failed"))
        self.assertEqual(self.issues(report), ["result=failed"])

    def test_nonzero_exit_code_fails_clause_e(self):
        report = self.edited_run(lambda m, s: s.update(exit_code=3))
        self.assertEqual(self.issues(report), ["exit_code=3"])

    def test_summary_failures_fail_clause_e(self):
        report = self.edited_run(lambda m, s: s.update(failures=["x", "y"]))
        self.assertEqual(self.issues(report), ["failures=2"])


class UnusableInputTests(WorldCase):
    def test_stock_mode_is_refused(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m.update(mode="stock"),
        )
        self.unusable(world, "stock mode is refused")

    def test_unknown_mode_is_refused(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m.update(mode="replay"),
        )
        self.unusable(world, "unknown generation mode")

    def test_summary_mode_must_match_the_manifest(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: s.update(generation_mode="stock"),
        )
        self.unusable(world, "summary generation mode differs")

    def test_descriptor_row_mode_must_match(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["descriptors"][0].update(mode="stock"),
        )
        self.unusable(world, "descriptor mode differs")

    def test_manifest_digest_disagreeing_with_the_container_file(self):
        world = self.world()
        world.happy()
        path = world.base / "r0" / "capture" / "0000-generation-vs.container.bin"
        data = bytearray(path.read_bytes())
        data[-1] ^= 1
        path.write_bytes(bytes(data))
        self.unusable(world, "container SHA-256 differs from the file on disk")

    def test_manifest_microcode_word_digest_disagreeing_with_the_file(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0]["container"].update(
                microcode_word_sha256="0" * 64
            ),
        )
        self.unusable(world, "microcode_word_sha256 differs from the file")

    def test_container_length_disagreeing_with_the_file(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0]["container"].update(length=7),
        )
        self.unusable(world, "container length differs")

    def test_missing_container_file(self):
        world = self.world()
        world.happy()
        (world.base / "r0" / "capture" / "0001-generation-ps.container.bin").unlink()
        self.unusable(world, "not a file")

    def test_container_file_name_must_follow_the_capture_stem(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0]["container"].update(
                file="capture/../escape.bin"
            ),
        )
        self.unusable(world, "container file name does not follow the capture stem")

    def test_container_rejected_by_the_extractor(self):
        world = self.world()
        world.happy()
        path = world.base / "r0" / "capture" / "0000-generation-vs.container.bin"
        path.write_bytes(b"\0" * 64)

        def fix(doc):
            doc["captures"][0]["container"]["container_sha256"] = hashlib.sha256(
                b"\0" * 64
            ).hexdigest()
            doc["captures"][0]["container"]["length"] = 64

        edit_json(world.base / "r0" / "capture-manifest.json", fix)
        self.unusable(world, "contradicts the container bytes")

    def test_container_with_trailing_bytes(self):
        world = self.world()
        world.happy()
        path = world.base / "r0" / "capture" / "0000-generation-vs.container.bin"
        data = path.read_bytes() + b"\0\0\0\0"
        path.write_bytes(data)

        def fix(doc):
            doc["captures"][0]["container"]["container_sha256"] = hashlib.sha256(
                data
            ).hexdigest()
            doc["captures"][0]["container"]["length"] = len(data)

        edit_json(world.base / "r0" / "capture-manifest.json", fix)
        self.unusable(world, "trailing bytes")

    def test_capture_folder_linked_outside_the_run_folder(self):
        world = self.world()
        world.happy()
        capture = world.base / "r0" / "capture"
        capture.rename(self.base / "elsewhere")
        self.link_directory(capture, self.base / "elsewhere")
        self.unusable(world, "path escapes its folder")

    def test_capture_index_out_of_range(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["descriptors"][0]["passes"][0]["stages"]["vs"].update(
                captures=[99], capture_count=1
            ),
        )
        self.unusable(world, "names a capture that does not exist")

    def test_negative_capture_index(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0].update(index=-1),
        )
        self.unusable(world, "'index' out of range")

    def test_capture_index_above_the_32_bit_range(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0].update(index=1 << 32),
        )
        self.unusable(world, "'index' out of range")

    def test_duplicate_capture_index(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            boot=[P1, P2],
            mutate=lambda m, s: m["captures"][1].update(index=0),
        )
        self.unusable(world, "index 0 differs from its position 1")

    def test_capture_whose_pass_differs_from_the_pass_that_claims_it(self):
        def swap(manifest, summary):
            manifest["captures"][0]["pass"] = 3

        world = self.world()
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))], mutate=swap)
        self.unusable(world, "disagrees with the pass that claims it")

    def test_generation_capture_that_no_pass_claims(self):
        def drop(manifest, summary):
            stage = manifest["descriptors"][0]["passes"][0]["stages"]["ps"]
            stage.update(captures=[], capture_count=0)
            manifest["descriptors"][0].update(captures=[0], capture_count=1)

        world = self.world()
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))], mutate=drop)
        self.unusable(world, "belongs to no pass stage")

    def test_capture_claimed_by_two_stages(self):
        def twice(manifest, summary):
            stages = manifest["descriptors"][0]["passes"][0]["stages"]
            stages["ps"].update(captures=[0], capture_count=1)

        world = self.world()
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))], mutate=twice)
        self.unusable(world, "is claimed twice")

    def test_object_digest_differing_from_the_captured_container(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["descriptors"][0]["passes"][0]["stages"]["vs"].update(
                object_word_sha256="1" * 64
            ),
        )
        report = self.failing(world)
        self.assertEqual(
            pass_defects(report), ["vs object matches none of its captures"]
        )
        self.assertEqual(uninspectable_at(report), [(0, "vs")])

    def test_reuse_of_a_later_capture(self):
        def forward(manifest, summary):
            stage = manifest["descriptors"][0]["passes"][0]["stages"]["vs"]
            stage.update(
                returned=True,
                reused_capture=1,
                reused_captures=[1],
                reuse_basis="container_sha256",
                object_word_sha256=V1.word_sha(),
            )

        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(ABSENT, Own(P1))),
                descriptor(W2, one_pass(Own(V1), Own(P2))),
            ],
            mutate=forward,
        )
        report = self.failing(world)
        self.assertIn(
            "vs reuse has no eligible generation origin", pass_defects(report)
        )
        self.assertIn((0, "vs"), uninspectable_at(report))

    def test_reuse_of_a_boot_capture(self):
        def boot(manifest, summary):
            stage = manifest["descriptors"][0]["passes"][0]["stages"]["vs"]
            stage.update(
                returned=True,
                reused_capture=0,
                reused_captures=[0],
                reuse_basis="container_sha256",
                object_word_sha256=V1.word_sha(),
            )

        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(ABSENT, Own(P1)))],
            boot=[V1],
            mutate=boot,
        )
        report = self.failing(world)
        self.assertIn(
            "vs reuse has no eligible generation origin", pass_defects(report)
        )
        self.assertIn((0, "vs"), uninspectable_at(report))

    def test_reuse_with_another_basis(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Reuse(V1), Own(P1))),
            ],
            mutate=lambda m, s: m["descriptors"][1]["passes"][0]["stages"]["vs"].update(
                reuse_basis="microcode_words_only"
            ),
        )
        self.unusable(world, "reuse must be container_sha256")

    def test_totals_disagreeing_with_the_rows(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["totals"].update(captures=7),
        )
        self.unusable(world, "totals.captures disagrees with the manifest rows")

    def test_incomplete_reasons_that_do_not_add_up(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["totals"].update(incomplete_reasons={"x": 1}),
        )
        self.unusable(world, "incomplete_reasons do not add up")

    def test_missing_manifest_key(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["descriptors"][0].pop("status"),
        )
        self.unusable(world, "missing 'status'")

    def test_boolean_where_a_number_is_required(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0].update(flags=True),
        )
        self.unusable(world, "'flags' must be int")

    def test_malformed_descriptor_word(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["descriptors"][0]["words"].__setitem__(0, "1"),
        )
        self.unusable(world, "not an 8-digit hexadecimal word")

    def test_complete_generation_capture_without_a_container(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m["captures"][0]["container"].update(
                status="empty", file="", length=0
            ),
        )
        self.unusable(world, "has no container")

    def test_manifest_schema_other_than_two(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m.update(schema=1),
        )
        self.unusable(world, "manifest schema 2 required")

    def test_duplicate_json_key(self):
        world = self.world()
        world.happy()
        path = world.base / "r0" / "summary.json"
        path.write_text('{"result": "completed", "result": "failed"}', encoding="ascii")
        self.unusable(world, "duplicate JSON key")

    def test_non_finite_json_number(self):
        world = self.world()
        world.happy()
        path = world.base / "r0" / "summary.json"
        path.write_text('{"exit_code": NaN}', encoding="ascii")
        self.unusable(world, "non-finite JSON number")

    def test_duplicate_run_base_names(self):
        world = self.world()
        world.happy("r0")
        nested = world.base / "nested"
        nested.mkdir()
        world.base = nested
        world.run("r0", [descriptor(W3, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))])
        world.base = nested.parent
        argv = world.argv(["r0"])
        argv.insert(argv.index("--out"), "--run")
        argv.insert(argv.index("--out"), str(nested / "r0"))
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            self.assertEqual(CHECK.main(argv), 2)
        self.assertIn("base names must be unique", stderr.getvalue())

    def test_diagnostic_run_sharing_a_run_base_name(self):
        world = self.world()
        world.happy("r0")
        argv = world.argv(["r0"], diagnostic=["r0"])
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            self.assertEqual(CHECK.main(argv), 2)
        self.assertIn("base names must be unique", stderr.getvalue())

    def test_malformed_diagnostic_run_is_still_refused(self):
        world = self.world()
        world.happy()
        world.run(
            "diag",
            [descriptor(NOT_ENUMERATED, one_pass(Own(V1), Own(P1)))],
            mutate=lambda m, s: m.update(mode="stock"),
        )
        self.unusable(world, "stock mode is refused", diagnostic=("diag",))

    def test_run_folder_that_does_not_exist(self):
        world = self.world()
        self.unusable(world, "not a folder", runs=("absent",))

    def test_existing_output_folder_is_refused(self):
        world = self.world()
        world.happy()
        existing = world.base / "taken"
        existing.mkdir()
        (existing / "keep.txt").write_text("kept", encoding="ascii")
        code, _, stderr, _ = world.check(out="taken")
        self.assertEqual(code, 2)
        self.assertIn("output exists", stderr)
        self.assertEqual([p.name for p in existing.iterdir()], ["keep.txt"])


class PinnedInputTests(WorldCase):
    def refused(self, world, message):
        world.happy()
        self.unusable(world, message)

    def test_corpus_hash_differing_from_the_fixture_manifest(self):
        world = self.world()
        world.fixtures_doc["corpus_sha256"] = "2" * 64
        world.save_fixtures()
        self.refused(world, "SHA-256 differs from the fixture manifest")

    def test_positive_count_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["positive"]["vs"]["count"] = 3
        world.save_fixtures()
        self.refused(world, "positive vs count 3 expected, 2 found")

    def test_positive_list_digest_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["positive"]["ps"]["sorted_list_sha256"] = "3" * 64
        world.save_fixtures()
        self.refused(world, "positive ps sorted-list digest differs")

    def test_negative_count_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["negative"]["vs"]["count"] = 2
        world.save_fixtures()
        self.refused(world, "negative vs count 2 expected, 1 found")

    def test_negative_list_digest_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["negative"]["ps"]["sorted_list_sha256"] = "4" * 64
        world.save_fixtures()
        self.refused(world, "negative ps sorted-list digest differs")

    def test_capture_directory_count_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["pairs"]["capture_directories"] = 4
        world.save_fixtures()
        self.refused(world, "capture directories 4 expected, 3 found")

    def test_distinct_pair_count_differing_from_the_fixtures(self):
        world = self.world()
        world.fixtures_doc["pairs"]["distinct"] = 3
        world.save_fixtures()
        self.refused(world, "distinct pairs 3 expected, 2 found")

    def test_unexpected_fixture_key(self):
        world = self.world()
        world.fixtures_doc["extra"] = 1
        world.save_fixtures()
        self.refused(world, "unexpected keys ['extra']")

    def reclassify(self, change):
        base = self.base / f"w{len(list(self.base.glob('w*')))}"
        base.mkdir()
        world = World(base, reclassified=[RP])
        change(world.fixtures_doc["reclassified"]["ps"])
        world.save_fixtures()
        return world

    def test_reclassified_digest_must_be_a_corpus_other_difference_row(self):
        for digest in (P1.word_sha(), "5" * 64):
            with self.subTest(digest=digest[:8]):
                world = self.reclassify(lambda ps: ps["digests"].append(digest))
                self.refused(world, f"reclassified ps {digest} is not an other_diff")

    def test_reclassified_status_must_be_the_pinned_one(self):
        world = self.reclassify(lambda ps: ps.update(status="unresolved"))
        self.refused(world, "ps status must be other_difference")

    def test_reclassified_digests_must_be_well_formed(self):
        for bad in ([], [RP.word_sha()] * 2, ["ABC"], [7]):
            with self.subTest(bad=bad):
                world = self.reclassify(lambda ps: ps.update(digests=bad))
                self.refused(world, "digests must be")

    def test_reclassified_block_takes_only_ps(self):
        world = self.world(reclassified=[RP])
        world.fixtures_doc["reclassified"]["vs"] = {}
        world.save_fixtures()
        self.refused(world, "unexpected keys ['vs']")

    def test_reclassifying_every_ps_control_leaves_no_negative_ps(self):
        world = self.world(reclassified=[RP, NP])
        world.fixtures_doc["negative"]["ps"].update(empty_block())
        world.save_fixtures()
        world.happy()
        self.unusable(world, "no pinned positive or negative ps stage")

    def test_fixture_negative_status_must_be_the_pinned_one(self):
        world = self.world()
        world.fixtures_doc["negative"]["vs"]["status"] = "exact"
        world.save_fixtures()
        self.refused(world, "negative vs status must be vertex_difference_only")

    def test_stage_file_differing_from_the_corpus_digest(self):
        world = self.world()
        (world.stage_root / FAMILY / "b0" / "ps.ucode.be.bin").write_bytes(P1.raw())
        self.refused(world, "word digest differs from the corpus row")

    def test_missing_stage_file(self):
        world = self.world()
        (world.stage_root / FAMILY / "a0" / "vs.ucode.be.bin").unlink()
        self.refused(world, "not a file")

    def test_stage_file_that_is_not_whole_dwords(self):
        world = self.world()
        (world.stage_root / FAMILY / "a0" / "vs.ucode.be.bin").write_bytes(b"\1\2\3")
        self.refused(world, "is empty or not whole dwords")

    def test_vs_stage_file_that_does_not_decode(self):
        world = self.world(dirs={"a0": (V1, P1)})
        digest = hashlib.sha256(struct.pack("<I", 0)).hexdigest()
        rows = [dict(r) for r in world.rows]
        for row in rows:
            if row["pack_word_sha256"] == V1.word_sha():
                row["pack_word_sha256"] = digest
        doc = json.loads(world.corpus.read_text(encoding="ascii"))
        corpus = json.dumps({**doc, "coverage": rows}).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.fixtures_doc["positive"]["vs"] = {
            "count": 1,
            "sorted_list_sha256": list_sha([digest]),
        }
        world.save_fixtures()
        (world.stage_root / FAMILY / "a0" / "vs.ucode.be.bin").write_bytes(
            struct.pack(">I", 0)
        )
        self.refused(world, "microcode rejected")

    def test_locator_with_a_parent_reference(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        rows["coverage"][0]["locators"].append(f"{FAMILY}/../x/vs.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "malformed locator")

    def test_locator_naming_the_other_stage_file(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        rows["coverage"][0]["locators"].append(f"{FAMILY}/a0/ps.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "malformed locator")

    def test_family_locator_without_a_capture_directory(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        rows["coverage"][0]["locators"].append(f"{FAMILY}/vs.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "locator without a capture directory")

    def test_negative_row_locator_with_a_parent_reference(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        negative = next(
            r for r in rows["coverage"] if r["status"] == "vertex_difference_only"
        )
        negative["locators"].append("other/../vs.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "malformed locator")

    def add_negative_vs_locator(self, world, locator, data=None):
        doc = json.loads(world.corpus.read_text(encoding="ascii"))
        row = next(
            r for r in doc["coverage"] if r["status"] == "vertex_difference_only"
        )
        if data is None:
            data = (world.stage_root / row["locators"][0]).read_bytes()
        row["locators"].append(locator)
        corpus = json.dumps(doc).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        target = world.stage_root / locator
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    def test_panel_stage_locator_on_a_negative_row(self):
        world = self.world()
        self.add_negative_vs_locator(world, "native-g-1/adapter/vs-patched.be.bin")
        world.happy()
        self.assertTrue(self.passes(world)["verdict"]["passed"])

    def refuse_panel_locator(self, locator):
        world = self.world()
        self.add_negative_vs_locator(world, locator)
        self.refused(world, "malformed locator")

    def test_panel_locator_of_the_other_stage_is_malformed(self):
        self.refuse_panel_locator("native-g-1/adapter/ps.be.bin")

    def test_panel_stage_name_outside_the_adapter_folder_is_malformed(self):
        self.refuse_panel_locator("native-g-1/other/vs-patched.be.bin")

    def test_other_adapter_files_are_not_stage_locators(self):
        self.refuse_panel_locator("native-g-1/adapter/vs-source.be.bin")

    def test_stage_folder_linked_outside_the_stage_root(self):
        world = self.world()
        folder = world.stage_root / FAMILY / "a0"
        folder.rename(self.base / "elsewhere")
        self.link_directory(folder, self.base / "elsewhere")
        self.refused(world, "path escapes its folder")

    def test_capture_directory_listing_two_digests_for_one_stage(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        other = next(
            r for r in rows["coverage"] if r["pack_word_sha256"] == V2.word_sha()
        )
        other["locators"].append(f"{FAMILY}/a0/vs.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "lists two vs digests")

    def test_duplicate_corpus_digest(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        rows["coverage"].append(dict(rows["coverage"][0]))
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "duplicate stage digest")

    def test_corpus_row_without_a_digest(self):
        world = self.world()
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        del rows["coverage"][0]["pack_word_sha256"]
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "missing 'pack_word_sha256'")

    def test_capture_directory_with_one_stage_entry(self):
        world = self.world(dirs={"a0": (V1, P1), "b0": (V2, P1)})
        rows = json.loads(world.corpus.read_text(encoding="ascii"))
        for row in rows["coverage"]:
            if row["pack_word_sha256"] == P1.word_sha():
                row["locators"].remove(f"{FAMILY}/b0/ps.ucode.be.bin")
        corpus = json.dumps(rows).encode("ascii")
        world.corpus.write_bytes(corpus)
        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(corpus).hexdigest()
        world.save_fixtures()
        self.refused(world, "lacks a stage file entry")

    def test_positive_set_ignores_unresolved_rows_outside_the_family(self):
        world = self.world()
        world.happy()
        report = self.passes(world)
        digests = {t["digest"] for t in report["positive"]["vs"]["targets"]}
        self.assertNotIn(OUTSIDE_VS.word_sha(), digests)
        self.assertEqual(report["pinned"]["positive_vs"], 2)


class DescriptorInputTests(WorldCase):
    def test_duplicate_enumerated_words(self):
        world = self.world(enumerated=[W1, W1])
        world.happy()
        self.unusable(world, "duplicate words")

    def test_enumeration_without_descriptors(self):
        world = self.world(enumerated=[])
        world.happy()
        self.unusable(world, "no descriptors")

    def test_non_ascii_source_label(self):
        world = self.world()
        world.happy()
        world.descriptors.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "descriptors": [
                        {"words": [hexword(0)] * 4, "sources": ["caf\u00e9"]}
                    ],
                }
            ),
            encoding="ascii",
        )
        self.unusable(world, "printable ASCII")

    def test_enumeration_bases_must_be_a_list(self):
        world = self.world()
        world.happy()
        doc = json.loads(world.descriptors.read_text(encoding="ascii"))
        doc["descriptors"][0]["bases"] = "derived"
        world.descriptors.write_text(json.dumps(doc), encoding="ascii")
        self.unusable(world, "'bases' must be list")

    def test_inventory_without_members(self):
        world = self.world()
        world.inventory.write_text('{"schema": 1, "members": []}', encoding="ascii")
        world.happy()
        self.unusable(world, "no members")

    def test_inventory_member_without_a_disposition(self):
        world = self.world()
        world.inventory.write_text('{"schema": 1, "members": [{}]}', encoding="ascii")
        world.happy()
        self.unusable(world, "missing 'disposition'")


class InventoryInputTests(WorldCase):
    def refused(self, world, message):
        world.save_inventory()
        world.happy()
        self.unusable(world, message)

    def test_missing_closure_object(self):
        world = self.world()
        del world.inventory_doc["closure"]
        self.refused(world, "missing 'closure'")

    def test_closure_must_be_an_object(self):
        world = self.world()
        world.inventory_doc["closure"] = True
        self.refused(world, "'closure' must be dict")

    def test_closure_complete_must_be_a_boolean(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": 1, "failing": {}}
        self.refused(world, "'complete' must be bool")

    def test_closure_without_complete(self):
        world = self.world()
        world.inventory_doc["closure"] = {"failing": {}}
        self.refused(world, "missing 'complete'")

    def test_closure_without_failing(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": True}
        self.refused(world, "missing 'failing'")

    def test_closure_failing_must_be_an_object(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": False, "failing": ["x"]}
        self.refused(world, "'failing' must be dict")

    def test_closure_failing_count_must_be_positive(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": False, "failing": {"x": 0}}
        self.refused(world, "is not positive")

    def test_closure_failing_count_must_not_be_a_boolean(self):
        world = self.world()
        world.inventory_doc["closure"] = {"complete": False, "failing": {"x": True}}
        self.refused(world, "is not positive")

    def test_closure_with_an_extra_key(self):
        world = self.world()
        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "extra": 1,
        }
        self.refused(world, "unexpected keys ['extra']")

    def test_complete_closure_with_a_failing_member_disposition(self):
        world = self.world(members=["named_material", "unknown_mapping"])
        self.refused(world, "closure complete, but 1 members have failing")

    def test_witnessed_gr2_member_is_not_a_failing_disposition(self):
        world = self.world(members=["named_material", "witnessed_model"])
        world.happy()
        self.passes(world)

    def test_gr2_member_without_a_model_is_a_closed_disposition(self):
        world = self.world(members=["named_material", "gr2_no_model"])
        world.happy()
        self.passes(world)


def pair_descriptors():
    return [
        descriptor(W1, one_pass(Own(V1), Own(P1))),
        descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
    ]


def empty_block():
    return {"count": 0, "sorted_list_sha256": hashlib.sha256(b"\n").hexdigest()}


def edit_corpus(world, change):
    """Rewrite the corpus rows and re-pin the fixture manifest to the new bytes."""
    doc = json.loads(world.corpus.read_text(encoding="ascii"))
    change(doc["coverage"])
    data = json.dumps(doc).encode("ascii")
    world.corpus.write_bytes(data)
    world.fixtures_doc["corpus_sha256"] = hashlib.sha256(data).hexdigest()


class HardeningTests(WorldCase):
    def fresh(self, name):
        base = self.base / name
        base.mkdir()
        return World(base)

    def refuse(self, mutate, message, descriptors=None):
        world = self.world()
        world.run("r0", descriptors or pair_descriptors(), mutate=mutate)
        self.unusable(world, message)

    def stage(self, manifest, descriptor_index=0, name="vs"):
        return manifest["descriptors"][descriptor_index]["passes"][0]["stages"][name]

    def test_inventory_bound_to_a_descriptor_file_that_lost_a_descriptor(self):
        world = self.world()
        world.descriptors.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "descriptors": [{"words": [hexword(w) for w in W1], "sources": []}],
                }
            ),
            encoding="ascii",
        )
        world.run("r0", [descriptor(W1, one_pass(Own(V1), Own(P1)))])
        self.unusable(world, "bound to a different descriptors file")

    def test_inventory_descriptor_count_differing_from_the_descriptors(self):
        world = self.world()
        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "descriptor_count": 5,
        }
        world.save_inventory()
        world.happy()
        self.unusable(world, "descriptor count differs")

    def test_family_absent_from_the_corpus_pins_nothing(self):
        world = self.world()
        world.fixtures_doc["family"] = "nofam"
        world.fixtures_doc["positive"] = {"vs": empty_block(), "ps": empty_block()}
        world.fixtures_doc["pairs"] = {"capture_directories": 0, "distinct": 0}
        world.save_fixtures()
        world.happy()
        self.unusable(world, "no pinned positive or negative vs stage")

    def test_no_pinned_positive_ps_stage(self):
        world = self.world()

        def demote(rows):
            for row in rows:
                if row["stage"] == "ps" and row["status"] == "unresolved":
                    row["status"] = "exact"

        edit_corpus(world, demote)
        world.fixtures_doc["positive"]["ps"] = empty_block()
        world.save_fixtures()
        world.happy()
        self.unusable(world, "no pinned positive or negative ps stage")

    def test_no_pinned_negative_vs_stage(self):
        world = self.world()
        edit_corpus(
            world,
            lambda rows: rows.__setitem__(
                slice(None),
                [r for r in rows if r["status"] != "vertex_difference_only"],
            ),
        )
        world.fixtures_doc["negative"]["vs"]["count"] = 0
        world.fixtures_doc["negative"]["vs"]["sorted_list_sha256"] = empty_block()[
            "sorted_list_sha256"
        ]
        world.save_fixtures()
        world.happy()
        self.unusable(world, "no pinned positive or negative vs stage")

    def test_negative_vs_row_without_a_locator(self):
        world = self.world()

        def strip(rows):
            for row in rows:
                if row["status"] == "vertex_difference_only":
                    row["locators"] = []

        edit_corpus(world, strip)
        world.save_fixtures()
        world.happy()
        self.unusable(world, "has no stage-file locator")

    def test_negative_ps_row_without_a_locator(self):
        world = self.world()

        def strip(rows):
            for row in rows:
                if row["status"] == "other_difference":
                    row["locators"] = []

        edit_corpus(world, strip)
        world.save_fixtures()
        world.happy()
        self.unusable(world, "has no stage-file locator")

    def test_a_run_is_required(self):
        world = self.world()
        stderr = io.StringIO()
        with (
            contextlib.redirect_stderr(stderr),
            self.assertRaises(SystemExit) as caught,
        ):
            CHECK.main(world.argv(()))
        self.assertEqual(caught.exception.code, 2)

    def test_run_without_a_verified_generated_stage(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(ABSENT, ABSENT)),
                descriptor(W2, one_pass(ABSENT, ABSENT)),
            ],
        )
        report = self.failing(world)
        self.assertEqual(
            report["verdict"],
            {
                "positive": False,
                "pairing": False,
                "negative": False,
                "closure": False,
                "passed": False,
            },
        )
        self.assertEqual(report["negative"]["inspected"], 0)

    def test_pass_captures_that_do_not_follow_pass_order(self):
        def cross(manifest, summary):
            first, second = manifest["descriptors"][0]["passes"]
            first["stages"]["ps"].update(captures=[3])
            second["stages"]["vs"].update(captures=[2])
            second["stages"]["ps"].update(captures=[1])
            manifest["captures"][3]["pass"] = 0
            manifest["captures"][1]["pass"] = 1
            manifest["descriptors"][0].update(captures=[0, 3, 2, 1])

        self.refuse(
            cross,
            "pass stage captures are not in capture order",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    one_pass(Own(V2), Own(P2)),
                )
            ],
        )

    def test_descriptor_captures_that_precede_an_earlier_descriptor(self):
        def cross(manifest, summary):
            first, second = manifest["descriptors"]
            first["passes"][0]["stages"]["vs"].update(captures=[2])
            first["passes"][0]["stages"]["ps"].update(captures=[3])
            second["passes"][0]["stages"]["vs"].update(captures=[0])
            second["passes"][0]["stages"]["ps"].update(captures=[1])
            first.update(captures=[2, 3])
            second.update(captures=[0, 1])
            for number, owner in enumerate((1, 1, 0, 0)):
                manifest["captures"][number]["descriptor"] = owner

        self.refuse(cross, "captures precede an earlier one")

    def test_reuse_of_a_capture_that_had_not_completed(self):
        def late(manifest, summary):
            stage = self.stage(manifest, 1)
            stage.update(
                returned=True,
                reused_capture=0,
                reused_captures=[0],
                reuse_basis="container_sha256",
                object_word_sha256=V1.word_sha(),
            )

        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, complete=False), Own(P1))),
                descriptor(W2, one_pass(ABSENT, Own(P2))),
            ],
            mutate=late,
        )
        report = self.failing(world)
        self.assertIn(
            "vs reuse has no eligible generation origin", pass_defects(report)
        )
        self.assertIn((1, "vs"), uninspectable_at(report))

    def test_returned_captured_stage_without_an_object_digest(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors(),
            mutate=lambda m, s: self.stage(m).update(object_word_sha256=""),
        )
        report = self.failing(world)
        self.assertEqual(
            pass_defects(report), ["vs object holds no readable container"]
        )
        self.assertEqual(uninspectable_at(report), [(0, "vs")])
        self.assertIn("d_passes_returned_clean", failing_clauses(report))
        self.assertFalse(report["verdict"]["negative"])
        self.assertEqual(report["positive"]["vs"]["exact"], 0)

    def test_returned_reused_stage_without_an_object_digest(self):
        self.refuse(
            lambda m, s: self.stage(m, 1).update(object_word_sha256=""),
            "lacks object_word_sha256",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Reuse(V1), Own(P2))),
            ],
        )

    def test_uncaptured_stage_that_lists_a_capture(self):
        self.refuse(
            lambda m, s: self.stage(m).update(uncaptured=True),
            "uncaptured contradicts",
        )

    def test_container_reuse_that_names_no_capture(self):
        self.refuse(
            lambda m, s: self.stage(m).update(reuse_basis="container_sha256"),
            "names no capture",
        )

    def test_descriptor_that_was_not_generated(self):
        self.refuse(
            lambda m, s: m["descriptors"][0].update(generated=False),
            "descriptor was not generated",
        )

    def test_ok_descriptor_with_a_split_return(self):
        self.refuse(
            lambda m, s: m["descriptors"][0].update(split_return=7),
            "ok descriptor has split_return 7",
        )

    def test_descriptor_status_contradicting_its_failure(self):
        self.refuse(
            lambda m, s: m["descriptors"][0].update(failure="slot 24 returned 1"),
            "status contradicts failure",
        )

    def test_capture_recorded_during_a_concurrent_boot_compile(self):
        self.refuse(
            lambda m, s: m["captures"][0].update(concurrent_boot=True),
            "boot compile was concurrent",
        )

    def test_summary_schema_other_than_one(self):
        self.refuse(lambda m, s: s.update(schema=2), "unsupported summary schema")

    def test_summary_failures_must_be_strings(self):
        self.refuse(lambda m, s: s.update(failures=[1]), "failures must hold strings")

    def test_descriptor_index_differing_from_its_position(self):
        self.refuse(
            lambda m, s: m["descriptors"][1].update(index=7),
            "index 7 differs from its position 1",
        )

    def test_pass_index_differing_from_its_position(self):
        self.refuse(
            lambda m, s: m["descriptors"][0]["passes"][0].update(index=4),
            "index differs from its position",
        )

    def test_capture_index_beyond_the_capture_count(self):
        self.refuse(
            lambda m, s: m["captures"][1].update(index=7), "'index' out of range: 7"
        )

    def test_boolean_in_a_descriptor_capture_list(self):
        self.refuse(
            lambda m, s: m["descriptors"][0].update(captures=[True], capture_count=1),
            "of another descriptor",
        )

    def test_descriptor_capture_list_repeating_a_capture(self):
        self.refuse(
            lambda m, s: m["descriptors"][0].update(captures=[0, 0], capture_count=2),
            "captures differ from the captures its pass stages claim",
        )

    def test_skipped_pass_earns_no_credit(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(ABSENT, ABSENT, skipped=True)),
                pair_descriptors()[1],
            ],
        )
        report = self.failing(world)
        missing = {
            stage: [
                t["digest"]
                for t in report["positive"][stage]["targets"]
                if t["kind"] == "missing"
            ]
            for stage in ("vs", "ps")
        }
        self.assertEqual(missing, {"vs": [V1.word_sha()], "ps": [P1.word_sha()]})
        self.assertEqual(report["pairing"]["unpaired"], 1)
        self.assertTrue(report["negative"]["passed"])

    def test_skipped_pass_that_claims_a_returned_stage(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1), skipped=True)),
                pair_descriptors()[1],
            ],
        )
        self.unusable(world, "a skipped pass carries")

    def test_returned_uncaptured_stage_fails_the_negative_gate(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), UNCAPTURED)), pair_descriptors()[1]],
        )
        report = self.failing(world)
        self.assertFalse(report["negative"]["passed"])
        self.assertEqual(report["negative"]["hits"], [])
        self.assertEqual(
            report["negative"]["uninspectable"],
            [
                {
                    "run": "r0",
                    "descriptor": 0,
                    "words": "00000001:00000000:00000000:00000000",
                    "pass": 0,
                    "stage": "ps",
                }
            ],
        )

    def test_returned_stage_with_a_failed_compile_fails_the_negative_gate(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, hresult=HRESULT_FAILED), Own(P1))),
                pair_descriptors()[1],
            ],
        )
        report = self.failing(world)
        self.assertFalse(report["negative"]["passed"])
        (item,) = report["negative"]["uninspectable"]
        self.assertEqual((item["descriptor"], item["stage"]), (0, "vs"))

    def test_top_level_value_that_is_not_an_object(self):
        names = (
            "fixtures",
            "corpus",
            "descriptors",
            "inventory",
            "manifest",
            "summary",
        )
        for number, name in enumerate(names):
            with self.subTest(name):
                world = self.fresh(f"t{number}")
                world.happy()
                text = "[{}]"
                path = {
                    "fixtures": world.fixtures,
                    "corpus": world.corpus,
                    "descriptors": world.descriptors,
                    "inventory": world.inventory,
                    "manifest": world.base / "r0" / "capture-manifest.json",
                    "summary": world.base / "r0" / "summary.json",
                }[name]
                path.write_text(text, encoding="ascii")
                if name == "corpus":
                    data = text.encode("ascii")
                    world.fixtures_doc["corpus_sha256"] = hashlib.sha256(
                        data
                    ).hexdigest()
                    world.save_fixtures()
                self.unusable(world, "expected an object")

    def test_non_ascii_compiler_entry(self):
        self.refuse(
            lambda m, s: m["captures"][0].update(entry="M\u00e4in"),
            "text is not ASCII",
        )

    def test_non_ascii_compiler_profile(self):
        self.refuse(
            lambda m, s: m["captures"][0].update(profile="vs_3_\u0660"),
            "text is not ASCII",
        )

    def test_non_ascii_summary_result(self):
        self.refuse(lambda m, s: s.update(result="caf\u00e9"), "text is not ASCII")

    def test_source_label_that_is_a_filesystem_path(self):
        labels = ("C:\\Users\\me\\a.nif", "D:/models/a.nif", "/etc/a.nif", "x/../a.nif")
        for number, label in enumerate(labels):
            with self.subTest(label):
                world = self.fresh(f"p{number}")
                world.happy()
                world.descriptors.write_text(
                    json.dumps(
                        {
                            "schema": 1,
                            "descriptors": [
                                {"words": [hexword(w) for w in W1], "sources": [label]}
                            ],
                        }
                    ),
                    encoding="ascii",
                )
                self.unusable(world, "looks like a filesystem path")

    def test_unexpected_error_while_loading_is_unusable(self):
        world = self.world()
        world.happy()
        with mock.patch.object(CHECK, "load_run", side_effect=RuntimeError("boom")):
            self.unusable(world, "unusable input (RuntimeError)")

    def test_unexpected_error_in_a_gate_is_not_converted(self):
        world = self.world()
        world.happy()
        with (
            mock.patch.object(CHECK, "positive_gate", side_effect=RuntimeError("boom")),
            self.assertRaises(RuntimeError),
        ):
            world.check()


class RoundTwoTests(WorldCase):
    def refuse(self, mutate, message, descriptors=None, boot=()):

        world = self.world()

        world.run("r0", descriptors or pair_descriptors(), boot=boot, mutate=mutate)

        self.unusable(world, message)

    def pass_row(self, manifest, descriptor_index=0, pass_index=0):

        return manifest["descriptors"][descriptor_index]["passes"][pass_index]

    def clause_a(self, report):

        return report["closure"]["clauses"]["a_inventory_complete"]

    def test_inventory_missing_an_archive_of_the_corpus_census(self):

        world = self.world()

        world.inventory_doc["archives"].pop()

        world.save_inventory()

        world.happy()

        self.unusable(world, "archives differ from the corpus FPK sources: ['beta']")

    def test_inventory_archive_with_another_digest(self):

        world = self.world()

        world.inventory_doc["archives"][0]["sha256"] = "d" * 64

        world.save_inventory()

        world.happy()

        self.unusable(world, "archives differ from the corpus FPK sources: ['alpha']")

    def test_inventory_archive_beyond_the_corpus_census(self):

        world = self.world()

        world.inventory_doc["archives"].append(
            {"name": "Extra.FPK", "sha256": "e" * 64}
        )

        world.save_inventory()

        world.happy()

        self.unusable(world, "archives differ from the corpus FPK sources: ['extra']")

    def test_inventory_listing_an_archive_twice_ignoring_case(self):

        world = self.world()

        world.inventory_doc["archives"].append(
            {"name": "alpha.fpk", "sha256": "a" * 64}
        )

        world.save_inventory()

        world.happy()

        self.unusable(world, "duplicate archive alpha.fpk")

    def test_corpus_expected_names_differing_from_its_sources(self):

        world = self.world()

        data = json.loads(world.corpus.read_text(encoding="ascii"))

        data["inputs"]["inventory"]["expected_fpk"] = ["Alpha"]

        raw = json.dumps(data).encode("ascii")

        world.corpus.write_bytes(raw)

        world.fixtures_doc["corpus_sha256"] = hashlib.sha256(raw).hexdigest()

        world.save_fixtures()

        world.happy()

        self.unusable(world, "expected_fpk differs from the FPK sources")

    def test_enumerator_that_held_a_different_archive_census_fails_clause_a(self):

        world = self.world()

        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "expected_archives": ["Alpha"],
        }

        world.save_inventory()

        world.happy()

        report = self.failing(world)

        self.assertFalse(self.clause_a(report)["passed"])

        self.assertFalse(self.clause_a(report)["census_held"])

    def test_enumerator_without_expected_totals_fails_clause_a(self):

        world = self.world()

        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "expected_totals": {},
        }

        world.save_inventory()

        world.happy()

        report = self.failing(world)

        self.assertFalse(self.clause_a(report)["census_held"])

    def test_enumerator_whose_expected_archives_were_missing_fails_clause_a(self):

        world = self.world()

        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "archives_held": False,
        }

        world.save_inventory()

        world.happy()

        self.assertFalse(self.clause_a(self.failing(world))["census_held"])

    def test_enumerator_whose_expected_totals_failed_fails_clause_a(self):

        world = self.world()

        world.inventory_doc["closure"] = {
            "complete": True,
            "failing": {},
            "totals_held": False,
        }

        world.save_inventory()

        world.happy()

        self.assertFalse(self.clause_a(self.failing(world))["census_held"])

    def test_nonzero_compose_without_a_failure(self):

        self.refuse(
            lambda m, s: self.pass_row(m).update(compose=5),
            "a pass without a failure lacks a stage or has a compose failure",
        )

    def test_pass_without_a_failure_whose_stage_was_not_returned(self):

        self.refuse(
            lambda m, s: self.pass_row(m).update(failure=""),
            "a pass without a failure lacks a stage or has a compose failure",
            [
                descriptor(W1, one_pass(ABSENT, Own(P1))),
                pair_descriptors()[1],
            ],
        )

    def test_nonzero_compose_with_a_failure_earns_no_credit(self):

        world = self.world()

        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(
                        Own(V1),
                        Own(P1),
                        compose=5,
                        failure="pass 0: slot 25 returned 5",
                    ),
                ),
                pair_descriptors()[1],
            ],
        )

        report = self.failing(world)

        missing = [
            t["digest"]
            for t in report["positive"]["vs"]["targets"]
            if t["kind"] == "missing"
        ]

        self.assertEqual(missing, [V1.word_sha()])

        self.assertFalse(report["negative"]["passed"])

    def test_pass_following_a_failed_pass(self):

        self.refuse(
            lambda m, s: self.pass_row(m, 0, 0).update(
                failure="pass 0: slot 25 returned 5"
            ),
            "a pass follows a failed pass",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    one_pass(Own(V2), Own(P2)),
                )
            ],
        )

    def test_ok_descriptor_holding_a_failed_pass(self):

        self.refuse(
            lambda m, s: m["descriptors"][0].update(status="ok", failure=""),
            "ok descriptor has no pass, a failed pass or a failed stage",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1), failure="pass 0: declined")),
                pair_descriptors()[1],
            ],
        )

    def test_ok_descriptor_holding_a_failed_compile(self):

        self.refuse(
            lambda m, s: m["descriptors"][0].update(status="ok", failure=""),
            "ok descriptor has no pass, a failed pass or a failed stage",
            [
                descriptor(W1, one_pass(Own(V1, hresult=HRESULT_FAILED), Own(P1))),
                pair_descriptors()[1],
            ],
        )

    def test_skipped_pass_with_a_failure_or_compose(self):

        self.refuse(
            lambda m, s: self.pass_row(m).update(compose=3),
            "a skipped pass carries",
            [
                descriptor(W1, one_pass(ABSENT, ABSENT, skipped=True)),
                pair_descriptors()[1],
            ],
        )

    def test_skipped_pass_with_an_object_digest_only(self):

        self.refuse(
            lambda m, s: self.pass_row(m)["stages"]["gs"].update(
                object_word_sha256="1" * 64
            ),
            "a stage that was not returned holds an object digest",
            [
                descriptor(W1, one_pass(ABSENT, ABSENT, skipped=True)),
                pair_descriptors()[1],
            ],
        )

    def test_capture_claimed_by_a_pass_but_marked_overlapped(self):

        world = self.world()

        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, overlap=0), Own(P1))),
                pair_descriptors()[1],
            ],
        )

        self.unusable(world, "is claimed by a pass but marked overlapped")

    def test_boot_capture_naming_a_descriptor(self):

        self.refuse(
            lambda m, s: m["captures"][0].update(descriptor=0),
            "a boot or background capture names a descriptor or pass",
            boot=[V1],
        )

    def test_incomplete_generation_capture_that_no_pass_claims(self):

        def drop(manifest, summary):

            stage = self.pass_row(manifest)["stages"]["vs"]

            stage.update(captures=[], capture_count=0)

            manifest["descriptors"][0].update(captures=[1], capture_count=1)

        self.refuse(
            drop,
            "belongs to no pass stage",
            [
                descriptor(W1, one_pass(Own(V1, complete=False), Own(P1))),
                pair_descriptors()[1],
            ],
        )

    def test_takeover_that_was_not_reached(self):

        self.refuse(
            lambda m, s: s["takeover"].update(reached=False),
            "the takeover was not reached",
        )

    def test_takeover_whose_preconditions_did_not_hold(self):

        self.refuse(
            lambda m, s: s["takeover"].update(preconditions_hold=False),
            "the takeover preconditions did not hold",
        )

    def test_summary_without_a_takeover_object(self):

        self.refuse(lambda m, s: s.pop("takeover"), "missing 'takeover'")

    def test_summary_descriptor_words_differing_from_the_manifest(self):

        self.refuse(
            lambda m, s: s["descriptors"][0].update(words=[hexword(9)] * 4),
            "words differ from the manifest descriptor",
        )

    def test_summary_generation_ok_contradicting_the_manifest(self):

        self.refuse(
            lambda m, s: s["descriptors"][0].update(generation_ok=False),
            "generation_ok contradicts the manifest descriptor status",
        )

    def test_summary_claiming_success_for_a_failed_descriptor(self):

        def claim(manifest, summary):

            summary["descriptors"][0]["generation_ok"] = True

        self.refuse(
            claim,
            "generation_ok contradicts the manifest descriptor status",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    status="failed",
                    failure="slot 28 rejected the program",
                ),
                pair_descriptors()[1],
            ],
        )

    def test_failed_generation_reported_by_the_summary_fails_clause_b(self):

        world = self.world()

        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1)),
                    status="failed",
                    failure="slot 28 rejected the program",
                ),
                pair_descriptors()[1],
            ],
        )

        report = self.failing(world)

        (problem,) = report["closure"]["clauses"]["b_enumerated_run_once"]["problems"]

        self.assertEqual(problem["problem"], "not_ok")

    def test_summary_descriptor_missing_for_a_manifest_row(self):

        self.refuse(
            lambda m, s: s["descriptors"].pop(),
            "differ in number",
        )

    def test_summary_duplicate_of_a_descriptor_not_generated_before(self):

        self.refuse(
            lambda m, s: s["descriptors"][0].update(duplicate=True),
            "duplicate names a descriptor that was not generated before",
        )

    def test_summary_descriptor_out_of_generation_order(self):
        self.refuse(
            lambda m, s: s["descriptors"].reverse(),
            "descriptor_index is out of generation order",
        )

    def test_summary_duplicate_entry_matches_the_earlier_row(self):

        world = self.world()

        def repeat(manifest, summary):

            summary["descriptors"].append(
                dict(summary["descriptors"][0], duplicate=True)
            )

        world.run("r0", pair_descriptors(), mutate=repeat)

        self.assertEqual(world.check()[0], 0)

    def test_unenumerated_descriptor_closes_no_positive_stage_or_pair(self):

        world = self.world()

        world.run(
            "r0",
            [
                descriptor(W3, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )

        report = self.failing(world)

        missing = {
            stage: [
                t["digest"]
                for t in report["positive"][stage]["targets"]
                if t["kind"] == "missing"
            ]
            for stage in ("vs", "ps")
        }

        self.assertEqual(missing, {"vs": [V1.word_sha()], "ps": [P1.word_sha()]})

        self.assertEqual(report["pairing"]["unpaired"], 1)

        clauses = report["closure"]["clauses"]

        self.assertFalse(clauses["c_no_unenumerated_descriptor"]["passed"])

        self.assertFalse(clauses["b_enumerated_run_once"]["passed"])

    def test_reuse_location_names_the_reusing_pass_and_the_origin_capture(self):

        world = self.world(enumerated=[W1, W2, W3])

        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                pair_descriptors()[1],
                descriptor(W3, one_pass(Reuse(V1), Reuse(P1))),
            ],
        )

        report = self.passes(world)

        target = {t["digest"]: t for t in report["positive"]["vs"]["targets"]}[
            V1.word_sha()
        ]

        self.assertEqual(
            [
                (
                    x["descriptor"],
                    x["pass"],
                    x["via"],
                    x["capture"],
                    x["origin_descriptor"],
                    x["origin_pass"],
                )
                for x in target["exact_locations"]
            ],
            [(0, 0, "capture", 0, 0, 0), (2, 0, "reuse", 0, 0, 0)],
        )

    def test_reuse_of_a_capture_from_a_failed_pass_earns_no_credit(self):

        world = self.world(enumerated=[W1, W2, W3])

        world.run(
            "r0",
            [
                descriptor(
                    W1,
                    one_pass(Own(V1), Own(P1), failure="pass 0: slot 22 declined"),
                ),
                pair_descriptors()[1],
                descriptor(W3, one_pass(Reuse(V1), Own(P1))),
            ],
        )

        report = self.failing(world)

        missing = [
            t["digest"]
            for t in report["positive"]["vs"]["targets"]
            if t["kind"] == "missing"
        ]

        self.assertEqual(missing, [V1.word_sha()])

        defective = report["closure"]["clauses"]["d_passes_returned_clean"]["defective"]

        reused = [d for d in defective if d["descriptor"] == 2]

        self.assertEqual(reused[0]["defects"], ["capture 0 reused from a failed pass"])

        self.assertIn(
            {"run": "r0", "descriptor": 2, "stage": "vs"},
            [
                {k: u[k] for k in ("run", "descriptor", "stage")}
                for u in report["negative"]["uninspectable"]
            ],
        )


class FinalRoundTests(WorldCase):
    def test_unenumerated_run_descriptor_keeps_its_negative_hit(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors() + [descriptor(W3, one_pass(Own(STRANGER_VS), Own(NP)))],
        )
        report = self.failing(world)
        (hit,) = report["negative"]["hits"]
        self.assertEqual((hit["kind"], hit["stage"]), ("exact", "ps"))
        self.assertEqual(hit["locations"][0]["descriptor"], 2)
        self.assertTrue(report["verdict"]["positive"])
        self.assertIn("c_no_unenumerated_descriptor", failing_clauses(report))

    def test_unenumerated_run_descriptor_keeps_an_uninspectable_stage(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors() + [descriptor(W3, one_pass(UNCAPTURED, Own(P1)))],
        )
        report = self.failing(world)
        self.assertEqual(uninspectable_at(report), [(2, "vs")])
        self.assertFalse(report["verdict"]["negative"])
        self.assertTrue(report["verdict"]["positive"])

    def test_unenumerated_run_descriptor_earns_no_positive_credit(self):
        world = self.world(enumerated=[W1])
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        vs = report["positive"]["vs"]
        self.assertEqual((vs["exact"], vs["equal_outside_vertex_fetch"]), (1, 0))
        self.assertEqual((vs["missing"], report["positive"]["ps"]["exact"]), (1, 1))

    def census_report(self, expected_totals=None, totals=None):
        world = self.world()
        if expected_totals is not None:
            world.inventory_doc["closure"] = {
                "complete": True,
                "failing": {},
                "expected_totals": expected_totals,
            }
        if totals is not None:
            world.inventory_doc["totals"] = totals
        world.save_inventory()
        world.happy()
        return self.failing(world)["closure"]["clauses"]["a_inventory_complete"]

    def test_expected_totals_that_omit_a_required_name_do_not_hold(self):
        clause = self.census_report({"files": 3})
        self.assertFalse(clause["totals_reconciled"])
        self.assertFalse(clause["census_held"])

    def test_misspelled_expected_total_does_not_hold(self):
        clause = self.census_report({"fiels": 0})
        self.assertFalse(clause["census_held"])

    def test_expected_count_differing_from_the_recorded_total(self):
        expected = dict(INVENTORY_TOTALS, files=4)
        clause = self.census_report(expected)
        self.assertFalse(clause["totals_reconciled"])
        self.assertFalse(clause["census_held"])

    def test_recorded_total_differing_from_the_expected_count(self):
        clause = self.census_report(totals=dict(INVENTORY_TOTALS, NiTriShape=5))
        self.assertFalse(clause["totals_reconciled"])

    def test_inventory_without_totals_is_refused(self):
        world = self.world()
        del world.inventory_doc["totals"]
        world.save_inventory()
        world.happy()
        code, _, stderr, out_dir = world.check()
        self.assertEqual(code, 2)
        self.assertIn("totals", stderr)
        self.assertFalse(out_dir.exists())

    def test_failed_compile_with_no_container_is_a_report(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, hresult=HRESULT_FAILED), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        self.assertEqual(pass_defects(report), ["capture 0 HRESULT 0x80004005"])
        self.assertEqual(uninspectable_at(report), [(0, "vs")])
        self.assertIn("d_passes_returned_clean", failing_clauses(report))
        self.assertFalse(report["verdict"]["negative"])

    def test_failed_compile_that_holds_a_container_is_refused(self):
        def contain(manifest, summary):
            manifest["captures"][0]["container"]["status"] = "ok"

        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1, hresult=HRESULT_FAILED), Own(P1)))],
            mutate=contain,
        )
        self.unusable(world, "a failed compile holds a container")

    def test_returned_stage_with_an_empty_object_digest_earns_no_credit(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors(),
            mutate=lambda m, s: m["descriptors"][0]["passes"][0]["stages"]["ps"].update(
                object_word_sha256=""
            ),
        )
        report = self.failing(world)
        self.assertEqual(
            pass_defects(report), ["ps object holds no readable container"]
        )
        self.assertEqual(uninspectable_at(report), [(0, "ps")])

    def test_run_with_only_skipped_passes_is_a_report(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(ABSENT, ABSENT, skipped=True)),
                descriptor(W2, one_pass(ABSENT, ABSENT, skipped=True)),
            ],
        )
        report = self.failing(world)
        self.assertEqual(
            report["verdict"],
            {
                "positive": False,
                "pairing": False,
                "negative": False,
                "closure": False,
                "passed": False,
            },
        )
        self.assertEqual(report["negative"]["inspected"], 0)
        self.assertIn("pass skipped", pass_defects(report))

    def test_reuse_list_mixing_boot_and_generation_credits_the_generation_origin(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            pair_descriptors()
            + [
                descriptor(
                    W3, one_pass(Reuse(V1, phases=("boot", "generation")), Own(P1))
                )
            ],
            boot=[V1],
        )
        code, report, stderr, _ = world.check()
        self.assertEqual(code, 0, stderr)
        self.assertEqual(report["negative"]["uninspectable"], [])
        clause = report["closure"]["clauses"]["d_passes_returned_clean"]
        self.assertTrue(clause["passed"])

    def test_reuse_list_of_only_boot_captures_is_uninspectable(self):
        world = self.world(enumerated=[W1, W2, W3])
        world.run(
            "r0",
            pair_descriptors()
            + [descriptor(W3, one_pass(Reuse(V1, phases=("boot",)), Own(P1)))],
            boot=[V1],
        )
        report = self.failing(world)
        self.assertEqual(
            pass_defects(report), ["vs reuse has no eligible generation origin"]
        )
        self.assertEqual(uninspectable_at(report), [(2, "vs")])

    def test_stage_compiled_twice_credits_the_returned_capture_only(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, earlier=NV), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.passes(world)
        self.assertEqual(report["negative"]["hits"], [])
        self.assertEqual(report["negative"]["uninspectable"], [])

    def test_stage_compiled_twice_that_returns_the_negative_object_hits(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(NV.fetch(VF1), earlier=V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        report = self.failing(world)
        (hit,) = report["negative"]["hits"]
        self.assertEqual(hit["kind"], "equal_outside_vertex_fetch")

    def scenes(self, groups):
        def move(manifest, summary):
            entries = summary["descriptors"]
            summary["descriptors"] = []
            summary["scenes"] = []
            for geometries, meshes in groups(entries):
                summary["scenes"].append(
                    {"geometries": geometries, "mesh_particle_geometries": meshes}
                )

        return move

    @staticmethod
    def scene_entry(entry, duplicate=False):
        return {
            "descriptor_index": entry["descriptor_index"],
            "descriptor_words": entry["words"],
            "duplicate_of_earlier": duplicate,
            "generation_ok": entry["generation_ok"],
        }

    def scene_world(self, groups):
        world = self.world()
        world.run("r0", pair_descriptors(), mutate=self.scenes(groups))
        return world

    def test_descriptor_entries_under_scenes_reconcile(self):
        make = self.scene_entry
        world = self.scene_world(
            lambda e: [
                ([make(e[0]), {"name": "no descriptor"}], []),
                ([], [make(e[1])]),
            ]
        )
        self.passes(world)

    def test_scene_entry_repeating_an_earlier_descriptor_reconciles(self):
        make = self.scene_entry
        world = self.scene_world(
            lambda e: [([make(e[0]), make(e[0], True)], [make(e[1])])]
        )
        self.passes(world)

    def test_scene_entries_out_of_generation_order_are_refused(self):
        make = self.scene_entry
        world = self.scene_world(lambda e: [([make(e[1]), make(e[0])], [])])
        self.unusable(world, "descriptor_index is out of generation order")

    def test_scene_entry_with_other_words_is_refused(self):
        make = self.scene_entry

        def groups(entries):
            first = make(entries[0])
            first["descriptor_words"] = entries[1]["words"]
            return [([first, make(entries[1])], [])]

        self.unusable(self.scene_world(groups), "words differ from the manifest")

    def test_scene_entries_missing_a_descriptor_are_refused(self):
        make = self.scene_entry
        world = self.scene_world(lambda e: [([make(e[0])], [])])
        self.unusable(world, "differ in number")

    def test_scene_entry_naming_an_ungenerated_duplicate_is_refused(self):
        make = self.scene_entry
        world = self.scene_world(lambda e: [([make(e[1], True), make(e[0])], [])])
        self.unusable(world, "duplicate names a descriptor that was not generated")

    def test_scene_entries_must_be_objects(self):
        make = self.scene_entry
        cases = []
        for name, bad in (("null", None), ("number", 3), ("string", "x"), ("list", [])):
            cases.append((f"geometry-{name}", [([bad, "first"], ["second"])]))
            cases.append((f"mesh-{name}", [(["first"], [bad, "second"])]))
        for name, groups in cases:
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)

                def arrange(entries, groups=groups):
                    names = {"first": make(entries[0]), "second": make(entries[1])}

                    def fill(items):
                        return [
                            names[i] if isinstance(i, str) and i in names else i
                            for i in items
                        ]

                    return [(fill(g), fill(m)) for g, m in groups]

                world.run("r0", pair_descriptors(), mutate=self.scenes(arrange))
                self.unusable(world, "expected an object")

    def test_a_scene_and_a_descriptor_entry_must_be_objects(self):
        for name, damage in (
            ("scene", lambda m, s: s.update(scenes=[None])),
            ("descriptor", lambda m, s: s["descriptors"].__setitem__(0, None)),
        ):
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                world.run("r0", pair_descriptors(), mutate=damage)
                self.unusable(world, "expected an object")


BOOT_A = Shader("ps", alu(30))
BOOT_B = Shader("vs", alu(31))


def sha_of(data):
    return hashlib.sha256(data).hexdigest()


def container_sha(shader):
    return sha_of(shader.container()[0])


def witness(run, words, pass_index, capture):
    return {
        "run": run,
        "words": [hexword(word) for word in words],
        "pass": pass_index,
        "capture": capture,
    }


def stage_entry(shader, *witnesses):
    return {
        "stage": shader.stage,
        "container_sha256": container_sha(shader),
        "microcode_word_sha256": shader.word_sha(),
        "witnesses": list(witnesses),
    }


def boot_entry(shader, runs, *captures):
    held = sorted({run for run, _ in captures})
    return {
        "stage": shader.stage,
        "container_sha256": container_sha(shader),
        "microcode_word_sha256": shader.word_sha(),
        "captures": [
            {
                "run": run,
                "capture": capture,
                "family": "error_shader",
                "entry_function": "8257EE38",
            }
            for run, capture in captures
        ],
        "runs": held,
        "witnessed": held == sorted(runs),
    }


def by_key(entries):
    return sorted(entries, key=lambda e: (e["stage"], e["container_sha256"]))


class LiteralVariant:
    """The microcode of a shader in a container with different literals."""

    def __init__(self, base):
        self.base = base
        self.stage = base.stage

    def container(self):
        return build_container(
            self.base.stage,
            alu_words=self.base.alu,
            second_cf=self.base.cf,
            vfetch=self.base.vfetch,
            floats=((0xFC, (9, 9, 9, 9)),),
        )

    def code(self):
        return self.base.code()

    def raw(self):
        return self.base.raw()

    def word_sha(self):
        return self.base.word_sha()


class ClosureDocumentTests(WorldCase):
    def three(self):
        return self.world(enumerated=[W1, W2, W3])

    def closure_of(self, out_dir):
        return json.loads((out_dir / "closure.json").read_text(encoding="ascii"))

    def file_sha(self, *parts):
        return sha_of(Path(self.base, *parts).read_bytes())

    def binding(self, label):
        return {
            "label": label,
            "manifest_sha256": self.file_sha(label, "capture-manifest.json"),
            "summary_sha256": self.file_sha(label, "summary.json"),
        }

    def two_runs(self, world):
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A, BOOT_B],
        )
        world.run(
            "r1",
            [descriptor(W3, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
            boot=[BOOT_A],
        )

    def test_a_passing_run_writes_the_closure_document(self):
        world = self.three()
        self.two_runs(world)
        code, report, _, out_dir = world.check(runs=("r1", "r0"))
        self.assertEqual(code, 0)
        expected = {
            "schema": "generated-closure.v3",
            "complete": True,
            "gates": {
                "positive": True,
                "pairing": True,
                "negative": True,
                "closure": True,
            },
            "corpus_sha256": self.file_sha("corpus.json"),
            "base_sources_sha256": sha_of(
                (
                    f"fpk:Alpha.FPK {'a' * 64}\n"
                    f"fpk:Beta.FPK {'b' * 64}\n"
                    f"image:Pic.PNG {'c' * 64}\n"
                ).encode("ascii")
            ),
            "descriptors_sha256": self.file_sha("descriptors.json"),
            "inventory_sha256": self.file_sha("inventory.json"),
            "runs": [self.binding("r0"), self.binding("r1")],
            "diagnostic_runs": [],
            "stages": by_key(
                [
                    stage_entry(V1, witness("r0", W1, 0, 2)),
                    stage_entry(P1, witness("r0", W1, 0, 3)),
                    stage_entry(V2.fetch(VF1), witness("r0", W2, 0, 4)),
                    stage_entry(P2, witness("r0", W2, 0, 5)),
                    stage_entry(STRANGER_VS, witness("r1", W3, 0, 1)),
                    stage_entry(STRANGER_PS, witness("r1", W3, 0, 2)),
                ]
            ),
            "boot": by_key(
                [
                    boot_entry(BOOT_A, ["r0", "r1"], ("r0", 0), ("r1", 0)),
                    boot_entry(BOOT_B, ["r0", "r1"], ("r0", 1)),
                ]
            ),
            "boot_rejected": [],
            "run_phase": [],
            "run_phase_rejected": [],
        }
        self.assertEqual(self.closure_of(out_dir), expected)
        self.assertTrue(report["verdict"]["passed"])

    def test_a_boot_container_missing_from_a_run_is_not_witnessed(self):
        world = self.three()
        self.two_runs(world)
        _, _, _, out_dir = world.check(runs=("r0", "r1"))
        boot = {e["container_sha256"]: e for e in self.closure_of(out_dir)["boot"]}
        self.assertTrue(boot[container_sha(BOOT_A)]["witnessed"])
        lone = boot[container_sha(BOOT_B)]
        self.assertFalse(lone["witnessed"])
        self.assertEqual(lone["runs"], ["r0"])

    def test_a_single_run_witnesses_every_boot_container_it_holds(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A, BOOT_B],
        )
        code, _, _, out_dir = world.check()
        self.assertEqual(code, 0)
        boot = self.closure_of(out_dir)["boot"]
        self.assertEqual(len(boot), 2)
        self.assertTrue(all(entry["witnessed"] for entry in boot))

    def test_complete_is_false_exactly_when_a_gate_fails(self):
        def positive(world):
            world.run(
                "r0",
                [
                    descriptor(W1, one_pass(Own(V1), Own(P1))),
                    descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
                ],
            )

        def pairing(world):
            world.run(
                "r0",
                [
                    descriptor(W1, one_pass(Own(V1), Own(STRANGER_PS))),
                    descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                    descriptor(W3, one_pass(Own(STRANGER_VS), Own(P1))),
                ],
            )

        def negative(world):
            world.run(
                "r0",
                [
                    descriptor(W1, one_pass(Own(V1), Own(P1))),
                    descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                    descriptor(W3, one_pass(Own(STRANGER_VS), Own(NP))),
                ],
            )

        def closure(world):
            world.inventory_doc["closure"] = {"complete": False, "failing": {}}
            world.save_inventory()
            world.happy()

        for gate, setup, enumerated in (
            ("positive", positive, [W1, W2]),
            ("pairing", pairing, [W1, W2, W3]),
            ("negative", negative, [W1, W2, W3]),
            ("closure", closure, [W1, W2]),
        ):
            with self.subTest(gate=gate):
                base = self.base / gate
                base.mkdir()
                world = World(base, enumerated=enumerated)
                setup(world)
                code, report, _, out_dir = world.check()
                document = self.closure_of(out_dir)
                self.assertEqual(code, 1)
                self.assertIs(document["complete"], False)
                self.assertIs(document["gates"][gate], False)
                self.assertEqual(
                    document["gates"],
                    {g: report["verdict"][g] for g in CHECK.GATES},
                )

    def test_a_diagnostic_run_is_listed_apart_and_never_witnesses(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(STRANGER_PS))),
            ],
        )
        world.run(
            "diag",
            [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(P2)))],
            boot=[BOOT_A],
        )
        code, _, _, out_dir = world.check(diagnostic=("diag",))
        self.assertEqual(code, 1)
        document = self.closure_of(out_dir)
        self.assertEqual(document["runs"], [self.binding("r0")])
        self.assertEqual(document["diagnostic_runs"], [self.binding("diag")])
        digests = {e["container_sha256"] for e in document["stages"]}
        self.assertEqual(
            digests,
            {container_sha(s) for s in (V1, P1, V2.fetch(VF1), STRANGER_PS)},
        )
        self.assertEqual(document["boot"], [])
        runs = {w["run"] for e in document["stages"] for w in e["witnesses"]}
        self.assertEqual(runs, {"r0"})

    def test_a_descriptor_outside_the_enumeration_earns_no_witness(self):
        world = self.world()
        world.happy()
        world.run(
            "r1",
            [descriptor(NOT_ENUMERATED, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
        )
        code, _, _, out_dir = world.check(runs=("r0", "r1"))
        self.assertEqual(code, 1)
        document = self.closure_of(out_dir)
        self.assertIs(document["complete"], False)
        self.assertEqual(
            {e["container_sha256"] for e in document["stages"]},
            {container_sha(s) for s in (V1, P1, V2.fetch(VF1), P2)},
        )

    def test_a_reused_container_names_the_capture_it_reuses(self):
        world = self.three()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Reuse(V1), Reuse(P1))),
            ],
        )
        code, _, _, out_dir = world.check()
        self.assertEqual(code, 0)
        found = {e["container_sha256"]: e for e in self.closure_of(out_dir)["stages"]}
        self.assertEqual(
            found[container_sha(V1)]["witnesses"],
            [witness("r0", W1, 0, 0), witness("r0", W3, 0, 0)],
        )
        self.assertEqual(
            found[container_sha(P1)]["witnesses"],
            [witness("r0", W1, 0, 1), witness("r0", W3, 0, 1)],
        )

    def test_containers_sharing_microcode_are_separate_stages(self):
        world = self.three()
        variant = LiteralVariant(V1)
        self.assertEqual(variant.word_sha(), V1.word_sha())
        self.assertNotEqual(container_sha(variant), container_sha(V1))
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Own(variant), Own(STRANGER_PS))),
            ],
        )
        _, _, _, out_dir = world.check()
        same = [
            e
            for e in self.closure_of(out_dir)["stages"]
            if e["microcode_word_sha256"] == V1.word_sha()
        ]
        self.assertEqual(
            sorted(e["container_sha256"] for e in same),
            sorted([container_sha(V1), container_sha(variant)]),
        )
        self.assertEqual(sorted(e["witnesses"][0]["capture"] for e in same), [0, 4])

    def assert_rejected_compile_fails(self, report, out_dir):
        self.assertEqual(
            (report["verdict"]["closure"], report["verdict"]["positive"]),
            (False, True),
        )
        self.assertFalse(self.closure_of(out_dir)["complete"])
        clause = report["closure"]["clauses"]["g_no_rejected_compiles"]
        self.assertFalse(clause["passed"])
        self.assertEqual(
            {c["problem"] for c in clause["compiles"]}, {"compile_container_rejected"}
        )
        text = (out_dir / "coverage.md").read_text(encoding="ascii")
        self.assertIn("compile_container_rejected: run r0 boot capture 0", text)

    def test_a_boot_container_that_does_not_parse_is_listed_as_rejected(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A, BOOT_B],
        )
        path = world.base / "r0" / "capture" / "0000-boot-ps.container.bin"
        data = BOOT_A.container()[0] + bytes(4)
        path.write_bytes(data)

        def fix(doc):
            doc["captures"][0]["container"]["container_sha256"] = sha_of(data)
            doc["captures"][0]["container"]["length"] = len(data)

        edit_json(world.base / "r0" / "capture-manifest.json", fix)
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assert_rejected_compile_fails(report, out_dir)
        document = self.closure_of(out_dir)
        [rejected] = document["boot_rejected"]
        self.assertEqual(
            {k: rejected[k] for k in ("run", "capture", "stage", "family")},
            {"run": "r0", "capture": 0, "stage": "ps", "family": "error_shader"},
        )
        self.assertEqual(rejected["reason"], "trailing_bytes")
        self.assertEqual(
            [e["container_sha256"] for e in document["boot"]],
            [container_sha(BOOT_B)],
        )

    def test_a_boot_capture_without_a_container_is_a_rejected_candidate(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A],
            mutate=lambda m, s: m["captures"][0].update(
                container={"status": "unreadable", "length": 0, "file": ""}
            ),
        )
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assert_rejected_compile_fails(report, out_dir)
        document = self.closure_of(out_dir)
        self.assertEqual(
            [(r["capture"], r["reason"]) for r in document["boot_rejected"]],
            [(0, "container_unreadable")],
        )
        self.assertEqual(document["boot"], [])

    def test_boot_container_files_are_verified_like_generation_ones(self):
        world = self.world()
        world.happy()
        world.run(
            "r1",
            [descriptor(W3, one_pass(Own(STRANGER_VS), Own(STRANGER_PS)))],
            boot=[BOOT_A],
        )
        boot_file = world.base / "r1" / "capture" / "0000-boot-ps.container.bin"
        original = boot_file.read_bytes()
        boot_file.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        self.unusable(world, "container SHA-256 differs", runs=("r0", "r1"))
        boot_file.unlink()
        self.unusable(world, "not a file", runs=("r0", "r1"))

    def test_a_failed_boot_compile_holding_a_container_is_refused(self):
        world = self.world()
        world.run(
            "r0",
            [descriptor(W1, one_pass(Own(V1), Own(P1)))],
            boot=[BOOT_A],
            mutate=lambda m, s: m["captures"][0].update(hresult="0x80004005"),
        )
        self.unusable(world, "a failed compile holds a container")

    def test_a_returned_stage_matching_two_containers_has_no_witness(self):
        world = self.three()
        variant = LiteralVariant(V1)
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1, earlier=variant), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Own(V1), Own(STRANGER_PS))),
            ],
        )
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assertEqual(
            pass_defects(report),
            ["vs captures share microcode across different containers"],
        )
        self.assertIn((0, "vs"), uninspectable_at(report))
        document = self.closure_of(out_dir)
        self.assertIs(document["gates"]["closure"], False)
        self.assertIs(document["complete"], False)
        found = {e["container_sha256"]: e for e in document["stages"]}
        self.assertNotIn(container_sha(variant), found)
        self.assertEqual(
            found[container_sha(V1)]["witnesses"], [witness("r0", W3, 0, 5)]
        )

    def test_a_reuse_list_naming_two_containers_has_no_witness(self):
        world = self.three()
        variant = LiteralVariant(V1)
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(variant), Own(P2))),
                descriptor(W3, one_pass(Reuse(V1), Reuse(P1))),
            ],
        )
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assertEqual(
            pass_defects(report), ["vs reuse names captures with different containers"]
        )
        self.assertIn((2, "vs"), uninspectable_at(report))
        document = self.closure_of(out_dir)
        self.assertIs(document["complete"], False)
        found = {e["container_sha256"]: e for e in document["stages"]}
        self.assertEqual(
            found[container_sha(V1)]["witnesses"], [witness("r0", W1, 0, 0)]
        )
        self.assertEqual(
            [w["words"] for w in found[container_sha(variant)]["witnesses"]],
            [[hexword(word) for word in W2]],
        )

    def test_malformed_boot_metadata_is_refused_whether_or_not_it_decodes(self):
        cases = (
            ("microcode_word_sha256", "nothex", "microcode_word_sha256"),
            ("microcode_sha256", 5, "microcode_sha256"),
            ("header", "x", "header"),
            ("header", ["0x1"], "hexadecimal"),
            ("layout_ok", "yes", "layout_ok"),
            ("extent", "big", "extent"),
            ("microcode_offset", -1, "microcode_offset"),
            ("microcode_size", None, "microcode_size"),
            ("stage", 3, "stage"),
            ("stage", "vs", "container stage differs"),
        )
        for key, value, message in cases:
            with self.subTest(key=key, value=value):
                base = self.base / f"{key}-{len(str(value))}-{type(value).__name__}"
                base.mkdir()
                world = World(base)
                world.run(
                    "r0",
                    [
                        descriptor(W1, one_pass(Own(V1), Own(P1))),
                        descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                    ],
                    boot=[BOOT_A],
                )
                path = base / "r0" / "capture" / "0000-boot-ps.container.bin"
                data = BOOT_A.container()[0] + bytes(4)
                path.write_bytes(data)

                def damage(doc, key=key, value=value):
                    container = doc["captures"][0]["container"]
                    container["container_sha256"] = sha_of(data)
                    container["length"] = len(data)
                    container[key] = value

                edit_json(base / "r0" / "capture-manifest.json", damage)
                self.unusable(world, message)

    def test_a_reuse_list_mixing_phases_is_judged_before_any_filter(self):
        world = self.three()
        variant = LiteralVariant(V1)
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(
                    W3,
                    one_pass(Reuse(V1, phases=("generation", "boot")), Reuse(P1)),
                ),
            ],
            boot=[variant],
        )
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assertEqual(
            pass_defects(report), ["vs reuse names captures with different containers"]
        )
        self.assertIn((2, "vs"), uninspectable_at(report))
        document = self.closure_of(out_dir)
        self.assertIs(document["gates"]["closure"], False)
        self.assertIs(document["complete"], False)
        found = {e["container_sha256"]: e for e in document["stages"]}
        self.assertEqual(
            found[container_sha(V1)]["witnesses"], [witness("r0", W1, 0, 1)]
        )
        self.assertNotIn(container_sha(variant), found)

    def layout_failure(self, name, data, reason, stage, extent, damage=None):
        """A one-capture boot run whose container the harness calls unusable."""
        base = self.base / name
        base.mkdir()
        world = World(base)
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A],
        )
        (base / "r0" / "capture" / "0000-boot-ps.container.bin").write_bytes(data)
        head = (data + bytes(36))[:36] if len(data) >= 36 else bytes(36)
        shape = {
            "status": "ok",
            "length": len(data),
            "file": "capture/0000-boot-ps.container.bin",
            "container_sha256": sha_of(data),
            "layout_ok": False,
            "layout_reason": reason,
            "stage": stage,
            "header": [hexword(w) for w in struct.unpack(">9I", head)],
            "extent": extent,
            "microcode_offset": 0,
            "microcode_size": 0,
            "microcode_sha256": "",
            "microcode_word_sha256": "",
        }
        for key, value in (damage or {}).items():
            if value is None:
                del shape[key]
            else:
                shape[key] = value

        def swap(doc):
            doc["captures"][0]["container"] = shape

        edit_json(base / "r0" / "capture-manifest.json", swap)
        return world

    def extent_failure(self):
        data = struct.pack(">9I", 0x102A1100, 64, 1000, 0, 0, 0, 0, 0, 0) + bytes(28)
        return data, "extent_exceeds_source", "ps", 1064

    def test_a_harness_marked_boot_layout_failure_is_a_rejected_candidate(self):
        cases = (
            ("bad_flags", bytes(64), "bad_flags", "", 0),
            ("header_truncated", bytes(20), "header_truncated", "", 0),
            ("extent", *self.extent_failure()),
        )
        for name, data, reason, stage, extent in cases:
            with self.subTest(name):
                world = self.layout_failure(name, data, reason, stage, extent)
                code, report, stderr, out_dir = world.check()
                self.assertEqual(code, 1, stderr)
                self.assert_rejected_compile_fails(report, out_dir)
                document = self.closure_of(out_dir)
                [rejected] = document["boot_rejected"]
                self.assertEqual(
                    (rejected["run"], rejected["capture"], rejected["reason"]),
                    ("r0", 0, reason),
                )
                self.assertEqual(document["boot"], [])

    def test_a_layout_failure_the_harness_cannot_write_is_refused(self):
        cases = (
            ("unknown", {"layout_reason": "weird"}, "unknown layout reason"),
            ("flags", {"layout_reason": "bad_flags"}, "contradicts the container"),
            ("missing", {"layout_reason": None}, "layout_reason"),
            ("hash", {"microcode_word_sha256": "a" * 64}, "holds no microcode_word"),
            ("raw", {"microcode_sha256": "a" * 64}, "holds no microcode_sha256"),
            ("header", {"header": [hexword(0)] * 9}, "header differs"),
            ("short", {"header": [hexword(0)] * 8}, "header must hold 9 words"),
            ("extent", {"extent": 1}, "extent differs"),
            ("stage", {"stage": "vs"}, "stage differs from its flags"),
            ("size", {"microcode_size": 4}, "holds no microcode_size"),
            ("offset", {"microcode_offset": 4}, "holds no microcode_offset"),
        )
        for name, damage, message in cases:
            with self.subTest(name):
                world = self.layout_failure(name, *self.extent_failure(), damage=damage)
                self.unusable(world, message)
        world = self.layout_failure(
            "truncated-claim", bytes(64), "header_truncated", "", 0
        )
        self.unusable(world, "contradicts the container")

    def test_a_layout_failure_in_a_generation_capture_is_refused(self):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
        )
        data = bytes(64)
        path = world.base / "r0" / "capture" / "0000-generation-vs.container.bin"
        path.write_bytes(data)

        def swap(doc):
            container = doc["captures"][0]["container"]
            container.update(
                length=64,
                container_sha256=sha_of(data),
                layout_ok=False,
                layout_reason="bad_flags",
                stage="",
                header=[hexword(0)] * 9,
                extent=0,
                microcode_offset=0,
                microcode_size=0,
                microcode_sha256="",
                microcode_word_sha256="",
            )

        edit_json(world.base / "r0" / "capture-manifest.json", swap)
        self.unusable(world, "container rejected")

    def test_every_json_input_refuses_a_repeated_key(self):
        def corpus_pin(world, text):
            world.fixtures_doc["corpus_sha256"] = sha_of(text.encode("ascii"))
            world.save_fixtures()

        inputs = (
            ("manifest", lambda w: w.base / "r0" / "capture-manifest.json", None),
            ("summary", lambda w: w.base / "r0" / "summary.json", None),
            ("descriptors", lambda w: w.descriptors, None),
            ("inventory", lambda w: w.inventory, None),
            ("fixtures", lambda w: w.fixtures, None),
            ("corpus", lambda w: w.corpus, corpus_pin),
        )
        for name, locate, pin in inputs:
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                world.happy()
                path = locate(world)
                text = path.read_text(encoding="ascii")
                text = text.replace("{", '{"again": 1, "again": 2,', 1)
                path.write_text(text, encoding="ascii")
                if pin:
                    pin(world, text)
                self.unusable(world, "duplicate JSON key")

    def test_a_reuse_list_must_name_one_container(self):
        def widen(manifest, summary):
            stage = manifest["descriptors"][2]["passes"][0]["stages"]["vs"]
            stage.update(reused_capture=0, reused_captures=[0, 2])

        world = self.three()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
                descriptor(W3, one_pass(Reuse(V1), Reuse(P1))),
            ],
            mutate=widen,
        )
        code, report, _, out_dir = world.check()
        self.assertEqual(code, 1)
        self.assertEqual(
            pass_defects(report), ["vs reuse names captures with different containers"]
        )
        document = self.closure_of(out_dir)
        self.assertIs(document["complete"], False)
        found = {e["container_sha256"]: e for e in document["stages"]}
        self.assertEqual(
            found[container_sha(V1)]["witnesses"], [witness("r0", W1, 0, 0)]
        )

    @staticmethod
    def layout_bytes(flags, virtual, physical, metadata, offset, size, total):
        head = struct.pack(">9I", flags, virtual, physical, 0, 0, 0, metadata, 0, 0)
        body = bytearray(total)
        body[:36] = head
        if 36 <= metadata and metadata + 8 <= total:
            body[metadata : metadata + 8] = struct.pack(">II", offset, size)
        return bytes(body)

    def layout_samples(self):
        """Containers that fail each step of the harness's layout check."""
        make = self.layout_bytes
        vs, ps = 0x102A1101, 0x102A1100
        return (
            ("header_truncated", bytes(20), "", 0),
            ("bad_flags", bytes(64), "", 0),
            ("virtual_size_below_header", make(vs, 20, 0, 0, 0, 0, 64), "vs", 0),
            ("extent_exceeds_source", make(ps, 64, 1000, 0, 0, 0, 64), "ps", 1064),
            ("stage_metadata_extent", make(ps, 64, 0, 10, 0, 0, 64), "ps", 64),
            ("microcode_alignment", make(ps, 80, 16, 36, 0, 6, 96), "ps", 96),
            ("microcode_extent", make(ps, 80, 16, 36, 0, 24, 96), "ps", 96),
            ("microcode_extent", make(ps, 80, 16, 36, 0, 8, 96), "ps", 96),
        )

    def test_every_layout_failure_is_recomputed_from_the_bytes(self):
        from_checker = CHECK.LAYOUT_REASONS
        samples = self.layout_samples()
        self.assertEqual({s[0] for s in samples}, set(from_checker))
        for number, (reason, data, stage, extent) in enumerate(samples):
            with self.subTest(reason=reason, number=number):
                world = self.layout_failure(f"ok{number}", data, reason, stage, extent)
                code, report, stderr, out_dir = world.check()
                self.assertEqual(code, 1, stderr)
                self.assert_rejected_compile_fails(report, out_dir)
                [rejected] = self.closure_of(out_dir)["boot_rejected"]
                self.assertEqual(rejected["reason"], reason)
            for other in from_checker:
                if other == reason:
                    continue
                with self.subTest(reason=reason, claimed=other, number=number):
                    world = self.layout_failure(
                        f"bad{number}-{other}", data, other, stage, extent
                    )
                    self.unusable(world, "contradicts the container bytes")

    def test_an_accepted_layout_must_agree_with_the_bytes(self):
        world = self.layout_failure(
            "garbage",
            bytes(64),
            "",
            "",
            0,
            damage={"layout_ok": True, "layout_reason": ""},
        )
        self.unusable(world, "contradicts the container bytes")
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=[BOOT_A],
            mutate=lambda m, s: m["captures"][0]["container"].update(
                layout_reason="bad_flags"
            ),
        )
        self.unusable(world, "names a layout reason")

    def test_a_container_record_holds_a_known_status_and_its_fields(self):
        cases = (
            ("unknown", 0, {"status": "weird"}, "unknown container status"),
            ("unknown-copied", 0, {"status": "weird", "file": ""}, "unknown"),
            ("unreadable", 0, {"status": "unreadable"}, "names a file or a length"),
            ("length", 0, {"status": "empty", "file": "", "length": 5}, "a length"),
            ("file", 0, {"file": "capture/other.bin"}, "capture stem"),
            ("empty", 0, {"length": 0}, "a copied container is empty"),
            ("failed", 1, {"status": "unreadable"}, "a failed compile holds"),
            ("incomplete", 1, {"status": "weird"}, "unknown container status"),
            (
                "incomplete-file",
                1,
                {"status": "ok", "file": "capture/other.bin", "length": 5},
                "capture stem",
            ),
        )
        for name, index, damage, message in cases:
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                own = Own(V1, hresult=HRESULT_FAILED) if name == "failed" else Own(V1)
                if name.startswith("incomplete"):
                    own = Own(V1, complete=False)
                world.run(
                    "r0",
                    [descriptor(W1, one_pass(own, Own(P1)))],
                    boot=[BOOT_A],
                    mutate=lambda m, s, i=index, d=damage: m["captures"][i][
                        "container"
                    ].update(d),
                )
                self.unusable(world, message)

    def test_a_recursion_error_is_an_input_error(self):
        world = self.world()
        world.happy()
        with mock.patch.object(CHECK, "run", side_effect=RecursionError):
            code, _, stderr, _ = world.check()
        self.assertEqual(code, 2)
        self.assertIn("error:", stderr)

    def test_every_json_input_refuses_deep_nesting(self):
        inputs = (
            ("manifest", lambda w: w.base / "r0" / "capture-manifest.json"),
            ("summary", lambda w: w.base / "r0" / "summary.json"),
            ("descriptors", lambda w: w.descriptors),
            ("inventory", lambda w: w.inventory),
            ("fixtures", lambda w: w.fixtures),
            ("corpus", lambda w: w.corpus),
        )
        deep = "[" * 100000 + "]" * 100000
        for name, locate in inputs:
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                world.happy()
                locate(world).write_text(deep, encoding="ascii")
                if name == "corpus":
                    world.fixtures_doc["corpus_sha256"] = sha_of(deep.encode("ascii"))
                    world.save_fixtures()
                self.unusable(world, "not valid JSON")

    def test_the_closure_document_is_deterministic(self):
        world = self.three()
        self.two_runs(world)
        outs = []
        for runs in (("r0", "r1"), ("r1", "r0"), ("r0", "r1")):
            code, _, _, out_dir = world.check(runs=runs)
            self.assertEqual(code, 0)
            outs.append((out_dir / "closure.json").read_bytes())
        self.assertEqual(outs[0], outs[1])
        self.assertEqual(outs[0], outs[2])


RUN_V = Shader("vs", alu(40))
RUN_P = Shader("ps", alu(41))
FILE_V = Shader("vs", alu(42))


def run_entry(shader, runs, *captures):
    held = sorted({run for run, _ in captures})
    return {
        "stage": shader.stage,
        "container_sha256": container_sha(shader),
        "microcode_word_sha256": shader.word_sha(),
        "captures": [
            {
                "run": run,
                "capture": capture,
                "entry_function": "8257EE38",
                "caller": "0x8254B608",
            }
            for run, capture in captures
        ],
        "runs": held,
        "witnessed": held == sorted(runs),
    }


class RunModeTests(WorldCase):
    def closure_of(self, out_dir):
        return json.loads((out_dir / "closure.json").read_text(encoding="ascii"))

    def add_run(self, world, label="m0", boot=(BOOT_A,), run=(RUN_V, RUN_P), **extra):
        creates = extra.pop("creates", None)
        if creates is None:
            creates = [
                ("boot", BOOT_A, (0,)),
                ("run", RUN_V, (1,)),
                ("run", FILE_V, ()),
            ]
        return world.run_mode(label, boot, run, creates, **extra)

    def paired(self, boot=(BOOT_A,), **extra):
        world = self.world()
        world.run(
            "r0",
            [
                descriptor(W1, one_pass(Own(V1), Own(P1))),
                descriptor(W2, one_pass(Own(V2.fetch(VF1)), Own(P2))),
            ],
            boot=list(boot),
        )
        self.add_run(world, **extra)
        return world

    def test_a_run_mode_run_enters_the_closure_document(self):
        world = self.paired()
        code, report, _, out_dir = world.check(runs=("m0", "r0"))
        self.assertEqual(code, 0)
        document = self.closure_of(out_dir)
        self.assertEqual(document["schema"], "generated-closure.v3")
        self.assertEqual(
            document["runs"], [self.binding(world, "m0"), self.binding(world, "r0")]
        )
        self.assertEqual(
            document["run_phase"],
            by_key(
                [
                    run_entry(RUN_V, ["m0"], ("m0", 1)),
                    run_entry(RUN_P, ["m0"], ("m0", 2)),
                ]
            ),
        )
        self.assertEqual(document["run_phase_rejected"], [])
        self.assertEqual(
            document["boot"],
            [boot_entry(BOOT_A, ["m0", "r0"], ("m0", 0), ("r0", 0))],
        )
        self.assertEqual(
            len(document["stages"]), 4, "run mode adds no generation stage"
        )
        self.assertTrue(report["verdict"]["passed"])

    def binding(self, world, label):
        base = world.base / label
        return {
            "label": label,
            "manifest_sha256": sha_of((base / "capture-manifest.json").read_bytes()),
            "summary_sha256": sha_of((base / "summary.json").read_bytes()),
        }

    def test_a_run_mode_run_changes_no_gate_verdict_or_count(self):
        for name, enumerated, code in (
            ("passing", [W1, W2], 0),
            ("closure_fails", [W1, W2, W3], 1),
        ):
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base, enumerated=enumerated)
                world.happy()
                self.add_run(world)
                alone = world.check(runs=("r0",))
                both = world.check(runs=("r0", "m0"))
                self.assertEqual((alone[0], both[0]), (code, code))
                for key in (
                    "verdict",
                    "pinned",
                    "generated",
                    "positive",
                    "pairing",
                    "negative",
                    "closure",
                ):
                    self.assertEqual(alone[1][key], both[1][key], key)
                self.assertEqual(
                    alone[1]["inputs"]["runs"], both[1]["inputs"]["runs"][1:]
                )
                self.assertEqual(
                    self.closure_of(alone[3])["stages"],
                    self.closure_of(both[3])["stages"],
                )

    def test_the_report_lists_a_run_mode_run_with_its_run_count(self):
        world = self.paired()
        _, report, _, out_dir = world.check(runs=("r0", "m0"))
        self.assertEqual(
            report["inputs"]["runs"][0],
            {
                "run": "m0",
                "captures": 3,
                "captures_by_phase": {
                    "boot": 1,
                    "generation": 0,
                    "background": 0,
                    "run": 2,
                },
                "descriptors": 0,
                "passes": 0,
                "manifest_sha256": self.binding(world, "m0")["manifest_sha256"],
                "summary_sha256": self.binding(world, "m0")["summary_sha256"],
            },
        )
        self.assertNotIn("run", report["inputs"]["runs"][1]["captures_by_phase"])
        text = (out_dir / "coverage.md").read_text(encoding="ascii")
        self.assertIn(
            "- run m0: 0 descriptors, 0 passes, 3 captures (boot 1, generation 0, "
            "background 0, run 2)",
            text,
        )
        self.assertIn("5 captures (boot 1, generation 4, background 0)", text)

    def test_a_run_phase_container_is_witnessed_only_when_every_run_mode_run_holds_it(
        self,
    ):
        world = self.paired()
        self.add_run(world, "m1", boot=(), run=(RUN_V,), creates=[])
        _, _, _, out_dir = world.check(runs=("r0", "m0", "m1"))
        entries = {
            e["container_sha256"]: e for e in self.closure_of(out_dir)["run_phase"]
        }
        held = entries[container_sha(RUN_V)]
        self.assertEqual((held["runs"], held["witnessed"]), (["m0", "m1"], True))
        self.assertEqual(
            [(c["run"], c["capture"]) for c in held["captures"]],
            [("m0", 1), ("m1", 0)],
        )
        lone = entries[container_sha(RUN_P)]
        self.assertEqual((lone["runs"], lone["witnessed"]), (["m0"], False))
        self.assertNotIn(container_sha(FILE_V), entries)

    def test_boot_containers_of_run_mode_runs_join_the_boot_witnessing_rule(self):
        world = self.paired(boot=(BOOT_A, BOOT_B))
        _, _, _, out_dir = world.check(runs=("r0", "m0"))
        boot = {e["container_sha256"]: e for e in self.closure_of(out_dir)["boot"]}
        self.assertTrue(boot[container_sha(BOOT_A)]["witnessed"])
        self.assertEqual(boot[container_sha(BOOT_A)]["runs"], ["m0", "r0"])
        self.assertFalse(boot[container_sha(BOOT_B)]["witnessed"])
        self.assertEqual(boot[container_sha(BOOT_B)]["runs"], ["r0"])
        _, _, _, alone = world.check(runs=("r0",))
        self.assertTrue(all(e["witnessed"] for e in self.closure_of(alone)["boot"]))

    def test_without_a_run_mode_run_the_run_phase_lists_are_empty(self):
        world = self.world()
        world.happy()
        _, _, _, out_dir = world.check()
        document = self.closure_of(out_dir)
        self.assertEqual(document["run_phase"], [])
        self.assertEqual(document["run_phase_rejected"], [])
        self.assertEqual(document["schema"], "generated-closure.v3")

    def test_a_run_mode_run_alone_cannot_pass_the_gates(self):
        world = self.world()
        self.add_run(world)
        self.unusable(world, "at least one direct mode run is required", runs=("m0",))

    def test_a_diagnostic_run_must_be_a_direct_mode_run(self):
        world = self.paired()
        self.unusable(
            world,
            "a diagnostic run must be recorded in direct mode",
            runs=("r0",),
            diagnostic=("m0",),
        )

    def test_the_closure_document_is_deterministic_with_a_run_mode_run(self):
        world = self.paired()
        outs = []
        for runs in (("r0", "m0"), ("m0", "r0"), ("r0", "m0")):
            code, _, _, out_dir = world.check(runs=runs)
            self.assertEqual(code, 0)
            outs.append((out_dir / "closure.json").read_bytes())
        self.assertEqual(outs[0], outs[1])
        self.assertEqual(outs[0], outs[2])

    def test_stock_mode_is_still_refused(self):
        world = self.world()
        world.happy()
        self.add_run(world, mutate=lambda m, s: m.update(mode="stock"))
        self.unusable(
            world, "stock mode is refused; direct or run mode", runs=("r0", "m0")
        )

    def test_a_direct_run_refuses_a_run_phase_capture(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors(),
            mutate=lambda m, s: m["captures"][0].update(phase="run"),
        )
        self.unusable(world, "unknown phase 'run' for direct mode")

    def refusals(self):
        def summary(**change):
            return lambda m, s: s.update(**change)

        def block(**change):
            return lambda m, s: s["run"].update(**change)

        def totals(**change):
            return lambda m, s: m["totals"].update(**change)

        def capture(position, **change):
            return lambda m, s: m["captures"][position].update(**change)

        def create(position, **change):
            return lambda m, s: m["creates"][position].update(**change)

        def match(position, **change):
            return lambda m, s: m["creates"][position]["compile_match"].update(**change)

        def container(position, **change):
            return lambda m, s: m["creates"][position]["container"].update(**change)

        def drop(path, key):
            def change(m, s):
                holder = {"m": m, "s": s}[path[0]]
                for step in path[1:]:
                    holder = holder[step]
                del holder[key]

            return change

        return (
            (
                "result",
                summary(result="failed"),
                "the run is not clean (result=failed)",
            ),
            ("exit code", summary(exit_code=3), "the run is not clean (exit_code=3)"),
            ("failures", summary(failures=["x"]), "the run is not clean (failures=1)"),
            ("point", block(point_reached=False), "the run point was not reached"),
            ("point type", block(point_reached="yes"), "'point_reached' must be bool"),
            ("late compile", block(late_compiles=1), "arrived after"),
            ("late create", block(late_creates=1), "arrived after"),
            ("no run block", drop("s", "run"), "missing 'run'"),
            ("compile count", block(compiles=9), "summary compile count differs"),
            ("create count", block(creates=9), "summary create count differs"),
            (
                "compiles before the point",
                block(compiles_before_point=0),
                "compiles before the point differ from the boot captures",
            ),
            ("manifest late", totals(late=1), "the manifest counts late entries"),
            ("run total", totals(run=5), "totals.run disagrees"),
            ("no run total", drop(("m", "totals"), "run"), "missing 'run'"),
            (
                "descriptors",
                lambda m, s: m["descriptors"].append({}),
                "a run mode manifest holds descriptors",
            ),
            (
                "generation phase",
                capture(1, phase="generation"),
                "unknown phase 'generation' for run mode",
            ),
            (
                "background phase",
                capture(1, phase="background"),
                "unknown phase 'background' for run mode",
            ),
            ("descriptor", capture(1, descriptor=0), "names a descriptor or pass"),
            ("run stage", capture(1, stage="gs"), "unsupported run stage 'gs'"),
            ("no caller", drop(("m", "captures", 0), "caller"), "missing 'caller'"),
            ("caller form", capture(0, caller="8254B608"), "8-digit hexadecimal"),
            ("capture index", capture(1, index=2), "differs from its position"),
            ("no creates", drop(("m",), "creates"), "missing 'creates'"),
            ("create index", create(1, index=0), "index 0 differs from its position 1"),
            ("create phase", create(1, phase="generation"), "unknown phase"),
            ("create stage", create(1, stage="gs"), "unsupported create stage"),
            ("create caller", create(1, caller="x"), "8-digit hexadecimal"),
            ("create pointer", create(1, pointer="5"), "8-digit hexadecimal"),
            ("image offset", create(1, image_offset=4), "image offset without"),
            ("create thread", create(1, thread=-1), "'thread' out of range"),
            (
                "create complete",
                container(1, status="empty"),
                "complete contradicts",
            ),
            (
                "no container",
                drop(("m", "creates", 1), "container"),
                "missing 'container'",
            ),
            (
                "unknown status",
                container(1, status="weird"),
                "unknown container status",
            ),
            ("basis", match(1, basis="weird"), "unknown compile match basis"),
            ("matched capture", match(1, capture=9, captures=[9]), "does not exist"),
            ("matched order", match(1, captures=[1, 0]), "not sorted, unique and led"),
            ("matched lead", match(1, capture=-1), "not sorted, unique and led"),
            (
                "matched other container",
                match(1, capture=0, captures=[0]),
                "container differs from the compile 0 it matches",
            ),
            (
                "matched and filed",
                container(1, file="create/0001-vs.container.bin"),
                "names a file or no compile",
            ),
            (
                "matched to nothing",
                match(1, basis="container_sha256", capture=-1, captures=[]),
                "names a file or no compile",
            ),
            (
                "words basis with compiles",
                match(2, basis="microcode_words_only", capture=0, captures=[0]),
                "basis microcode_words_only names compiles",
            ),
            (
                "not copied but held",
                match(2, basis="not_copied"),
                "no match basis or no length",
            ),
            ("no length", container(2, length=0), "no match basis or no length"),
            (
                "unread with a file",
                lambda m, s: (
                    m["creates"][2].update(complete=False),
                    m["creates"][2]["container"].update(status="unreadable"),
                    m["creates"][2]["compile_match"].update(basis="not_copied"),
                ),
                "status unreadable names a file or a compile",
            ),
            (
                "unread with a match",
                lambda m, s: (
                    m["creates"][1].update(complete=False),
                    m["creates"][1]["container"].update(status="empty", file=""),
                ),
                "status empty names a file or a compile",
            ),
            (
                "create file name",
                container(2, file="create/other.container.bin"),
                "does not follow the capture stem",
            ),
            (
                "incomplete capture",
                capture(1, complete=False, incomplete_reason="in_flight"),
                "a run mode capture is incomplete (in_flight)",
            ),
            (
                "incomplete boot capture",
                capture(0, complete=False, incomplete_reason="in_flight"),
                "a run mode capture is incomplete (in_flight)",
            ),
            (
                "failed compile",
                capture(1, hresult="0x80004005"),
                "a run mode capture is a failed compile",
            ),
            (
                "incomplete create",
                create(1, complete=False),
                "the create is incomplete: its container file was not written",
            ),
            (
                "uncopied create",
                lambda m, s: m["creates"][2].update(
                    complete=False,
                    container={"status": "unreadable", "length": 0, "file": ""},
                    compile_match={
                        "basis": "not_copied",
                        "capture": -1,
                        "captures": [],
                        "source_ambiguous": False,
                    },
                ),
                "the create is incomplete (container status unreadable)",
            ),
            (
                "create stage",
                lambda m, s: m["creates"][1].update(
                    stage="ps", entry_function="826944D8"
                ),
                "stage differs from the compile 1 it matches",
            ),
            *(
                (
                    f"create {key}",
                    container(1, **{key: value}),
                    f"{key} differs from the compile 1 it matches",
                )
                for key, value in (
                    ("length", 4096),
                    ("layout_ok", False),
                    ("layout_reason", "bad_flags"),
                    ("stage", "ps"),
                    ("header", [hexword(0)] * 9),
                    ("extent", 1),
                    ("microcode_offset", 1),
                    ("microcode_size", 4),
                    ("microcode_sha256", "0" * 64),
                    ("microcode_word_sha256", "0" * 64),
                )
            ),
            *(
                (
                    f"direct member {key} {value!r}",
                    summary(**{key: value}),
                    f"a run mode summary holds the direct mode member '{key}'",
                )
                for key, value in (
                    ("takeover", {"reached": True, "preconditions_hold": True}),
                    ("generation_mode", "run"),
                    ("generation_mode", "direct"),
                    ("descriptors", []),
                    ("scenes", []),
                    ("archives", []),
                    ("scene_classes", {}),
                    ("light_rig", {}),
                    ("lifetime", {}),
                    ("library_state_after_batch", {}),
                )
            ),
            ("summary member", summary(extra=1), "unknown summary member 'extra'"),
            ("run block member", block(extra=1), "unknown member 'extra'"),
            (
                "run block short",
                drop(("s", "run"), "log_stub_calls"),
                "missing 'log_stub_calls'",
            ),
            (
                "run block tail",
                block(guest_log_tail="x"),
                "'guest_log_tail' must be list",
            ),
            (
                "run block limit",
                block(limit_seconds="115"),
                "'limit_seconds' must be int",
            ),
            (
                "boot count beyond the captures",
                block(compiles_before_point=2),
                "compiles before the point differ from the boot captures",
            ),
            (
                "boot create after a run create",
                create(2, phase="boot"),
                "a boot create follows a run create",
            ),
            (
                "boot create of a run compile",
                create(1, phase="boot"),
                "boot create 1 matches a compile of the run phase",
            ),
            (
                "empty container",
                capture(1, container={"status": "empty", "length": 0, "file": ""}),
                "a run mode capture holds no copied container (empty)",
            ),
            (
                "complete with a reason",
                capture(1, incomplete_reason="in_flight"),
                "a complete run mode capture names an incomplete reason",
            ),
            (
                "capture entry function",
                capture(1, entry_function="826945E8"),
                "unknown compile entry '826945E8'",
            ),
            (
                "capture from a file",
                capture(1, entry_function="8257EDC8"),
                "a compile from a file is never a complete capture",
            ),
            (
                "create entry function",
                create(1, entry_function="826944D8"),
                "entry function differs from the create stage",
            ),
            (
                "ambiguous sources without a match",
                match(2, source_ambiguous=True),
                "basis no_earlier_capture names no compile sources to differ",
            ),
            (
                "run capture family",
                capture(1, family="gfx_ps"),
                "a run capture names a boot family",
            ),
            ("totals member", totals(extra=1), "unexpected totals member 'extra'"),
            (
                "manifest member",
                lambda m, s: m.update(extra=1),
                "unknown manifest member 'extra'",
            ),
            (
                "direct manifest member",
                lambda m, s: m.update(lifetime={}),
                "unknown manifest member 'lifetime'",
            ),
        )

    def test_every_run_mode_refusal_names_its_reason(self):
        for number, (name, mutate, message) in enumerate(self.refusals()):
            with self.subTest(name):
                base = self.base / f"case{number}"
                base.mkdir()
                world = World(base)
                world.happy()
                self.add_run(world, mutate=mutate)
                self.unusable(world, message, runs=("r0", "m0"))

    def test_run_mode_files_are_verified_like_generation_ones(self):
        files = {
            "run capture": "capture/0001-run-vs.container.bin",
            "boot capture": "capture/0000-boot-ps.container.bin",
            "create": "create/0002-vs.container.bin",
        }
        for number, (name, relative) in enumerate(files.items()):
            with self.subTest(name):
                base = self.base / f"file{number}"
                base.mkdir()
                world = World(base)
                world.happy()
                self.add_run(world)
                path = base / "m0" / relative
                original = path.read_bytes()
                path.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
                self.unusable(world, "container SHA-256 differs", runs=("r0", "m0"))
                path.write_bytes(original + bytes(4))
                self.unusable(world, "container length differs", runs=("r0", "m0"))
                path.unlink()
                self.unusable(world, "not a file", runs=("r0", "m0"))

    def test_a_run_mode_manifest_refuses_a_repeated_key(self):
        world = self.paired()
        path = world.base / "m0" / "capture-manifest.json"
        text = path.read_text(encoding="ascii")
        path.write_text(
            text.replace("{", '{"again": 1, "again": 2,', 1), encoding="ascii"
        )
        self.unusable(world, "duplicate JSON key", runs=("r0", "m0"))

    def swap_file(self, world, relative, data, **fields):
        path = world.base / "m0" / relative
        path.write_bytes(data)
        position = int(path.name[:4])
        kind = "creates" if path.parent.name == "create" else "captures"

        def fix(doc):
            doc[kind][position]["container"].update(
                container_sha256=sha_of(data), length=len(data), **fields
            )

        edit_json(world.base / "m0" / "capture-manifest.json", fix)

    def test_a_run_mode_container_the_extractor_rejects_refuses_the_run(self):
        for name, relative, shader in (
            ("run capture", "capture/0001-run-vs.container.bin", RUN_V),
            ("boot capture", "capture/0000-boot-ps.container.bin", BOOT_A),
        ):
            with self.subTest(name):
                base = self.base / name.replace(" ", "")
                base.mkdir()
                world = World(base)
                world.happy()
                self.add_run(world, creates=[])
                self.swap_file(world, relative, shader.container()[0] + bytes(4))
                self.unusable(world, "container has trailing bytes", runs=("r0", "m0"))

    def test_a_run_mode_container_without_an_accepted_layout_refuses_the_run(self):
        layout = dict(
            layout_ok=False,
            layout_reason="bad_flags",
            stage="",
            header=[hexword(0)] * 9,
            extent=0,
            microcode_offset=0,
            microcode_size=0,
            microcode_sha256="",
            microcode_word_sha256="",
        )
        for name, relative in (
            ("run capture", "capture/0001-run-vs.container.bin"),
            ("create", "create/0000-vs.container.bin"),
        ):
            with self.subTest(name):
                base = self.base / name.replace(" ", "")
                base.mkdir()
                world = World(base)
                world.happy()
                self.add_run(world, creates=[("run", FILE_V, ())])
                self.swap_file(world, relative, bytes(64), **layout)
                self.unusable(world, "container rejected: bad_flags", runs=("r0", "m0"))

    def test_a_create_container_absent_from_the_corpus_fails_the_closure(self):
        world = self.world(containers=[])
        world.happy()
        self.add_run(world)
        code, report, _, out_dir = world.check(runs=("r0", "m0"))
        self.assertEqual(code, 1)
        self.assertEqual(
            (report["verdict"]["closure"], report["verdict"]["positive"]),
            (False, True),
        )
        self.assertFalse(self.closure_of(out_dir)["complete"])
        clause = report["closure"]["clauses"]["f_creates_held_by_corpus"]
        self.assertEqual(
            clause,
            {
                "passed": False,
                "creates": [
                    {
                        "problem": "create_container_not_in_corpus",
                        "run": "m0",
                        "create": 2,
                        "stage": "vs",
                        "container_sha256": container_sha(FILE_V),
                    }
                ],
            },
        )
        text = (out_dir / "coverage.md").read_text(encoding="ascii")
        self.assertIn(
            f"create_container_not_in_corpus: run m0 create 2 vs container "
            f"{container_sha(FILE_V)}",
            text,
        )

    def test_a_create_matched_to_a_compile_needs_no_corpus_container(self):
        world = self.world(containers=[])
        world.happy()
        self.add_run(world, creates=[("run", RUN_V, (1,))])
        code, report, _, _ = world.check(runs=("r0", "m0"))
        self.assertEqual(code, 0)
        self.assertEqual(
            sorted(report["closure"]["clauses"]),
            [
                "a_inventory_complete",
                "b_enumerated_run_once",
                "c_no_unenumerated_descriptor",
                "d_passes_returned_clean",
                "e_totals_and_summaries",
            ],
        )

    def test_a_run_mode_run_holds_no_rejected_container(self):
        world = self.paired()
        _, _, _, out_dir = world.check(runs=("r0", "m0"))
        document = self.closure_of(out_dir)
        self.assertEqual(document["run_phase_rejected"], [])
        self.assertEqual(document["boot_rejected"], [])

    def test_boot_captures_must_come_first_in_a_run_mode_run(self):
        world = self.world()
        world.happy()
        self.add_run(world, creates=[], boot_last=True)
        self.unusable(
            world,
            "capture 0 is a run capture; the first 1 compiles are the boot ones",
            runs=("r0", "m0"),
        )

    def test_declared_fields_are_kept_only_after_the_bytes_verify_them(self):
        world = self.world()
        world.run("r0", pair_descriptors(), boot=[BOOT_A, BOOT_B])
        self.swap_boot_file(world, 0, BOOT_A.container()[0] + bytes(4))
        run = CHECK.load_run("r0", world.base / "r0")
        self.assertEqual(run.captures[0].rejected["reason"], "trailing_bytes")
        self.assertIsNone(run.captures[0].fields)
        self.assertEqual(
            run.captures[1].fields["container_sha256"], container_sha(BOOT_B)
        )

    def swap_boot_file(self, world, position, data):
        name = f"{position:04}-boot-ps.container.bin"
        (world.base / "r0" / "capture" / name).write_bytes(data)

        def fix(doc):
            doc["captures"][position]["container"].update(
                container_sha256=sha_of(data), length=len(data)
            )

        edit_json(world.base / "r0" / "capture-manifest.json", fix)

    def test_a_direct_run_must_hold_every_member_the_harness_always_writes(self):
        for key in (
            "result",
            "exit_code",
            "failures",
            "takeover",
            "descriptors",
            "generation_mode",
            "lifetime",
            "library_state_after_batch",
        ):
            with self.subTest(key):
                base = self.base / key
                base.mkdir()
                world = World(base)
                world.run(
                    "r0",
                    pair_descriptors(),
                    mutate=lambda m, s, key=key: s.pop(key),
                )
                self.unusable(world, f"missing '{key}'")

    def test_a_direct_takeover_holds_a_compile_count_the_manifest_can_hold(self):
        for name, change, message in (
            (
                "absent",
                lambda m, s: s["takeover"].pop("compiles_before"),
                "missing 'compiles_before'",
            ),
            (
                "too many",
                lambda m, s: s["takeover"].update(compiles_before=9),
                "takeover counted more compiles than the boot captures",
            ),
        ):
            with self.subTest(name):
                base = self.base / name.replace(" ", "")
                base.mkdir()
                world = World(base)
                world.run("r0", pair_descriptors(), mutate=change)
                self.unusable(world, message)

    def test_a_direct_manifest_holds_no_run_mode_member(self):
        for name, change, message in (
            (
                "creates",
                lambda m, s: m.update(creates=[]),
                "a direct mode manifest holds the run mode member 'creates'",
            ),
            (
                "run total",
                lambda m, s: m["totals"].update(run=0),
                "unexpected totals member 'run' for direct mode",
            ),
            (
                "unknown",
                lambda m, s: m.update(extra=1),
                "unknown manifest member 'extra'",
            ),
        ):
            with self.subTest(name):
                base = self.base / name.replace(" ", "")
                base.mkdir()
                world = World(base)
                world.run("r0", pair_descriptors(), mutate=change)
                self.unusable(world, message)

    def test_overlap_and_concurrency_metadata_is_ordinary_in_a_run_mode_run(self):
        world = self.world()
        world.happy()

        def mark(manifest, summary):
            manifest["captures"][1]["overlap_descriptor"] = 3
            manifest["captures"][0]["concurrent_boot"] = True
            manifest["totals"].update(overlapped=1, concurrent_boot=1)

        self.add_run(world, mutate=mark)
        code, _, stderr, _ = world.check(runs=("r0", "m0"))
        self.assertEqual(code, 0, stderr)

    def test_run_mode_overlap_and_concurrency_totals_must_match_the_rows(self):
        for name, change in (
            ("overlapped", lambda m: m["captures"][1].update(overlap_descriptor=3)),
            (
                "concurrent_boot",
                lambda m: m["captures"][0].update(concurrent_boot=True),
            ),
        ):
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                world.happy()
                self.add_run(world, mutate=lambda m, s: change(m))
                self.unusable(world, f"totals.{name} disagrees", runs=("r0", "m0"))

    def test_a_direct_run_keeps_refusing_concurrency_and_overlap(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors(),
            mutate=lambda m, s: m["captures"][0].update(concurrent_boot=True),
        )
        self.unusable(world, "boot compile was concurrent")

    def test_a_direct_summary_holds_no_run_block_or_unknown_member(self):
        for name, change, message in (
            (
                "runblock",
                {"run": {"point_reached": True}},
                "a direct mode summary holds the run mode member 'run'",
            ),
            ("unknown", {"extra": 1}, "unknown summary member 'extra'"),
        ):
            with self.subTest(name):
                base = self.base / name
                base.mkdir()
                world = World(base)
                world.run(
                    "r0",
                    pair_descriptors(),
                    mutate=lambda m, s: s.update(**change),
                )
                self.unusable(world, message)

    def test_a_direct_summary_may_hold_every_member_the_harness_writes(self):
        world = self.world()
        world.run(
            "r0",
            pair_descriptors(),
            mutate=lambda m, s: s.update(
                scene_classes={},
                light_rig={},
                scenes=[],
                archives=[],
                lifetime={},
                library_state_after_batch={},
            ),
        )
        self.passes(world)

    def test_direct_summary_archives_must_be_a_list(self):
        world = self.world()
        world.run("r0", pair_descriptors(), mutate=lambda m, s: s.update(archives={}))
        self.unusable(world, "'archives' must be list")

    def test_a_create_matches_the_verified_bytes_of_a_compile(self):
        raw = {
            "index": 0,
            "phase": "run",
            "entry_function": "826945E8",
            "stage": "vs",
            "caller": "0x825584DC",
            "thread": 6,
            "pointer": "0x50240E60",
            "pointer_in_image": False,
            "image_offset": 0,
            "container": container_block(RUN_V, ""),
            "compile_match": {
                "basis": "container_sha256",
                "capture": 0,
                "captures": [0],
                "source_ambiguous": False,
            },
            "complete": True,
        }
        unread = CHECK.Capture(0, "run", "vs", -1, -1, True, 0, "Main", "vs_3_0", 0, -1)
        with self.assertRaisesRegex(
            CHECK.InputError, "container differs from the compile 0 it matches"
        ):
            CHECK.parse_create(raw, self.base, 1, 0, {0: unread}, "run m0")


class CliTests(unittest.TestCase):
    def test_run_label_defaults_to_the_base_name(self):
        self.assertEqual(CHECK.parse_run_spec("some/where/r0"), ("r0", "some/where/r0"))

    def test_run_label_can_be_given_explicitly(self):
        self.assertEqual(CHECK.parse_run_spec("x=some/out"), ("x", "some/out"))

    def test_path_with_a_drive_letter_is_not_a_label(self):
        self.assertEqual(CHECK.parse_run_spec("Z:/runs/out"), ("out", "Z:/runs/out"))

    def test_unusable_label_is_refused(self):
        with self.assertRaises(CHECK.InputError):
            CHECK.parse_run_spec("..")

    def test_bare_path_needs_a_simple_base_name(self):
        for text in ("some/dir/a b", "some/dir/a=b/c d", "C:\\x=d"):
            with self.subTest(text), self.assertRaises(CHECK.InputError):
                CHECK.parse_run_spec(text)

    def test_list_digest_is_over_sorted_lines_with_a_final_newline(self):
        self.assertEqual(
            CHECK.list_digest(["b", "a"]), hashlib.sha256(b"a\nb\n").hexdigest()
        )


class HarnessSummaryAgreement(unittest.TestCase):
    def test_only_direct_summaries_hold_an_archive_census(self):
        self.assertIn("archives", CHECK.SUMMARY_MEMBERS["direct"])
        self.assertNotIn("archives", CHECK.SUMMARY_MEMBERS["run"])
        source = (
            Path(__file__).resolve().parents[2] / "tools" / "guest_shader_harness.cpp"
        ).read_text(encoding="utf-8")
        # The harness appends archives to every summary it writes when the
        # census ran, so a run-mode process must not take the census.
        self.assertRegex(
            source,
            r"if \(const std::filesystem::path game\{[^\n]*\}; !isRunMode\(\) && !game\.empty\(\)\)"
            r"\s*\{[^}]*hashArchives\(game, archivesJson",
        )


if __name__ == "__main__":
    unittest.main()
