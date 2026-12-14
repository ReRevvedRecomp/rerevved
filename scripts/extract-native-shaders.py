"""Extract Xenos shader containers from retail sources and report pack coverage.

Every byte offset of each source (or FPK member payload) is searched for a
container magic. A candidate is accepted only after its header, constant table,
definition table, stage metadata and microcode extents all validate against the
candidate's own bounds. The report maps each current pack microcode file to the
extracted corpus as an exact match, an unproven candidate with every differing
dword classified, or an unresolved shader with its reason.

A harness output folder given with --generated-run is a further source of kind
generated. The loader of scripts/check-generated-shader-coverage.py validates
its manifest, summary and capture files; each complete boot, generation or
run capture is then parsed as a whole file, and a capture that does not parse
is reported as a rejected candidate. The run is recorded in direct or run mode;
creates of a run mode run are not candidates.
"""

import argparse
import bisect
import collections
import hashlib
import importlib.util
import json
import mmap
import re
import struct
import sys
import time
from pathlib import Path

SCHEMA_VERSION = 1
IMAGE_BASE = 0x82000000
HEADER_BYTES = 36
MAGICS = {0x102A1101: "vs", 0x102A1100: "ps"}
MAGIC_PREFIX = bytes.fromhex("102a11")
EXEC_OPCODES = frozenset({1, 2, 3, 4, 5, 6, 13, 14})
MAX_NAME = 4096
MAX_LIST_WORDS = 4096
MAX_TYPE_DEPTH = 8
CF_TARGET_OPCODES = frozenset({7, 8, 9, 11})
CF_INSTRUCTION_TARGETS = frozenset({7, 8, 9})
UNPROVEN = ("unresolved", "other_difference", "vertex_difference_only")
EXPECTED_FPK = "buildings,Common0,hoa,leaderhead,Level,Misc0,Misc1,pedia,Pregame,units"
EXPECTED_FXOBJ = (
    "CivConShadowMap,CivCon_Borders,CivCon_Common,CivCon_CurveWorldSpace,"
    "CivCon_Fur,CivCon_GuiEnv,CivCon_LeaderheadShader,"
    "CivCon_LeaderheaderGamebryo,CivCon_Lighting,CivCon_NormalMap,"
    "CivCon_NormalMap_Shared,CivCon_PPFX_ColorCorrect,CivCon_PPFX_DoF,"
    "CivCon_PPFX_HDR,CivCon_PPFX_MotionBlur,CivCon_PPFX_Nuke,"
    "CivCon_PPFX_Shared,CivCon_ReflectionMap,CivCon_Rivers,CivCon_Simple,"
    "CivCon_TerrainContour,CivCon_Water,CivCon_Wave,CivCon_WorldMap,"
    "FogOfWar,General,Grass,Terrain"
)
EXPECTED_PACK_FILES = 548
EXPECTED_PACK_STAGES = 216
PANEL_STAGE_FILES = {"vs": "vs-patched.be.bin", "ps": "ps.be.bin"}

VFETCH_FIELDS = (
    (0, "opcode", 0, 5),
    (0, "src_register", 5, 6),
    (0, "src_register_am", 11, 1),
    (0, "dst_register", 12, 6),
    (0, "dst_register_aam", 18, 1),
    (0, "must_be_one", 19, 1),
    (0, "const_index", 20, 5),
    (0, "const_index_select", 25, 2),
    (0, "prefetch_count", 27, 3),
    (0, "src_swizzle", 30, 2),
    (1, "dst_swizzle", 0, 12),
    (1, "format_comp_all", 12, 1),
    (1, "num_format_all", 13, 1),
    (1, "signed_rf_mode_all", 14, 1),
    (1, "is_index_rounded", 15, 1),
    (1, "format", 16, 6),
    (1, "reserved2", 22, 2),
    (1, "exp_adjust", 24, 6),
    (1, "is_mini_fetch", 30, 1),
    (1, "is_predicated", 31, 1),
    (2, "stride", 0, 8),
    (2, "offset", 8, 23),
    (2, "predicate_condition", 31, 1),
)


class Reject(Exception):
    """A candidate failed structural validation."""

    def __init__(self, reason, **detail):
        super().__init__(reason)
        self.reason = reason
        self.detail = detail


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def word_digest(data):
    """SHA-256 over the words serialized little-endian."""
    count = len(data) // 4
    return sha256_hex(struct.pack(f"<{count}I", *struct.unpack(f">{count}I", data)))


def canonical_digest(value):
    text = json.dumps(value, sort_keys=True, separators=(",", ":"))
    return sha256_hex(text.encode("ascii"))


def u32(data, offset, limit, reason):
    if offset < 0 or offset + 4 > limit:
        raise Reject(reason, offset=offset, limit=limit)
    return struct.unpack_from(">I", data, offset)[0]


def u32_run(data, offset, count, limit, reason):
    if offset < 0 or count < 0 or offset + 4 * count > limit:
        raise Reject(reason, offset=offset, count=count, limit=limit)
    return list(struct.unpack_from(f">{count}I", data, offset))


def c_string(data, offset, limit, reason):
    if offset < 0 or offset >= limit:
        raise Reject(reason, offset=offset, limit=limit)
    end = data.find(b"\0", offset, min(limit, offset + MAX_NAME))
    if end < 0:
        raise Reject(reason, offset=offset, limit=limit)
    return data[offset:end].decode("latin-1")


def parse_type(table, offset, size, depth, reserved):
    """A D3DX type record with its struct members, validated recursively."""
    if depth > MAX_TYPE_DEPTH or offset < 0 or offset + 16 > size:
        raise Reject("constant_type_extent", offset=offset, depth=depth)
    if any(offset < end and start < offset + 16 for start, end in reserved):
        raise Reject("constant_type_overlap", offset=offset, depth=depth)
    pclass, ptype, rows, columns, elements, members, info = struct.unpack_from(
        ">HHHHHHI", table, offset
    )
    record = {
        "class": pclass,
        "type": ptype,
        "rows": rows,
        "columns": columns,
        "elements": elements,
        "struct_members": members,
        "struct_member_info": info,
    }
    if members:
        if info < 28 or info + members * 8 > size:
            raise Reject("constant_member_extent", offset=offset, info=info)
        record["members"] = []
        for index in range(members):
            name, type_offset = struct.unpack_from(">II", table, info + index * 8)
            record["members"].append(
                {
                    "name": c_string(table, name, size, "constant_member_name"),
                    "type": parse_type(table, type_offset, size, depth + 1, reserved),
                }
            )
    return record


