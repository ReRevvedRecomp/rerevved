"""Check generated shader coverage of the pinned unresolved scene stages.

Four gates run over guest shader harness capture manifests recorded in direct
mode; at least one direct run is required. Run-mode runs (the guest booted and
ran on to a fixed point, with its compiles and creates recorded) are accepted
as further --run folders and change no gate verdict; such a run holds only
complete, parseable records, so its run_phase_rejected list is always empty.
Positive: the stages generated from the enumerated descriptors reproduce every
pinned unresolved scene stage. Pairing: each fixture pair comes from one
descriptor pass. Negative: no generated stage equals a negative-control stage.
Fixture PS rows listed as reclassified are not controls: they are generated
stages that keep their recorded difference from the captures, and the positive
gate requires each to be generated. Closure: the enumerated descriptor set ran
completely, no compile container was rejected, and every container of a create
without a compile is in the corpus. Diagnostic runs never satisfy a gate; they only say which
un-enumerated descriptor would close a gap.

Exit 0 when every gate passes, 1 when a gate fails (the reports are still
written), 2 for unusable input.

closure.json (generated-closure.v3) records the verdict, every generated
container a credited pass of an enumerated descriptor returned with its
witnesses, every boot-phase container with the runs that held it, and every
run-phase container with the run-mode runs that held it. It also carries the
digest of the base corpus sources it was checked against. The pack assembler
publishes only against a complete closure that matches the generated sources of
the corpus it assembles and re-derives every witness from the runs. A returned
stage whose microcode matches captures with different containers cannot be
attributed to one of them; it fails the closure gate.
"""

import argparse
import collections
import hashlib
import importlib.util
import json
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

SCHEMA_VERSION = 1
CLOSURE_SCHEMA = "generated-closure.v3"
MANIFEST_SCHEMA = 2
INPUT_SCHEMA = 1
MAX_JSON_BYTES = 1 << 28
MAX_BINARY_BYTES = 1 << 22
MAX_LABEL = 512
MAX_INDEX = 0xFFFFFFFF
STAGES = ("vs", "ps")
PASS_STAGES = ("vs", "gs", "ps")
MODES = ("direct", "run")
MODE_PHASES = {
    "direct": ("boot", "generation", "background"),
    "run": ("boot", "run"),
}
SUMMARY_COMMON = ("schema", "result", "exit_code", "failures")
SCENE_MEMBERS = ("scene_classes", "light_rig", "scenes")
SUMMARY_REQUIRED = {
    "direct": SUMMARY_COMMON
    + (
        "takeover",
        "descriptors",
        "generation_mode",
        "lifetime",
        "library_state_after_batch",
    ),
    "run": SUMMARY_COMMON + ("run",),
}
SUMMARY_MEMBERS = {
    "direct": SUMMARY_REQUIRED["direct"] + SCENE_MEMBERS + ("archives",),
    "run": SUMMARY_REQUIRED["run"],
}
MANIFEST_BASE = ("schema", "mode", "totals", "captures", "descriptors")
MANIFEST_MEMBERS = {"direct": MANIFEST_BASE, "run": MANIFEST_BASE + ("creates",)}
RUN_BLOCK_COUNTS = (
    "limit_seconds",
    "compiles_before_point",
    "compiles",
    "creates",
    "late_compiles",
    "late_creates",
    "log_stub_calls",
    "guest_log_calls",
)
COMPILE_ENTRIES = ("8257EE38", "8257EDC8")
CREATE_ENTRIES = {"vs": "826945E8", "ps": "826944D8"}
MATCH_BASES = (
    "container_sha256",
    "no_earlier_capture",
    "microcode_words_only",
    "ambiguous_microcode_words",
    "not_copied",
)
PROFILES = {"vs": "vs_3_0", "ps": "ps_3_0"}
POSITIVE_STATUS = "unresolved"
NEGATIVE_STATUS = {"vs": "vertex_difference_only", "ps": "other_difference"}
ACCEPTED_DISPOSITIONS = frozenset(
    {
        "default_material_geometry",
        "named_material",
        "no_geometry",
        "witnessed_model",
        "gr2_no_model",
    }
)
TOTAL_FAILURES = (
    "failed_compiles",
    "incomplete",
    "overlapped",
    "late",
    "uncaptured_stages",
)
EXACT = "exact"
OUTSIDE_FETCH = "equal_outside_vertex_fetch"
MISSING = "missing"
GATES = ("positive", "pairing", "negative", "closure")
DIGEST = re.compile(r"[0-9a-f]{64}")
WORD = re.compile(r"0x[0-9A-F]{8}")
NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9._-]*")
PATH_LIKE = re.compile(r"^[A-Za-z]:[/\\]|^[/\\]|\\|(^|/)\.\.?(/|$)")
REQUIRED_TOTALS = (
    "files",
    "NiMeshParticleSystem",
    "NiParticleSystem",
    "NiTriShape",
    "NiTriStrips",
)
SHOWN = 5
# Mirrors SerializeManifest and SummarizeContainer in guest_shader_generator.cpp.
HEADER_WORDS = 9
STAGE_FLAGS = {0x102A1101: "vs", 0x102A1100: "ps"}
LAYOUT_REASONS = (
    "header_truncated",
    "bad_flags",
    "virtual_size_below_header",
    "extent_exceeds_source",
    "stage_metadata_extent",
    "microcode_alignment",
    "microcode_extent",
)
COPY_STATUSES = ("ok", "empty", "over_limit", "unreadable")


