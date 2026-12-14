"""Assemble the native shader pack from the pinned corpus and the translator.

Every corpus stage is translated by the pinned container adapter, compiled to
DXIL (and, with --output-format dual, to validated SPIR-V) for the variants its
partners need, and written content-addressed under a candidate runtime tree. native-shader-families.json names each family's pairs by
the original word digests; a pair endpoint resolves only through an exact
coverage row of the corpus, or through a --vertex-proofs entry: the native vertex
proof check (tests/gpu/native_vertex_proof_test.cpp) proves which original corpus
vertex stage the guest patched into a catalog's words, and an entry counts only for
this corpus, this pair and a vertex stage this assembly has. Every corpus vertex
stage, translated or not, is written with its words and reconstruction metadata to
vertex-stages.json beside report.json, from the containers the assembly verified;
the proof check authenticates that file against the corpus. Every byte,
requirement and artifact comes from the corpus and the translator.

Publication gates: every corpus stage is translated or carries a disposition,
every family-listed pair is proven and its stages have their artifacts, family
lists respect the loader's bounds, and the --closure input agrees with the
generated sources of this corpus. The closure is the harness checker's
generated-closure.v3 document. Every generated source of the corpus needs its
--generated-run (LABEL=PATH), recorded in direct or run mode; the checker's
validating loader reads each run, and its manifest and summary digests must be
the corpus record's, the closure's and the files'. The closure must be complete
with four boolean gate verdicts that agree, carry the digest of the corpus's
non-generated sources, list exactly those runs, and carry the SHA-256 of the
--descriptors and --inventory files the checker read. It must name every
generation-phase generated container of the corpus as a stage and no container
the corpus lacks; each witness (run, descriptor words, pass, capture) is
re-derived from the run and must be a pass that returned that container for
that stage. Boot-phase generated containers must match the boot list in both
directions, with witnessed recomputed as present in every run. Run-phase
generated containers (compiles a run mode run recorded after the direct mode
takeover point) must match the run-phase list the same way, witnessed as
present in every run-mode run. The stages, boot and run-phase entries derived
from the runs must equal the closure's (witnesses included) and the generated
containers of the corpus by phase, every generated occurrence must carry the
provenance of its run's capture, and a corpus stage of the same kind must
reference each such container. Every shipped source the corpus records must be
supplied and hash to its record, since the closure binds only that source set;
coverage rows and stage metadata stay trusted input. Each generated container
is also verified against its corpus digest, like a shipped source.
The harness checker
proves completeness over the enumerated descriptors; this assembly does not.
Coverage rows of harvested comparisons are report evidence only. Draw-time admission is not
mirrored here: run the native pack admission check (tests/gpu/
native_pack_admission_test.cpp) on the candidate before publishing.

report.json and the candidate tree are always written; the exit status is
nonzero unless every assembler gate passes. The assembly never writes the
publishable pack.toml: the native pack admission check writes
admission.result.toml into the candidate, and --promote <candidate> publishes
pack.toml and receipt.json only when that result names the candidate's current
pack digest and identity.
"""

import argparse
import functools
import hashlib
import importlib.util
import json
import re
import shutil
import subprocess
import sys
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
CLOSURE_SCHEMA = "generated-closure.v3"
PROOF_SCHEMA = "vertex-proofs.v1"
PROOF_STATUSES = ("proven", "ambiguous", "unresolved", "missing_input")
RESULT_NAME = "admission.result.toml"
SCHEMA_VERSION = 1
CONTROL_ABI_VERSION = 1
METADATA_SCHEMA_VERSION = 1
FORMAT_SETS = {"dxil": ("dxil",), "dual": ("dxil", "spirv")}
OBJECT_EXTENSIONS = {"dxil": "dxil", "spirv": "spv"}
MAX_VARIANTS = 64
MAX_JOBS = 8
MAX_FETCH_SITES = 16
MAX_EXPORT_SITES = 32
TEXTURE_SLOTS = 32
VERTEX_TEXTURE_SLOT = 16
FAMILY_NAMES = ("gfx", "label", "leader", "menu", "mesh", "movie", "panel", "scene")
CLOSED_FAMILIES = tuple(name for name in FAMILY_NAMES if name != "scene")
LIST_BOUND = 4096
OBJECT_BOUND = 4 * 1024 * 1024
MANIFEST_BOUND = 1024 * 1024
CAUSES = (
    "stage_absent",
    "pair_unproven",
    "translation",
    "variants",
    "family",
    "closure",
)
WRAPPER_POLICY = {
    "movie": ("screen_space",),
    "scene": ("normal", "user_clip"),
}
GAPS = (
    {
        "name": "WMV decoder bank",
        "reason_contains": "export register 32",
        "source_contains": "image:",
    },
    {
        "name": "Mode 2 skin pair PS",
        "word_sha256_prefix": "4c914e0b",
    },
)
WRAPPERS = {
    "normal": (False, False),
    "screen_space": (True, False),
    "user_clip": (False, True),
}
ID_PATTERN = re.compile(r"[0-9a-f]{64}")
KIND_NAMES = {"alu": 1, "vfetch": 2, "tfetch": 3, "ambiguous": 4, "cf": 5}