def parse_constant_table(data, offset, virtual):
    if offset < HEADER_BYTES or offset + 4 > virtual:
        raise Reject("constant_table_offset", offset=offset)
    size = u32(data, offset, virtual, "constant_table_offset")
    base = offset + 4
    if size < 28 or base + size > virtual:
        raise Reject("constant_table_extent", offset=offset, size=size)
    table = data[base : base + size]
    _, creator, version, count, info_offset, flags, target = struct.unpack_from(
        ">7I", table
    )
    if count > size // 20 or info_offset + count * 20 > size:
        raise Reject("constant_info_extent", count=count, info_offset=info_offset)
    forbidden = [(0, 28), (info_offset, info_offset + count * 20)]
    constants = []
    for index in range(count):
        record = info_offset + index * 20
        name, reg_set, reg_index, reg_count, reserved, type_offset, default = (
            struct.unpack_from(">IHHHHII", table, record)
        )
        if reg_set > 3:
            raise Reject("constant_register_set", index=index, value=reg_set)
        type_record = parse_type(table, type_offset, size, 0, forbidden)
        item = {
            "name": c_string(table, name, size, "constant_name_extent"),
            "register_set": reg_set,
            "register_index": reg_index,
            "register_count": reg_count,
            "reserved": reserved,
            "type": type_record,
            "default_offset": default,
        }
        if default:
            length = {0: 4, 1: 16, 2: 16}.get(reg_set, 0) * reg_count
            if default + length > size or (not length and default >= size):
                raise Reject("constant_default_extent", index=index)
            item["default_hex"] = table[default : default + length].hex()
        constants.append(item)
    return {
        "wrapper_size": size,
        "creator_offset": creator,
        "version": version,
        "flags": flags,
        "target_offset": target,
        "constants": constants,
    }


def parse_definitions(data, offset, virtual, physical_start, physical_size):
    if offset < HEADER_BYTES or offset + 20 > virtual:
        raise Reject("definition_table_offset", offset=offset)
    header = u32_run(data, offset, 5, virtual, "definition_table_offset")
    size = header[4]
    if size % 4 or offset + 20 + size > virtual:
        raise Reject("definition_table_extent", offset=offset, size=size)
    count = size // 4
    table = u32_run(data, offset + 20, count, virtual, "definition_table_extent")
    position = 0
    floats = []
    while True:
        if position >= count:
            raise Reject("definition_float_unterminated")
        head = table[position]
        if head == 0:
            position += 1
            break
        if position + 2 > count:
            raise Reject("definition_float_extent")
        reg_index, dwords, where = head >> 16, head & 0xFFFF, table[position + 1]
        if where % 4 or where + dwords * 4 > physical_size:
            raise Reject("definition_float_physical", register=reg_index)
        values = u32_run(
            data,
            physical_start + where,
            dwords,
            physical_start + physical_size,
            "definition_float_physical",
        )
        floats.append(
            {
                "register_index": reg_index,
                "dwords": dwords,
                "physical_offset": where,
                "values": values,
            }
        )
        position += 2
    ints = []
    while True:
        if position >= count:
            raise Reject("definition_int_unterminated")
        head = table[position]
        if head == 0:
            position += 1
            break
        reg_index, values = head >> 16, head & 0xFFFF
        # The upstream walk advances 2 + count words, so each record carries
        # one word after its values; its value is preserved as extra_word.
        if position + 2 + values > count:
            raise Reject("definition_int_extent", register=reg_index)
        ints.append(
            {
                "register_index": reg_index,
                "count": values,
                "values": table[position + 1 : position + 1 + values],
                "extra_word": table[position + 1 + values],
            }
        )
        position += 2 + values
    return {
        "header": header,
        "float": floats,
        "int4": ints,
        "trailing_words": table[position:],
    }


def decode_instructions(code):
    """Decode control-flow exec clauses and classify each instruction slot."""
    if not code or len(code) % 12:
        raise Reject("microcode_extent", size=len(code))
    slots = len(code) // 12
    words = struct.unpack(f">{len(code) // 4}I", code)
    boundary, pair = slots, 0
    kinds, execs, targets = {}, [], []
    while pair < boundary:
        w0, w1, w2 = words[pair * 3 : pair * 3 + 3]
        for cf in (w0 | (w1 & 0xFFFF) << 32, w1 >> 16 | w2 << 16):
            opcode = cf >> 44
            if opcode in CF_TARGET_OPCODES:
                targets.append((opcode, cf & 0x1FFF))
            if opcode not in EXEC_OPCODES:
                continue
            address, count, sequence = cf & 4095, (cf >> 12) & 7, (cf >> 16) & 4095
            if address <= pair or address + count > slots:
                raise Reject("exec_clause_extent", address=address, count=count)
            boundary = min(boundary, address)
            execs.append([opcode, address, count, sequence])
            for step in range(count):
                slot = address + step
                if (sequence >> (step * 2)) & 1:
                    kind = "vfetch" if words[slot * 3] & 31 == 0 else "tfetch"
                else:
                    kind = "alu"
                if kinds.setdefault(slot, kind) != kind:
                    kinds[slot] = "ambiguous"
        pair += 1
    for opcode, target in targets:
        limit = boundary * 2 - (opcode in CF_INSTRUCTION_TARGETS)
        if target > limit:
            raise Reject("control_flow_target", target=target, cf_slots=boundary)
    for slot in range(boundary):
        kinds[slot] = "cf"
    return {
        "words": words,
        "cf_slots": boundary,
        "kinds": kinds,
        "execs": execs,
        "targets": [list(t) for t in targets],
    }


def vfetch_record(words, slot):
    triple = words[slot * 3 : slot * 3 + 3]
    fields = {
        name: (triple[lane] >> shift) & ((1 << width) - 1)
        for lane, name, shift, width in VFETCH_FIELDS
    }
    return {"slot": slot, "words": triple, "fields": fields}