def load_extractor():
    path = Path(__file__).resolve().with_name("extract-native-shaders.py")
    spec = importlib.util.spec_from_file_location("extract_native_shaders", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


EXTRACT = load_extractor()


class InputError(ValueError):
    """Unusable input; the run exits 2."""


def fail(what, message):
    raise InputError(f"{what}: {message}")


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def unique_object(pairs):
    keys = [key for key, _ in pairs]
    if len(set(keys)) != len(keys):
        raise InputError("duplicate JSON key")
    return dict(pairs)


def reject_constant(name):
    raise InputError(f"non-finite JSON number {name}")


def parse_json(data, what):
    try:
        return json.loads(
            data.decode("utf-8"),
            object_pairs_hook=unique_object,
            parse_constant=reject_constant,
        )
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as error:
        raise InputError(f"{what}: not valid JSON ({type(error).__name__})") from None
    except InputError as error:
        raise InputError(f"{what}: {error}") from None


def read_file(path, what, limit):
    path = Path(path)
    if not path.is_file():
        fail(what, f"not a file: {path.name}")
    try:
        with path.open("rb") as handle:
            data = handle.read(limit + 1)
    except OSError as error:
        fail(what, f"cannot read {path.name}: {error.strerror}")
    if len(data) > limit:
        fail(what, f"{path.name} exceeds {limit} bytes")
    return data


def load_json_file(path, what):
    data = read_file(path, what, MAX_JSON_BYTES)
    return parse_json(data, what), sha256_hex(data)


def member(obj, key, kind, what):
    if not isinstance(obj, dict):
        fail(what, "expected an object")
    if key not in obj:
        fail(what, f"missing '{key}'")
    value = obj[key]
    if kind is int:
        valid = isinstance(value, int) and not isinstance(value, bool)
    else:
        valid = isinstance(value, kind)
    if not valid:
        fail(what, f"'{key}' must be {kind.__name__}")
    return value


def int_member(obj, key, what, low=0, high=MAX_INDEX):
    value = member(obj, key, int, what)
    if not low <= value <= high:
        fail(what, f"'{key}' out of range: {value}")
    return value


def digest_member(obj, key, what, allow_empty=False):
    value = member(obj, key, str, what)
    if allow_empty and not value:
        return value
    if not DIGEST.fullmatch(value):
        fail(what, f"'{key}' is not a lowercase SHA-256")
    return value


def word_value(text, what):
    if not isinstance(text, str) or not WORD.fullmatch(text):
        fail(what, f"not an 8-digit hexadecimal word: {text!r}")
    return int(text, 16)


def words_member(obj, key, what):
    items = member(obj, key, list, what)
    if len(items) != 4:
        fail(what, f"'{key}' must hold four words")
    return tuple(word_value(item, what) for item in items)


def label_text(value, what):
    if (
        not isinstance(value, str)
        or not 0 < len(value) <= MAX_LABEL
        or any(not 0x20 <= ord(ch) < 0x7F for ch in value)
    ):
        fail(what, "label must be 1 to 512 printable ASCII characters")
    if PATH_LIKE.search(value):
        fail(what, "label looks like a filesystem path")
    return value


def ascii_tree(doc, what):
    """Every string and key of a parsed document, so reports stay ASCII."""
    pending = [doc]
    while pending:
        item = pending.pop()
        if isinstance(item, dict):
            pending.extend(item.keys())
            pending.extend(item.values())
        elif isinstance(item, list):
            pending.extend(item)
        elif isinstance(item, str) and not item.isascii():
            fail(what, "text is not ASCII")


def words_text(words):
    return ":".join(f"{word:08X}" for word in words)


def list_digest(digests):
    return sha256_hex(("\n".join(sorted(digests)) + "\n").encode("ascii"))


def contained_file(root, parts, what):
    """The file under a resolved root, refusing names that could leave it."""
    for part in parts:
        if not NAME.fullmatch(part) or part.endswith("."):
            fail(what, f"unsafe path component {part!r}")
    target = root.joinpath(*parts).resolve()
    try:
        target.relative_to(root)
    except ValueError:
        fail(what, "path escapes its folder")
    return target


def resolved_folder(path, what):
    folder = Path(path)
    if not folder.is_dir():
        fail(what, f"not a folder: {folder.name}")
    return folder.resolve()


@dataclass
class Target:
    stage: str
    digest: str
    status: str
    locators: list
    dirs: list
    decoded: dict = None


@dataclass
class Pinned:
    family: str
    corpus_sha256: str
    fixtures_sha256: str
    positives: dict
    negatives: dict
    reclassified: dict
    pairs: dict
    targets: dict
    capture_directories: int
    census: dict
    base_sources_sha256: str
    container_digests: frozenset = frozenset()


def only_keys(obj, keys, what):
    if not isinstance(obj, dict):
        fail(what, "expected an object")
    extra = set(obj) - set(keys)
    if extra:
        fail(what, f"unexpected keys {sorted(extra)}")


def count_block(obj, key, what, with_status=False):
    block = member(obj, key, dict, what)
    keys = ("count", "sorted_list_sha256") + (("status",) if with_status else ())
    only_keys(block, keys, f"{what}.{key}")
    result = {
        "count": int_member(block, "count", f"{what}.{key}"),
        "digest": digest_member(block, "sorted_list_sha256", f"{what}.{key}"),
    }
    if with_status:
        result["status"] = member(block, "status", str, f"{what}.{key}")
    return result


def load_fixtures(path):
    doc, sha = load_json_file(path, "fixtures")
    what = "fixtures"
    only_keys(
        doc,
        (
            "schema",
            "corpus_sha256",
            "family",
            "positive",
            "pairs",
            "negative",
            "reclassified",
        ),
        what,
    )
    if member(doc, "schema", int, what) != INPUT_SCHEMA:
        fail(what, "unsupported schema")
    family = member(doc, "family", str, what)
    if not NAME.fullmatch(family):
        fail(what, "unsafe family name")
    positive = member(doc, "positive", dict, what)
    only_keys(positive, STAGES, f"{what}.positive")
    negative = member(doc, "negative", dict, what)
    only_keys(negative, STAGES, f"{what}.negative")
    pairs = member(doc, "pairs", dict, what)
    only_keys(pairs, ("capture_directories", "distinct"), f"{what}.pairs")
    fixtures = {
        "corpus_sha256": digest_member(doc, "corpus_sha256", what),
        "family": family,
        "positive": {s: count_block(positive, s, f"{what}.positive") for s in STAGES},
        "negative": {
            s: count_block(negative, s, f"{what}.negative", True) for s in STAGES
        },
        "capture_directories": int_member(pairs, "capture_directories", what),
        "distinct_pairs": int_member(pairs, "distinct", what),
    }
    for stage in STAGES:
        if fixtures["negative"][stage]["status"] != NEGATIVE_STATUS[stage]:
            fail(what, f"negative {stage} status must be {NEGATIVE_STATUS[stage]}")
    fixtures["reclassified"] = (
        load_reclassified(member(doc, "reclassified", dict, what))
        if "reclassified" in doc
        else []
    )
    return fixtures, sha


def load_reclassified(block):
    what = "fixtures.reclassified"
    only_keys(block, ("ps",), what)
    ps = member(block, "ps", dict, what)
    only_keys(ps, ("status", "digests"), f"{what}.ps")
    if member(ps, "status", str, f"{what}.ps") != NEGATIVE_STATUS["ps"]:
        fail(what, f"ps status must be {NEGATIVE_STATUS['ps']}")
    digests = member(ps, "digests", list, f"{what}.ps")
    for digest in digests:
        if not isinstance(digest, str) or not DIGEST.fullmatch(digest):
            fail(what, "digests must be lowercase SHA-256 strings")
    if not digests or len(set(digests)) != len(digests):
        fail(what, "digests must be a non-empty list without repeats")
    return sorted(digests)


def parse_locator(text, stage, family, what):
    """(family, capture directory or None) of a stage-file locator."""
    parts = text.split("/")
    panel = len(parts) == 3 and parts[1:] == [
        "adapter",
        EXTRACT.PANEL_STAGE_FILES[stage],
    ]
    if len(parts) not in (2, 3) or not (panel or parts[-1] == f"{stage}.ucode.be.bin"):
        fail(what, f"malformed locator {text!r}")
    for part in parts[:-1]:
        if not NAME.fullmatch(part) or part.endswith("."):
            fail(what, f"malformed locator {text!r}")
    if parts[0] == family and len(parts) != 3:
        fail(what, f"locator without a capture directory: {text!r}")
    return parts[0], (parts[1] if len(parts) == 3 else None)


def fpk_stem(name, what):
    stem, dot, suffix = name.rpartition(".")
    if not stem or not dot or suffix.lower() != "fpk":
        fail(what, f"archive name {name!r} lacks the .FPK extension")
    return stem.lower()


def parse_census(doc):
    """The corpus FPK sources by lowercase stem, and the expected FPK names."""
    archives = {}
    for number, raw in enumerate(member(doc, "sources", list, "corpus")):
        what = f"corpus sources[{number}]"
        if member(raw, "kind", str, what) != "fpk":
            continue
        name = label_text(member(raw, "name", str, what), what)
        stem = fpk_stem(name, what)
        if stem in archives:
            fail(what, f"duplicate FPK source {name}")
        archives[stem] = digest_member(raw, "sha256", what)
    inputs = member(doc, "inputs", dict, "corpus")
    inventory = member(inputs, "inventory", dict, "corpus inputs")
    listed = member(inventory, "expected_fpk", list, "corpus inventory")
    expected = {label_text(name, "corpus expected_fpk").lower() for name in listed}
    if not archives or expected != set(archives):
        fail("corpus", "expected_fpk differs from the FPK sources")
    return {"archives": archives, "expected": sorted(expected)}


def base_sources_sha256(sources):
    """SHA-256 of the sorted (id, sha256) pairs of the non-generated sources."""
    pairs = []
    for number, raw in enumerate(sources):
        what = f"corpus sources[{number}]"
        kind = member(raw, "kind", str, what)
        if kind == "generated":
            continue
        name = member(raw, "name", str, what)
        source_id = member(raw, "id", str, what) if "id" in raw else f"{kind}:{name}"
        pairs.append((source_id, digest_member(raw, "sha256", what)))
    if len({source_id for source_id, _ in pairs}) != len(pairs):
        fail("corpus", "duplicate source id")
    return sha256_hex("".join(f"{i} {d}\n" for i, d in sorted(pairs)).encode("ascii"))


def corpus_container_digests(doc):
    found = set()
    for number, raw in enumerate(doc.get("containers", [])):
        found.add(digest_member(raw, "sha256", f"corpus containers[{number}]"))
    return frozenset(found)


def parse_corpus(doc, family):
    rows = {}
    for number, raw in enumerate(member(doc, "coverage", list, "corpus")):
        what = f"corpus coverage[{number}]"
        stage = member(raw, "stage", str, what)
        if stage not in STAGES:
            fail(what, f"unknown stage {stage!r}")
        digest = digest_member(raw, "pack_word_sha256", what)
        status = member(raw, "status", str, what)
        locators = member(raw, "locators", list, what)
        dirs = set()
        for text in locators:
            if not isinstance(text, str):
                fail(what, "locator must be a string")
            if text.split("/", 1)[0] == family:
                dirs.add(parse_locator(text, stage, family, what)[1])
        if (stage, digest) in rows:
            fail(what, f"duplicate stage digest {digest}")
        rows[(stage, digest)] = Target(
            stage, digest, status, sorted(locators), sorted(dirs)
        )
    return rows


def stage_file(stage_root, locator, stage, family, expected, what):
    parse_locator(locator, stage, family, what)
    target = contained_file(stage_root, locator.split("/"), what)
    data = read_file(target, what, MAX_BINARY_BYTES)
    if not data or len(data) % 4:
        fail(what, f"{locator} is empty or not whole dwords")
    if EXTRACT.word_digest(data) != expected:
        fail(what, f"{locator} word digest differs from the corpus row")
    return data


def decode_microcode(data, what):
    try:
        return EXTRACT.decode_instructions(data)
    except EXTRACT.Reject as error:
        fail(what, f"microcode rejected: {error.reason}")
    except (struct.error, ValueError, IndexError) as error:
        fail(what, f"microcode undecodable ({type(error).__name__})")


def pin_inputs(args):
    fixtures, fixtures_sha = load_fixtures(args.fixtures)
    family = fixtures["family"]
    corpus_data = read_file(args.corpus, "corpus", MAX_JSON_BYTES)
    corpus_sha = sha256_hex(corpus_data)
    if corpus_sha != fixtures["corpus_sha256"]:
        fail("corpus", "SHA-256 differs from the fixture manifest")
    corpus_doc = parse_json(corpus_data, "corpus")
    rows = parse_corpus(corpus_doc, family)
    census = parse_census(corpus_doc)
    stage_root = resolved_folder(args.stage_root, "stage root")

    family_dirs = collections.defaultdict(dict)
    for (stage, digest), row in sorted(rows.items()):
        for name in row.dirs:
            known = family_dirs[name].setdefault(stage, digest)
            if known != digest:
                fail("corpus", f"capture directory {name} lists two {stage} digests")

    positives = {s: {} for s in STAGES}
    positive_dirs = set()
    for (stage, digest), row in rows.items():
        if row.status == POSITIVE_STATUS and row.dirs:
            positives[stage][digest] = row
            positive_dirs.update(row.dirs)
    negatives = {
        s: {d: r for (st, d), r in rows.items() if st == s and r.status == status}
        for s, status in NEGATIVE_STATUS.items()
    }
    reclassified = {}
    for digest in fixtures["reclassified"]:
        if digest not in negatives["ps"]:
            fail("fixtures", f"reclassified ps {digest} is not an other_difference row")
        reclassified[digest] = negatives["ps"].pop(digest)
    for kind, sets in (("positive", positives), ("negative", negatives)):
        for stage in STAGES:
            pinned = fixtures[kind][stage]
            found = sets[stage]
            if len(found) != pinned["count"]:
                fail(
                    "fixtures",
                    f"{kind} {stage} count {pinned['count']} expected, "
                    f"{len(found)} found",
                )
            if list_digest(found) != pinned["digest"]:
                fail("fixtures", f"{kind} {stage} sorted-list digest differs")

    for stage in STAGES:
        if not positives[stage] or not negatives[stage]:
            fail("fixtures", f"no pinned positive or negative {stage} stage")
    pairs = collections.defaultdict(list)
    for name in sorted(positive_dirs):
        info = family_dirs[name]
        if set(info) != set(STAGES):
            fail("corpus", f"capture directory {name} lacks a stage file entry")
        pairs[(info["vs"], info["ps"])].append(name)
    if len(positive_dirs) != fixtures["capture_directories"]:
        fail(
            "fixtures",
            f"capture directories {fixtures['capture_directories']} expected, "
            f"{len(positive_dirs)} found",
        )
    if len(pairs) != fixtures["distinct_pairs"]:
        fail(
            "fixtures",
            f"distinct pairs {fixtures['distinct_pairs']} expected, {len(pairs)} found",
        )

    targets = {}

    def target_for(stage, digest):
        key = (stage, digest)
        if key not in targets:
            row = rows[key]
            targets[key] = Target(
                stage, digest, row.status, row.locators, row.dirs, None
            )
        return targets[key]

    for name in sorted(positive_dirs):
        for stage in STAGES:
            digest = family_dirs[name][stage]
            data = stage_file(
                stage_root,
                f"{family}/{name}/{stage}.ucode.be.bin",
                stage,
                family,
                digest,
                f"stage file {family}/{name}",
            )
            target = target_for(stage, digest)
            if stage == "vs" and target.decoded is None:
                target.decoded = decode_microcode(data, f"stage file {name}")
    for stage in STAGES:
        held = {**negatives[stage], **(reclassified if stage == "ps" else {})}
        for digest, row in held.items():
            if not row.locators:
                fail("corpus", f"negative {stage} {digest} has no stage-file locator")
    for digest, row in sorted(negatives["vs"].items()):
        target = target_for("vs", digest)
        for locator in row.locators:
            data = stage_file(
                stage_root, locator, "vs", family, digest, f"negative vs {digest}"
            )
            if target.decoded is None:
                target.decoded = decode_microcode(data, f"negative vs {digest}")
    for digest, row in sorted({**negatives["ps"], **reclassified}.items()):
        target_for("ps", digest)
        for locator in row.locators:
            stage_file(
                stage_root, locator, "ps", family, digest, f"negative ps {digest}"
            )
    return Pinned(
        family,
        corpus_sha,
        fixtures_sha,
        {s: {d: target_for(s, d) for d in sorted(positives[s])} for s in STAGES},
        {s: {d: target_for(s, d) for d in sorted(negatives[s])} for s in STAGES},
        {d: target_for("ps", d) for d in sorted(reclassified)},
        dict(sorted(pairs.items())),
        targets,
        len(positive_dirs),
        census,
        base_sources_sha256(corpus_doc["sources"]),
        corpus_container_digests(corpus_doc),
    )


class Enumeration(dict):
    """Source labels per descriptor words; bases holds what generated each."""

    def __init__(self):
        super().__init__()
        self.bases = {}


def load_enumeration(path):
    doc, sha = load_json_file(path, "descriptors")
    what = "descriptors"
    if member(doc, "schema", int, what) != INPUT_SCHEMA:
        fail(what, "unsupported schema")
    items = member(doc, "descriptors", list, what)
    if not items:
        fail(what, "no descriptors")
    enumerated = Enumeration()
    for number, item in enumerate(items):
        where = f"descriptors[{number}]"
        words = words_member(item, "words", where)
        sources = [
            label_text(label, where) for label in member(item, "sources", list, where)
        ]
        if words in enumerated:
            fail(where, f"duplicate words {words_text(words)}")
        enumerated[words] = sorted(set(sources))
        raw_bases = member(item, "bases", list, where) if "bases" in item else []
        enumerated.bases[words] = sorted({label_text(b, where) for b in raw_bases})
    return enumerated, sha


def load_inventory(path):
    doc, sha = load_json_file(path, "inventory")
    what = "inventory"
    if member(doc, "schema", int, what) != INPUT_SCHEMA:
        fail(what, "unsupported schema")
    members = member(doc, "members", list, what)
    if not members:
        fail(what, "no members")
    unmapped = sum(
        member(item, "disposition", str, f"inventory members[{number}]")
        not in ACCEPTED_DISPOSITIONS
        for number, item in enumerate(members)
    )
    totals = member(doc, "totals", dict, what)
    for name, value in totals.items():
        label_text(name, f"{what} totals")
        if isinstance(value, bool) or not isinstance(value, int) or value < 0:
            fail(what, f"total {name!r} is not a count")
    archives = {}
    for number, item in enumerate(member(doc, "archives", list, what)):
        where = f"{what} archives[{number}]"
        name = label_text(member(item, "name", str, where), where)
        stem = fpk_stem(name, where)
        if stem in archives:
            fail(where, f"duplicate archive {name}")
        archives[stem] = digest_member(item, "sha256", where)
    closure = member(doc, "closure", dict, what)
    only_keys(
        closure,
        (
            "complete",
            "failing",
            "descriptors_sha256",
            "descriptor_count",
            "expected_archives",
            "archives_held",
            "expected_totals",
            "totals_held",
        ),
        f"{what} closure",
    )
    expected_archives = sorted(
        label_text(name, f"{what} closure expected_archives").lower()
        for name in member(closure, "expected_archives", list, f"{what} closure")
    )
    archives_held = member(closure, "archives_held", bool, f"{what} closure")
    expected_totals = member(closure, "expected_totals", dict, f"{what} closure")
    for name, value in expected_totals.items():
        label_text(name, f"{what} closure expected_totals")
        if isinstance(value, bool) or not isinstance(value, int) or value < 0:
            fail(what, f"closure expected total for {name!r} is not a count")
    totals_held = member(closure, "totals_held", bool, f"{what} closure")
    bound = digest_member(closure, "descriptors_sha256", f"{what} closure")
    bound_count = int_member(closure, "descriptor_count", f"{what} closure", 1)
    complete = member(closure, "complete", bool, f"{what} closure")
    raw_failing = member(closure, "failing", dict, f"{what} closure")
    failing = {}
    for name, count in sorted(raw_failing.items()):
        label_text(name, f"{what} closure failing")
        if isinstance(count, bool) or not isinstance(count, int) or count < 1:
            fail(what, f"closure failing count for {name!r} is not positive")
        failing[name] = count
    if complete and unmapped:
        fail(
            what, f"closure complete, but {unmapped} members have failing dispositions"
        )
    return {
        "members": len(members),
        "complete": complete,
        "failing": failing,
        "descriptors_sha256": bound,
        "descriptor_count": bound_count,
        "archives": archives,
        "expected_archives": expected_archives,
        "archives_held": archives_held,
        "totals": totals,
        "expected_totals": expected_totals,
        "totals_held": totals_held,
    }, sha


@dataclass
class Capture:
    index: int
    phase: str
    stage: str
    descriptor: int
    pass_index: int
    complete: bool
    hresult: int
    entry: str
    profile: str
    flags: int
    overlap: int
    family: str = ""
    entry_function: str = ""
    caller: str = ""
    incomplete_reason: str = ""
    digest: str = ""
    container_sha256: str = ""
    fields: dict = None
    decoded: dict = None
    parsed: dict = None
    rejected: dict = None


@dataclass
class Create:
    index: int
    phase: str
    stage: str
    matched: list
    container_sha256: str = ""
    fields: dict = None
    digest: str = ""
    decoded: dict = None
    parsed: dict = None
    rejected: dict = None


@dataclass
class StageUse:
    returned: bool
    uncaptured: bool
    own: list
    reused: list
    basis: str
    object_digest: str
    emits: int


@dataclass
class Yield:
    via: str
    captures: list
    digest: str
    decoded: dict


@dataclass
class PassView:
    descriptor: int
    words: tuple
    pass_index: int
    yields: dict
    defects: list
    unverified: list
    credited: bool = True


@dataclass
class Descriptor:
    index: int
    words: tuple
    status: str
    failure: str
    pass_count: int
    claimed: list


@dataclass
class Run:
    label: str
    manifest_sha256: str
    summary_sha256: str
    captures: dict
    descriptors: list
    passes: list
    totals: dict
    summary: dict
    mode: str = ""
    creates: list = field(default_factory=list)


def container_layout(data):
    """What the harness's SummarizeContainer finds in these bytes.

    Returns (reason, header, stage, extent): the first layout failure in the
    harness's own order, or "" when the layout is accepted, with the header
    words, stage and extent it would have recorded by that point.
    """
    header = [0] * HEADER_WORDS
    if len(data) < HEADER_WORDS * 4:
        return "header_truncated", header, "", 0
    header = list(struct.unpack(f">{HEADER_WORDS}I", data[: HEADER_WORDS * 4]))
    stage = STAGE_FLAGS.get(header[0], "")
    if not stage:
        return "bad_flags", header, "", 0
    virtual, physical = header[1], header[2]
    if virtual < HEADER_WORDS * 4:
        return "virtual_size_below_header", header, stage, 0
    extent = virtual + physical
    if extent > len(data):
        return "extent_exceeds_source", header, stage, extent
    metadata = header[6]
    minimum = 9 if stage == "vs" else 8
    if metadata < HEADER_WORDS * 4 or metadata + minimum * 4 > virtual:
        return "stage_metadata_extent", header, stage, extent
    offset, size = struct.unpack(">II", data[metadata : metadata + 8])
    if offset % 4 or size % 4 or size == 0:
        return "microcode_alignment", header, stage, extent
    if offset + size > physical or size % 12:
        return "microcode_extent", header, stage, extent
    return "", header, stage, extent


def check_layout_failure(container, header, data, what):
    """The reason of a container the harness itself marked as a layout failure.

    The manifest's reason, header, stage and extent must be what the harness
    finds in the file bytes, and everything computed from the microcode must
    be zero or empty; anything else is a shape the harness cannot write.
    """
    reason = member(container, "layout_reason", str, what)
    if reason not in LAYOUT_REASONS:
        fail(what, f"unknown layout reason {reason!r}")
    expected, words, expected_stage, extent = container_layout(data)
    if reason != expected:
        found = expected or "an accepted layout"
        fail(what, f"layout reason contradicts the container bytes ({found})")
    if len(header) != HEADER_WORDS:
        fail(what, f"header must hold {HEADER_WORDS} words")
    if header != words:
        fail(what, "container header differs from the file on disk")
    if member(container, "stage", str, what) != expected_stage:
        fail(what, "container stage differs from its flags")
    if int_member(container, "extent", what, 0, 1 << 40) != extent:
        fail(what, "extent differs from the file on disk")
    for key in ("microcode_offset", "microcode_size"):
        if int_member(container, key, what, 0, 1 << 40) != 0:
            fail(what, f"a layout failure holds no {key}")
    for key in ("microcode_sha256", "microcode_word_sha256"):
        if member(container, key, str, what):
            fail(what, f"a layout failure holds no {key}")
    return reason


def container_fields(container, what):
    """The container members a capture record and a create record both carry."""
    return {
        "length": int_member(container, "length", what, 0, 1 << 40),
        "layout_ok": member(container, "layout_ok", bool, what),
        "layout_reason": member(container, "layout_reason", str, what),
        "stage": member(container, "stage", str, what),
        "header": [
            word_value(w, what) for w in member(container, "header", list, what)
        ],
        "extent": int_member(container, "extent", what, 0, 1 << 40),
        "microcode_offset": int_member(container, "microcode_offset", what, 0, 1 << 40),
        "microcode_size": int_member(container, "microcode_size", what, 0, 1 << 40),
        "container_sha256": digest_member(container, "container_sha256", what),
        "microcode_sha256": digest_member(
            container, "microcode_sha256", what, allow_empty=True
        ),
        "microcode_word_sha256": digest_member(
            container, "microcode_word_sha256", what, allow_empty=True
        ),
    }


def check_container(root, cap, raw, what, keep_rejects, stem=None):
    """Verify a capture's container file against the manifest and parse it.

    A file that cannot be read or disagrees with the manifest refuses the run.
    A container the extractor rejects refuses it too, unless keep_rejects
    records the reason on the capture for the caller to report. A create
    record names its own stem; a capture's follows from its index and phase.
    """
    container = member(raw, "container", dict, what)
    stem = stem or f"capture/{cap.index:04}-{cap.phase}-{cap.stage}"
    expected = f"{stem}.container.bin"
    if member(container, "file", str, what) != expected:
        fail(what, "container file name does not follow the capture stem")
    path = contained_file(root, expected.split("/"), what)
    data = read_file(path, what, MAX_BINARY_BYTES)
    if len(data) != int_member(container, "length", what):
        fail(what, "container length differs from the file on disk")
    container_sha = digest_member(container, "container_sha256", what)
    if sha256_hex(data) != container_sha:
        fail(what, "container SHA-256 differs from the file on disk")
    cap.container_sha256 = container_sha
    layout_ok = member(container, "layout_ok", bool, what)
    header = [word_value(w, what) for w in member(container, "header", list, what)]
    if layout_ok:
        if member(container, "layout_reason", str, what):
            fail(what, "an accepted layout names a layout reason")
        if container_layout(data)[0]:
            fail(what, "layout was accepted but contradicts the container bytes")
        stated_digests = {
            key: digest_member(container, key, what)
            for key in ("microcode_word_sha256", "microcode_sha256")
        }
        stated_numbers = {
            key: int_member(container, key, what, 0, 1 << 40)
            for key in ("extent", "microcode_offset", "microcode_size")
        }
        if member(container, "stage", str, what) != cap.stage:
            fail(what, "container stage differs from the capture stage")
    else:
        layout_reason = check_layout_failure(container, header, data, what)
        cap.fields = container_fields(container, what)
    try:
        parsed = EXTRACT.parse_container(data, 0, len(data))
        rejection = None
        if parsed["container"]["length"] != len(data):
            rejection = ("trailing_bytes", {}, "container has trailing bytes")
    except EXTRACT.Reject as error:
        rejection = (error.reason, error.detail, f"container rejected: {error.reason}")
    except (struct.error, ValueError, IndexError, OverflowError) as error:
        name = type(error).__name__
        rejection = ("undecodable", {}, f"container undecodable ({name})")
    if rejection:
        reason, detail, message = rejection
        if not keep_rejects:
            fail(what, message)
        if not layout_ok:
            reason, detail = layout_reason, {}
        cap.rejected = {"reason": reason, "detail": detail}
        return
    if layout_ok is not True:
        fail(what, "container layout was not accepted by the harness")
    record = parsed["stage_record"]
    if header != list(parsed["container"]["header"]):
        fail(what, "container header differs from the file on disk")
    if parsed["stage"] != cap.stage:
        fail(what, "container stage differs from the capture stage")
    checks = (
        ("microcode_word_sha256", record["microcode_word_sha256"]),
        ("microcode_sha256", record["microcode_sha256"]),
        ("extent", len(data)),
        ("microcode_offset", parsed["microcode_offset"]),
        ("microcode_size", record["metadata"]["microcode_size"]),
    )
    for key, actual in checks:
        if {**stated_digests, **stated_numbers}[key] != actual:
            fail(what, f"{key} differs from the file on disk")
    cap.fields = container_fields(container, what)
    cap.digest = record["microcode_word_sha256"]
    cap.decoded = parsed["decoded"]
    cap.parsed = parsed


def container_status(raw, cap, what):
    """The copy status of a capture's container, checked with its fields.

    The harness names a file and a length only for a copied container, and
    copies one only after a successful compile (SerializeManifest and
    CopyBuffer in guest_shader_generator.cpp); a failed compile keeps the
    default status.
    """
    container = member(raw, "container", dict, what)
    status = member(container, "status", str, what)
    if status not in COPY_STATUSES:
        fail(what, f"unknown container status {status!r}")
    if cap.hresult >= 0x80000000 and status != "empty":
        fail(what, "a failed compile holds a container")
    length = int_member(container, "length", what)
    name = member(container, "file", str, what)
    if status == "ok":
        stem = f"{cap.index:04}-{cap.phase}-{cap.stage}.container.bin"
        if name != f"capture/{stem}":
            fail(what, "container file name does not follow the capture stem")
        if not length:
            fail(what, "a copied container is empty")
    elif name or length:
        fail(what, f"a container with status {status} names a file or a length")
    return status


def parse_capture(raw, root, mode_what, count, position, keep_rejects, mode):
    what = f"{mode_what} capture"
    index = int_member(raw, "index", what, 0, count - 1)
    if index != position:
        fail(what, f"index {index} differs from its position {position}")
    what = f"{mode_what} capture {index}"
    phase = member(raw, "phase", str, what)
    if phase not in MODE_PHASES[mode]:
        fail(what, f"unknown phase {phase!r} for {mode} mode")
    stage = member(raw, "stage", str, what)
    cap = Capture(
        index=index,
        phase=phase,
        stage=stage,
        descriptor=int_member(raw, "descriptor", what, -1),
        pass_index=int_member(raw, "pass", what, -1),
        complete=member(raw, "complete", bool, what),
        hresult=word_value(member(raw, "hresult", str, what), what),
        entry=member(raw, "entry", str, what),
        profile=member(raw, "profile", str, what),
        flags=int_member(raw, "flags", what),
        overlap=int_member(raw, "overlap_descriptor", what, -1),
        family=member(raw, "family", str, what),
        entry_function=member(raw, "entry_function", str, what),
    )
    concurrent = member(raw, "concurrent_boot", bool, what)
    cap.incomplete_reason = member(raw, "incomplete_reason", str, what)
    if mode == "run":
        cap.caller = member(raw, "caller", str, what)
        word_value(cap.caller, what)
        if not cap.complete:
            fail(what, f"a run mode capture is incomplete ({cap.incomplete_reason})")
        if cap.incomplete_reason:
            fail(what, "a complete run mode capture names an incomplete reason")
        if cap.hresult >= 0x80000000:
            fail(what, "a run mode capture is a failed compile")
        if cap.entry_function not in COMPILE_ENTRIES:
            fail(what, f"unknown compile entry {cap.entry_function!r}")
        if cap.entry_function == COMPILE_ENTRIES[1]:
            fail(what, "a compile from a file is never a complete capture")
        if phase == "run" and cap.family:
            fail(what, "a run capture names a boot family")
        if phase == "run" and stage not in STAGES:
            fail(what, f"unsupported run stage {stage!r}")
    if phase != "generation" and (cap.descriptor != -1 or cap.pass_index != -1):
        fail(what, "a boot or background capture names a descriptor or pass")
    if phase == "generation":
        if stage not in STAGES:
            fail(what, f"unsupported generation stage {stage!r}")
        if cap.complete and (cap.descriptor < 0 or cap.pass_index < 0):
            fail(what, "complete generation capture lacks descriptor or pass")
    status = container_status(raw, cap, what)
    if mode == "run" and status != "ok":
        fail(what, f"a run mode capture holds no copied container ({status})")
    keep = mode == "direct" and (keep_rejects or phase == "boot")
    if phase != "background" and cap.complete:
        if cap.hresult >= 0x80000000:
            pass
        elif status == "ok":
            check_container(root, cap, raw, what, keep)
        elif phase == "generation":
            fail(what, "complete generation capture has no container")
        else:
            cap.rejected = {"reason": f"container_{status}", "detail": {}}
    return cap, concurrent


def parse_create(raw, root, count, position, captures, mode_what):
    """A create record of a run mode manifest, checked with the compiles it names.

    The harness writes a container file only for a copied container that no
    compile produced, and otherwise names the compiles that did (CreateNeedsFile
    and MatchCreateToCompiles in guest_shader_generator.cpp).
    """
    what = f"{mode_what} create"
    index = int_member(raw, "index", what, 0, count - 1)
    if index != position:
        fail(what, f"index {index} differs from its position {position}")
    what = f"{what} {index}"
    phase = member(raw, "phase", str, what)
    if phase not in MODE_PHASES["run"]:
        fail(what, f"unknown phase {phase!r}")
    stage = member(raw, "stage", str, what)
    if stage not in STAGES:
        fail(what, f"unsupported create stage {stage!r}")
    if member(raw, "entry_function", str, what) != CREATE_ENTRIES[stage]:
        fail(what, "entry function differs from the create stage")
    word_value(member(raw, "caller", str, what), what)
    word_value(member(raw, "pointer", str, what), what)
    int_member(raw, "thread", what)
    in_image = member(raw, "pointer_in_image", bool, what)
    if int_member(raw, "image_offset", what) and not in_image:
        fail(what, "an image offset without an image pointer")
    complete = member(raw, "complete", bool, what)
    container = member(raw, "container", dict, what)
    status = member(container, "status", str, what)
    if status not in COPY_STATUSES:
        fail(what, f"unknown container status {status!r}")
    if status == "ok" and not complete:
        fail(what, "the create is incomplete: its container file was not written")
    length = int_member(container, "length", what, 0, 1 << 40)
    named = member(container, "file", str, what)
    match = member(raw, "compile_match", dict, what)
    basis = member(match, "basis", str, what)
    if basis not in MATCH_BASES:
        fail(what, f"unknown compile match basis {basis!r}")
    first = int_member(match, "capture", what, -1)
    matched = member(match, "captures", list, what)
    for item in matched:
        if isinstance(item, bool) or not isinstance(item, int) or item not in captures:
            fail(what, "compile_match names a capture that does not exist")
    if matched != sorted(set(matched)) or first != (matched[0] if matched else -1):
        fail(what, "compile_match captures are not sorted, unique and led by capture")
    ambiguous = member(match, "source_ambiguous", bool, what)
    if ambiguous and basis != "container_sha256":
        fail(what, f"basis {basis} names no compile sources to differ")
    if complete != (status == "ok"):
        fail(what, "complete contradicts the container status")
    create = Create(index, phase, stage, matched)
    if status != "ok":
        if basis != "not_copied" or named or matched:
            fail(what, f"a container with status {status} names a file or a compile")
        fail(what, f"the create is incomplete (container status {status})")
    if basis == "not_copied" or not length:
        fail(what, "a copied container has no match basis or no length")
    if basis != "container_sha256":
        if matched:
            fail(what, f"basis {basis} names compiles")
        check_container(
            root, create, raw, what, False, stem=f"create/{index:04}-{stage}"
        )
        return create
    if named or not matched:
        fail(what, "a create matched to compiles names a file or no compile")
    create.fields = container_fields(container, what)
    create.container_sha256 = create.fields["container_sha256"]
    for item in matched:
        compile_ = captures[item]
        if compile_.container_sha256 != create.container_sha256:
            fail(what, f"container differs from the compile {item} it matches")
        if compile_.stage != stage:
            fail(what, f"stage differs from the compile {item} it matches")
        for key, value in create.fields.items():
            if compile_.fields[key] != value:
                fail(what, f"{key} differs from the compile {item} it matches")
    return create


def parse_stage_use(raw, caps, what):
    returned = member(raw, "returned", bool, what)
    uncaptured = member(raw, "uncaptured", bool, what)
    emits = int_member(raw, "emit_calls", what)
    object_digest = digest_member(raw, "object_word_sha256", what, True)
    own = member(raw, "captures", list, what)
    reused = member(raw, "reused_captures", list, what)
    for name, items in (("captures", own), ("reused_captures", reused)):
        for item in items:
            if isinstance(item, bool) or not isinstance(item, int) or item not in caps:
                fail(what, f"'{name}' names a capture that does not exist")
        if items != sorted(set(items)):
            fail(what, f"'{name}' is not a sorted unique list")
    if int_member(raw, "capture_count", what) != len(own):
        fail(what, "capture_count differs from captures")
    first = int_member(raw, "reused_capture", what, -1)
    if first != (reused[0] if reused else -1):
        fail(what, "reused_capture is not the lowest reused capture")
    basis = member(raw, "reuse_basis", str, what)
    member(raw, "reuse_source_ambiguous", bool, what)
    if reused and (own or basis != "container_sha256"):
        fail(what, "reuse must be container_sha256 and exclude own captures")
    if basis == "container_sha256" and not reused:
        fail(what, "container_sha256 reuse names no capture")
    if reused and not returned:
        fail(what, "a stage that was not returned cannot reuse a capture")
    if not returned and object_digest:
        fail(what, "a stage that was not returned holds an object digest")
    if uncaptured and (own or reused or not returned):
        fail(what, "uncaptured contradicts the stage captures or return")
    if returned and reused and not object_digest:
        fail(what, "a returned reused stage lacks object_word_sha256")
    return StageUse(returned, uncaptured, own, reused, basis, object_digest, emits)


def check_pass(skipped, failure, compose, uses, what):
    """The pass record the harness writes for a skipped, failed or clean pass.

    A skipped pass is recorded untouched. A pass that ran carries no failure
    only when its vertex and pixel stages returned and slot 25 returned 0.
    """
    if skipped:
        untouched = StageUse(False, False, [], [], "", "", 0)
        if failure or compose or any(use != untouched for use in uses.values()):
            fail(what, "a skipped pass carries a failure, compose or stage result")
    elif not failure and (
        compose != 0 or not uses["vs"].returned or not uses["ps"].returned
    ):
        fail(what, "a pass without a failure lacks a stage or has a compose failure")


def parse_descriptor(raw, mode, caps, claims, position, what):
    index = int_member(raw, "index", what)
    if index != position:
        fail(what, f"index {index} differs from its position {position}")
    what = f"{what}[{index}]"
    if member(raw, "mode", str, what) != mode:
        fail(what, "descriptor mode differs from the manifest mode")
    words = words_member(raw, "words", what)
    for label in member(raw, "sources", list, what):
        label_text(label, what)
    member(raw, "name", str, what)
    if member(raw, "generated", bool, what) is not True:
        fail(what, "descriptor was not generated")
    split_return = int_member(raw, "split_return", what)
    status = member(raw, "status", str, what)
    failure = member(raw, "failure", str, what)
    if status not in ("ok", "failed") or (status == "ok") != (not failure):
        fail(what, "status contradicts failure")
    if status == "ok" and split_return != 0:
        fail(what, f"ok descriptor has split_return {split_return}")
    listed = member(raw, "captures", list, what)
    if int_member(raw, "capture_count", what) != len(listed):
        fail(what, "capture_count differs from captures")
    for item in listed:
        valid = isinstance(item, int) and not isinstance(item, bool)
        cap = caps.get(item) if valid else None
        if cap is None or cap.descriptor != index:
            fail(what, f"captures lists capture {item!r} of another descriptor")
    pass_rows = member(raw, "passes", list, what)
    passes, claimed = [], []
    for pass_index, entry in enumerate(pass_rows):
        where = f"{what} pass {pass_index}"
        if int_member(entry, "index", where) != pass_index:
            fail(where, "index differs from its position")
        skipped = member(entry, "skipped", bool, where)
        pass_failure = member(entry, "failure", str, where)
        compose = int_member(entry, "compose", where)
        stages = member(entry, "stages", dict, where)
        uses = {
            name: parse_stage_use(
                member(stages, name, dict, where), caps, f"{where} {name}"
            )
            for name in PASS_STAGES
        }
        check_pass(skipped, pass_failure, compose, uses, where)
        if pass_failure and pass_index != len(pass_rows) - 1:
            fail(where, "a pass follows a failed pass")
        for name, use in uses.items():
            for item in use.own:
                if item in claims:
                    fail(where, f"capture {item} is claimed twice")
                claims[item] = (index, pass_index, name)
                claimed.append(item)
        passes.append((entry, uses))
    if listed != claimed:
        fail(what, "captures differ from the captures its pass stages claim")
    if claimed != sorted(claimed):
        fail(what, "pass stage captures are not in capture order")
    if status == "ok":
        failed_compile = any(
            not caps[i].complete or caps[i].hresult >= 0x80000000 for i in claimed
        )
        if (
            not passes
            or any(entry["failure"] for entry, _ in passes)
            or any(use.uncaptured for _, uses in passes for use in uses.values())
            or failed_compile
        ):
            fail(what, "ok descriptor has no pass, a failed pass or a failed stage")
    return (
        Descriptor(index, words, status, failure, len(passes), claimed),
        passes,
    )


def mixed_containers(captures):
    """True when two captures hold equal microcode in different containers."""
    seen = {}
    for cap in captures:
        if cap.digest:
            seen.setdefault(cap.digest, set()).add(cap.container_sha256)
    return any(len(group) > 1 for group in seen.values())


def resolve_stage(run, name, use, origins, dirty, what):
    defects = []
    # The harness records only the returned object's microcode digest, so equal
    # microcode in different containers cannot be told apart.
    listed = [run.captures[i] for i in (use.own or use.reused)]
    if use.returned and use.reused and not use.own:
        held = {cap.container_sha256 for cap in listed}
        if len(held) > 1:
            defects.append(f"{name} reuse names captures with different containers")
            return None, defects
    elif use.returned and mixed_containers(listed):
        defects.append(f"{name} captures share microcode across different containers")
        return None, defects
    if not use.returned:
        defects.append(f"{name} not returned")
    if use.uncaptured:
        defects.append(f"{name} uncaptured")
    if use.own:
        refs, via = use.own, "capture"
    elif use.reused:
        refs, via = origins, "reuse"
        if not refs:
            defects.append(f"{name} reuse has no eligible generation origin")
            return None, defects
    else:
        defects.append(f"{name} has no capture or container reuse")
        return None, defects
    caps = [run.captures[i] for i in refs]
    clean = len(defects)
    for cap in caps:
        if via == "reuse" and cap.index in dirty:
            defects.append(f"capture {cap.index} reused from a failed pass")
        if not cap.complete:
            defects.append(f"capture {cap.index} incomplete")
        if cap.hresult != 0:
            defects.append(f"capture {cap.index} HRESULT 0x{cap.hresult:08X}")
        if cap.entry != "Main":
            defects.append(f"capture {cap.index} entry {cap.entry!r}")
        if cap.profile != PROFILES[name]:
            defects.append(f"capture {cap.index} profile {cap.profile!r}")
        if cap.flags != 0:
            defects.append(f"capture {cap.index} flags {cap.flags}")
    if not use.returned:
        return None, defects
    if via == "capture":
        if not use.object_digest:
            defects.append(f"{name} object holds no readable container")
            return None, defects
        chosen = [cap for cap in caps if cap.digest == use.object_digest]
        if not chosen:
            if len(defects) == clean:
                defects.append(f"{name} object matches none of its captures")
            return None, defects
        chosen = chosen[:1]
    else:
        chosen = caps
        if use.object_digest != chosen[0].digest:
            fail(what, "object_word_sha256 differs from the reused container")
    refs = [cap.index for cap in chosen]
    return Yield(via, refs, chosen[0].digest, chosen[0].decoded), defects


def check_totals(manifest, captures, descriptors, uses, concurrent, what, mode):
    totals = member(manifest, "totals", dict, what)
    reasons = member(totals, "incomplete_reasons", dict, what)
    expected = {
        "captures": len(captures),
        "boot": sum(c.phase == "boot" for c in captures),
        "generation": sum(c.phase == "generation" for c in captures),
        "background": sum(c.phase == "background" for c in captures),
        "failed_compiles": sum(c.hresult >= 0x80000000 for c in captures),
        "incomplete": sum(not c.complete for c in captures),
        "overlapped": sum(c.overlap >= 0 for c in captures),
        "concurrent_boot": concurrent,
        "uncaptured_stages": sum(u.uncaptured for u in uses),
        "descriptors": len(descriptors),
    }
    if mode == "run":
        expected["run"] = sum(c.phase == "run" for c in captures)
    for key, value in expected.items():
        if int_member(totals, key, what) != value:
            fail(what, f"totals.{key} disagrees with the manifest rows ({value})")
    for key, value in reasons.items():
        if isinstance(value, bool) or not isinstance(value, int) or value < 0:
            fail(what, f"incomplete_reasons.{key} is not a count")
    if sum(reasons.values()) != expected["incomplete"]:
        fail(what, "incomplete_reasons do not add up to the incomplete total")
    for key in totals:
        if key not in expected and key not in ("incomplete_reasons", "late"):
            fail(what, f"unexpected totals member '{key}' for {mode} mode")
    result = dict(expected)
    result["late"] = int_member(totals, "late", what)
    return result


def check_run_block(block, what):
    where = f"{what} run"
    for key in block:
        if key not in RUN_BLOCK_COUNTS + ("point_reached", "guest_log_tail"):
            fail(where, f"unknown member '{key}'")
    if member(block, "point_reached", bool, where) is not True:
        fail(where, "the run point was not reached")
    member(block, "guest_log_tail", list, where)
    counts = {key: int_member(block, key, where) for key in RUN_BLOCK_COUNTS}
    if counts["late_compiles"] or counts["late_creates"]:
        fail(where, "compiles or creates arrived after the captures were sealed")
    return counts


def check_shape(doc, mode, members, kind, what):
    """Refuse a member the other mode writes or no mode writes."""
    if not isinstance(doc, dict):
        fail(what, "expected an object")
    for key in doc:
        if key in members[mode]:
            continue
        other = "direct" if mode == "run" else "run"
        if key in members[other]:
            fail(what, f"a {mode} mode {kind} holds the {other} mode member '{key}'")
        fail(what, f"unknown {kind} member '{key}'")


def check_summary(doc, mode, what):
    ascii_tree(doc, what)
    check_shape(doc, mode, SUMMARY_MEMBERS, "summary", what)
    for key in SUMMARY_REQUIRED[mode]:
        if key not in doc:
            fail(what, f"missing '{key}'")
    if member(doc, "schema", int, what) != 1:
        fail(what, "unsupported summary schema")
    counts = None
    if mode == "run":
        counts = check_run_block(member(doc, "run", dict, what), what)
    else:
        if member(doc, "generation_mode", str, what) != mode:
            fail(what, "summary generation mode differs from the manifest")
        member(doc, "lifetime", dict, what)
        if "archives" in doc:
            member(doc, "archives", list, what)
        member(doc, "library_state_after_batch", dict, what)
        takeover = member(doc, "takeover", dict, what)
        int_member(takeover, "compiles_before", what)
        if member(takeover, "reached", bool, what) is not True:
            fail(what, "the takeover was not reached")
        if member(takeover, "preconditions_hold", bool, what) is not True:
            fail(what, "the takeover preconditions did not hold")
    failures = member(doc, "failures", list, what)
    if any(not isinstance(item, str) for item in failures):
        fail(what, "failures must hold strings")
    summary = {
        "result": member(doc, "result", str, what),
        "exit_code": int_member(doc, "exit_code", what, -(1 << 31), 1 << 32),
        "failures": len(failures),
    }
    if counts:
        summary["run"] = counts
    return summary


def summary_issues(summary):
    """What makes a run summary unclean; the closure gate and the extractor agree."""
    issues = []
    if summary["result"] != "completed":
        issues.append(f"result={summary['result']}")
    if summary["exit_code"] != 0:
        issues.append(f"exit_code={summary['exit_code']}")
    if summary["failures"]:
        issues.append(f"failures={summary['failures']}")
    return issues


def summary_entries(doc, what):
    """Summary entries that name a descriptor row, in the order generated.

    The harness generates every scene geometry first (scenes in order, a scene's
    geometries and then its mesh particle geometries), then the descriptor list
    (guest_shader_harness.cpp, sceneFromRoot and takeoverBatch). A scene entry
    without descriptor_index had no descriptor and made no row.
    """
    found = []
    scenes = doc.get("scenes", [])
    if not isinstance(scenes, list):
        fail(what, "'scenes' must be a list")
    for number, scene in enumerate(scenes):
        if not isinstance(scene, dict):
            fail(f"{what} scenes[{number}]", "expected an object")
        for key in ("geometries", "mesh_particle_geometries"):
            items = scene.get(key, [])
            if not isinstance(items, list):
                fail(f"{what} scenes[{number}]", f"'{key}' must be a list")
            for position, entry in enumerate(items):
                where = f"{what} scenes[{number}] {key}[{position}]"
                if not isinstance(entry, dict):
                    fail(where, "expected an object")
                if "descriptor_index" in entry:
                    found.append(
                        (where, entry, "descriptor_words", "duplicate_of_earlier")
                    )
    for number, entry in enumerate(member(doc, "descriptors", list, what)):
        where = f"{what} descriptors[{number}]"
        member(entry, "name", str, where)
        found.append((where, entry, "words", "duplicate"))
    return found


def reconcile_summary(doc, descriptors, what):
    """The summary's descriptor entries against the manifest rows, one to one.

    The harness creates a row for each first sight of a descriptor, in call
    order, and reports a repeat as a duplicate of the earlier row.
    """
    created = 0
    for where, entry, words_key, duplicate_key in summary_entries(doc, what):
        index = int_member(entry, "descriptor_index", where, 0, len(descriptors) - 1)
        duplicate = member(entry, duplicate_key, bool, where)
        ok = member(entry, "generation_ok", bool, where)
        if words_member(entry, words_key, where) != descriptors[index].words:
            fail(where, "words differ from the manifest descriptor")
        if ok != (descriptors[index].status == "ok"):
            fail(where, "generation_ok contradicts the manifest descriptor status")
        if duplicate and index >= created:
            fail(where, "duplicate names a descriptor that was not generated before")
        if not duplicate:
            if index != created:
                fail(where, "descriptor_index is out of generation order")
            created += 1
    if created != len(descriptors):
        fail(what, "manifest descriptors and summary entries differ in number")


def reuse_origins(captures, parsed, claims):
    """For each reusing stage, the listed captures that can be its evidence.

    The harness lists every complete capture that shares the container and the
    stage kind, boot and background ones included (FindReuse, 545-575 in
    guest_shader_generator.cpp), as of the attribution. Evidence is a complete
    generation capture that an earlier pass returned as the same stage kind;
    pass stage captures ascend in (descriptor, pass, stage) order, so such a
    capture also lies below every capture of the reusing pass.
    """
    uses = {}
    for descriptor, passes in parsed:
        for entry, stage_uses in passes:
            for name, use in stage_uses.items():
                uses[(descriptor.index, entry["index"], name)] = use
    origins = {}
    for key, use in uses.items():
        *position, name = key
        eligible = []
        for target in use.reused:
            claim = claims.get(target)
            if (
                claim is not None
                and claim[2] == name
                and captures[target].complete
                and uses[claim].returned
                and claim[:2] < tuple(position)
            ):
                eligible.append(target)
        origins[key] = eligible
    return origins


def load_run(label, path, keep_rejects=False):
    what = f"run {label}"
    root = resolved_folder(path, what)
    manifest, manifest_sha = load_json_file(
        contained_file(root, ["capture-manifest.json"], what), f"{what} manifest"
    )
    summary_doc, summary_sha = load_json_file(
        contained_file(root, ["summary.json"], what), f"{what} summary"
    )
    ascii_tree(manifest, f"{what} manifest")
    if member(manifest, "schema", int, what) != MANIFEST_SCHEMA:
        fail(what, f"manifest schema {MANIFEST_SCHEMA} required")
    mode = member(manifest, "mode", str, what)
    if mode == "stock":
        fail(what, "stock mode is refused; direct or run mode is required")
    if mode not in MODES:
        fail(what, f"unknown generation mode {mode!r}")
    check_shape(manifest, mode, MANIFEST_MEMBERS, "manifest", what)
    for key in MANIFEST_MEMBERS[mode]:
        if key not in manifest:
            fail(what, f"missing '{key}'")
    summary = check_summary(summary_doc, mode, f"{what} summary")
    if mode == "run":
        issues = summary_issues(summary)
        if issues:
            fail(what, f"the run is not clean ({', '.join(issues)})")
    raw_captures = member(manifest, "captures", list, what)
    raw_descriptors = member(manifest, "descriptors", list, what)
    if mode == "run" and raw_descriptors:
        fail(what, "a run mode manifest holds descriptors")
    captures, concurrent = {}, 0
    for position, raw in enumerate(raw_captures):
        cap, boot_overlap = parse_capture(
            raw, root, what, len(raw_captures), position, keep_rejects, mode
        )
        captures[cap.index] = cap
        concurrent += boot_overlap
    if concurrent and mode == "direct":
        fail(what, "a capture was recorded while a boot compile was concurrent")
    creates = []
    if mode == "run":
        raw_creates = member(manifest, "creates", list, what)
        for position, raw in enumerate(raw_creates):
            creates.append(
                parse_create(raw, root, len(raw_creates), position, captures, what)
            )
        counted = summary["run"]
        if counted["compiles"] != len(captures):
            fail(what, "the summary compile count differs from the manifest")
        if counted["creates"] != len(creates):
            fail(what, "the summary create count differs from the manifest")
        booted = sum(c.phase == "boot" for c in captures.values())
        point = counted["compiles_before_point"]
        if point != booted:
            fail(
                what,
                "the summary compiles before the point differ from the boot captures",
            )
        for index, cap in captures.items():
            if cap.phase != ("boot" if index < point else "run"):
                fail(
                    what,
                    f"capture {index} is a {cap.phase} capture; the first {point} "
                    "compiles are the boot ones and no others",
                )
        phases = [create.phase for create in creates]
        if phases != sorted(phases, key=MODE_PHASES["run"].index):
            fail(what, "a boot create follows a run create")
        for create in creates:
            if create.phase == "boot" and any(
                captures[item].phase != "boot" for item in create.matched
            ):
                fail(
                    what,
                    f"boot create {create.index} matches a compile of the run phase",
                )
    claims, descriptors, parsed, last = {}, [], [], -1
    for position, raw in enumerate(raw_descriptors):
        descriptor, passes = parse_descriptor(
            raw, mode, captures, claims, position, f"{what} descriptor"
        )
        if descriptor.claimed:
            if descriptor.claimed[0] < last:
                fail(what, f"descriptor {position} captures precede an earlier one")
            last = descriptor.claimed[-1]
        descriptors.append(descriptor)
        parsed.append((descriptor, passes))
    for index, cap in sorted(captures.items()):
        claim = claims.get(index)
        if cap.phase == "generation" and claim is None:
            fail(what, f"generation capture {index} belongs to no pass stage")
        if claim is None:
            continue
        if cap.phase != "generation" or claim != (
            cap.descriptor,
            cap.pass_index,
            cap.stage,
        ):
            fail(what, f"capture {index} disagrees with the pass that claims it")
        if cap.overlap >= 0:
            fail(what, f"capture {index} is claimed by a pass but marked overlapped")
    if mode == "direct":
        reconcile_summary(summary_doc, descriptors, f"{what} summary")
        booted = sum(c.phase == "boot" for c in captures.values())
        if summary_doc["takeover"]["compiles_before"] > booted:
            fail(what, "the takeover counted more compiles than the boot captures")
    origins = reuse_origins(captures, parsed, claims)
    run = Run(
        label,
        manifest_sha,
        summary_sha,
        captures,
        descriptors,
        [],
        {},
        summary,
        mode,
        creates,
    )
    dirty = {
        item
        for _, passes in parsed
        for entry, stage_uses in passes
        if entry["failure"]
        for use in stage_uses.values()
        for item in use.own
    }
    uses = []
    for descriptor, passes in parsed:
        for entry, stage_uses in passes:
            pass_index = entry["index"]
            where = f"{what} descriptor {descriptor.index} pass {pass_index}"
            yields, defects, unverified = {}, [], []
            if entry["skipped"]:
                defects.append("pass skipped")
            if entry["failure"]:
                defects.append("pass failed")
            sound = not defects
            for name in PASS_STAGES:
                uses.append(stage_uses[name])
            for name in STAGES:
                found, problems = resolve_stage(
                    run,
                    name,
                    stage_uses[name],
                    origins[(descriptor.index, pass_index, name)],
                    dirty,
                    where,
                )
                defects += problems
                if found and sound and not problems:
                    yields[name] = found
                elif stage_uses[name].returned and not entry["skipped"]:
                    unverified.append(name)
            run.passes.append(
                PassView(
                    descriptor.index,
                    descriptor.words,
                    pass_index,
                    yields,
                    sorted(set(defects)),
                    unverified,
                )
            )
    run.totals = check_totals(
        manifest,
        list(captures.values()),
        descriptors,
        uses,
        concurrent,
        f"{what} totals",
        mode,
    )
    if mode == "run" and run.totals["late"]:
        fail(what, "the manifest counts late entries")
    return run


def outside_vertex_fetch(target, generated):
    """Same length; every differing dword is a vertex-fetch slot on both sides.

    classify_differences labels a word in a control-flow slot of either side cf
    or kind_mismatch, so equal control flow follows from an all-vfetch result.
    """
    if len(target["words"]) != len(generated["words"]):
        return None
    differences = EXTRACT.classify_differences(target, generated)
    if not differences or any(d["class"] != "vfetch" for d in differences):
        return None
    return {
        "differing_dwords": len(differences),
        "slots": sorted({d["slot"] for d in differences}),
        "fields": sorted({f for d in differences for f in d.get("fields", [])}),
    }


class Matcher:
    def __init__(self):
        self.cache = {}

    def vs(self, target, digest, decoded):
        """(kind, detail) for a generated VS against a VS target."""
        key = (target.digest, digest)
        if key not in self.cache:
            if digest == target.digest:
                self.cache[key] = (EXACT, None)
            else:
                detail = outside_vertex_fetch(target.decoded, decoded)
                self.cache[key] = (OUTSIDE_FETCH, detail) if detail else (None, None)
        return self.cache[key]


def locations_of(runs, credited_only=False):
    """Generated stages by digest, from verified returned pass stages only.

    With credited_only, only passes of enumerated descriptors count.

    A location names the pass that returned the stage; a reused stage also
    names the descriptor and pass of the capture it reuses.
    """
    index = {s: {} for s in STAGES}
    for run in runs:
        for view in run.passes:
            if credited_only and not view.credited:
                continue
            for stage, found in view.yields.items():
                for number in found.captures:
                    cap = run.captures[number]
                    entry = index[stage].setdefault(
                        cap.digest, {"decoded": cap.decoded, "locations": []}
                    )
                    entry["locations"].append(
                        {
                            "run": run.label,
                            "descriptor": view.descriptor,
                            "words": words_text(view.words),
                            "pass": view.pass_index,
                            "via": found.via,
                            "capture": cap.index,
                            "origin_descriptor": cap.descriptor,
                            "origin_pass": cap.pass_index,
                        }
                    )
    for stage in STAGES:
        for entry in index[stage].values():
            entry["locations"].sort(
                key=lambda x: (x["run"], x["descriptor"], x["pass"], x["capture"])
            )
    return index


def positive_gate(pinned, generated, matcher):
    result = {}
    by_generated = collections.defaultdict(list)
    for stage in STAGES:
        records = []
        for digest, target in pinned.positives[stage].items():
            have = generated[stage]
            record = {
                "digest": digest,
                "capture_directories": target.dirs,
                "kind": MISSING,
                "exact_locations": [],
                "outside_fetch_candidates": [],
            }
            if digest in have:
                record["kind"] = EXACT
                record["exact_locations"] = have[digest]["locations"]
                if stage == "vs":
                    by_generated[digest].append({"target": digest, "kind": EXACT})
            if stage == "vs":
                for found in sorted(have):
                    kind, detail = matcher.vs(target, found, have[found]["decoded"])
                    if kind == OUTSIDE_FETCH:
                        record["outside_fetch_candidates"].append(
                            {
                                "digest": found,
                                "locations": have[found]["locations"],
                                **detail,
                            }
                        )
                        by_generated[found].append(
                            {"target": digest, "kind": OUTSIDE_FETCH}
                        )
                if record["kind"] == MISSING and record["outside_fetch_candidates"]:
                    record["kind"] = OUTSIDE_FETCH
            record["multiple_outside_fetch_candidates"] = (
                len(record["outside_fetch_candidates"]) > 1
            )
            records.append(record)
        counts = collections.Counter(r["kind"] for r in records)
        result[stage] = {
            "total": len(records),
            "exact": counts[EXACT],
            "equal_outside_vertex_fetch": counts[OUTSIDE_FETCH],
            "missing": counts[MISSING],
            "targets": records,
        }
    result["generated_matching_multiple_targets"] = [
        {
            "digest": digest,
            "targets": sorted(items, key=lambda x: x["target"]),
            "locations": generated["vs"][digest]["locations"],
        }
        for digest, items in sorted(by_generated.items())
        if len(items) > 1
    ]
    have = generated["ps"]
    held = [
        {
            "digest": digest,
            "status": target.status,
            "capture_directories": target.dirs,
            "kind": EXACT if digest in have else MISSING,
            "exact_locations": have[digest]["locations"] if digest in have else [],
        }
        for digest, target in pinned.reclassified.items()
    ]
    result["reclassified_ps"] = {
        "total": len(held),
        "exact": sum(r["kind"] == EXACT for r in held),
        "missing": sum(r["kind"] == MISSING for r in held),
        "targets": held,
    }
    result["passed"] = (
        all(result[s]["missing"] == 0 for s in STAGES)
        and result["reclassified_ps"]["missing"] == 0
    )
    return result


def pass_record(run_label, view, enumerated, **extra):
    return {
        "run": run_label,
        "descriptor": view.descriptor,
        "words": words_text(view.words),
        "enumerated": view.words in enumerated,
        "sources": enumerated.get(view.words, []),
        "bases": enumerated.bases.get(view.words, []),
        "pass": view.pass_index,
        **extra,
    }


def match_pass(view, vs_target, ps_digest, matcher):
    vs_yield, ps_yield = view.yields.get("vs"), view.yields.get("ps")
    vs_kind = None
    if vs_yield:
        vs_kind = matcher.vs(vs_target, vs_yield.digest, vs_yield.decoded)[0]
    ps_kind = EXACT if ps_yield and ps_yield.digest == ps_digest else None
    return vs_kind, ps_kind


def pair_passes(vs_target, ps_digest, runs, enumerated, matcher):
    """Passes yielding both pair stages, and those yielding only one."""
    found = {"paired": [], "vs_alone": [], "ps_alone": []}
    for run in runs:
        for view in run.passes:
            if not view.credited:
                continue
            vs_kind, ps_kind = match_pass(view, vs_target, ps_digest, matcher)
            sides = {}
            if vs_kind:
                sides["vs"] = {"kind": vs_kind, "via": view.yields["vs"].via}
            if ps_kind:
                sides["ps"] = {"kind": ps_kind, "via": view.yields["ps"].via}
            if not sides:
                continue
            key = "paired" if len(sides) == 2 else f"{next(iter(sides))}_alone"
            found[key].append(pass_record(run.label, view, enumerated, **sides))
    return found


def pairing_gate(pinned, runs, enumerated, matcher):
    pairs = []
    for (vs_digest, ps_digest), dirs in pinned.pairs.items():
        vs_target = pinned.targets[("vs", vs_digest)]
        found = pair_passes(vs_target, ps_digest, runs, enumerated, matcher)
        paired = bool(found["paired"])
        pairs.append(
            {
                "vs": vs_digest,
                "ps": ps_digest,
                "capture_directories": dirs,
                "paired": paired,
                "passes": found["paired"],
                "vs_alone": [] if paired else found["vs_alone"],
                "ps_alone": [] if paired else found["ps_alone"],
            }
        )
    return {
        "passed": all(p["paired"] for p in pairs),
        "distinct": len(pairs),
        "paired": sum(p["paired"] for p in pairs),
        "unpaired": sum(not p["paired"] for p in pairs),
        "pairs": pairs,
    }


def row_summary(target):
    return {
        "digest": target.digest,
        "status": target.status,
        "locator_count": len(target.locators),
        "locators": target.locators[:3],
    }


def uninspectable_stages(runs):
    """Returned stages the gates could not inspect, so the generated set is open."""
    return [
        {
            "run": run.label,
            "descriptor": view.descriptor,
            "words": words_text(view.words),
            "pass": view.pass_index,
            "stage": name,
        }
        for run in runs
        for view in run.passes
        for name in view.unverified
    ]


def negative_gate(pinned, generated, runs, matcher):
    hits = []
    for stage in STAGES:
        for digest in sorted(generated[stage]):
            entry = generated[stage][digest]
            found = pinned.negatives[stage].get(digest)
            if found:
                hits.append(
                    {
                        "kind": EXACT,
                        "stage": stage,
                        "generated": digest,
                        "negative": row_summary(found),
                        "locations": entry["locations"],
                    }
                )
            if stage != "vs":
                continue
            for negative in pinned.negatives["vs"].values():
                kind, detail = matcher.vs(negative, digest, entry["decoded"])
                if kind == OUTSIDE_FETCH:
                    hits.append(
                        {
                            "kind": OUTSIDE_FETCH,
                            "stage": stage,
                            "generated": digest,
                            "negative": row_summary(negative),
                            "locations": entry["locations"],
                            **detail,
                        }
                    )
    unknown = uninspectable_stages(runs)
    inspected = len(generated["vs"]) + len(generated["ps"])
    return {
        "passed": not hits and not unknown and inspected > 0,
        "inspected": inspected,
        "hits": hits,
        "uninspectable": unknown,
    }


def fixture_conflicts(pinned, matcher):
    conflicts = []
    for (vs_digest, ps_digest), dirs in pinned.pairs.items():
        pair = {"vs": vs_digest, "ps": ps_digest, "capture_directories": dirs}
        for stage, digest in (("vs", vs_digest), ("ps", ps_digest)):
            found = pinned.negatives[stage].get(digest)
            if found:
                conflicts.append(
                    {
                        "pair": pair,
                        "stage": stage,
                        "kind": EXACT,
                        "negative": row_summary(found),
                    }
                )
        vs_target = pinned.targets[("vs", vs_digest)]
        for negative in pinned.negatives["vs"].values():
            if negative.digest == vs_digest:
                continue
            kind, detail = matcher.vs(negative, vs_digest, vs_target.decoded)
            if kind == OUTSIDE_FETCH:
                conflicts.append(
                    {
                        "pair": pair,
                        "stage": "vs",
                        "kind": OUTSIDE_FETCH,
                        "negative": row_summary(negative),
                        **detail,
                    }
                )
    return conflicts


def creates_outside_corpus(pinned, runs):
    """Own-file creates whose container the corpus does not hold.

    A create with no compile of its own is a shader the guest created that
    nothing else in the closure accounts for.
    """
    return [
        {
            "problem": "create_container_not_in_corpus",
            "run": run.label,
            "create": create.index,
            "stage": create.stage,
            "container_sha256": create.container_sha256,
        }
        for run in runs
        for create in run.creates
        if not create.matched
        and create.container_sha256 not in pinned.container_digests
    ]


def rejected_compiles(runs):
    """Successful compiles whose container the extractor rejected.

    No input names a disposition for a container outside the corpus, so each
    one fails the closure.
    """
    found = []
    for item in closure_boot(runs)[1]:
        problem = "compile_container_rejected"
        found.append({"problem": problem, "phase": "boot", **item})
    return found


def closure_gate(inventory, pinned, enumerated, runs, every=None):
    expected_totals = inventory["expected_totals"]
    totals_reconciled = all(
        name in expected_totals for name in REQUIRED_TOTALS
    ) and all(
        count == inventory["totals"].get(name, 0)
        for name, count in expected_totals.items()
    )
    census_held = (
        inventory["expected_archives"] == pinned.census["expected"]
        and inventory["archives_held"]
        and inventory["totals_held"]
        and totals_reconciled
    )
    rows = collections.defaultdict(list)
    outside = []
    for run in runs:
        for descriptor in run.descriptors:
            rows[descriptor.words].append((run.label, descriptor))
            if descriptor.words not in enumerated:
                outside.append(
                    {
                        "run": run.label,
                        "descriptor": descriptor.index,
                        "words": words_text(descriptor.words),
                    }
                )
    problems = []
    for words in sorted(enumerated):
        found = rows.get(words, [])
        base = {"words": words_text(words), "sources": enumerated[words]}
        if not found:
            problems.append({**base, "problem": "missing"})
        elif len(found) > 1:
            runs_seen = sorted(f"{label}#{d.index}" for label, d in found)
            problems.append({**base, "problem": "repeated", "rows": runs_seen})
        else:
            label, descriptor = found[0]
            if descriptor.status != "ok":
                problems.append(
                    {
                        **base,
                        "problem": "not_ok",
                        "run": label,
                        "descriptor": descriptor.index,
                        "status": descriptor.status,
                        "failure": bool(descriptor.failure),
                        "passes": descriptor.pass_count,
                    }
                )
    defects = [
        {
            "run": run.label,
            "descriptor": view.descriptor,
            "words": words_text(view.words),
            "pass": view.pass_index,
            "defects": view.defects,
        }
        for run in runs
        for view in run.passes
        if view.defects
    ]
    totals = []
    for run in runs:
        issues = [f"{k}={run.totals[k]}" for k in TOTAL_FAILURES if run.totals[k]]
        issues += summary_issues(run.summary)
        if issues:
            totals.append({"run": run.label, "issues": issues})
    every = runs if every is None else every
    clauses = {
        "a_inventory_complete": {
            "passed": inventory["complete"] is True
            and not inventory["failing"]
            and census_held,
            "complete": inventory["complete"],
            "failing": inventory["failing"],
            "members": inventory["members"],
            "census_held": census_held,
            "totals_reconciled": totals_reconciled,
        },
        "b_enumerated_run_once": {
            "passed": not problems,
            "enumerated": len(enumerated),
            "problems": problems,
        },
        "c_no_unenumerated_descriptor": {
            "passed": not outside,
            "descriptors": outside,
        },
        "d_passes_returned_clean": {
            "passed": not defects,
            "passes": sum(len(r.passes) for r in runs),
            "defective": defects,
        },
        "e_totals_and_summaries": {"passed": not totals, "runs": totals},
    }
    unheld = creates_outside_corpus(pinned, every)
    if unheld:
        clauses["f_creates_held_by_corpus"] = {"passed": False, "creates": unheld}
    rejected = rejected_compiles(every)
    if rejected:
        clauses["g_no_rejected_compiles"] = {"passed": False, "compiles": rejected}
    return {
        "passed": all(c["passed"] for c in clauses.values()),
        "clauses": clauses,
    }


def diagnostic_report(pinned, positive, pairing, runs, enumerated, matcher):
    gaps = [
        (stage, record["digest"])
        for stage in STAGES
        for record in positive[stage]["targets"]
        if record["kind"] == MISSING
    ]
    gaps += [
        ("ps", record["digest"])
        for record in positive["reclassified_ps"]["targets"]
        if record["kind"] == MISSING
    ]
    open_pairs = [p for p in pairing["pairs"] if not p["paired"]]
    stages = []
    for stage, digest in gaps:
        target = pinned.targets[(stage, digest)]
        found = []
        for run in runs:
            for view in run.passes:
                yielded = view.yields.get(stage)
                if not yielded:
                    continue
                if stage == "vs":
                    kind, _ = matcher.vs(target, yielded.digest, yielded.decoded)
                else:
                    kind = EXACT if yielded.digest == digest else None
                if kind:
                    found.append(pass_record(run.label, view, enumerated, kind=kind))
        stages.append({"stage": stage, "digest": digest, "reproduced_by": found})
    pairs = []
    for pair in open_pairs:
        vs_target = pinned.targets[("vs", pair["vs"])]
        found = pair_passes(vs_target, pair["ps"], runs, enumerated, matcher)
        pairs.append(
            {
                "vs": pair["vs"],
                "ps": pair["ps"],
                "paired_by": found["paired"],
                "vs_alone": found["vs_alone"],
                "ps_alone": found["ps_alone"],
            }
        )
    return {
        "runs": [run.label for run in runs],
        "stages": stages,
        "pairs": pairs,
        "stages_closed": sum(bool(s["reproduced_by"]) for s in stages),
        "stages_open": sum(not s["reproduced_by"] for s in stages),
        "pairs_closed": sum(bool(p["paired_by"]) for p in pairs),
        "pairs_open": sum(not p["paired_by"] for p in pairs),
    }


def run_summary(run):
    counts = {
        "boot": run.totals["boot"],
        "generation": run.totals["generation"],
        "background": run.totals["background"],
    }
    if run.mode == "run":
        counts["run"] = run.totals["run"]
    return {
        "run": run.label,
        "captures": run.totals["captures"],
        "captures_by_phase": counts,
        "descriptors": len(run.descriptors),
        "passes": len(run.passes),
        "manifest_sha256": run.manifest_sha256,
        "summary_sha256": run.summary_sha256,
    }


def run_binding(run):
    return {
        "label": run.label,
        "manifest_sha256": run.manifest_sha256,
        "summary_sha256": run.summary_sha256,
    }


def closure_stages(runs):
    """Generated containers a credited pass returned, each with its witnesses.

    Only passes of enumerated descriptors count, and only stages the gates
    verified; a container is keyed by its own digest, not by its microcode.
    """
    found = {}
    for run in runs:
        for view in run.passes:
            if not view.credited:
                continue
            for stage, got in view.yields.items():
                for number in got.captures:
                    cap = run.captures[number]
                    entry = found.setdefault(
                        (stage, cap.container_sha256),
                        {
                            "stage": stage,
                            "container_sha256": cap.container_sha256,
                            "microcode_word_sha256": cap.digest,
                            "witnesses": [],
                        },
                    )
                    witness = {
                        "run": run.label,
                        "words": [f"0x{word:08X}" for word in view.words],
                        "pass": view.pass_index,
                        "capture": cap.index,
                    }
                    if witness not in entry["witnesses"]:
                        entry["witnesses"].append(witness)
    for entry in found.values():
        entry["witnesses"].sort(
            key=lambda w: (w["run"], w["words"], w["pass"], w["capture"])
        )
    return [found[key] for key in sorted(found)]


def phase_containers(runs, phase, labels, held, named):
    """Containers of one capture phase; witnessed only when every run in labels
    held the container. held names the fields of a listed capture and named
    those of a rejected one."""
    found, rejected = {}, []
    for run in runs:
        for index in sorted(run.captures):
            cap = run.captures[index]
            if cap.phase != phase:
                continue
            if cap.rejected:
                rejected.append(
                    {
                        "run": run.label,
                        "capture": cap.index,
                        "stage": cap.stage,
                        **{key: getattr(cap, key) for key in named},
                        "reason": cap.rejected["reason"],
                    }
                )
            elif cap.parsed is not None:
                entry = found.setdefault(
                    (cap.stage, cap.container_sha256),
                    {
                        "stage": cap.stage,
                        "container_sha256": cap.container_sha256,
                        "microcode_word_sha256": cap.digest,
                        "captures": [],
                    },
                )
                entry["captures"].append(
                    {
                        "run": run.label,
                        "capture": cap.index,
                        **{key: getattr(cap, key) for key in held},
                    }
                )
    for entry in found.values():
        entry["captures"].sort(key=lambda c: (c["run"], c["capture"]))
        entry["runs"] = sorted({c["run"] for c in entry["captures"]})
        entry["witnessed"] = entry["runs"] == labels
    return [found[key] for key in sorted(found)], rejected


def closure_boot(runs):
    """Boot-phase containers; witnessed only when every run held the container."""
    labels = sorted(run.label for run in runs)
    return phase_containers(
        runs, "boot", labels, ("family", "entry_function"), ("family",)
    )


def closure_run_phase(runs):
    """Run-phase containers; witnessed only when every run-mode run held it."""
    labels = sorted(run.label for run in runs if run.mode == "run")
    keys = ("entry_function", "caller")
    return phase_containers(runs, "run", labels, keys, keys)


def closure_document(verdict, pinned, descriptors_sha, inventory_sha, runs, diagnostic):
    boot, boot_rejected = closure_boot(runs)
    run_phase, run_phase_rejected = closure_run_phase(runs)
    return {
        "schema": CLOSURE_SCHEMA,
        "complete": verdict["passed"],
        "gates": {gate: verdict[gate] for gate in GATES},
        "corpus_sha256": pinned.corpus_sha256,
        "base_sources_sha256": pinned.base_sources_sha256,
        "descriptors_sha256": descriptors_sha,
        "inventory_sha256": inventory_sha,
        "runs": [run_binding(run) for run in runs],
        "diagnostic_runs": [run_binding(run) for run in diagnostic],
        "stages": closure_stages(runs),
        "boot": boot,
        "boot_rejected": boot_rejected,
        "run_phase": run_phase,
        "run_phase_rejected": run_phase_rejected,
    }


def load_inputs_unguarded(args):
    pinned = pin_inputs(args)
    enumerated, descriptors_sha = load_enumeration(args.descriptors)
    inventory, inventory_sha = load_inventory(args.inventory)
    if inventory["descriptors_sha256"] != descriptors_sha:
        fail("inventory", "closure is bound to a different descriptors file")
    if inventory["descriptor_count"] != len(enumerated):
        fail("inventory", "closure descriptor count differs from the descriptors")
    census = pinned.census["archives"]
    if inventory["archives"] != census:
        differing = sorted(
            name
            for name in census.keys() | inventory["archives"].keys()
            if census.get(name) != inventory["archives"].get(name)
        )
        fail("inventory", f"archives differ from the corpus FPK sources: {differing}")
    specs = [(parse_run_spec(text), False) for text in args.run]
    specs += [(parse_run_spec(text), True) for text in args.diagnostic_run]
    if not args.run:
        fail("runs", "at least one run is required")
    labels = [spec[0][0] for spec in specs]
    if len(set(labels)) != len(labels):
        fail("runs", "run folder base names must be unique across all runs")
    loaded = [(load_run(*spec), diagnostic) for spec, diagnostic in specs]
    if any(diagnostic and run.mode != "direct" for run, diagnostic in loaded):
        fail("runs", "a diagnostic run must be recorded in direct mode")
    if not any(run.mode == "direct" for run, diagnostic in loaded if not diagnostic):
        fail("runs", "at least one direct mode run is required")
    runs = sorted((r for r, d in loaded if not d), key=lambda r: r.label)
    diagnostic = sorted((r for r, d in loaded if d), key=lambda r: r.label)
    for run in runs:
        for view in run.passes:
            view.credited = view.words in enumerated
    return (
        pinned,
        enumerated,
        descriptors_sha,
        inventory,
        inventory_sha,
        runs,
        diagnostic,
    )


def load_inputs(args):
    try:
        return load_inputs_unguarded(args)
    except (InputError, OSError):
        raise
    except Exception as error:
        raise InputError(f"unusable input ({type(error).__name__})") from None


def build_report(args):
    pinned, enumerated, descriptors_sha, inventory, inventory_sha, runs, diagnostic = (
        load_inputs(args)
    )
    matcher = Matcher()
    direct = [run for run in runs if run.mode == "direct"]
    generated = locations_of(direct)
    positive = positive_gate(pinned, locations_of(direct, True), matcher)
    pairing = pairing_gate(pinned, direct, enumerated, matcher)
    negative = negative_gate(pinned, generated, direct, matcher)
    conflicts = fixture_conflicts(pinned, matcher)
    closure = closure_gate(inventory, pinned, enumerated, direct, runs)
    verdict = {
        "positive": positive["passed"],
        "pairing": pairing["passed"],
        "negative": negative["passed"],
        "closure": closure["passed"],
    }
    verdict["passed"] = all(verdict[g] for g in GATES)
    closure_doc = closure_document(
        verdict, pinned, descriptors_sha, inventory_sha, runs, diagnostic
    )
    report = {
        "schema": SCHEMA_VERSION,
        "verdict": verdict,
        "inputs": {
            "corpus_sha256": pinned.corpus_sha256,
            "fixtures_sha256": pinned.fixtures_sha256,
            "descriptors_sha256": descriptors_sha,
            "inventory_sha256": inventory_sha,
            "family": pinned.family,
            "runs": [run_summary(r) for r in runs],
            "diagnostic_runs": [run_summary(r) for r in diagnostic],
        },
        "pinned": {
            "positive_vs": len(pinned.positives["vs"]),
            "positive_ps": len(pinned.positives["ps"]),
            "negative_vs": len(pinned.negatives["vs"]),
            "negative_ps": len(pinned.negatives["ps"]),
            "reclassified_ps": len(pinned.reclassified),
            "capture_directories": pinned.capture_directories,
            "distinct_pairs": len(pinned.pairs),
        },
        "generated": {
            "distinct_vs": len(generated["vs"]),
            "distinct_ps": len(generated["ps"]),
        },
        "positive": positive,
        "pairing": pairing,
        "negative": negative,
        "fixture_conflicts": conflicts,
        "closure": closure,
        "diagnostic": diagnostic_report(
            pinned, positive, pairing, diagnostic, enumerated, matcher
        ),
    }
    return report, closure_doc


def shown(items, limit=SHOWN):
    text = ", ".join(items[:limit])
    return text + (f", ... ({len(items)} in all)" if len(items) > limit else "")


def where(entry):
    return f"{entry['run']} descriptor {entry['descriptor']} pass {entry['pass']}"


def bases_text(entry):
    return ", ".join(entry["bases"]) or "none"


def render_markdown(report):
    verdict = report["verdict"]
    lines = ["# Generated shader coverage", ""]
    lines.append(f"Verdict: {'passed' if verdict['passed'] else 'failed'}")
    lines.append("")
    for gate in GATES:
        lines.append(f"- {gate}: {'passed' if verdict[gate] else 'failed'}")
    inputs = report["inputs"]
    lines += ["", "## Inputs", ""]
    lines.append(f"- family: {inputs['family']}")
    lines.append(f"- corpus SHA-256: {inputs['corpus_sha256']}")
    for key in ("fixtures", "descriptors", "inventory"):
        lines.append(f"- {key} SHA-256: {inputs[key + '_sha256']}")
    for kind in ("runs", "diagnostic_runs"):
        for run in inputs[kind]:
            phases = run["captures_by_phase"]
            lines.append(
                f"- {kind[:-1].replace('_', ' ')} {run['run']}: "
                f"{run['descriptors']} descriptors, {run['passes']} passes, "
                f"{run['captures']} captures (boot {phases['boot']}, "
                f"generation {phases['generation']}, "
                f"background {phases['background']}"
                + (f", run {phases['run']})" if "run" in phases else ")")
            )
    pinned = report["pinned"]
    lines.append(
        f"- pinned: {pinned['positive_vs']} VS, {pinned['positive_ps']} PS, "
        f"{pinned['capture_directories']} capture directories, "
        f"{pinned['distinct_pairs']} distinct pairs, negative "
        f"{pinned['negative_vs']} VS and {pinned['negative_ps']} PS, "
        f"reclassified {pinned['reclassified_ps']} PS"
    )
    generated = report["generated"]
    lines.append(
        f"- generated: {generated['distinct_vs']} distinct VS, "
        f"{generated['distinct_ps']} distinct PS"
    )

    positive = report["positive"]
    lines += ["", "## Positive gate", ""]
    for stage in STAGES:
        block = positive[stage]
        line = f"- {stage}: {block['exact']} exact"
        if stage == "vs":
            line += (
                f", {block['equal_outside_vertex_fetch']} equal outside vertex fetch"
            )
        lines.append(f"{line}, {block['missing']} missing of {block['total']}")
    for stage in STAGES:
        for record in positive[stage]["targets"]:
            if record["kind"] == MISSING:
                dirs = shown(record["capture_directories"])
                lines.append(f"- missing {stage} {record['digest']} in {dirs}")
            elif record["kind"] == OUTSIDE_FETCH:
                found = record["outside_fetch_candidates"]
                lines.append(
                    f"- vs {record['digest']} equal outside vertex fetch to "
                    + shown([c["digest"] for c in found])
                )
    block = positive["reclassified_ps"]
    lines.append(
        f"- reclassified ps: {block['exact']} exact, {block['missing']} missing "
        f"of {block['total']}"
    )
    for record in block["targets"]:
        if record["kind"] == MISSING:
            dirs = shown(record["capture_directories"])
            lines.append(f"- missing reclassified ps {record['digest']} in {dirs}")
    for item in positive["generated_matching_multiple_targets"]:
        targets = [f"{t['target']} ({t['kind']})" for t in item["targets"]]
        lines.append(
            f"- generated vs {item['digest']} matches {len(targets)} targets: "
            + "; ".join(targets)
        )

    pairing = report["pairing"]
    lines += ["", "## Pairing gate", ""]
    lines.append(
        f"- {pairing['paired']} paired, {pairing['unpaired']} unpaired of "
        f"{pairing['distinct']}"
    )
    for pair in pairing["pairs"]:
        head = f"- pair vs {pair['vs']} ps {pair['ps']}"
        if pair["paired"]:
            for entry in pair["passes"]:
                lines.append(
                    f"{head} paired by {where(entry)} words {entry['words']} "
                    f"(vs {entry['vs']['kind']} via {entry['vs']['via']}, "
                    f"ps {entry['ps']['kind']} via {entry['ps']['via']}; "
                    f"{len(entry['sources'])} sources: {shown(entry['sources'], 3)}; "
                    f"bases {bases_text(entry)})"
                )
            continue
        lines.append(f"{head} unpaired in {shown(pair['capture_directories'], 2)}")
        for side in ("vs", "ps"):
            for entry in pair[f"{side}_alone"]:
                lines.append(
                    f"  - {side} alone: {where(entry)} words {entry['words']} "
                    f"({entry[side]['kind']})"
                )
            if not pair[f"{side}_alone"]:
                lines.append(f"  - {side} not generated in any pass")

    negative = report["negative"]
    lines += ["", "## Negative gate", ""]
    lines.append(f"- {len(negative['hits'])} hits")
    if not negative["inspected"]:
        lines.append("- no generated stage was inspected")
    for item in negative["uninspectable"]:
        lines.append(
            f"- uninspectable returned {item['stage']}: {where(item)} "
            f"words {item['words']}"
        )
    for hit in negative["hits"]:
        lines.append(
            f"- {hit['stage']} {hit['generated']} {hit['kind']} negative "
            f"{hit['negative']['digest']} ({hit['negative']['status']})"
        )
    lines += ["", "## Fixture conflicts", ""]
    lines.append(f"- {len(report['fixture_conflicts'])} conflicts")
    for item in report["fixture_conflicts"]:
        pair = item["pair"]
        lines.append(
            f"- pair vs {pair['vs']} ps {pair['ps']}: {item['stage']} "
            f"{item['kind']} negative {item['negative']['digest']} "
            f"({item['negative']['status']})"
        )

    closure = report["closure"]
    lines += ["", "## Closure gate", ""]
    for name, clause in closure["clauses"].items():
        lines.append(f"- {name}: {'passed' if clause['passed'] else 'failed'}")
    clauses = closure["clauses"]
    lines += ["", "### Failing detail", ""]
    clause = clauses["a_inventory_complete"]
    if not clause["passed"] and not clause["complete"]:
        lines.append("- enumerator closure is not complete")
    if not clause["census_held"]:
        lines.append("- enumerator did not hold the pinned archive census and totals")
    for key, count in clause["failing"].items():
        lines.append(f"- enumerator failing class {key}: {count}")
    for item in clauses["b_enumerated_run_once"]["problems"]:
        lines.append(f"- enumerated {item['words']} {item['problem']}")
    for item in clauses["c_no_unenumerated_descriptor"]["descriptors"]:
        lines.append(f"- unenumerated {item['words']} in {item['run']}")
    for item in clauses["d_passes_returned_clean"]["defective"]:
        lines.append(
            f"- pass {where(item)} words {item['words']}: " + "; ".join(item["defects"])
        )
    for item in clauses["e_totals_and_summaries"]["runs"]:
        lines.append(f"- run {item['run']}: {', '.join(item['issues'])}")
    for item in clauses.get("f_creates_held_by_corpus", {}).get("creates", []):
        lines.append(
            f"- {item['problem']}: run {item['run']} create {item['create']} "
            f"{item['stage']} container {item['container_sha256']}"
        )
    for item in clauses.get("g_no_rejected_compiles", {}).get("compiles", []):
        lines.append(
            f"- {item['problem']}: run {item['run']} {item['phase']} capture "
            f"{item['capture']} {item['stage']}: {item['reason']}"
        )

    diagnostic = report["diagnostic"]
    lines += ["", "## Diagnostic runs", ""]
    lines.append(
        f"- runs: {', '.join(diagnostic['runs']) or 'none'}; stages "
        f"{diagnostic['stages_closed']} closable, {diagnostic['stages_open']} "
        f"still open; pairs {diagnostic['pairs_closed']} closable, "
        f"{diagnostic['pairs_open']} still open"
    )
    for item in diagnostic["stages"]:
        for entry in item["reproduced_by"]:
            lines.append(
                f"- {item['stage']} {item['digest']} reproduced by "
                f"{where(entry)} words {entry['words']} ({entry['kind']}; "
                f"bases {bases_text(entry)})"
            )
    for item in diagnostic["pairs"]:
        head = f"- pair vs {item['vs']} ps {item['ps']}"
        for entry in item["paired_by"]:
            lines.append(
                f"{head} paired by {where(entry)} words {entry['words']} "
                f"(bases {bases_text(entry)})"
            )
        for side in ("vs", "ps"):
            for entry in item[f"{side}_alone"]:
                lines.append(
                    f"{head}: {side} alone in {where(entry)} words {entry['words']} "
                    f"(bases {bases_text(entry)})"
                )
    return "\n".join(lines) + "\n"


def write_outputs(out, report, closure):
    text = (json.dumps(report, sort_keys=True, indent=1) + "\n").encode("ascii")
    closure_text = (json.dumps(closure, sort_keys=True, indent=1) + "\n").encode(
        "ascii"
    )
    markdown = render_markdown(report).encode("ascii")
    out.mkdir(parents=True)
    (out / "coverage.json").write_bytes(text)
    (out / "closure.json").write_bytes(closure_text)
    (out / "coverage.md").write_bytes(markdown)


def parse_run_spec(text):
    label, separator, rest = text.partition("=")
    if separator and NAME.fullmatch(label):
        path = rest
    else:
        label, path = Path(text).name, text
    if not NAME.fullmatch(label):
        fail("runs", f"cannot derive a run label from {text!r}")
    return label, path


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--corpus", required=True)
    parser.add_argument("--fixtures", required=True)
    parser.add_argument("--stage-root", required=True)
    parser.add_argument("--descriptors", required=True)
    parser.add_argument("--inventory", required=True)
    parser.add_argument(
        "--run",
        action="append",
        required=True,
        help="harness output folder, optionally LABEL=PATH; the label defaults "
        "to the folder base name",
    )
    parser.add_argument("--diagnostic-run", action="append", default=[])
    parser.add_argument("--out", required=True, help="must not exist")
    return parser.parse_args(argv)


def run(args):
    out = Path(args.out)
    if os.path.lexists(out):
        print(f"error: output exists: {out.name}", file=sys.stderr)
        return 2
    report, closure = build_report(args)
    write_outputs(out, report, closure)
    print(
        json.dumps(
            {
                "passed": report["verdict"]["passed"],
                "verdict": {g: report["verdict"][g] for g in GATES},
            },
            sort_keys=True,
        )
    )
    return 0 if report["verdict"]["passed"] else 1


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        return run(args)
    except (InputError, OSError, RecursionError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