def load_module(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


EXTRACT = load_module("extract_native_shaders", "extract-native-shaders.py")
BUILD = load_module("build_native_shaders", "build-native-shaders.py")


@functools.cache
def checker_module():
    return load_module(
        "check_generated_shader_coverage", "check-generated-shader-coverage.py"
    )


class Failed(Exception):
    """A tool or check failed with a concrete reason."""

    def __init__(self, reason, detail=""):
        super().__init__(reason)
        self.reason = reason
        self.detail = detail


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def canonical_json(value):
    return json.dumps(value, indent=1, sort_keys=True) + "\n"


def toml_value(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, str):
        value.encode("ascii")
        return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'
    if isinstance(value, list):
        return "[" + ", ".join(toml_value(item) for item in value) + "]"
    if isinstance(value, dict):
        body = ", ".join(f"{key} = {toml_value(item)}" for key, item in value.items())
        return "{ " + body + " }" if body else "{}"
    raise TypeError(f"unsupported TOML value: {value!r}")


def toml_lines(mapping):
    return [f"{key} = {toml_value(value)}" for key, value in mapping.items()]


def render_stage_toml(doc):
    lines = toml_lines(doc["identity"])
    lines += ["", "[requirements]"] + toml_lines(doc["requirements"])
    if "reconstruction" in doc:
        reconstruction = dict(doc["reconstruction"])
        definitions = reconstruction.pop("definitions")
        lines += ["", "[reconstruction]"] + toml_lines(reconstruction)
        lines += ["", "[reconstruction.definitions]"] + toml_lines(definitions)
    for variant in doc["variants"]:
        lines += ["", "[[variants]]"] + toml_lines(variant)
    return "\n".join(lines) + "\n"


def render_family_toml(name, contract, stage_ids, pairs):
    doc = {
        "schema_version": 1,
        "family": name,
        "contract": contract,
        "stages": stage_ids,
    }
    lines = toml_lines(doc)
    for vertex, pixel in pairs:
        lines += ["", "[[pairs]]", f"vertex = {toml_value(vertex)}"]
        lines.append(f"pixel = {toml_value(pixel)}")
    return "\n".join(lines) + "\n"


def render_pack_toml(corpus_sha256, stage_ids, family_names, adapter_sha256, compiler):
    root = {
        "schema_version": 1,
        "control_abi_version": CONTROL_ABI_VERSION,
        "metadata_schema_version": METADATA_SCHEMA_VERSION,
        "corpus_sha256": corpus_sha256,
        "stages": stage_ids,
        "families": family_names,
    }
    lines = toml_lines(root)
    lines += ["", "[toolchain]"]
    lines += toml_lines({"adapter_sha256": adapter_sha256, "compiler": compiler})
    return "\n".join(lines) + "\n"


def pack_digest(pack_toml_text, stage_files, family_files):
    """The loader's pack identity: SHA-256 over the manifest files' digests.

    `stage_files` and `family_files` are (relative path, text) in index order.
    """
    manifest = f"pack.toml {sha256_bytes(pack_toml_text.encode('ascii'))}\n"
    for path, text in list(stage_files) + list(family_files):
        manifest += f"{path} {sha256_bytes(text.encode('ascii'))}\n"
    return sha256_bytes(manifest.encode("ascii"))


def texture_entries(metadata):
    return [
        {"slot": item["slot"], "dimension": item["dimension"]}
        for item in metadata["textures"]
    ]


def build_requirements(metadata):
    stage = metadata["stage"]
    textures = texture_entries(metadata)
    requirements = {
        "uses_loops": metadata["uses_loops"],
        "textures": textures,
        "zero_descriptor_bias_slots": metadata["register_lod"][
            "zero_descriptor_bias_slots"
        ],
    }
    if stage == "ps":
        bits = metadata["register_lod"]["effective_ps_c0_x_bits"]
        if bits is not None:
            requirements["effective_ps_c0_x_bits"] = bits
        outputs = metadata["outputs"]
        requirements.update(
            inputs=metadata["inputs"],
            color_targets=outputs["color_targets"],
            depth=outputs["depth"],
            alpha_test_applicable=outputs["alpha_test_applicable"],
            supported_alpha_functions=outputs["supported_alpha_functions"],
        )
        return requirements
    requirements.update(
        vertex_texture_fetch=metadata["vertex_texture_fetch"],
        fetch_destination_registers=metadata["fetch_destination_registers"],
        fetch_sites=[
            {
                "slot": site["slot"],
                "destination_register": site["destination_register"],
                "mini_fetch": bool(site["mini_fetch"]),
                "predicated": bool(site["predicated"]),
                "predicate_condition": bool(site["predicate_condition"]),
            }
            for site in metadata["fetch_sites"]
        ],
        export_sites=[
            {
                "slot": site["slot"],
                "original_destination": site["original_destination"],
            }
            for site in metadata["export_sites"]
        ],
    )
    return requirements


def ascending_unique(values, limit, where):
    for index, value in enumerate(values):
        if not 0 <= value < limit or (index and value <= values[index - 1]):
            raise Failed(f"{where}: expected ascending unique values below {limit}")


def check_requirements(requirements, stage):
    """The checks parseRequirements in native_gameplay_shaders.cpp makes."""
    slots = [item["slot"] for item in requirements["textures"]]
    ascending_unique(slots, TEXTURE_SLOTS, "texture slots")
    if any(
        item["dimension"] not in ("1d", "2d", "3d", "cube")
        for item in requirements["textures"]
    ):
        raise Failed("texture dimension is not 1d, 2d, 3d or cube")
    ascending_unique(
        requirements["zero_descriptor_bias_slots"], TEXTURE_SLOTS, "zero bias slots"
    )
    if not set(requirements["zero_descriptor_bias_slots"]) <= set(slots):
        raise Failed("a zero-bias slot is not a texture slot")
    if stage == "ps":
        bits = requirements.get("effective_ps_c0_x_bits")
        if bits is not None and bits != 0x3FC00000:
            raise Failed("effective_ps_c0_x_bits must be 1069547520")
        ascending_unique(requirements["inputs"], 16, "inputs")
        ascending_unique(requirements["color_targets"], 4, "color targets")
        ascending_unique(
            requirements["supported_alpha_functions"], 8, "alpha functions"
        )
        if any(
            item not in (4, 6) for item in requirements["supported_alpha_functions"]
        ):
            raise Failed("supported_alpha_functions admits only 4 and 6")
        return
    ascending_unique(requirements["fetch_destination_registers"], 64, "fetch registers")
    sites = requirements["fetch_sites"]
    if len({site["slot"] for site in sites}) != len(sites):
        raise Failed("a fetch slot is listed twice")
    if any(
        site["destination_register"] not in requirements["fetch_destination_registers"]
        for site in sites
    ):
        raise Failed("a fetch destination is not in fetch_destination_registers")
    if len(sites) > MAX_FETCH_SITES:
        raise Failed(f"fetch_sites exceeds {MAX_FETCH_SITES}")
    exports = requirements["export_sites"]
    if len(exports) > MAX_EXPORT_SITES:
        raise Failed(f"export_sites exceeds {MAX_EXPORT_SITES}")
    if any(site["original_destination"] > 15 for site in exports):
        raise Failed("an export destination exceeds the interpolators")


def kind_codes(decoded):
    kinds = decoded["kinds"]
    return [
        KIND_NAMES[kinds.get(slot, "")] if slot in kinds else 0
        for slot in range(len(decoded["words"]) // 3)
    ]


def build_reconstruction(record):
    """The vertex reconstruction the loader's preparer takes, from the container."""
    meta = record["metadata"]
    definitions = record["definitions"]
    if definitions is None:
        table = {
            "present": False,
            "header": [0, 0, 0, 0],
            "trailing_words": [],
            "floats": [],
            "int4": [],
        }
    else:
        table = {
            "present": True,
            "header": definitions["header"][:4],
            "trailing_words": definitions["trailing_words"],
            "floats": [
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
        }
    reconstruction = {
        "header": meta["header"],
        "field_words": meta["field18_words"],
        "fetch_records": [item["word"] for item in meta["vertex_elements"]],
        "interpolators": [item["word"] for item in meta["interpolators"]],
        "linkage_lists": [item["words"] for item in meta["linkage_lists"]],
        "definitions": table,
    }
    return reconstruction


def check_adapter_agrees(reconstruction, metadata):
    """The adapter and the extractor read the same container the same way."""
    literals = metadata["literals"]
    table = reconstruction["definitions"]
    agrees = (
        metadata["stage_header"] == reconstruction["header"]
        and [item["word"] for item in metadata["interpolators"]]
        == reconstruction["interpolators"]
        and [item["word"] for item in metadata["vertex_elements"]]
        == reconstruction["fetch_records"]
        and metadata["linkage_lists"] == reconstruction["linkage_lists"]
        and (literals is not None) == table["present"]
    )
    if agrees and literals is not None:
        agrees = (
            literals["header"][:4] == table["header"]
            and literals["trailing_words"] == table["trailing_words"]
            and [(i["register"], i["values"]) for i in literals["float"]]
            == [(i["register"], i["values"]) for i in table["floats"]]
            and [
                (i["register"], i["values"], i["extra_word"]) for i in literals["int4"]
            ]
            == [(i["register"], i["values"], i["extra_word"]) for i in table["int4"]]
        )
    if not agrees:
        raise Failed("adapter metadata disagrees with the container")


def check_reconstruction(reconstruction, code, kinds):
    """The checks PrepareCorpusVertexStage makes on a vertex manifest."""
    slots = len(code) // 12
    header = reconstruction["header"]
    count = (header[5] >> 5) & 31
    interpolators = reconstruction["interpolators"]
    lists = reconstruction["linkage_lists"]
    if not code or len(code) % 12 or len(code) > 64 * 1024:
        raise Failed("corpus_stage_code_extent")
    if not (
        header[1] == len(code) and len(interpolators) == count == len(lists)
    ) or not (
        len(reconstruction["fetch_records"]) == header[7] <= 32
        and len(reconstruction["field_words"]) == header[6] <= 4096
    ):
        raise Failed("corpus_stage_header")
    claimed = {}
    for record in reconstruction["fetch_records"]:
        slot = record & 0xFFF
        if slot >= slots or slot in claimed:
            raise Failed("corpus_stage_fetch_slot")
        if kinds[slot] != 2:
            raise Failed("corpus_stage_fetch_site_kind")
        claimed[slot] = 1
    words = [int.from_bytes(code[i : i + 4], "big") for i in range(0, len(code), 4)]
    flat = {}
    for index, word in enumerate(interpolators):
        first, items = (word >> 16) & 0xFFF, lists[index]
        if not items or len(items) > 4096:
            raise Failed("corpus_stage_linkage_lists")
        for offset, value in enumerate(items):
            last = offset + 1 == len(items)
            if bool(value & 0x1000) != last or (value & 0xFFF) >= slots:
                raise Failed("corpus_stage_linkage_lists")
            if flat.setdefault(first + offset, value) != value:
                raise Failed("corpus_stage_linkage_lists")
            slot = value & 0xFFF
            if claimed.get(slot) == 1:
                raise Failed("corpus_stage_patch_sites_overlap")
            if kinds[slot] != 1 or not (words[slot * 3] >> 15) & 1:
                raise Failed("corpus_stage_linkage_site_kind")
            claimed.setdefault(slot, 2)


def reject_reserved_sample_control(context):
    """SQ_CONTEXT_MISC bits 2..3 select every input (0), none (1) or the sample
    pattern of SQ_INTERPOLATOR_CNTL bits 16..31 per input (2, a clear bit means
    centroid) for a multisampled draw; 3 is reserved.
    """
    if ((context >> 2) & 3) == 3:
        raise Failed("interpolator_sample_control_reserved")


def union_table(*textures):
    """The pair-scoped descriptor table: sorted union, rank as descriptor index."""
    dimensions = {}
    for entries in textures:
        for item in entries:
            if item["dimension"] == "3d":
                continue
            if (
                dimensions.setdefault(item["slot"], item["dimension"])
                != item["dimension"]
            ):
                raise Failed(f"conflicting texture dimensions for slot {item['slot']}")
    return tuple(
        (slot, index, dimensions[slot]) for index, slot in enumerate(sorted(dimensions))
    )


def table_entries(table):
    return [
        {"slot": slot, "descriptor_index": index, "dimension": dimension}
        for slot, index, dimension in table
    ]


class Plan:
    """The stages of a run, the family membership and the variants required."""

    def __init__(self, stages, families):
        self.stages = stages  # id -> {"kind", "requirements", "header"}
        self.families = families  # name -> {"stages", "pairs", "scene"}
        self.closed_pairs = {
            frozenset(pair)
            for family in families.values()
            if not family["scene"]
            for pair in family["pairs"]
        }

    def family_partners(self, stage_id, names):
        """Partners of a stage in the named families, as listed or scene."""
        kind = self.stages[stage_id]["kind"]
        result = set()
        for name in names:
            family = self.families[name]
            if family["scene"]:
                if stage_id in family["stages"]:
                    result.update(
                        other
                        for other in family["stages"]
                        if self.stages[other]["kind"] != kind
                    )
                continue
            for vertex, pixel in family["pairs"]:
                if kind == "vs" and vertex == stage_id:
                    result.add(pixel)
                if kind == "ps" and pixel == stage_id:
                    result.add(vertex)
        return sorted(result)

    def tables(self, stage_id, partners, own=True):
        """The descriptor tables a stage is drawn under, one per partner union.

        A vertex stage also has its own table, for a draw with no pixel stage.
        A conflicting union rules out a pair no closed family lists; a listed
        pair with a conflict is a failure.
        """
        stage = self.stages[stage_id]
        textures = stage["requirements"]["textures"]
        tables = set()
        for other in partners:
            try:
                tables.add(
                    union_table(
                        textures, self.stages[other]["requirements"]["textures"]
                    )
                )
            except Failed as error:
                if frozenset((stage_id, other)) in self.closed_pairs:
                    raise Failed("variant_texture_conflict", error.reason) from error
        if (stage["kind"] == "vs" and own) or not partners:
            tables.add(union_table(textures))
        if not tables:
            raise Failed(
                "variant_texture_conflict", "no partner has a consistent table"
            )
        return sorted(tables)

    def centroid_sets(self, stage_id, listed):
        """Centroid sets a pixel stage is compiled for.

        The runtime picks the signature from the live context word, so every
        stage carries the sample-control classes 0 (all declared inputs below
        16), 1 (none) and 2 (its own interpolator pattern). Control 3 is
        reserved: a listed pair with it is a failure, a scene combination adds
        nothing.
        """
        stage = self.stages[stage_id]
        header, inputs = stage["header"], stage["requirements"]["inputs"]
        sets = {
            (),
            tuple(item for item in inputs if item < 16),
            tuple(
                item
                for item in inputs
                if item < 16 and not (header[6] >> (16 + item)) & 1
            ),
        }
        for other in listed:
            reject_reserved_sample_control(header[3] | self.stages[other]["header"][3])
        return sorted(sets)

    def vertex_pairs(self, stage_id):
        """The (table, wrapper name) pairs of a vertex stage.

        A closed family with its own wrapper policy draws only its listed
        pairs, always with a pixel stage, so its wrappers apply to those
        tables alone. Every other family keeps the tables of all its partners
        and the stage's own table.
        """
        members = [
            name
            for name, family in self.families.items()
            if stage_id in family["stages"]
        ]
        split = [
            name
            for name in members
            if name in WRAPPER_POLICY and not self.families[name]["scene"]
        ]
        pairs = set()
        for name in split:
            partners = self.family_partners(stage_id, [name])
            for table in self.tables(stage_id, partners, own=not partners):
                pairs.update((table, wrapper) for wrapper in WRAPPER_POLICY[name])
        rest = [name for name in self.families if name not in split]
        if len(split) < len(members) or not split:
            wrappers = {
                wrapper
                for name in members
                if name not in split
                for wrapper in WRAPPER_POLICY.get(name, ("normal",))
            } or {"normal"}
            partners = self.family_partners(stage_id, rest)
            for table in self.tables(stage_id, partners):
                pairs.update((table, wrapper) for wrapper in wrappers)
        return sorted(pairs)

    def variants(self, stage_id):
        """Variant specs of a stage, deterministic; the cap is a named failure."""
        stage = self.stages[stage_id]
        if stage["kind"] == "ps":
            listed = self.family_partners(
                stage_id, [n for n, f in self.families.items() if not f["scene"]]
            )
            scene = self.family_partners(
                stage_id, [n for n, f in self.families.items() if f["scene"]]
            )
            tables = self.tables(stage_id, sorted(set(listed) | set(scene)))
            sets = self.centroid_sets(stage_id, listed)
            specs = [
                {"table": table, "centroid": centroid}
                for table in tables
                for centroid in sets
            ]
        else:
            specs = []
            for table, name in self.vertex_pairs(stage_id):
                screen, clip = WRAPPERS[name]
                specs.append({"table": table, "screen": screen, "clip": clip})
        if len(specs) > MAX_VARIANTS:
            raise Failed(
                "variant_cap_exceeded",
                f"{len(specs)} variants required, at most {MAX_VARIANTS}",
            )
        return specs


def unique_json(text):
    """Parse JSON, refusing an object that repeats a key."""

    def build(pairs):
        keys = [key for key, _ in pairs]
        if len(set(keys)) != len(keys):
            raise ValueError("duplicate JSON key")
        return dict(pairs)

    try:
        return json.loads(text, object_pairs_hook=build)
    except RecursionError:
        raise ValueError("JSON is nested too deeply") from None


def well_formed_bindings(items):
    """A list of run bindings: a label with its manifest and summary digests."""
    return isinstance(items, list) and all(
        isinstance(item, dict)
        and isinstance(item.get("label"), str)
        and item["label"]
        and all(
            isinstance(item.get(key), str) and ID_PATTERN.fullmatch(item[key])
            for key in ("manifest_sha256", "summary_sha256")
        )
        for item in items
    )


def load_corpus(path):
    data = Path(path).read_bytes()
    doc = unique_json(data.decode("ascii"))
    if doc.get("schema_version") != EXTRACT.SCHEMA_VERSION:
        raise ValueError("unsupported corpus schema")
    return doc, sha256_bytes(data)


def load_json(path, schema):
    doc = unique_json(Path(path).read_text(encoding="ascii"))
    if doc.get("schema_version") != 1:
        raise ValueError(f"unsupported {schema} schema")
    return doc


def validate_families(doc):
    seen = set()
    for family in doc["families"]:
        name = family["name"]
        if name in seen or name not in FAMILY_NAMES:
            raise ValueError(f"unknown or repeated family: {name}")
        seen.add(name)
        if not re.fullmatch(r"[a-z]+\.corpus\.v1", family["contract"]):
            raise ValueError(f"invalid contract for {name}")
        scene = family.get("membership") == "corpus"
        if scene == bool(family.get("pairs")):
            raise ValueError(f"{name}: corpus membership and pairs are exclusive")
        for pair in family.get("pairs", []):
            if not all(ID_PATTERN.fullmatch(pair[key]) for key in ("vertex", "pixel")):
                raise ValueError(f"{name}: a pair holds a malformed digest")
            if not all(
                re.fullmatch(r"[A-Za-z0-9._-]+", pair.get(key, ""))
                for key in ("catalog", "entry")
            ):
                raise ValueError(f"{name}: a pair needs its catalog family and entry")
    if seen != set(FAMILY_NAMES):
        raise ValueError("families file must describe every family")


def load_dispositions(path, corpus_ids):
    if path is None:
        return {}
    doc = load_json(path, "dispositions")
    result = {}
    for item in doc["exclusions"]:
        stage = item["stage"]
        if stage not in corpus_ids or stage in result:
            raise ValueError(f"disposition names an unknown or repeated stage: {stage}")
        if not item.get("reason") or not item.get("proof"):
            raise ValueError(f"disposition for {stage} needs a reason and a proof")
        result[stage] = item
    return result


def load_closure(path):
    """The generated-stage closure document, validated by the assembly."""
    if path is None:
        return None
    doc = unique_json(Path(path).read_text(encoding="ascii"))
    if not isinstance(doc, dict):
        raise ValueError("closure input is not an object")
    return doc


class VertexProofs:
    """Proof entries by (catalog, entry), bound to one corpus and the vertex stages
    the proof check examined."""

    def __init__(self, doc, corpus_sha):
        if doc.get("schema") != PROOF_SCHEMA:
            raise ValueError(f"vertex proofs: schema is not {PROOF_SCHEMA}")
        if doc.get("corpus_sha256") != corpus_sha:
            raise ValueError("vertex proofs: they were made for another corpus")
        examined = doc.get("vertex_stages")
        if not isinstance(examined, list) or not all(
            isinstance(i, str) and ID_PATTERN.fullmatch(i) for i in examined
        ):
            raise ValueError("vertex proofs: vertex_stages is not a list of stage ids")
        self.examined = set(examined)
        self.unexamined = set()
        self.entries = {}
        for record in doc.get("proofs", []):
            try:
                key = (record["catalog"], record["entry"])
                status = record["status"]
                if (
                    status not in PROOF_STATUSES
                    or not ID_PATTERN.fullmatch(record["catalog_vertex_sha256"])
                    or not ID_PATTERN.fullmatch(record["catalog_pixel_sha256"])
                    or (
                        status == "proven"
                        and (
                            not ID_PATTERN.fullmatch(record["stage"])
                            or "reason" in record
                            or "unconfirmed_stage" in record
                        )
                    )
                    or (
                        status != "proven"
                        and (not record["reason"] or "stage" in record)
                    )
                ):
                    raise ValueError("invalid entry")
            except (KeyError, TypeError, ValueError):
                raise ValueError("vertex proofs: a proof entry is malformed") from None
            if key in self.entries:
                raise ValueError(f"vertex proofs: repeated entry {key[0]}/{key[1]}")
            self.entries[key] = record


def load_vertex_proofs(path, corpus_sha):
    if path is None:
        return None
    return VertexProofs(
        tomllib.loads(Path(path).read_text(encoding="ascii")), corpus_sha
    )


class Sources:
    """Corpus sources, each verified against its recorded digest on first use."""

    def __init__(self, corpus, args):
        self.records = {item["id"]: item for item in corpus["sources"]}
        self.paths = {}
        self.folders = {}
        self.loaded = {}
        self.refused = {}
        for text in args.generated_run or []:
            label, path = checker_module().parse_run_spec(text)
            if label in self.folders:
                raise ValueError(f"duplicate generated run label: {label}")
            self.folders[label] = Path(path)
        for path in (
            sorted(Path(args.fxobj_dir).glob("*.fxobj")) if args.fxobj_dir else ()
        ):
            self.paths[f"fxobj:{path.name}"] = path
        if args.image:
            self.paths[f"image:{Path(args.image).name}"] = Path(args.image)
        for name in args.fpk:
            self.paths[f"fpk:{Path(name).name}"] = Path(name)
        self.data = {}

    def read(self, source_id):
        if source_id not in self.data:
            path = self.paths.get(source_id)
            if path is None:
                raise Failed("source_unavailable", source_id)
            data = Path(path).read_bytes()
            if sha256_bytes(data) != self.records[source_id]["sha256"]:
                raise Failed("source_digest_mismatch", source_id)
            self.data[source_id] = data
        return self.data[source_id]

    def digest(self, source_id):
        """SHA-256 of a supplied source file, streamed so archives stay on disk."""
        return EXTRACT.file_sha256(self.paths[source_id])

    def is_generated(self, source_id):
        return self.records.get(source_id, {}).get("kind") == "generated"

    def generated_records(self):
        return {
            source_id: item
            for source_id, item in self.records.items()
            if item.get("kind") == "generated"
        }

    def run(self, source):
        """The harness run behind a generated corpus source.

        The checker's validating loader reads it, and its manifest and summary
        digests must be the ones the corpus recorded.
        """
        if source in self.refused:
            raise self.refused[source]
        if source not in self.loaded:
            try:
                self.loaded[source] = self.load_run(source)
            except Failed as error:
                self.refused[source] = error
                raise
        return self.loaded[source]

    def load_run(self, source):
        checker = checker_module()
        record = self.generated_records().get(source)
        label = source.removeprefix("generated:")
        folder = self.folders.get(label)
        if record is None or folder is None or record.get("name") != label:
            raise Failed("source_unavailable", source)
        try:
            run = checker.load_run(label, folder)
        except checker.InputError as error:
            raise Failed("generated_run_invalid", str(error)) from error
        except OSError as error:
            raise Failed("source_unavailable", source) from error
        except Exception as error:
            raise Failed("generated_run_invalid", type(error).__name__) from error
        for key in ("manifest_sha256", "summary_sha256"):
            if getattr(run, key) != record.get(key):
                raise Failed("source_digest_mismatch", f"{source} {key}")
        return run

    def read_generated(self, where, digest):
        """A generated container, named by its occurrence and verified by digest."""
        source = where["source"]
        run = self.run(source)
        index = where.get("capture_index")
        phase, stage = where.get("phase"), where.get("stage")
        valid = (
            isinstance(index, int)
            and not isinstance(index, bool)
            and phase in ("boot", "generation", "run")
            and stage in ("vs", "ps")
        )
        cap = run.captures.get(index) if valid else None
        if cap is None:
            raise Failed("generated_occurrence_invalid", source)
        if (
            (cap.phase, cap.stage) != (phase, stage)
            or cap.rejected is not None
            or cap.container_sha256 != digest
        ):
            raise Failed("generated_capture_mismatch", f"{source}#{index}")
        checker = checker_module()
        name = f"{index:04}-{phase}-{stage}.container.bin"
        try:
            root = checker.resolved_folder(
                self.folders[source.removeprefix("generated:")], source
            )
            path = checker.contained_file(root, ["capture", name], source)
            blob = checker.read_file(path, source, checker.MAX_BINARY_BYTES)
        except (checker.InputError, OSError) as error:
            raise Failed("source_unavailable", f"{source}#{index}") from error
        if sha256_bytes(blob) != digest:
            raise Failed("container_digest_mismatch", f"{source}#{index}")
        return blob


def container_bytes(containers, stage, sources):
    """The representative container of a stage, verified against the corpus.

    Shipped occurrences come first, so a container found there needs no
    generated run folder.
    """
    digest = stage["container_sha256"][0]
    container = containers[digest]
    where = sorted(
        container["occurrences"],
        key=lambda o: (
            sources.is_generated(o["source"]),
            o["source"],
            o.get("source_offset", o.get("capture_index", 0)),
        ),
    )[0]
    if sources.is_generated(where["source"]):
        return sources.read_generated(where, digest)
    data = sources.read(where["source"])
    start = where["source_offset"]
    blob = data[start : start + container["length"]]
    if sha256_bytes(blob) != digest:
        raise Failed("container_digest_mismatch", f"{where['source']}+{start}")
    return blob


def run_tool(arguments, log):
    result = subprocess.run(arguments, capture_output=True, text=True)
    text = (result.stdout or "") + (result.stderr or "")
    Path(log).write_text(text, encoding="utf-8", errors="replace")
    if result.returncode:
        lines = [line.strip() for line in text.splitlines() if line.strip()]
        raise Failed(
            lines[-1] if lines else f"exit status {result.returncode}", text[:400]
        )


def check_artifact(artifact):
    """A compiled artifact the loader can read: present, not empty, within its bound."""
    if not artifact.is_file():
        raise Failed("artifact_missing", "the compiler exited without an artifact")
    size = artifact.stat().st_size
    if not 0 < size <= OBJECT_BOUND:
        raise Failed(
            "artifact_empty" if not size else "artifact_oversized",
            f"{size} bytes; the loader reads 1..{OBJECT_BOUND}",
        )


class Toolchain:
    """The pinned adapter, header and DXC the real run uses."""

    def __init__(
        self,
        adapter,
        dxc_dir,
        header,
        spirv_val=None,
        spirv_val_sha256=None,
        allow_unvalidated=False,
    ):
        self.adapter, self.header = Path(adapter), Path(header)
        dxc_dir = Path(dxc_dir)
        self.files = {
            "adapter": self.adapter,
            "dxc": dxc_dir / "dxc.exe",
            "dxcompiler": dxc_dir / "dxcompiler.dll",
            "dxil": dxc_dir / "dxil.dll",
        }
        if spirv_val is not None:
            self.files["spirv_val"] = Path(spirv_val)
        recipe = {
            "tools": {
                name: {"file": str(path), "sha256": EXTRACT.file_sha256(path)}
                for name, path in self.files.items()
            }
        }
        self.tools = BUILD.pinned_tools(Path("."), recipe)
        self.digests = {name: item["sha256"] for name, item in recipe["tools"].items()}
        self.digests["header"] = EXTRACT.file_sha256(self.header)
        self.validator = None
        if spirv_val is not None:
            self.validator = self.identify_validator(
                spirv_val_sha256, allow_unvalidated
            )

    def identify_validator(self, expected, allow_unvalidated):
        """The validator's digest and reported version, and whether a digest the
        caller named in advance pinned it; a validator nobody named is refused
        unless the caller asks for an unvalidated pack."""
        digest = self.digests["spirv_val"]
        if expected is not None:
            expected = expected.strip().lower()
            if not ID_PATTERN.fullmatch(expected):
                raise ValueError("the expected spirv-val digest is not 64 hex digits")
        if (expected is None) == (not allow_unvalidated):
            raise ValueError(
                "spirv-val needs exactly one of an expected digest or the "
                "unvalidated override"
            )
        if expected is not None and expected != digest:
            raise ValueError(f"spirv-val digest {digest} is not the expected digest")
        try:
            result = subprocess.run(
                [str(self.tools["spirv_val"]), "--version"],
                capture_output=True,
                text=True,
                timeout=60,
            )
            lines = ((result.stdout or "") + (result.stderr or "")).splitlines()
            version = lines[0].strip() if result.returncode == 0 and lines else ""
        except (OSError, subprocess.SubprocessError):
            version = ""
        return {
            "sha256": digest,
            "version": version or "unavailable",
            "pinned_by_expected_digest": expected is not None,
        }

    def spirv_identity(self):
        return self.validator

    def validator_unchanged(self):
        """Whether the validator still hashes to the digest it was identified by."""
        try:
            return (
                EXTRACT.file_sha256(self.tools["spirv_val"])
                == self.digests["spirv_val"]
            )
        except OSError:
            return False

    def compiler_identity(self):
        return "dxc " + "/".join(
            self.digests[name][:16] for name in ("dxc", "dxcompiler", "dxil")
        )

    def common_text(self):
        return self.header.read_bytes()

    def translate(self, container, hlsl, metadata, log):
        hlsl.unlink(missing_ok=True)
        metadata.unlink(missing_ok=True)
        run_tool(
            [
                str(self.adapter),
                "--container",
                str(container),
                str(hlsl),
                str(self.header),
                str(metadata),
            ],
            log,
        )
        if not hlsl.is_file() or not metadata.is_file():
            raise Failed("adapter_output_missing", "the adapter exited without output")

    def compile(self, stage, source, artifact, prefix, output_format="dxil"):
        artifact.unlink(missing_ok=True)
        try:
            BUILD.compile_artifact(
                self.tools, stage, source, artifact, output_format, prefix
            )
        except subprocess.CalledProcessError as error:
            # The validator log exists only when the compiler succeeded.
            for kind in ("validation", "compile"):
                log = artifact.with_name(f"{prefix}.{kind}.log")
                if log.exists():
                    break
            text = (
                log.read_text(encoding="utf-8", errors="replace")
                if log.exists()
                else ""
            )
            lines = [line.strip() for line in text.splitlines() if line.strip()]
            raise Failed(
                lines[-1] if lines else "compiler failed", text[:400]
            ) from error
        check_artifact(artifact)


def variant_text(
    common_bytes,
    body,
    kind,
    table,
    vertex_fetch,
    screen,
    clip,
    centroid,
    output_format="dxil",
):
    header = common_bytes.decode("ascii")
    if output_format == "spirv":
        header = BUILD.spirv_shared_header(header)
    rendered = BUILD.render_container_header(header, table_entries(table), vertex_fetch)
    text = rendered.encode("ascii") + body[len(common_bytes) :]
    text = BUILD.container_executable_text(
        text.decode("ascii"), kind, screen, clip, centroid if kind == "ps" else ()
    )
    if output_format == "spirv":
        try:
            text = BUILD.spirv_container_text(text, kind, len(rendered))
        except ValueError as error:
            reason = getattr(error, "reason", "spirv_source_unsupported")
            raise Failed(reason, str(error)[:400]) from error
    return text


def parse_stage_container(blob):
    return EXTRACT.parse_container(blob, 0, len(blob))


def vertex_stage_entry(parsed, record):
    """A vertex stage's words and reconstruction in the proof check's stage-file form."""
    rec = build_reconstruction(record)
    table = rec["definitions"]
    definitions = None
    if table["present"]:
        definitions = {
            "header": table["header"],
            "trailing_words": table["trailing_words"],
            "floats": [
                {"register": i["register"], "values": i["values"]}
                for i in table["floats"]
            ],
            "int4": [
                {
                    "register": i["register"],
                    "values": i["values"],
                    "extra_word": i["extra_word"],
                }
                for i in table["int4"]
            ],
        }
    return {
        "id": record["identity"],
        "code": parsed["code"].hex(),
        "word_sha256": record["microcode_word_sha256"],
        "header": rec["header"],
        "field_words": rec["field_words"],
        "fetch_records": rec["fetch_records"],
        "interpolators": rec["interpolators"],
        "linkage_lists": rec["linkage_lists"],
        "definitions": definitions,
    }


def prepare_stage(stage, containers, sources, toolchain, diagnostics, captured):
    """Translate one stage and derive its record; raises Failed per stage.

    `captured` receives a vertex stage's entry as soon as its container is verified,
    so a stage the translator then refuses is still listed."""
    stage_id = stage["identity"]
    folder = diagnostics / stage_id[:16]
    folder.mkdir()
    blob = container_bytes(containers, stage, sources)
    (folder / "container.bin").write_bytes(blob)
    try:
        parsed = parse_stage_container(blob)
    except EXTRACT.Reject as error:
        raise Failed("container_rejected", error.reason) from error
    record = parsed["stage_record"]
    if record["identity"] != stage_id or parsed["stage"] != stage["stage"]:
        raise Failed("container_identity_mismatch", record["identity"])
    if record["microcode_word_sha256"] != stage["microcode_word_sha256"]:
        raise Failed("container_word_digest_mismatch")
    if stage["stage"] == "vs":
        captured[stage_id] = vertex_stage_entry(parsed, record)
    hlsl, metadata_path = folder / "stage.hlsl", folder / "metadata.json"
    toolchain.translate(
        folder / "container.bin", hlsl, metadata_path, folder / "translation.log"
    )
    try:
        metadata = unique_json(metadata_path.read_text(encoding="ascii"))
        if metadata["stage"] != stage["stage"]:
            raise Failed("adapter_stage_mismatch")
        requirements = build_requirements(metadata)
        header = metadata["stage_header"]
        if len(header) < 7 or not all(isinstance(word, int) for word in header):
            raise ValueError("stage_header")
        check_requirements(requirements, stage["stage"])
    except (KeyError, TypeError, ValueError, IndexError, UnicodeError) as error:
        raise Failed("adapter_metadata_invalid", repr(error)) from error
    result = {
        "id": stage_id,
        "kind": stage["stage"],
        "hlsl": hlsl,
        "metadata": metadata,
        "requirements": requirements,
        "header": metadata["stage_header"],
        "code": parsed["code"],
        "word_sha256": record["microcode_word_sha256"],
        "code_sha256": record["microcode_sha256"],
        "container_sha256": stage["container_sha256"][0],
        "translation_sha256": stage_id,
    }
    if stage["stage"] == "vs":
        reconstruction = build_reconstruction(record)
        check_adapter_agrees(reconstruction, metadata)
        check_reconstruction(
            reconstruction, parsed["code"], kind_codes(parsed["decoded"])
        )
        result["reconstruction"] = reconstruction
    return result


def variant_entry(kind, spec, digests):
    entry = {"dxil": digests["dxil"]}
    if "spirv" in digests:
        entry["spirv"] = digests["spirv"]
    if kind == "ps":
        entry["centroid_inputs"] = list(spec["centroid"])
    else:
        if spec["screen"]:
            entry["screen_space_position"] = True
        if spec["clip"]:
            entry["user_clip_plane"] = True
    entry["texture_bindings"] = table_entries(spec["table"])
    return entry


def compile_variant(spec_job, toolchain, common_bytes, work, formats=("dxil",)):
    """Compile one variant in each format; returns {format: bytes} or raises Failed.

    A failure in any listed format fails the variant and keeps its folder.
    """
    stage, index, spec = spec_job
    folder = work / f"{stage['id'][:12]}-{index}"
    folder.mkdir(parents=True)
    body = stage["hlsl"].read_bytes()
    artifacts = {}
    for output_format in formats:
        suffix = "" if output_format == "dxil" else f"_{output_format}"
        text = variant_text(
            common_bytes,
            body,
            stage["kind"],
            spec["table"],
            stage["kind"] == "vs" and stage["metadata"]["vertex_texture_fetch"],
            spec.get("screen", False),
            spec.get("clip", False),
            spec.get("centroid", ()),
            output_format,
        )
        source = folder / f"variant{suffix}.hlsl"
        source.write_text(text, encoding="ascii")
        artifact = folder / f"variant{suffix}.{OBJECT_EXTENSIONS[output_format]}"
        if output_format == "dxil":
            toolchain.compile(stage["kind"], source, artifact, "variant")
        else:
            try:
                toolchain.compile(
                    stage["kind"], source, artifact, f"variant{suffix}", output_format
                )
            except Failed as error:
                raise Failed(
                    f"{output_format}: {error.reason}", error.detail
                ) from error
        artifacts[output_format] = artifact.read_bytes()
    shutil.rmtree(folder)
    return artifacts


def checked_stage(stage_id, label, kind, by_id, failed, excluded):
    """A resolved stage id with the checks every resolution passes, or why not."""
    if stage_id not in by_id or by_id[stage_id]["stage"] != kind:
        return None, {
            "end": label,
            "cause": "stage_absent",
            "reason": f"{label}_absent",
            "detail": f"the corpus lacks the {kind} stage the resolution names",
        }
    if stage_id in excluded:
        return None, {
            "end": label,
            "cause": "stage_absent",
            "reason": f"{label}_excluded",
            "detail": excluded[stage_id]["reason"],
        }
    if stage_id in failed:
        return None, {
            "end": label,
            "cause": "translation",
            "reason": f"{label}_stage_failed",
            "detail": failed[stage_id],
            "counted": True,
        }
    return stage_id, None


def proof_endpoint(proofs, item, by_id, failed, excluded):
    """A pair's vertex through its proof entry, or None when it has none."""
    record = proofs.entries.get((item["catalog"], item["entry"])) if proofs else None
    if record is None:
        return None

    def blocked(reason, detail, **extra):
        return None, {
            "end": "vertex",
            "cause": "pair_unproven",
            "reason": reason,
            "detail": detail,
            **extra,
        }

    if (
        record["catalog_vertex_sha256"] != item["vertex"]
        or record["catalog_pixel_sha256"] != item["pixel"]
    ):
        return blocked(
            "vertex_proof_mismatch", "the entry proves another catalog digest pair"
        )
    if record["status"] != "proven":
        return blocked(
            f"vertex_{record['reason']}",
            record.get("detail", record["status"]),
            candidates=len(record.get("candidates", [])),
        )
    if proofs.unexamined:
        return blocked(
            "vertex_proof_stale",
            f"{len(proofs.unexamined)} corpus vertex stages were not examined by the proof",
        )
    return checked_stage(record["stage"], "vertex", "vs", by_id, failed, excluded)


def endpoint(digest, kind, rows, by_id, failed, excluded):
    """A pair endpoint's stage id through an exact coverage row, or why not."""
    label = "vertex" if kind == "vs" else "pixel"
    row = rows.get((kind, digest))
    if row is None:
        other = "ps" if kind == "vs" else "vs"
        if (other, digest) in rows:
            return None, {
                "end": label,
                "cause": "pair_unproven",
                "reason": f"{label}_mis_kinded",
                "detail": f"the digest names a {other}",
            }
        return None, {
            "end": label,
            "cause": "stage_absent",
            "reason": f"{label}_absent",
            "detail": "no coverage row names this word digest",
        }
    if row["status"] != "exact":
        return None, {
            "end": label,
            "cause": "pair_unproven",
            "reason": f"{label}_identity_unproven",
            "detail": f"coverage {row['status']}",
            "candidates": row.get("candidate_count", row.get("same_size_count", 0)),
        }
    ids = row["corpus_identities"]
    if len(ids) != 1:
        return None, {
            "end": label,
            "cause": "pair_unproven",
            "reason": f"{label}_identity_ambiguous",
            "detail": f"{len(ids)} corpus identities",
        }
    return checked_stage(ids[0], label, kind, by_id, failed, excluded)


def vertex_proof_conflict(proofs, item, row):
    """The lost-vertex reason when a proven entry names another stage than the
    pair's single exact identity, else None."""
    record = proofs.entries.get((item["catalog"], item["entry"])) if proofs else None
    ids = row["corpus_identities"]
    if (
        record is None
        or record["status"] != "proven"
        or record["catalog_vertex_sha256"] != item["vertex"]
        or record["catalog_pixel_sha256"] != item["pixel"]
        or len(ids) != 1
        or record["stage"] == ids[0]
    ):
        return None
    return None, {
        "end": "vertex",
        "cause": "pair_unproven",
        "reason": "vertex_proof_conflict",
        "detail": f"the proof names {record['stage'][:16]}, "
        f"the exact row {ids[0][:16]}",
    }


def resolve_pairs(family, rows, by_id, failed, excluded, proofs=None):
    """Resolve a closed family's pairs to stage ids; returns (pairs, lost).

    An exact coverage row resolves a vertex on its own; otherwise the pair's
    proof entry decides."""
    pairs, lost = [], []
    for item in family.get("pairs", []):
        row = rows.get(("vs", item["vertex"]))
        exact = row is not None and row["status"] == "exact"
        proved = (
            vertex_proof_conflict(proofs, item, row)
            if exact
            else proof_endpoint(proofs, item, by_id, failed, excluded)
        )
        vertex, why_v = proved or endpoint(
            item["vertex"], "vs", rows, by_id, failed, excluded
        )
        pixel, why_p = endpoint(item["pixel"], "ps", rows, by_id, failed, excluded)
        reasons = [why for why in (why_v, why_p) if why]
        if reasons:
            lost.append(
                {
                    "vertex": item["vertex"],
                    "pixel": item["pixel"],
                    "catalog": item["catalog"],
                    "entry": item["entry"],
                    "endpoints": reasons,
                }
            )
        else:
            pairs.append((vertex, pixel))
    return sorted(set(pairs)), lost


def scene_members(stages):
    """Stages the scene contract accepts: PS below slot 16, VS only slot 16 fetched."""
    members = []
    for stage_id, stage in stages.items():
        requirements = stage["requirements"]
        slots = [item["slot"] for item in requirements["textures"]]
        if stage["kind"] == "ps":
            ok = all(slot < VERTEX_TEXTURE_SLOT for slot in slots)
        else:
            ok = all(slot == VERTEX_TEXTURE_SLOT for slot in slots) and (
                not slots or requirements["vertex_texture_fetch"]
            )
        if ok:
            members.append(stage_id)
    return sorted(members)


def family_of_locator(locator):
    if re.match(r"native-guest-adapter-[^/]+/adapter/", locator):
        return "panel"
    match = re.match(r"native-([a-z]+)-shaders-", locator)
    return match.group(1) if match else None


def gap_of(item):
    """The known gap a failure or coverage row belongs to, matched on its facts."""
    for gap in GAPS:
        if "reason_contains" in gap and gap["reason_contains"] not in item.get(
            "reason", ""
        ):
            continue
        if "source_contains" in gap and not any(
            gap["source_contains"] in name for name in item.get("sources", [])
        ):
            continue
        if "word_sha256_prefix" in gap and not item.get("word_sha256", "").startswith(
            gap["word_sha256_prefix"]
        ):
            continue
        return gap["name"]
    return None


def blocker_label(failure):
    if failure["cause"] in ("stage_absent", "pair_unproven", "family"):
        return failure.get("family", failure["reason"])
    return failure["reason"]


def compact_json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"))


class Assembly:
    """One assembly run; each step adds to the state the next one reads."""

    def __init__(self, args, toolchain):
        self.args, self.toolchain = args, toolchain
        self.output = Path(args.output)
        if self.output.exists():
            raise ValueError(f"output exists: {self.output}")
        self.validator_intact = True
        self.formats = FORMAT_SETS[args.output_format]
        self.jobs = min(max(args.jobs, 1), MAX_JOBS)
        self.corpus, self.corpus_sha = load_corpus(args.corpus)
        self.families_doc = load_json(args.families, "families")
        validate_families(self.families_doc)
        self.by_id = {s["identity"]: s for s in self.corpus["stages"]}
        if len({i[:16] for i in self.by_id}) != len(self.by_id):
            raise ValueError("stage identities collide in their first 16 digits")
        self.dispositions = load_dispositions(args.dispositions, set(self.by_id))
        self.closure = load_closure(args.closure)
        self.closure_binding = None
        self.proofs = load_vertex_proofs(args.vertex_proofs, self.corpus_sha)
        self.containers = {c["sha256"]: c for c in self.corpus["containers"]}
        self.sources = Sources(self.corpus, args)
        self.failures = []
        self.stages = {}
        self.failed = {}
        self.family_plans, self.family_reports = {}, {}
        self.variant_specs, self.compiled = {}, {}
        self.stage_texts, self.family_texts = {}, {}
        self.digest = ""
        self.vertex_stages_sha256 = None

    def fail(self, cause, reason, stage=None, **extra):
        entry = {"cause": cause, "reason": reason, **extra}
        if stage is not None:
            names = {
                item["source"]
                for digest in stage["container_sha256"]
                for item in self.containers[digest]["occurrences"]
            }
            entry.update(
                stage=stage["identity"],
                stage_kind=stage["stage"],
                word_sha256=stage["microcode_word_sha256"],
                sources=sorted(names),
            )
        self.failures.append(entry)

    def translate(self):
        diagnostics = self.output / "diagnostics"
        diagnostics.mkdir()
        selected = sorted(
            (
                s
                for s in self.corpus["stages"]
                if s["identity"] not in self.dispositions
            ),
            key=lambda s: s["identity"],
        )

        captured = {}

        def prepare(stage):
            try:
                return prepare_stage(
                    stage,
                    self.containers,
                    self.sources,
                    self.toolchain,
                    diagnostics,
                    captured,
                )
            except Failed as error:
                return error
            except OSError as error:
                return Failed("io_error", str(error))

        with ThreadPoolExecutor(self.jobs) as pool:
            prepared = list(pool.map(prepare, selected))
        for stage, result in zip(selected, prepared):
            if isinstance(result, Failed):
                self.failed[stage["identity"]] = result.reason
                self.fail("translation", result.reason, stage, detail=result.detail)
            else:
                self.stages[stage["identity"]] = result
        self.write_vertex_stages(captured)

    def write_vertex_stages(self, captured):
        """vertex-stages.json: every corpus vertex stage, from verified containers."""
        missing = []
        for stage in sorted(self.corpus["stages"], key=lambda s: s["identity"]):
            stage_id = stage["identity"]
            if stage["stage"] != "vs" or stage_id in captured:
                continue
            try:
                blob = container_bytes(self.containers, stage, self.sources)
                parsed = parse_stage_container(blob)
                record = parsed["stage_record"]
                if (
                    record["identity"] != stage_id
                    or record["microcode_word_sha256"] != stage["microcode_word_sha256"]
                ):
                    raise Failed("container_identity_mismatch")
                captured[stage_id] = vertex_stage_entry(parsed, record)
            except (Failed, EXTRACT.Reject, OSError, KeyError, ValueError) as error:
                missing.append(
                    {"id": stage_id, "reason": getattr(error, "reason", repr(error))}
                )
        document = {
            "corpus_sha256": self.corpus_sha,
            "missing": missing,
            "stages": [captured[i] for i in sorted(captured)],
        }
        path = self.output / "vertex-stages.json"
        path.write_text(json.dumps(document, sort_keys=True), encoding="ascii")
        self.vertex_stages_sha256 = EXTRACT.file_sha256(path)

    def resolve_families(self):
        rows = {(r["stage"], r["pack_word_sha256"]): r for r in self.corpus["coverage"]}
        if self.proofs:
            # A corpus vertex stage the proof never examined could be a second candidate.
            self.proofs.unexamined = {
                stage["identity"]
                for stage in self.corpus["stages"]
                if stage["stage"] == "vs"
                and stage["identity"] not in self.proofs.examined
            }
        for family in sorted(self.families_doc["families"], key=lambda f: f["name"]):
            name, scene = family["name"], family.get("membership") == "corpus"
            pairs, lost, dropped = [], [], 0
            if scene:
                members = scene_members(self.stages)
                if {self.stages[i]["kind"] for i in members} != {"vs", "ps"}:
                    self.fail(
                        "family",
                        "scene needs a vertex and a pixel stage",
                        family=name,
                    )
            else:
                pairs, lost = resolve_pairs(
                    family,
                    rows,
                    self.by_id,
                    self.failed,
                    self.dispositions,
                    self.proofs,
                )
                members = sorted({stage_id for pair in pairs for stage_id in pair})
            causes = {}
            for entry in lost:
                new = [e for e in entry["endpoints"] if not e.get("counted")]
                if not new:
                    dropped += 1
                    continue
                cause = min(new, key=lambda e: CAUSES.index(e["cause"]))["cause"]
                causes[cause] = causes.get(cause, 0) + 1
                self.fail(
                    cause,
                    "; ".join(e["reason"] for e in new),
                    family=name,
                    vertex=entry["vertex"],
                    pixel=entry["pixel"],
                    catalog=entry["catalog"],
                    entry=entry["entry"],
                    endpoints=entry["endpoints"],
                )
            over = False
            for label, items in (("stage", members), ("pair", pairs)):
                if len(items) > LIST_BOUND:
                    over = True
                    self.fail(
                        "family",
                        f"family_{label}_list_exceeds_bound",
                        family=name,
                        detail=f"{len(items)} entries, at most {LIST_BOUND} are read",
                    )
            self.family_plans[name] = {
                "stages": members,
                "pairs": pairs,
                "scene": scene,
                "contract": family["contract"],
                "over_bound": over,
            }
            self.family_reports[name] = {
                "stages": len(members),
                "pairs": len(pairs),
                "listed_pairs": len(family.get("pairs", [])),
                "blocked_pairs": len(lost) - dropped,
                "blocked_by_cause": dict(sorted(causes.items())),
                "dropped_for_stage_failure": dropped,
            }

    def compile_variants(self):
        plan = Plan(
            {
                i: {
                    "kind": s["kind"],
                    "requirements": s["requirements"],
                    "header": s["header"],
                }
                for i, s in self.stages.items()
            },
            self.family_plans,
        )
        for stage_id in sorted(self.stages):
            try:
                self.variant_specs[stage_id] = plan.variants(stage_id)
            except Failed as error:
                self.failed[stage_id] = error.reason
                self.fail(
                    "variants", error.reason, self.by_id[stage_id], detail=error.detail
                )
        common_bytes = self.toolchain.common_text()
        work = self.output / "work"
        jobs = [
            (self.stages[stage_id], index, spec)
            for stage_id in sorted(self.variant_specs)
            for index, spec in enumerate(self.variant_specs[stage_id])
        ]

        def build(job):
            try:
                return compile_variant(
                    job, self.toolchain, common_bytes, work, self.formats
                )
            except Failed as error:
                return error
            except OSError as error:
                return Failed("io_error", str(error))

        with ThreadPoolExecutor(self.jobs) as pool:
            artifacts = list(pool.map(build, jobs))
        self.compiled = {stage_id: [] for stage_id in self.variant_specs}
        for (stage, index, spec), result in zip(jobs, artifacts):
            if isinstance(result, Failed):
                self.failed.setdefault(stage["id"], result.reason)
                self.fail(
                    "translation",
                    result.reason,
                    self.by_id[stage["id"]],
                    detail=result.detail,
                    variant=index,
                )
            else:
                self.compiled[stage["id"]].append((spec, result))
        if work.exists() and not any(work.iterdir()):
            work.rmdir()

    def closure_fail(self, reason, **extra):
        self.fail("closure", reason, **extra)

    def generated_containers(self):
        """Corpus container digest -> its occurrences in generated sources."""
        found = {}
        for digest, container in self.containers.items():
            where = [
                o
                for o in container["occurrences"]
                if str(o.get("source", "")).startswith("generated:")
            ]
            if where:
                found[digest] = where
        return found

    def load_generated_runs(self):
        """Every generated corpus source's run, loaded and verified: label -> Run.

        A source whose run folder was not given, or whose run does not load or
        match its recorded digests, is a blocker whether or not the corpus kept
        a container from it; so is a run folder the corpus has no source for.
        """
        loaded = {}
        records = self.sources.generated_records()
        for source in sorted(records):
            label = source.removeprefix("generated:")
            if label not in self.sources.folders:
                self.closure_fail("generated_run_missing", source=source)
                continue
            try:
                loaded[label] = self.sources.run(source)
            except Failed as error:
                self.closure_fail(
                    "generated_source_unverified",
                    source=source,
                    detail=f"{error.reason}: {error.detail}",
                )
        named = {source.removeprefix("generated:") for source in records}
        for label in sorted(set(self.sources.folders) - named):
            self.closure_fail("generated_run_unknown", source=f"generated:{label}")
        return loaded

    def check_closure_gates(self, doc):
        gates = doc.get("gates")
        checker = checker_module()
        valid = (
            isinstance(gates, dict)
            and set(gates) == set(checker.GATES)
            and all(type(value) is bool for value in gates.values())
        )
        if not valid:
            self.closure_fail("generated_closure_gates", detail=repr(gates)[:200])
        elif doc.get("complete") is not all(gates.values()):
            self.closure_fail(
                "generated_closure_gates", detail="complete disagrees with the gates"
            )

    def check_closure_runs(self, doc):
        """The closure runs must be exactly the corpus generated sources."""
        runs = doc.get("runs")
        keys = ("label", "manifest_sha256", "summary_sha256")
        if not well_formed_bindings(runs):
            self.closure_fail("generated_closure_entry", detail="runs is malformed")
            return
        bound = [tuple(item[key] for key in keys) for item in runs]
        held = {
            (item.get("name"), item.get("manifest_sha256"), item.get("summary_sha256"))
            for item in self.sources.generated_records().values()
        }
        if len(set(bound)) != len(bound) or set(bound) != held:
            show = lambda items: sorted(f"{a}:{str(b)[:16]}" for a, b, _ in items)  # noqa: E731
            self.closure_fail(
                "generated_closure_runs_mismatch",
                detail=f"closure only {show(set(bound) - held)}; "
                f"corpus only {show(held - set(bound))}",
            )

    def check_closure_fields(self, doc):
        """The closure fields no later comparison covers, with their types."""
        for key in ("descriptors_sha256", "inventory_sha256"):
            value = doc.get(key)
            if not isinstance(value, str) or not ID_PATTERN.fullmatch(value):
                self.closure_fail("generated_closure_entry", detail=key)
        if not well_formed_bindings(doc.get("diagnostic_runs")):
            self.closure_fail(
                "generated_closure_entry", detail="diagnostic_runs is malformed"
            )
        self.check_closure_enumeration(doc)

    def check_closure_enumeration(self, doc):
        """The closure was computed from the supplied descriptors and inventory."""
        checker = checker_module()
        for name in ("descriptors", "inventory"):
            stated = doc.get(f"{name}_sha256")
            if not isinstance(stated, str) or not ID_PATTERN.fullmatch(stated):
                continue
            reason = f"generated_closure_{name}_mismatch"
            path = getattr(self.args, name)
            try:
                data = checker.read_file(path, name, checker.MAX_JSON_BYTES)
            except ValueError as error:
                self.closure_fail(reason, detail=str(error)[:200])
                continue
            held = checker.sha256_hex(data)
            if held != stated:
                self.closure_fail(reason, detail=f"closure {stated!r}; file {held}")

    def check_base_sources(self):
        """Every shipped source the corpus records must be the file supplied."""
        for source_id, record in sorted(self.sources.records.items()):
            if record.get("kind") == "generated":
                continue
            if source_id not in self.sources.paths:
                self.closure_fail("base_source_missing", source=source_id)
                continue
            try:
                digest = self.sources.digest(source_id)
            except OSError:
                self.closure_fail("base_source_missing", source=source_id)
                continue
            if digest != record.get("sha256"):
                self.closure_fail("base_source_digest_mismatch", source=source_id)

    def check_closure_base(self, doc):
        """The closure was computed against the shipped sources of this corpus.

        The binding covers the source set, not the corpus's coverage rows or
        stage metadata, which are trusted assembler input.
        """
        self.check_base_sources()
        checker = checker_module()
        try:
            held = checker.base_sources_sha256(self.corpus["sources"])
        except checker.InputError as error:
            self.closure_fail("generated_closure_base_mismatch", detail=str(error))
            return
        stated = doc.get("base_sources_sha256")
        corpus = doc.get("corpus_sha256")
        self.closure_binding = {
            "closure_base_corpus_sha256": corpus,
            "closure_base_sources_sha256": stated,
            "corpus_base_sources_sha256": held,
        }
        if not isinstance(corpus, str) or not ID_PATTERN.fullmatch(corpus):
            self.closure_fail("generated_closure_entry", detail="corpus_sha256")
        if stated != held:
            self.closure_fail(
                "generated_closure_base_mismatch",
                detail=f"closure {stated!r}; corpus sources {held}",
            )

    def closure_entries(self, doc, key):
        """Well-formed entries of a closure list by container digest."""
        items = doc.get(key)
        if not isinstance(items, list):
            self.closure_fail("generated_closure_entry", detail=f"{key} is not a list")
            return {}
        found = {}
        for item in items:
            digest = item.get("container_sha256") if isinstance(item, dict) else None
            if (
                not isinstance(digest, str)
                or not ID_PATTERN.fullmatch(digest)
                or item.get("stage") not in ("vs", "ps")
            ):
                self.closure_fail("generated_closure_entry", detail=repr(item)[:200])
                continue
            if digest in found:
                self.closure_fail("generated_closure_duplicate", container=digest)
            found[digest] = item
        return found

    def check_witnesses(self, digest, given, derived):
        """A closure entry's witnesses must be exactly those the runs give."""
        confirmed = {canonical_json(item) for item in derived}
        offered = (
            [canonical_json(item) for item in given] if isinstance(given, list) else []
        )
        if (
            not offered
            or len(set(offered)) != len(offered)
            or not set(offered) <= confirmed
        ):
            self.closure_fail("generated_closure_witness", container=digest)
        elif set(offered) != confirmed:
            self.closure_fail("generated_closure_witness_omitted", container=digest)

    def check_closure_sets(self, loaded, stages, boot, run_phase, doc):
        """Closure, runs and corpus must hold the same generated containers."""
        checker = checker_module()
        runs = [loaded[label] for label in sorted(loaded)]
        derived_stages = {
            item["container_sha256"]: item for item in checker.closure_stages(runs)
        }
        boot_items, derived_rejected = checker.closure_boot(runs)
        derived_boot = {item["container_sha256"]: item for item in boot_items}
        run_items, derived_run_rejected = checker.closure_run_phase(runs)
        derived_run = {item["container_sha256"]: item for item in run_items}
        same = lambda a, b: canonical_json(a) == canonical_json(b)  # noqa: E731
        if not same(doc.get("boot_rejected"), derived_rejected):
            self.closure_fail("generated_closure_entry", detail="boot_rejected")
        if not same(doc.get("run_phase_rejected"), derived_run_rejected):
            self.closure_fail("generated_closure_entry", detail="run_phase_rejected")
        for item in derived_rejected + derived_run_rejected:
            self.closure_fail(
                "generated_closure_compile_rejected",
                run=item["run"],
                capture=item["capture"],
            )
        for digest in sorted(set(derived_stages) - set(stages)):
            self.closure_fail("generated_closure_unwitnessed_stage", container=digest)
        for digest, item in sorted(stages.items()):
            derived = derived_stages.get(digest)
            if derived is None:
                self.closure_fail("generated_closure_stage_unknown", container=digest)
                continue
            if item["stage"] != derived["stage"]:
                self.closure_fail("generated_closure_entry", container=digest)
            if item.get("microcode_word_sha256") != derived["microcode_word_sha256"]:
                self.closure_fail("generated_closure_witness", container=digest)
                continue
            self.check_witnesses(digest, item.get("witnesses"), derived["witnesses"])
        for digest, item in sorted(derived_boot.items()):
            if digest not in boot or item["witnessed"] is not True:
                self.closure_fail(
                    "generated_closure_unwitnessed_boot", container=digest
                )
        for digest, item in sorted(boot.items()):
            if digest not in derived_boot:
                self.closure_fail("generated_closure_boot_unknown", container=digest)
            elif not same(item, derived_boot[digest]):
                self.closure_fail("generated_closure_boot_witness", container=digest)
        for digest, item in sorted(derived_run.items()):
            if digest not in run_phase or item["witnessed"] is not True:
                self.closure_fail("generated_closure_unwitnessed_run", container=digest)
        for digest, item in sorted(run_phase.items()):
            if digest not in derived_run:
                self.closure_fail("generated_closure_run_unknown", container=digest)
            elif not same(item, derived_run[digest]):
                self.closure_fail("generated_closure_run_witness", container=digest)
        corpus = self.generated_containers()
        held = {
            phase: {
                digest
                for digest, where in corpus.items()
                if any(o.get("phase") == phase for o in where)
            }
            for phase in ("generation", "boot", "run")
        }
        for kind, derived, phase in (
            ("stage", derived_stages, "generation"),
            ("boot", derived_boot, "boot"),
            ("run", derived_run, "run"),
        ):
            for digest in sorted(set(derived) - held[phase]):
                self.closure_fail(f"generated_corpus_lacks_{kind}", container=digest)
            for digest in sorted(held[phase] - set(derived)):
                self.closure_fail(f"generated_corpus_extra_{kind}", container=digest)
        expected = set()
        for run in runs:
            for where, _ in EXTRACT.GeneratedSource(run).occurrences:
                record = {
                    k: v for k, v in where.items() if k not in EXTRACT.OCCURRENCE_HIDDEN
                }
                expected.add(compact_json([where["container_sha256"], record]))
        actual = {
            compact_json([digest, o])
            for digest, container in self.containers.items()
            for o in container["occurrences"]
            if str(o.get("source", "")).startswith("generated:")
        }
        for item in sorted(expected - actual):
            self.closure_fail("generated_occurrence_missing", detail=item[:300])
        for item in sorted(actual - expected):
            self.closure_fail("generated_occurrence_mismatch", detail=item[:300])
        referenced = {
            (digest, stage.get("stage"))
            for stage in self.corpus["stages"]
            for digest in stage.get("container_sha256", [])
        }
        every = {**derived_run, **derived_stages, **derived_boot}
        for digest, item in sorted(every.items()):
            if (digest, item["stage"]) not in referenced:
                self.closure_fail("generated_stage_unreferenced", container=digest)

    def check_closure(self):
        """The generated-stage closure against the generated runs and the corpus.

        That the closure is complete over the enumerated descriptors is proved
        by the harness checker. This checks that the closure, the runs and the
        corpus agree: the same runs, the base sources the closure was computed
        against, the same generated containers by phase with the witnesses the
        runs themselves give, provenance that matches each run's captures, and
        a corpus stage for every such container.
        """
        doc = self.closure
        entries = doc.get("stages") if doc else None
        if not isinstance(entries, list) or not entries:
            detail = (
                "no closure input" if doc is None else "the closure lists no stages"
            )
            self.closure_fail("generated_closure_missing", detail=detail)
            return
        if doc.get("schema") != CLOSURE_SCHEMA:
            self.closure_fail(
                "generated_closure_schema", detail=repr(doc.get("schema"))
            )
            return
        if doc.get("complete") is not True:
            self.closure_fail("generated_closure_incomplete")
        self.check_closure_gates(doc)
        loaded = self.load_generated_runs()
        self.check_closure_runs(doc)
        self.check_closure_fields(doc)
        self.check_closure_base(doc)
        stages = self.closure_entries(doc, "stages")
        boot = self.closure_entries(doc, "boot")
        run_phase = self.closure_entries(doc, "run_phase")
        if len(loaded) != len(self.sources.generated_records()):
            return
        self.check_closure_sets(loaded, stages, boot, run_phase, doc)
        unverified = set()
        for digest, where in sorted(self.generated_containers().items()):
            for occurrence in where:
                source = occurrence["source"]
                if source in unverified:
                    continue
                try:
                    self.sources.read_generated(occurrence, digest)
                except Failed as error:
                    unverified.add(source)
                    self.closure_fail(
                        "generated_source_unverified",
                        source=source,
                        detail=f"{error.reason}: {error.detail}",
                    )

    def write_candidate(self):
        candidate = self.output / "candidate"
        objects = candidate / "objects"
        objects.mkdir(parents=True)
        for stage_id in sorted(self.stages):
            if stage_id in self.failed:
                continue
            stage = self.stages[stage_id]
            variants = [
                variant_entry(
                    stage["kind"],
                    spec,
                    {name: sha256_bytes(data) for name, data in artifacts.items()},
                )
                for spec, artifacts in self.compiled[stage_id]
            ]
            doc = {
                "identity": {
                    "schema_version": 1,
                    "id": stage_id,
                    "stage": stage["kind"],
                    "word_sha256": stage["word_sha256"],
                    "code_sha256": stage["code_sha256"],
                    "container_sha256": stage["container_sha256"],
                    "translation_sha256": stage["translation_sha256"],
                },
                "requirements": stage["requirements"],
                "variants": variants,
            }
            if "reconstruction" in stage:
                doc["reconstruction"] = stage["reconstruction"]
            text = render_stage_toml(doc)
            if len(text) > MANIFEST_BOUND:
                self.failed[stage_id] = "manifest_file_oversized"
                self.fail(
                    "translation",
                    "manifest_file_oversized",
                    self.by_id[stage_id],
                    detail=f"{len(text)} bytes, at most {MANIFEST_BOUND} are read",
                )
                continue
            code = objects / f"{stage['code_sha256']}.ucode.be.bin"
            code.write_bytes(stage["code"])
            for _spec, artifacts in self.compiled[stage_id]:
                for name, data in artifacts.items():
                    digest = sha256_bytes(data)
                    (objects / f"{digest}.{OBJECT_EXTENSIONS[name]}").write_bytes(data)
            folder = candidate / "stages" / stage_id
            folder.mkdir(parents=True)
            (folder / "stage.toml").write_text(text, encoding="ascii", newline="\n")
            self.stage_texts[stage_id] = text
        for name in sorted(self.family_plans):
            entry = self.family_plans[name]
            members = [i for i in entry["stages"] if i in self.stage_texts]
            pairs = [
                p
                for p in entry["pairs"]
                if p[0] in self.stage_texts and p[1] in self.stage_texts
            ]
            if not members or entry["over_bound"]:
                continue
            text = render_family_toml(name, entry["contract"], members, pairs)
            (candidate / name).mkdir()
            (candidate / name / "family.toml").write_text(
                text, encoding="ascii", newline="\n"
            )
            self.family_texts[name] = text
        pack_text = render_pack_toml(
            self.corpus_sha,
            sorted(self.stage_texts),
            sorted(self.family_texts),
            self.toolchain.digests["adapter"],
            self.toolchain.compiler_identity(),
        )
        (candidate / "pack.candidate.toml").write_text(
            pack_text, encoding="ascii", newline="\n"
        )
        self.digest = pack_digest(
            pack_text,
            [
                (f"stages/{i}/stage.toml", self.stage_texts[i])
                for i in sorted(self.stage_texts)
            ],
            [
                (f"{n}/family.toml", self.family_texts[n])
                for n in sorted(self.family_texts)
            ],
        )
        (candidate / "identity.candidate.toml").write_text(
            "\n".join(toml_lines(self.identity())) + "\n",
            encoding="ascii",
            newline="\n",
        )

    def identity(self):
        return {
            "corpus_sha256": self.corpus_sha,
            "adapter_sha256": self.toolchain.digests["adapter"],
            "compiler": self.toolchain.compiler_identity(),
            "pack_digest": self.digest,
        }

    def format_counts(self):
        """SPIR-V variant counts of a dual run; empty for a DXIL run, whose
        report keeps its bytes."""
        if "spirv" not in self.formats:
            return {}

        def count(kind):
            return sum(
                "spirv" in artifacts
                for stage_id, entries in self.compiled.items()
                if kind is None or self.stages[stage_id]["kind"] == kind
                for _spec, artifacts in entries
            )

        return {
            "spirv_variants": count(None),
            "spirv_variants_by_kind": {"vs": count("vs"), "ps": count("ps")},
        }

    def verify_objects(self):
        """Every object a written manifest names is on disk and hashes to its name."""
        candidate = self.output / "candidate"
        for stage_id, reason, name in object_problems(candidate, self.stage_texts):
            self.failed[stage_id] = reason
            self.fail("variants", reason, self.by_id[stage_id], detail=name)

    def check_validator(self):
        """The validator bytes that ran the last validation are the identified ones."""
        self.validator_intact = True
        if "spirv" in self.formats and not self.toolchain.validator_unchanged():
            self.validator_intact = False
            self.fail("translation", "spirv_validator_changed")

    def validator_report(self):
        """The validator's identity in a dual report; a stand-in or unnamed
        validator reads as not validated. A DXIL report gains nothing."""
        identity = self.toolchain.spirv_identity() if "spirv" in self.formats else None
        if identity is None:
            return {}
        return {
            "spirv_validator": identity,
            "spirv_validated": identity["pinned_by_expected_digest"]
            and self.validator_intact,
        }

    def coverage_evidence(self):
        """Harvested-comparison rows: evidence for the report, not a gate."""
        by_family, gaps = {}, {}
        for row in self.corpus["coverage"]:
            family = family_of_locator(row["locators"][0]) or "unknown"
            key = f"{row['stage']}:{row['status']}"
            counts = by_family.setdefault(family, {})
            counts[key] = counts.get(key, 0) + 1
            gap = gap_of({"word_sha256": row["pack_word_sha256"]})
            if gap:
                gaps.setdefault(gap, []).append(row["pack_word_sha256"])
        return {
            "by_family": {
                k: dict(sorted(v.items())) for k, v in sorted(by_family.items())
            },
            "gap_rows": gaps,
        }

    def report(self, passed):
        groups = {cause: {} for cause in CAUSES}
        gaps = {}
        for failure in self.failures:
            gap = gap_of(failure)
            if gap:
                failure["gap"] = gap
                gaps[gap] = gaps.get(gap, 0) + 1
            label = blocker_label(failure)
            groups[failure["cause"]].setdefault(label, []).append(failure)
        return {
            "schema_version": SCHEMA_VERSION,
            "assembler_gates_passed": passed,
            "publication": "needs the assembler gates, the native pack admission check and --promote",
            "closure_completeness": "proved by the harness checker over its enumerated descriptors; this assembly re-derives every closure witness from the generated runs and binds the closure to the generated runs and the shipped source files of this corpus, not to its coverage rows or stage metadata, which are trusted input",
            "inputs": {
                "corpus_sha256": self.corpus_sha,
                "closure": self.closure_binding,
                "families_sha256": EXTRACT.file_sha256(self.args.families),
                "vertex_proofs_sha256": (
                    EXTRACT.file_sha256(self.args.vertex_proofs)
                    if self.proofs
                    else None
                ),
                "vertex_stages_sha256": self.vertex_stages_sha256,
                "adapter_sha256": self.toolchain.digests["adapter"],
                "compiler": self.toolchain.compiler_identity(),
                "toolchain": self.toolchain.digests,
            },
            "counts": {
                "corpus_stages": len(self.corpus["stages"]),
                "excluded": len(self.dispositions),
                "translated": len(self.stages),
                "written": len(self.stage_texts),
                "variants": sum(len(v) for v in self.compiled.values()),
                **self.format_counts(),
                "failures": len(self.failures),
            },
            "excluded": sorted(
                ({"stage": i, **d} for i, d in self.dispositions.items()),
                key=lambda d: d["stage"],
            ),
            "families": self.family_reports,
            "coverage_evidence": self.coverage_evidence(),
            "known_gaps": dict(sorted(gaps.items())),
            "candidate_pack_digest": self.digest,
            "blockers": {
                cause: dict(sorted(items.items())) for cause, items in groups.items()
            },
            "blocker_counts": {
                cause: {label: len(items) for label, items in sorted(items.items())}
                for cause, items in groups.items()
            },
        }

    def run(self):
        self.output.mkdir(parents=True)
        self.translate()
        self.resolve_families()
        self.compile_variants()
        self.check_validator()
        self.check_closure()
        self.write_candidate()
        self.verify_objects()
        expected = len(self.corpus["stages"]) - len(self.dispositions)
        passed = not self.failures and len(self.stage_texts) == expected
        report = self.report(passed)
        report.update(self.validator_report())
        (self.output / "report.json").write_text(
            canonical_json(report), encoding="ascii"
        )
        return report, passed


def object_problems(candidate, stage_texts):
    """(stage id, reason, object name) for each object a stage manifest names that
    is missing or whose bytes do not hash to its name. Covers the microcode and
    every artifact format of every variant."""
    objects = Path(candidate) / "objects"
    base = objects.resolve()
    inside = base.parent == Path(candidate).resolve()
    problems = []
    for stage_id in sorted(stage_texts):
        doc = tomllib.loads(stage_texts[stage_id])
        objects_named = [(doc["code_sha256"], "ucode.be.bin")]
        for variant in doc["variants"]:
            for key, extension in OBJECT_EXTENSIONS.items():
                if key in variant:
                    objects_named.append((variant[key], extension))
        for digest, extension in sorted(
            {repr(item): item for item in objects_named}.values(), key=repr
        ):
            name = f"{digest}.{extension}"
            path = objects / name
            if not isinstance(digest, str) or not ID_PATTERN.fullmatch(digest):
                problems.append((stage_id, "object_name_invalid", name))
            elif not path.is_file():
                problems.append((stage_id, "object_missing", name))
            elif not inside or path.is_symlink() or path.resolve().parent != base:
                # The loader reads an object only under its canonical pack path.
                problems.append((stage_id, "object_outside_pack", name))
            elif sha256_bytes(path.read_bytes()) != digest:
                problems.append((stage_id, "object_corrupt", name))
    return problems


IDENTITY_FIELDS = ("corpus_sha256", "adapter_sha256", "compiler", "pack_digest")


def promote(candidate):
    """Publish a candidate whose admission result names its current digest."""
    candidate = Path(candidate)
    output = candidate.parent
    # Raw bytes, as the loader hashes them: read_text would normalize CRLF.
    read = lambda path: path.read_bytes().decode("ascii")  # noqa: E731
    pack_text = read(candidate / "pack.candidate.toml")
    pack = tomllib.loads(pack_text)
    stages, families = pack["stages"], pack["families"]
    if not all(isinstance(i, str) and ID_PATTERN.fullmatch(i) for i in stages):
        raise ValueError("promotion refused: a stage id is malformed")
    if not all(isinstance(n, str) and n in FAMILY_NAMES for n in families):
        raise ValueError("promotion refused: a family name is unknown")
    digest = pack_digest(
        pack_text,
        [
            (f"stages/{i}/stage.toml", read(candidate / "stages" / i / "stage.toml"))
            for i in stages
        ],
        [(f"{n}/family.toml", read(candidate / n / "family.toml")) for n in families],
    )
    result_path = candidate / RESULT_NAME
    if not result_path.is_file():
        raise ValueError("promotion refused: no admission result")
    result = tomllib.loads(read(result_path))
    identity = tomllib.loads(read(candidate / "identity.candidate.toml"))
    if result.get("result") != "passed":
        raise ValueError("promotion refused: the admission result is not a pass")
    if identity.get("pack_digest") != digest or result.get("pack_digest") != digest:
        raise ValueError("promotion refused: the admission result is stale")
    for field in IDENTITY_FIELDS:
        if not identity.get(field) or result.get(field) != identity[field]:
            raise ValueError(
                f"promotion refused: admission identity differs in {field}"
            )
    if pack.get("corpus_sha256") != identity["corpus_sha256"] or (
        pack.get("toolchain", {}).get("adapter_sha256") != identity["adapter_sha256"]
        or pack.get("toolchain", {}).get("compiler") != identity["compiler"]
    ):
        raise ValueError("promotion refused: the pack does not match its identity")
    report = unique_json(read(output / "report.json"))
    if report.get("assembler_gates_passed") is not True or (
        report.get("candidate_pack_digest") != digest
    ):
        raise ValueError(
            "promotion refused: the assembler gates did not pass this pack"
        )
    texts = {i: read(candidate / "stages" / i / "stage.toml") for i in stages}
    problems = object_problems(candidate, texts)
    if problems:
        stage_id, reason, name = problems[0]
        raise ValueError(
            f"promotion refused: {reason} {name} of stage {stage_id[:16]} "
            f"({len(problems)} objects)"
        )
    dual = any(
        "spirv" in variant
        for text in texts.values()
        for variant in tomllib.loads(text)["variants"]
    ) or "spirv_variants" in report.get("counts", {})
    if dual and report.get("spirv_validated") is not True:
        raise ValueError("promotion refused: the SPIR-V modules were not validated")
    if (candidate / "pack.toml").exists() or (output / "receipt.json").exists():
        raise ValueError("promotion refused: already published")
    (candidate / "pack.toml").write_text(pack_text, encoding="ascii", newline="\n")
    (output / "receipt.json").write_text(canonical_json(identity), encoding="ascii")
    return identity


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--promote", metavar="CANDIDATE")
    parser.add_argument("--corpus")
    parser.add_argument("--output", help="must not exist")
    parser.add_argument("--families", default=str(HERE / "native-shader-families.json"))
    parser.add_argument("--fxobj-dir")
    parser.add_argument("--image")
    parser.add_argument("--fpk", action="append", default=[])
    parser.add_argument("--adapter")
    parser.add_argument("--dxc-dir")
    parser.add_argument(
        "--output-format",
        choices=sorted(FORMAT_SETS),
        default="dxil",
        help="dual adds a validated SPIR-V module beside each DXIL variant",
    )
    parser.add_argument("--spirv-val", help="the SPIR-V validator; dual requires it")
    parser.add_argument(
        "--spirv-val-sha256", help="the validator's expected SHA-256 digest"
    )
    parser.add_argument(
        "--allow-unvalidated-spirv-val",
        action="store_true",
        help="accept any validator; the report then says the pack is not validated",
    )
    parser.add_argument(
        "--header", default=str(HERE / "native-shader-adapter" / "shader_common.h")
    )
    parser.add_argument("--dispositions")
    parser.add_argument("--closure")
    parser.add_argument("--descriptors", help="the checker's --descriptors file")
    parser.add_argument("--inventory", help="the checker's --inventory file")
    parser.add_argument(
        "--generated-run",
        action="append",
        default=[],
        metavar="[LABEL=]PATH",
        help="harness output folder of a generated source in the corpus",
    )
    parser.add_argument("--vertex-proofs")
    parser.add_argument("--jobs", type=int, default=4, help=f"at most {MAX_JOBS}")
    args = parser.parse_args(argv)
    required = [] if args.promote else ["corpus", "output", "adapter", "dxc_dir"]
    for name in required:
        if getattr(args, name) is None:
            parser.error(f"--{name.replace('_', '-')} is required")
    if not args.promote and (args.output_format == "dual") != bool(args.spirv_val):
        parser.error("--output-format dual and --spirv-val go together")
    if bool(args.spirv_val) and (
        bool(args.spirv_val_sha256) == args.allow_unvalidated_spirv_val
    ):
        parser.error(
            "--spirv-val needs exactly one of --spirv-val-sha256 and "
            "--allow-unvalidated-spirv-val"
        )
    if not args.spirv_val and (
        args.spirv_val_sha256 or args.allow_unvalidated_spirv_val
    ):
        parser.error("the validator options need --spirv-val")
    if args.closure is not None:
        for name in ("descriptors", "inventory"):
            if getattr(args, name) is None:
                parser.error(f"--{name} is required with --closure")
    return args


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)
    if args.promote:
        try:
            print(json.dumps(promote(args.promote), indent=1))
        except (OSError, ValueError, KeyError, RecursionError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
        return 0
    try:
        toolchain = Toolchain(
            args.adapter,
            args.dxc_dir,
            args.header,
            args.spirv_val,
            args.spirv_val_sha256,
            args.allow_unvalidated_spirv_val,
        )
        report, passed = Assembly(args, toolchain).run()
    except (OSError, ValueError, RecursionError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print(
        json.dumps(
            {
                "assembler_gates_passed": report["assembler_gates_passed"],
                "counts": report["counts"],
                "blockers": report["blocker_counts"],
            },
            indent=1,
        )
    )
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