def parse_stage(data, shader_offset, virtual, physical_size, stage):
    minimum = 9 if stage == "vs" else 8
    if shader_offset < HEADER_BYTES or shader_offset + minimum * 4 > virtual:
        raise Reject("stage_metadata_extent", offset=shader_offset)
    available = (virtual - shader_offset) // 4
    meta = u32_run(data, shader_offset, minimum, virtual, "stage_metadata_extent")
    physical_offset, size = meta[0], meta[1]
    if physical_offset % 4 or size % 4 or size == 0:
        raise Reject("microcode_alignment", offset=physical_offset, size=size)
    if physical_offset + size > physical_size:
        raise Reject("microcode_extent", offset=physical_offset, size=size)
    start = virtual + physical_offset
    code = data[start : start + size]
    decoded = decode_instructions(code)
    count = (meta[5] >> 5) & 0x1F
    record = {
        "header": meta,
        "physical_offset": physical_offset,
        "microcode_size": size,
        "interpolator_info": meta[5],
    }

    def run(first, length, reason):
        if first + length > available:
            raise Reject(reason, first=first, length=length)
        return u32_run(data, shader_offset + first * 4, length, virtual, reason)

    if stage == "ps":
        record["outputs"] = meta[7]
        record["interpolators"] = [
            interpolator(w) for w in run(8, count, "interpolator_extent")
        ]
    else:
        skipped, elements = meta[6], meta[7]
        record["field18_words"] = run(9, skipped, "fetch_record_extent")
        record["vertex_elements"] = [
            {
                "word": w,
                "address": w & 0xFFF,
                "usage": (w >> 12) & 0xF,
                "usage_index": (w >> 16) & 0xF,
            }
            for w in run(9 + skipped, elements, "fetch_record_extent")
        ]
        base = 9 + skipped + elements
        record["interpolators"] = [
            interpolator(w) for w in run(base, count, "interpolator_extent")
        ]
        slots = len(code) // 12
        for element in record["vertex_elements"]:
            if element["address"] >= slots:
                raise Reject("vertex_element_target", address=element["address"])
        record["linkage_lists"] = linkage_lists(
            data,
            shader_offset,
            virtual,
            base,
            record["interpolators"],
            available,
            slots,
        )
        kinds = decoded["kinds"]
        record["vertex_elements_without_vfetch"] = [
            e["address"]
            for e in record["vertex_elements"]
            if kinds.get(e["address"]) != "vfetch"
        ]
    return record, code, decoded


def interpolator(word):
    return {
        "word": word,
        "usage_index": word & 0xF,
        "usage": (word >> 4) & 0xF,
        "register": (word >> 8) & 0xF,
        "list_index": (word >> 16) & 0xFFF,
    }


def linkage_lists(data, shader_offset, virtual, base, interpolators, available, slots):
    """Walk each list as the guest does; each entry names an instruction slot."""
    lists = []
    first = base + len(interpolators)
    for item in interpolators:
        values = []
        for step in range(MAX_LIST_WORDS):
            index = first + item["list_index"] + step
            if index >= available:
                raise Reject("linkage_list_unterminated", list_index=item["list_index"])
            value = u32(data, shader_offset + index * 4, virtual, "linkage_extent")
            if value & 0xFFF >= slots:
                raise Reject("linkage_target_extent", target=value & 0xFFF)
            values.append(value)
            if value & 0x1000:
                break
        else:
            raise Reject("linkage_list_unterminated", list_index=item["list_index"])
        lists.append({"words": values, "terminated": True})
    return lists


def definition_identity(definitions):
    """Literal values and registers; physical offsets are layout, not meaning."""
    if definitions is None:
        return None
    return {
        "header": definitions["header"][:4],
        "float": [
            {k: v for k, v in item.items() if k != "physical_offset"}
            for item in definitions["float"]
        ],
        "int4": definitions["int4"],
        "trailing_words": definitions["trailing_words"],
    }


def parse_container(buf, start, limit):
    """Validate and parse one container candidate at buf[start:limit]."""
    if start < 0 or start + HEADER_BYTES > limit:
        raise Reject("header_truncated")
    head = struct.unpack_from(">9I", buf, start)
    stage = MAGICS.get(head[0])
    if stage is None:
        raise Reject("bad_flags", flags=head[0])
    virtual, physical = head[1], head[2]
    if virtual < HEADER_BYTES:
        raise Reject("virtual_size_below_header", virtual=virtual)
    if start + virtual + physical > limit:
        raise Reject("extent_exceeds_source", virtual=virtual, physical=physical)
    data = bytes(buf[start : start + virtual + physical])
    constants = None
    if head[4]:
        constants = parse_constant_table(data, head[4], virtual)
    definitions = None
    if head[5]:
        definitions = parse_definitions(data, head[5], virtual, virtual, physical)
    metadata, code, decoded = parse_stage(data, head[6], virtual, physical, stage)
    identity_source = {
        "stage": stage,
        "microcode": sha256_hex(code),
        "metadata": metadata["header"][2:],
        "field18_words": metadata.get("field18_words"),
        "vertex_elements": [e["word"] for e in metadata.get("vertex_elements", [])],
        "interpolators": [i["word"] for i in metadata["interpolators"]],
        "linkage_lists": metadata.get("linkage_lists"),
        "definitions": definition_identity(definitions),
    }
    vfetch = (
        [
            vfetch_record(decoded["words"], s)
            for s in sorted(decoded["kinds"])
            if decoded["kinds"][s] == "vfetch"
        ]
        if stage == "vs"
        else []
    )
    return {
        "stage": stage,
        "container": {
            "sha256": sha256_hex(data),
            "length": len(data),
            "header": head,
            "constant_table": constants,
            "definition_offset": head[5],
        },
        "stage_record": {
            "stage": stage,
            "identity": canonical_digest(identity_source),
            "microcode_sha256": sha256_hex(code),
            "microcode_word_sha256": word_digest(code),
            "microcode_words": len(code) // 4,
            "metadata": metadata,
            "definitions": definitions,
            "control_flow": {
                "cf_slots": decoded["cf_slots"],
                "execs": decoded["execs"],
            },
            "vfetch": vfetch,
        },
        "code": code,
        "decoded": decoded,
        "microcode_offset": virtual + metadata["physical_offset"],
    }


def find_magics(buf, start, end):
    """Every byte offset in [start, end) holding a container magic."""
    position = start
    while True:
        found = buf.find(MAGIC_PREFIX, position, end)
        if found < 0:
            return
        if found + 4 <= end and buf[found + 3] in (0, 1):
            yield found
        position = found + 1


def parse_fpk_table(buf):
    """Return (name, offset, size) for each member of an FPK version 6 archive."""
    length = len(buf)
    if length < 14 or struct.unpack_from("<I", buf, 0)[0] != 6:
        raise ValueError("not an FPK version 6 archive")
    if bytes(buf[4:8]) != b"FPK_":
        raise ValueError("missing FPK signature")
    count = struct.unpack_from("<I", buf, 10)[0]
    if count > length // 20:
        raise ValueError("FPK entry count exceeds archive")
    position, members = 14, []
    for _ in range(count):
        if position + 4 > length:
            raise ValueError("FPK table truncated")
        name_length = struct.unpack_from("<I", buf, position)[0]
        if name_length > MAX_NAME:
            raise ValueError("FPK name too long")
        padded = (name_length + 3) & ~3
        if position + 4 + padded + 16 > length:
            raise ValueError("FPK table truncated")
        name = bytes(buf[position + 4 : position + 4 + padded])
        name = name.split(b"\0", 1)[0][:name_length].decode("latin-1")
        size, offset = struct.unpack_from("<II", buf, position + 4 + padded + 8)
        if offset + size > length:
            raise ValueError("FPK member outside archive")
        members.append((name, offset, size))
        position += 4 + padded + 16
    for name, offset, size in members:
        if size and offset < position:
            raise ValueError(f"FPK member {name} overlaps the header or table")
    return members


def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 24), b""):
            digest.update(block)
    return digest.hexdigest()


class Source:
    """A scannable source: whole-file ranges, or FPK member payload ranges."""

    def __init__(self, source_id, kind, name, buf, sha256, ranges, extra=None):
        self.record = {
            "id": source_id,
            "kind": kind,
            "name": name,
            "length": len(buf),
            "sha256": sha256,
        }
        self.record.update(extra or {})
        self.buf = buf
        self.ranges = ranges  # (start, end, member name or None, member index)
        self.occurrences = []
        self.rejected = []
        self.candidates = 0


def excluded_reason(cap):
    """Why a capture holds no container candidate, if it is one."""
    if cap.phase == "background":
        return None
    if not cap.complete:
        return f"incomplete_{cap.incomplete_reason or 'unspecified'}"
    return "failed_compile"


class GeneratedSource(Source):
    """The captured containers of one validated harness run."""

    def __init__(self, run):
        phases = ("boot", "generation", "background")
        self.record = {
            "id": f"generated:{run.label}",
            "kind": "generated",
            "name": run.label,
            "mode": run.mode,
            "manifest_sha256": run.manifest_sha256,
            "summary_sha256": run.summary_sha256,
            "captures": {
                phase: run.totals[phase]
                for phase in phases + (("run",) if run.mode == "run" else ())
            },
        }
        excluded = {}
        self.occurrences = []
        self.rejected = []
        self.candidates = 0
        for index in sorted(run.captures):
            cap = run.captures[index]
            if cap.parsed is None and cap.rejected is None:
                reason = excluded_reason(cap)
                if reason:
                    excluded[reason] = excluded.get(reason, 0) + 1
                continue
            self.candidates += 1
            where = {
                "source": self.record["id"],
                "capture_index": cap.index,
                "phase": cap.phase,
                "stage": cap.stage,
            }
            if cap.phase == "generation":
                words = run.descriptors[cap.descriptor].words
                where["descriptor_words"] = [f"0x{word:08X}" for word in words]
                where["pass_index"] = cap.pass_index
            else:
                if cap.phase != "run":
                    where["family"] = cap.family
                where["entry_function"] = cap.entry_function
                if run.mode == "run":
                    where["caller"] = cap.caller
            if cap.rejected is not None:
                digest = cap.container_sha256 or None
                self.rejected.append(
                    dict(where, container_sha256=digest, **cap.rejected)
                )
                continue
            where["length"] = cap.parsed["container"]["length"]
            where["container_sha256"] = cap.container_sha256
            self.occurrences.append((where, cap.parsed))
        self.record["excluded"] = dict(sorted(excluded.items()))


def load_checker():
    path = Path(__file__).resolve().with_name("check-generated-shader-coverage.py")
    spec = importlib.util.spec_from_file_location(
        "check_generated_shader_coverage", path
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_generated_sources(specs):
    """Sources for each [LABEL=]PATH run; the checker's loader validates them."""
    if not specs:
        return []
    checker = load_checker()
    labels, sources = set(), []
    for text in specs:
        label, path = checker.parse_run_spec(text)
        if label in labels:
            raise ValueError(f"duplicate generated run label: {label}")
        labels.add(label)
        try:
            run = checker.load_run(label, path, True)
        except (checker.InputError, OSError):
            raise
        except Exception as error:
            raise ValueError(
                f"generated run {label}: unusable input ({type(error).__name__})"
            ) from None
        issues = checker.summary_issues(run.summary)
        if issues:
            raise ValueError(
                f"generated run {label}: the summary is not clean ({', '.join(issues)})"
            )
        sources.append(GeneratedSource(run))
    return sources


def load_sources(args, stack):
    sources = []

    def open_map(path):
        handle = stack.enter_context(open(path, "rb"))
        return stack.enter_context(
            mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
        )

    for path in sorted(Path(args.fxobj_dir).glob("*.fxobj")):
        data = path.read_bytes()
        sources.append(
            Source(
                f"fxobj:{path.name}",
                "fxobj",
                path.name,
                data,
                sha256_hex(data),
                [(0, len(data), None, 0)],
            )
        )
    image = Path(args.image)
    data = image.read_bytes()
    sources.append(
        Source(
            f"image:{image.name}",
            "image",
            image.name,
            data,
            sha256_hex(data),
            [(0, len(data), None, 0)],
            {"image_base": args.image_base},
        )
    )
    for name in sorted(args.fpk, key=lambda n: (Path(n).name, str(n))):
        path = Path(name)
        buf = open_map(path)
        members = parse_fpk_table(buf)
        sources.append(
            Source(
                f"fpk:{path.name}",
                "fpk",
                path.name,
                buf,
                file_sha256(path),
                [(o, o + s, n, i) for i, (n, o, s) in enumerate(members)],
                {"member_count": len(members)},
            )
        )
    sources.sort(key=lambda source: source.record["id"])
    ids = [source.record["id"] for source in sources]
    if len(set(ids)) != len(ids):
        raise ValueError("duplicate source names")
    return sources


def scan_sources(sources):
    for source in sources:
        for start, end, member, index in source.ranges:
            for offset in find_magics(source.buf, start, end):
                source.candidates += 1
                where = {
                    "source": source.record["id"],
                    "source_offset": offset,
                    "container_offset": offset - start,
                }
                if member is not None:
                    where.update(
                        member=member,
                        member_index=index,
                        member_offset=start,
                        member_size=end - start,
                    )
                if source.record["kind"] == "image":
                    where["guest_address"] = source.record["image_base"] + offset
                try:
                    parsed = parse_container(source.buf, offset, end)
                except Reject as error:
                    source.rejected.append(
                        dict(where, reason=error.reason, detail=error.detail)
                    )
                    continue
                where["length"] = parsed["container"]["length"]
                where["container_sha256"] = parsed["container"]["sha256"]
                where["microcode_offset"] = offset + parsed["microcode_offset"]
                where["microcode_size"] = len(parsed["code"])
                source.occurrences.append((where, parsed))
        source.occurrences.sort(key=lambda item: item[0]["source_offset"])
        source.rejected.sort(key=lambda item: item["source_offset"])


def semantic_record(record):
    """The stage record without per-container physical placement."""
    metadata = {k: v for k, v in record["metadata"].items() if k != "physical_offset"}
    metadata["header"] = metadata["header"][1:]
    definitions = record["definitions"]
    if definitions is not None:
        definitions = dict(
            definitions,
            float=[
                {k: v for k, v in item.items() if k != "physical_offset"}
                for item in definitions["float"]
            ],
        )
    return dict(record, metadata=metadata, definitions=definitions)


OCCURRENCE_HIDDEN = ("length", "container_sha256")


class Corpus:
    def __init__(self, sources):
        self.containers = {}
        self.stages = {}
        self.microcode = {}
        for source in sources:
            for where, parsed in source.occurrences:
                self.add(where, parsed)

    def add(self, where, parsed):
        digest = parsed["container"]["sha256"]
        container = self.containers.setdefault(
            digest,
            dict(
                parsed["container"],
                stage=parsed["stage"],
                stage_identity=parsed["stage_record"]["identity"],
                layout={
                    "metadata": parsed["stage_record"]["metadata"],
                    "definitions": parsed["stage_record"]["definitions"],
                },
                occurrences=[],
            ),
        )
        container["occurrences"].append(
            {k: v for k, v in where.items() if k not in OCCURRENCE_HIDDEN}
        )
        record = parsed["stage_record"]
        stage = self.stages.setdefault(
            record["identity"], dict(semantic_record(record), container_sha256=[])
        )
        if digest not in stage["container_sha256"]:
            stage["container_sha256"].append(digest)
            stage["container_sha256"].sort()
        key = (parsed["stage"], record["microcode_sha256"])
        entry = self.microcode.get(key)
        if entry is None:
            entry = self.microcode[key] = {
                "stage": parsed["stage"],
                "sha256": record["microcode_sha256"],
                "decoded": parsed["decoded"],
                "identities": [],
            }
        if record["identity"] not in entry["identities"]:
            entry["identities"].append(record["identity"])
            entry["identities"].sort()


def panel_stage_paths(root):
    """Stage files of every `adapter` folder holding the panel pair, by stage."""
    found = {stage: [] for stage in PANEL_STAGE_FILES}
    for folder in sorted(root.rglob("adapter")):
        if not folder.is_dir():
            continue
        paths = {stage: folder / name for stage, name in PANEL_STAGE_FILES.items()}
        present = [stage for stage, path in paths.items() if path.is_file()]
        if not present:
            continue
        if len(present) != len(paths):
            raise ValueError(
                f"incomplete panel pair in {folder.relative_to(root).as_posix()}"
            )
        for stage, path in paths.items():
            found[stage].append(path)
    return found


def load_pack_stages(directory):
    """Every stage file under the pack sources, with an authoritative inventory."""
    root = Path(directory)
    if not root.is_dir():
        raise ValueError(f"pack sources is not a directory: {root}")
    stages = {}
    counts = {"vs": 0, "ps": 0}
    panel = panel_stage_paths(root)
    total = sum(1 for _ in root.rglob("*.ucode.be.bin")) + sum(map(len, panel.values()))
    for stage in ("vs", "ps"):
        for path in sorted(root.rglob(f"{stage}.ucode.be.bin")) + panel[stage]:
            counts[stage] += 1
            data = path.read_bytes()
            entry = stages.setdefault(
                (stage, sha256_hex(data)),
                {"stage": stage, "data": data, "locators": []},
            )
            entry["locators"].append(path.relative_to(root).as_posix())
    inventory = {
        "files": total,
        "vs_files": counts["vs"],
        "ps_files": counts["ps"],
        "unrecognized_files": total - counts["vs"] - counts["ps"],
        "distinct_stages": len(stages),
    }
    return stages, inventory


def field_names(words_pair, lane):
    pack, corpus = words_pair
    changed = pack ^ corpus
    return [
        name
        for field_lane, name, shift, width in VFETCH_FIELDS
        if field_lane == lane and (changed >> shift) & ((1 << width) - 1)
    ]


def classify_differences(pack_decoded, corpus_decoded):
    pack_words, corpus_words = pack_decoded["words"], corpus_decoded["words"]
    result = []
    for index, (mine, theirs) in enumerate(zip(pack_words, corpus_words)):
        if mine == theirs:
            continue
        slot, lane = divmod(index, 3)
        corpus_kind = corpus_decoded["kinds"].get(slot, "unreferenced")
        pack_kind = pack_decoded["kinds"].get(slot, "unreferenced")
        item = {
            "word": index,
            "slot": slot,
            "lane": lane,
            "pack": f"{mine:08X}",
            "corpus": f"{theirs:08X}",
            "xor": f"{mine ^ theirs:08X}",
            "corpus_kind": corpus_kind,
            "pack_kind": pack_kind,
            "class": corpus_kind if corpus_kind == pack_kind else "kind_mismatch",
        }
        if corpus_kind == "vfetch":
            item["fields"] = field_names((mine, theirs), lane)
        if corpus_kind == "alu" and lane == 0:
            item["export_involved"] = bool(((mine | theirs) >> 15) & 1)
        result.append(item)
    return result


def structural_key(decoded):
    return decoded["cf_slots"], decoded["words"][: decoded["cf_slots"] * 3]


def cover(pack_stages, corpus):
    by_size = collections.defaultdict(list)
    for entry in corpus.microcode.values():
        by_size[(entry["stage"], len(entry["decoded"]["words"]))].append(entry)
    rows = []
    for (stage, digest), pack in sorted(pack_stages.items()):
        row = {
            "stage": stage,
            "pack_sha256": digest,
            "locators": pack["locators"],
            "bytes": len(pack["data"]),
        }
        rows.append(row)
        if len(pack["data"]) % 4:
            row.update(status="unresolved", reason="pack_microcode_extent")
            continue
        row["pack_word_sha256"] = word_digest(pack["data"])
        try:
            decoded = decode_instructions(pack["data"])
        except Reject as error:
            row.update(status="unresolved", reason=error.reason)
            continue
        row["_decoded"] = decoded
        exact = corpus.microcode.get((stage, digest))
        if exact:
            identities = exact["identities"]
            row["corpus_identities"] = identities
            if len(identities) == 1:
                row["status"] = "exact"
            else:
                row.update(
                    status="ambiguous",
                    reason="identical_microcode_distinct_identities",
                    identity_containers={
                        i: corpus.stages[i]["container_sha256"] for i in identities
                    },
                )
            continue
        same_size = by_size.get((stage, len(pack["data"]) // 4), [])
        if not same_size:
            row.update(status="unresolved", reason="no_same_size_corpus_stage")
            continue
        key = structural_key(decoded)
        structural = [e for e in same_size if structural_key(e["decoded"]) == key]
        if not structural:
            row.update(
                status="unresolved",
                reason="same_size_candidates_differ_in_control_flow",
                same_size_count=len(same_size),
            )
            continue
        scored = []
        for entry in structural:
            diffs = classify_differences(decoded, entry["decoded"])
            fetch_only = all(d["class"] == "vfetch" for d in diffs)
            scored.append((not fetch_only, len(diffs), entry["sha256"], entry, diffs))
        scored.sort(key=lambda item: item[:3])
        best = scored[0]
        row.update(
            status="other_difference" if best[0] else "vertex_difference_only",
            candidate_microcode_sha256=best[2],
            candidate_identities=best[3]["identities"],
            candidate_count=len(structural),
            differing_dwords=best[1],
            differences=best[4],
            candidates=[
                {
                    "microcode_sha256": item[2],
                    "identities": item[3]["identities"],
                    "differing_dwords": item[1],
                    "fetch_only": not item[0],
                    "classes": dict(
                        sorted(collections.Counter(d["class"] for d in item[4]).items())
                    ),
                }
                for item in scored
            ],
            proof="unproven: linkage and fetch patching are not replayed",
        )
    return rows


def pattern_hits(source, pattern, order, spans):
    """Raw hits of one pattern inside the source's validated ranges."""
    hits = []
    for start, end, member, index in source.ranges:
        position = start
        while True:
            found = source.buf.find(pattern, position, end)
            if found < 0:
                break
            position = found + 1
            at = bisect.bisect_right(spans, (found, 1 << 62)) - 1
            if at >= 0 and spans[at][0] <= found < spans[at][1]:
                continue
            hit = {
                "source": source.record["id"],
                "offset": found,
                "byte_order": order,
                "guest_address": guest_address(source, found),
                "near_string": near_string(source.buf, found, start),
                "inside_container": container_at(source, found),
            }
            if member is not None:
                hit.update(
                    member=member,
                    member_index=index,
                    member_offset=start,
                    container_offset=found - start,
                )
            hits.append(hit)
    return hits


def window_hits(pack, sources, cache):
    """Search validated source ranges for raw code windows outside containers."""
    decoded = pack["_decoded"]
    words, kinds = decoded["words"], decoded["kinds"]
    clean = [
        s for s in range(decoded["cf_slots"], len(words) // 3) if kinds.get(s) == "alu"
    ]
    if len(clean) < 3:
        return []
    picks = sorted({clean[len(clean) // 3], clean[(2 * len(clean)) // 3]})
    hits = []
    for source in sources:
        spans = sorted(
            (w["microcode_offset"], w["microcode_offset"] + w["microcode_size"])
            for w, _ in source.occurrences
        )
        for slot in picks:
            chunk = words[slot * 3 : slot * 3 + 3]
            for order, pattern in (
                ("big", struct.pack(">3I", *chunk)),
                ("little", struct.pack("<3I", *chunk)),
            ):
                key = (source.record["id"], pattern)
                if key not in cache:
                    cache[key] = pattern_hits(source, pattern, order, spans)
                hits += [dict(hit, slot=slot) for hit in cache[key]]
    return hits


def guest_address(source, offset):
    base = source.record.get("image_base")
    return None if base is None else f"0x{base + offset:08X}"


def near_string(buf, offset, floor=0):
    window = bytes(buf[max(floor, offset - 512) : offset])
    runs = re.findall(rb"[\x20-\x7e]{6,}", window)
    return runs[-1].decode("ascii") if runs else None


def container_at(source, offset):
    for where, _ in source.occurrences:
        if where["source_offset"] <= offset < where["source_offset"] + where["length"]:
            return where["container_sha256"]
    return None


def slot_overlap(pack, corpus, limit=3):
    """Corpus stages sharing the most distinct code slots with the pack stage."""
    decoded = pack["_decoded"]
    words = decoded["words"]
    mine = {
        words[s * 3 : s * 3 + 3] for s in range(decoded["cf_slots"], len(words) // 3)
    }
    mine.discard((0, 0, 0))
    scored = []
    for (stage, digest), entry in corpus.microcode.items():
        if stage != pack["stage"]:
            continue
        other = entry["decoded"]["words"]
        theirs = {
            other[s * 3 : s * 3 + 3]
            for s in range(entry["decoded"]["cf_slots"], len(other) // 3)
        }
        shared = len(mine & theirs)
        if shared:
            scored.append((shared, digest, len(other)))
    scored.sort(key=lambda s: (-s[0], s[1]))
    return [
        {
            "microcode_sha256": digest,
            "shared_slots": shared,
            "pack_slots": len(mine),
            "corpus_words": size,
        }
        for shared, digest, size in scored[:limit]
    ]


def same_size_relatives(pack, corpus, limit=3):
    decoded = pack["_decoded"]
    scored = []
    for (stage, digest), entry in corpus.microcode.items():
        if stage != pack["stage"] or len(entry["decoded"]["words"]) != len(
            decoded["words"]
        ):
            continue
        diffs = classify_differences(decoded, entry["decoded"])
        same_flow = structural_key(entry["decoded"]) == structural_key(decoded)
        scored.append((len(diffs), digest, same_flow))
    scored.sort()
    return [
        {"microcode_sha256": d, "differing_dwords": n, "same_control_flow": f}
        for n, d, f in scored[:limit]
    ]


def add_leads(rows, pack_stages, corpus, sources, search_windows):
    cache = {}
    for row in rows:
        if row["status"] not in UNPROVEN:
            continue
        if "_decoded" not in row:
            continue
        pack = dict(pack_stages[(row["stage"], row["pack_sha256"])], stage=row["stage"])
        pack["_decoded"] = row["_decoded"]
        leads = {
            "same_size_relatives": same_size_relatives(pack, corpus),
            "slot_overlap_relatives": slot_overlap(pack, corpus),
        }
        if search_windows:
            leads["raw_window_hits"] = window_hits(pack, sources, cache)
        row["leads"] = leads


def same_names(have, want):
    return sorted(map(str.casefold, have)) == sorted(map(str.casefold, want))


def inventory_of(sources, args, pack):
    fxobj = [
        Path(s.record["name"]).stem for s in sources if s.record["kind"] == "fxobj"
    ]
    fpk = [s.record["name"] for s in sources if s.record["kind"] == "fpk"]
    expected_fxobj = [n for n in args.expected_fxobj.split(",") if n]
    expected_fpk = [n for n in args.expected_fpk.split(",") if n]
    pack_ok = (
        pack is not None
        and pack["files"] == args.expected_pack_files
        and pack["distinct_stages"] == args.expected_pack_stages
        and pack["unrecognized_files"] == 0
    )
    return {
        "fxobj_names": fxobj,
        "expected_fxobj": expected_fxobj,
        "image": [s.record["name"] for s in sources if s.record["kind"] == "image"],
        "fpk": fpk,
        "expected_fpk": expected_fpk,
        "pack": pack,
        "expected_pack_files": args.expected_pack_files,
        "expected_pack_stages": args.expected_pack_stages,
        "complete": same_names(fxobj, expected_fxobj)
        and same_names([Path(n).stem for n in fpk], expected_fpk)
        and pack_ok,
    }


def summarize(rows, corpus, sources, args, pack):
    inventory = inventory_of(sources, args, pack)
    counts = collections.Counter((r["stage"], r["status"]) for r in rows)
    statuses = collections.Counter(r["status"] for r in rows)
    distinct = collections.Counter(stage for stage, _ in corpus.microcode)
    identities = collections.Counter(s["stage"] for s in corpus.stages.values())
    return {
        "pack_stages": len(rows),
        "status": dict(sorted(statuses.items())),
        "status_by_stage": {f"{s}:{k}": v for (s, k), v in sorted(counts.items())},
        "distinct_microcode": dict(distinct),
        "distinct_identities": dict(identities),
        "containers": len(corpus.containers),
        "by_source_kind": kind_totals(sources),
        "by_family": family_totals(rows),
        "inventory": inventory,
        "coverage_evaluated": pack is not None,
        "coverage_complete": bool(rows)
        and inventory["complete"]
        and statuses.keys() <= {"exact"},
    }


def kind_totals(sources):
    totals = {}
    for source in sources:
        entry = totals.setdefault(
            source.record["kind"], {"candidates": 0, "accepted": 0, "distinct": set()}
        )
        entry["candidates"] += source.candidates
        entry["accepted"] += len(source.occurrences)
        entry["distinct"].update(w["container_sha256"] for w, _ in source.occurrences)
    return {
        kind: {**entry, "distinct": len(entry["distinct"])}
        for kind, entry in sorted(totals.items())
    }


def family_totals(rows):
    totals = collections.defaultdict(collections.Counter)
    for row in rows:
        for family in sorted({loc.split("/")[0] for loc in row["locators"]}):
            totals[family][f"{row['stage']}:{row['status']}"] += 1
    return {family: dict(sorted(c.items())) for family, c in sorted(totals.items())}


def source_summary(source):
    reasons = collections.Counter(r["reason"] for r in source.rejected)
    return {
        "candidates": source.candidates,
        "accepted": len(source.occurrences),
        "distinct_containers": len(
            {w["container_sha256"] for w, _ in source.occurrences}
        ),
        "rejected": dict(sorted(reasons.items())),
    }


def public_row(row):
    return {k: v for k, v in row.items() if not k.startswith("_")}


def write_report(output, sources, corpus, rows, summary, args):
    body = {
        "schema_version": SCHEMA_VERSION,
        "inputs": {
            "image_base": args.image_base,
            "pack_sources": str(args.pack_sources) if args.pack_sources else None,
            "inventory": summary["inventory"],
        },
        "sources": [dict(s.record, **source_summary(s)) for s in sources],
        "rejected_candidates": [r for s in sources for r in s.rejected],
        "containers": sorted(corpus.containers.values(), key=lambda c: c["sha256"]),
        "stages": sorted(corpus.stages.values(), key=lambda s: s["identity"]),
        "coverage": [public_row(r) for r in rows],
        "summary": summary,
    }
    (output / "corpus.json").write_text(
        json.dumps(body, indent=1, sort_keys=True) + "\n", encoding="ascii"
    )
    (output / "coverage.md").write_text(
        render_markdown(sources, rows, summary), encoding="ascii"
    )


def short(digest):
    return digest[:16]


def render_markdown(sources, rows, summary):
    lines = ["# Native shader corpus coverage", ""]
    lines.append(f"coverage_complete: {str(summary['coverage_complete']).lower()}")
    inventory = summary["inventory"]
    lines += [
        "",
        f"Inventory: {len(inventory['fxobj_names'])} fxobj (expected "
        f"{len(inventory['expected_fxobj'])}), image {inventory['image']}, "
        f"FPK {inventory['fpk']} (expected {inventory['expected_fpk']}), "
        f"pack {inventory['pack']} (expected {inventory['expected_pack_files']} "
        f"files, {inventory['expected_pack_stages']} stages); "
        f"complete: {str(inventory['complete']).lower()}.",
    ]
    if not summary["coverage_evaluated"]:
        lines.append("No pack sources were given: extraction only, no verdict.")
    lines.append("")
    lines += [
        "## Sources",
        "",
        "| Source | Candidates | Accepted | Distinct | Rejected |",
    ]
    lines.append("|---|---|---|---|---|")
    for source in sources:
        info = source_summary(source)
        rejected = ", ".join(f"{k}={v}" for k, v in info["rejected"].items()) or "-"
        lines.append(
            f"| {source.record['id']} | {info['candidates']} | {info['accepted']} "
            f"| {info['distinct_containers']} | {rejected} |"
        )
    lines += ["", "Totals by source kind:", ""]
    for kind, entry in summary["by_source_kind"].items():
        lines.append(
            f"- {kind}: {entry['candidates']} candidates, {entry['accepted']} "
            f"accepted, {entry['distinct']} distinct containers"
        )
    generated = [s.record for s in sources if s.record["kind"] == "generated"]
    if generated:
        lines += ["", "Generated runs:", ""]
        for record in generated:
            captures = ", ".join(f"{k}={v}" for k, v in record["captures"].items())
            excluded = ", ".join(f"{k}={v}" for k, v in record["excluded"].items())
            lines.append(
                f"- {record['id']}: captures {captures}; excluded {excluded or 'none'}"
            )
    lines += [
        "",
        f"Distinct containers: {summary['containers']}. "
        f"Distinct microcode: {summary['distinct_microcode']}. "
        f"Distinct translation identities: {summary['distinct_identities']}.",
        "",
        "## Pack coverage",
        "",
        f"Pack stage digests: {summary['pack_stages']}. Status: {summary['status']}.",
        "Only an exact match is complete; candidates stay unproven until the",
        "a linkage and fetch replay classifies each difference.",
        "",
    ]
    lines += ["Per pack source folder:", ""]
    for family, counts in summary["by_family"].items():
        lines.append(f"- {family}: {counts}")
    lines.append("")
    titles = {
        "ambiguous": "ambiguous: identical microcode, distinct identities",
        "vertex_difference_only": "unproven candidate: fetch dwords only",
        "other_difference": "unproven candidate: other differences",
        "unresolved": "unresolved",
    }
    for status, title in titles.items():
        chosen = [r for r in rows if r["status"] == status]
        if not chosen:
            continue
        lines += [f"### {title} ({len(chosen)})", ""]
        for row in chosen:
            lines += render_row(row)
        lines.append("")
    return "\n".join(lines) + "\n"


def render_row(row):
    head = f"- {row['stage']} {short(row['pack_sha256'])} ({row['bytes']} bytes)"
    lines = [head + f" in {len(row['locators'])} pack entries: {row['locators'][0]}"]
    if row["status"] == "ambiguous":
        for identity, containers in row["identity_containers"].items():
            lines.append(f"  identity {short(identity)} in containers {containers}")
        return lines
    if row["status"] == "unresolved":
        lines.append(f"  reason: {row['reason']}")
        for key, items in row.get("leads", {}).items():
            for item in items:
                lines.append(f"  lead {key}: {json.dumps(item, sort_keys=True)}")
        return lines
    lines.append(
        f"  candidate {short(row['candidate_microcode_sha256'])} of "
        f"{row['candidate_count']} structural; {row['differing_dwords']} differing dwords"
    )
    counts = collections.Counter(d["class"] for d in row["differences"])
    lines.append(f"  classes: {dict(sorted(counts.items()))}; unproven")
    for key, items in row.get("leads", {}).items():
        for item in items:
            lines.append(f"  lead {key}: {json.dumps(item, sort_keys=True)}")
    for diff in row["differences"][:64]:
        extra = diff.get("fields") or ("export" if diff.get("export_involved") else "")
        lines.append(
            f"  - word {diff['word']} slot {diff['slot']}.{diff['lane']} "
            f"{diff['pack']} vs {diff['corpus']} {diff['class']} {extra}".rstrip()
        )
    if len(row["differences"]) > 64:
        lines.append("  - remaining differences are listed in corpus.json")
    return lines


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fxobj-dir", required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--image-base", type=lambda v: int(v, 0), default=IMAGE_BASE)
    parser.add_argument("--fpk", action="append", default=[])
    parser.add_argument(
        "--generated-run",
        action="append",
        default=[],
        metavar="[LABEL=]PATH",
        help="harness output folder; the label defaults to the folder base name",
    )
    parser.add_argument("--pack-sources")
    parser.add_argument("--output", required=True, help="must not exist")
    parser.add_argument("--no-window-search", action="store_true")
    parser.add_argument(
        "--expected-fxobj",
        default=EXPECTED_FXOBJ,
        help="comma separated fxobj file stems the verdict requires",
    )
    parser.add_argument("--expected-pack-files", type=int, default=EXPECTED_PACK_FILES)
    parser.add_argument(
        "--expected-pack-stages", type=int, default=EXPECTED_PACK_STAGES
    )
    parser.add_argument(
        "--expected-fpk",
        default=EXPECTED_FPK,
        help="comma separated archive stems the verdict requires; empty for none",
    )
    return parser.parse_args(argv)


def run(args, stack):
    output = Path(args.output)
    if output.exists():
        print(f"error: output exists: {output}", file=sys.stderr)
        return 2
    started = time.monotonic()
    shipped = load_sources(args, stack)
    scan_sources(shipped)
    sources = sorted(
        shipped + load_generated_sources(args.generated_run),
        key=lambda source: source.record["id"],
    )
    corpus = Corpus(sources)
    rows, pack = [], None
    if args.pack_sources is not None:
        pack_stages, pack = load_pack_stages(args.pack_sources)
        rows = cover(pack_stages, corpus)
        add_leads(rows, pack_stages, corpus, shipped, not args.no_window_search)
    summary = summarize(rows, corpus, sources, args, pack)
    output.mkdir(parents=True)
    write_report(output, sources, corpus, rows, summary, args)
    print(json.dumps(summary, sort_keys=True))
    print(f"elapsed {time.monotonic() - started:.1f}s", file=sys.stderr)
    return 0 if summary["coverage_complete"] else 1


def main(argv=None):
    import contextlib

    args = parse_args(sys.argv[1:] if argv is None else argv)
    with contextlib.ExitStack() as stack:
        try:
            return run(args, stack)
        except (OSError, ValueError, RecursionError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2


if __name__ == "__main__":
    sys.exit(main())
