"""Synthetic checks for the native shader corpus extractor."""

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
import unittest.mock
from pathlib import Path

SPEC = importlib.util.spec_from_file_location(
    "extract_native_shaders",
    Path(__file__).resolve().parents[1] / "extract-native-shaders.py",
)
EXTRACT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(EXTRACT)

VS_FLAGS = 0x102A1101
PS_FLAGS = 0x102A1100


def exec_pair(count, sequence, second=0):
    """One control-flow slot: an exec-end clause at slot 1 and a second cf."""
    first = 1 | count << 12 | sequence << 16 | 2 << 44
    return [
        first & 0xFFFFFFFF,
        first >> 32 | (second & 0xFFFF) << 16,
        second >> 16,
    ]


def build_code(stage, alu_words, second_cf=0, vfetch=(0x1000, 0x20, 0x400)):
    """cf slot, a vfetch slot for a VS, then one ALU slot per word triple."""
    slots = [list(w) for w in alu_words]
    sequence = 0
    if stage == "vs":
        slots.insert(0, list(vfetch))
        sequence = 1
    code = exec_pair(len(slots), sequence, second_cf)
    for slot in slots:
        code += slot
    return code


def build_container(
    stage="vs",
    alu_words=((0x11111111, 0x22222222, 0x33333333),),
    floats=((0xFC, (0x3F800000, 0, 0, 0x40000000)),),
    ints=(),
    elements=(1,),
    interpolators=(0x3050,),
    tail=b"",
    constants=True,
    definitions=True,
    lists=(0x1000,),
    second_cf=0,
    literal_pad=0,
    struct_members=False,
    vfetch=(0x1000, 0x20, 0x400),
):
    """Assemble a synthetic big-endian container; returns (bytes, layout)."""
    code = build_code(stage, alu_words, second_cf, vfetch)
    literals = [0xDEAD0000 + n for n in range(literal_pad)]
    literals += [value for _, values in floats for value in values]
    physical = struct.pack(f">{len(literals)}I", *literals)
    code_offset = len(physical)
    physical += struct.pack(f">{len(code)}I", *code) + tail
    be = lambda *w: struct.pack(f">{len(w)}I", *w)  # noqa: E731
    table = be(28, 64, 0xFFFE0300, 1, 28, 0, 64)
    table += struct.pack(">IHHHHII", 64, 2, 0, 1, 0, 48, 0)
    counted, info = (1, 68) if struct_members else (0, 0)
    table += struct.pack(">HHHHHHI", 1, 3, 1, 4, 1, counted, info) + b"c0\0\0"
    if struct_members:
        table += struct.pack(">II", 64, 76)
        table += struct.pack(">HHHHHHI", 1, 3, 1, 4, 1, 0, 0)
    ct_blob = be(len(table)) + table if constants else b""
    def_words, where = [], literal_pad * 4
    for index, values in floats:
        def_words += [index << 16 | len(values), where]
        where += len(values) * 4
    def_words.append(0)
    for index, values in ints:
        def_words += [index << 16 | len(values), *values, 0xEE]
    def_words += [0, 0]
    def_blob = be(0, 1, 0, 0, len(def_words) * 4) + be(*def_words)
    if not definitions:
        def_blob = b""
    base = 36
    ct_offset = base if constants else 0
    def_offset = base + len(ct_blob) if definitions else 0
    shader_offset = base + len(ct_blob) + len(def_blob)
    info = len(interpolators) << 5
    if stage == "vs":
        meta = be(code_offset, len(code) * 4, 0x310003, 0, 0, info, 1, len(elements), 5)
        meta += be(0x290, *elements, *interpolators, *lists)
    else:
        meta = be(code_offset, len(code) * 4, 0x20000300, 0, 0, info, 0x3000F, 3)
        meta += be(*interpolators)
    virtual = shader_offset + len(meta)
    head = be(
        VS_FLAGS if stage == "vs" else PS_FLAGS,
        virtual,
        len(physical),
        0x24,
        ct_offset,
        def_offset,
        shader_offset,
        0,
        0,
    )
    data = head + ct_blob + def_blob + meta + physical
    layout = {
        "shader_offset": shader_offset,
        "ct_offset": ct_offset,
        "def_offset": def_offset,
        "virtual": virtual,
        "code_offset": virtual + code_offset,
        "code_words": len(code),
    }
    return data, layout


def patch(data, offset, value):
    result = bytearray(data)
    struct.pack_into(">I", result, offset, value)
    return bytes(result)


def parse(data, pad=0):
    return EXTRACT.parse_container(b"\xaa" * pad + data, pad, pad + len(data))


def reason_of(data, limit=None):
    with unittest.TestCase().assertRaises(EXTRACT.Reject) as caught:
        EXTRACT.parse_container(data, 0, len(data) if limit is None else limit)
    return caught.exception.reason


def fpk_archive(members):
    table = b""
    position = 14 + sum(20 + ((len(n) + 3) & ~3) for n, _ in members)
    payload = b""
    for name, data in members:
        raw = name.encode("ascii")
        table += struct.pack("<I", len(raw)) + raw.ljust((len(raw) + 3) & ~3, b"\0")
        table += struct.pack("<IIII", 0, 0, len(data), position + len(payload))
        payload += data
    head = struct.pack("<I", 6) + b"FPK_" + b"\0\0" + struct.pack("<I", len(members))
    return head + table + payload


class ContainerParseTests(unittest.TestCase):
    def test_valid_vertex_container(self):
        data, layout = build_container("vs")
        parsed = parse(data, pad=7)
        stage = parsed["stage_record"]
        self.assertEqual(parsed["stage"], "vs")
        self.assertEqual(parsed["container"]["length"], len(data))
        self.assertEqual(
            parsed["container"]["sha256"], hashlib.sha256(data).hexdigest()
        )
        self.assertEqual([v["slot"] for v in stage["vfetch"]], [1])
        self.assertEqual(stage["vfetch"][0]["fields"]["opcode"], 0)
        self.assertEqual(stage["metadata"]["vertex_elements"][0]["address"], 1)
        self.assertEqual(stage["metadata"]["vertex_elements_without_vfetch"], [])
        self.assertEqual(stage["metadata"]["interpolators"][0]["usage"], 5)
        self.assertEqual(stage["metadata"]["linkage_lists"][0]["terminated"], True)
        self.assertEqual(stage["definitions"]["float"][0]["register_index"], 0xFC)
        self.assertEqual(stage["definitions"]["float"][0]["values"][3], 0x40000000)
        self.assertEqual(
            parsed["container"]["constant_table"]["constants"][0]["name"], "c0"
        )
        self.assertEqual(len(parsed["code"]), layout["code_words"] * 4)
        raw = parsed["code"]
        swapped = struct.pack(
            f"<{len(raw) // 4}I", *struct.unpack(f">{len(raw) // 4}I", raw)
        )
        self.assertEqual(
            stage["microcode_word_sha256"], hashlib.sha256(swapped).hexdigest()
        )

    def test_valid_pixel_container(self):
        data, _ = build_container(
            "ps", interpolators=(0x3050, 0x1151), ints=((9000, (0x01020304,)),)
        )
        stage = parse(data)["stage_record"]
        self.assertEqual(stage["vfetch"], [])
        self.assertEqual(stage["metadata"]["outputs"], 3)
        self.assertEqual(
            [i["register"] for i in stage["metadata"]["interpolators"]], [0, 1]
        )
        self.assertEqual(stage["definitions"]["int4"][0]["values"], [0x01020304])

    def test_optional_tables_may_be_absent(self):
        data, _ = build_container("ps", constants=False, definitions=False)
        parsed = parse(data)
        self.assertIsNone(parsed["container"]["constant_table"])
        self.assertIsNone(parsed["stage_record"]["definitions"])

    def test_identity_separates_definitions_but_not_container_position(self):
        a, _ = build_container("vs")
        b, _ = build_container("vs", floats=((0xFC, (1, 2, 3, 4)),))
        pa, pb = parse(a), parse(b, pad=12)
        self.assertEqual(
            pa["stage_record"]["microcode_sha256"],
            pb["stage_record"]["microcode_sha256"],
        )
        self.assertNotEqual(
            pa["stage_record"]["identity"], pb["stage_record"]["identity"]
        )
        self.assertEqual(
            pa["stage_record"]["identity"], parse(a, pad=40)["stage_record"]["identity"]
        )

    def test_truncated_candidates_are_rejected(self):
        data, _ = build_container("vs")
        self.assertEqual(reason_of(data, len(data) - 1), "extent_exceeds_source")
        self.assertEqual(reason_of(data, 35), "header_truncated")
        self.assertEqual(reason_of(patch(data, 0, 0x102A1102)), "bad_flags")
        self.assertEqual(reason_of(patch(data, 4, 20)), "virtual_size_below_header")

    def test_out_of_bounds_offsets_are_rejected(self):
        data, layout = build_container("vs")
        virtual = layout["virtual"]
        cases = {
            "constant_table_offset": patch(data, 16, virtual),
            "constant_table_extent": patch(data, layout["ct_offset"], virtual),
            "definition_table_offset": patch(data, 20, virtual - 4),
            "definition_table_extent": patch(data, layout["def_offset"] + 16, 4000),
            "stage_metadata_extent": patch(data, 24, virtual - 8),
            "microcode_extent": patch(data, layout["shader_offset"], 0x1000),
            "microcode_alignment": patch(data, layout["shader_offset"] + 4, 10),
            "exec_clause_extent": patch(data, layout["code_offset"], 0xFFF),
            "fetch_record_extent": patch(data, layout["shader_offset"] + 28, 500),
            "definition_float_physical": patch(data, layout["def_offset"] + 24, 4096),
        }
        for reason, mutated in cases.items():
            with self.subTest(reason=reason):
                self.assertEqual(reason_of(mutated), reason)

    def test_constant_info_and_name_extents(self):
        data, layout = build_container("vs")
        table = layout["ct_offset"] + 4
        self.assertEqual(
            reason_of(patch(data, table + 12, 10000)), "constant_info_extent"
        )
        self.assertEqual(
            reason_of(patch(data, table + 28, 10000)), "constant_name_extent"
        )

    def test_unterminated_definition_lists_are_rejected(self):
        data, layout = build_container("ps")
        size_offset = layout["def_offset"] + 16
        self.assertEqual(
            reason_of(patch(data, size_offset, 12)), "definition_int_unterminated"
        )

    def test_integer_definitions_advance_two_plus_count_words(self):
        data, _ = build_container("ps", ints=((9000, (1, 2)), (9004, (3,))), floats=())
        ints = parse(data)["stage_record"]["definitions"]["int4"]
        self.assertEqual([i["values"] for i in ints], [[1, 2], [3]])
        self.assertEqual([i["register_index"] for i in ints], [9000, 9004])
        self.assertEqual([i["extra_word"] for i in ints], [0xEE, 0xEE])

    def test_vertex_element_and_linkage_targets_must_lie_in_microcode(self):
        beyond = reason_of(build_container("vs", elements=(0x3FF,))[0])
        self.assertEqual(beyond, "vertex_element_target")
        far = reason_of(build_container("vs", lists=(0x1000 | 0x0FF0,))[0])
        self.assertEqual(far, "linkage_target_extent")
        open_list = reason_of(build_container("vs", lists=(0x0001,))[0])
        self.assertEqual(open_list, "linkage_list_unterminated")
        two = build_container("vs", lists=(0x0001, 0x1002))[0]
        lists = parse(two)["stage_record"]["metadata"]["linkage_lists"]
        self.assertEqual(lists[0]["words"], [0x0001, 0x1002])

    def test_struct_members_are_validated_and_retained(self):
        data, layout = build_container("vs", struct_members=True)
        constant = parse(data)["container"]["constant_table"]["constants"][0]
        member = constant["type"]["members"][0]
        self.assertEqual(member["name"], "c0")
        self.assertEqual(member["type"]["columns"], 4)
        table = layout["ct_offset"] + 4
        info = table + 48 + 12
        self.assertEqual(reason_of(patch(data, info, 10000)), "constant_member_extent")
        self.assertEqual(reason_of(patch(data, info, 8)), "constant_member_extent")
        member_type = table + 68 + 4
        self.assertEqual(
            reason_of(patch(data, member_type, 10000)), "constant_type_extent"
        )
        self.assertEqual(
            reason_of(patch(data, member_type, 48)), "constant_type_extent"
        )

    def test_control_flow_targets_must_lie_in_the_cf_extent(self):
        jump = 11 << 44
        inside = build_container("ps", second_cf=jump | 2)[0]
        self.assertEqual(parse(inside)["stage_record"]["control_flow"]["cf_slots"], 1)
        for opcode in (7, 8, 9, 11):
            with self.subTest(opcode=opcode):
                outside = build_container("ps", second_cf=opcode << 44 | 3)[0]
                self.assertEqual(reason_of(outside), "control_flow_target")

    def test_call_and_loop_targets_may_not_sit_one_past_the_last_slot(self):
        past_end = 2
        for opcode in (7, 8, 9):
            with self.subTest(opcode=opcode):
                data = build_container("ps", second_cf=opcode << 44 | past_end)[0]
                self.assertEqual(reason_of(data), "control_flow_target")
                last = build_container("ps", second_cf=opcode << 44 | past_end - 1)[0]
                self.assertEqual(parse(last)["stage"], "ps")
        jump = build_container("ps", second_cf=11 << 44 | past_end)[0]
        self.assertEqual(parse(jump)["stage"], "ps")

    def test_member_type_pointers_may_not_enter_the_header_or_info_records(self):
        data, layout = build_container("vs", struct_members=True)
        member_type = layout["ct_offset"] + 4 + 68 + 4
        for target in (12, 0, 24, 32, 44):
            with self.subTest(target=target):
                self.assertEqual(
                    reason_of(patch(data, member_type, target)),
                    "constant_type_overlap",
                )

    def test_physical_placement_is_kept_per_container(self):
        a, _ = build_container("vs")
        b, _ = build_container("vs", literal_pad=5)
        source = EXTRACT.Source(
            "fxobj:t", "fxobj", "t", a + b, "0" * 64, [(0, len(a + b), None, 0)]
        )
        EXTRACT.scan_sources([source])
        corpus = EXTRACT.Corpus([source])
        self.assertEqual(len(corpus.stages), 1)
        self.assertEqual(len(corpus.containers), 2)
        stage = next(iter(corpus.stages.values()))
        self.assertNotIn("physical_offset", stage["metadata"])
        self.assertNotIn("physical_offset", stage["definitions"]["float"][0])
        self.assertEqual(len(stage["container_sha256"]), 2)
        offsets = {
            c["layout"]["definitions"]["float"][0]["physical_offset"]
            for c in corpus.containers.values()
        }
        self.assertEqual(offsets, {0, 20})
        starts = {
            c["layout"]["metadata"]["physical_offset"]
            for c in corpus.containers.values()
        }
        self.assertEqual(len(starts), 2)

    def test_literal_offsets_stay_in_the_manifest_not_the_identity(self):
        plain = parse(build_container("vs")[0])["stage_record"]
        shifted = parse(build_container("vs", literal_pad=5)[0])["stage_record"]
        self.assertEqual(plain["identity"], shifted["identity"])
        self.assertEqual(plain["definitions"]["float"][0]["physical_offset"], 0)
        self.assertEqual(shifted["definitions"]["float"][0]["physical_offset"], 20)
        changed = build_container(
            "vs", floats=((0xFD, (0x3F800000, 0, 0, 0x40000000)),)
        )
        self.assertNotEqual(
            plain["identity"], parse(changed[0])["stage_record"]["identity"]
        )


class ScanTests(unittest.TestCase):
    def scan(self, buf, ranges=None, kind="fxobj"):
        source = EXTRACT.Source(
            f"{kind}:t",
            kind,
            "t",
            buf,
            "0" * 64,
            ranges or [(0, len(buf), None, 0)],
            {"image_base": EXTRACT.IMAGE_BASE},
        )
        EXTRACT.scan_sources([source])
        return source

    def test_every_byte_offset_is_searched(self):
        data, _ = build_container("ps")
        source = self.scan(b"abc" + data + b"\1" + data)
        self.assertEqual(
            [w["source_offset"] for w, _ in source.occurrences],
            [3, 3 + len(data) + 1],
        )

    def test_nested_magic_does_not_bound_the_outer_container(self):
        inner, _ = build_container("ps")
        fake = bytes.fromhex("102a1101") + b"\0" * 8
        outer, _ = build_container("vs", tail=b"\0\0" + inner + fake)
        source = self.scan(outer)
        found = {w["source_offset"]: w["length"] for w, _ in source.occurrences}
        self.assertEqual(found[0], len(outer))
        self.assertEqual(len(found), 2)
        self.assertEqual(source.candidates, 3)
        self.assertEqual([r["reason"] for r in source.rejected], ["header_truncated"])
        self.assertEqual(source.rejected[0]["source_offset"], len(outer) - len(fake))

    def test_fpk_member_boundaries_bound_each_scan(self):
        whole, _ = build_container("vs")
        first, second = whole[: len(whole) // 2], whole[len(whole) // 2 :]
        archive = fpk_archive(
            [
                ("a.bin", b"\0\0\0" + whole),
                ("b.bin", first),
                ("c.bin", second + whole),
            ]
        )
        members = EXTRACT.parse_fpk_table(archive)
        ranges = [(o, o + s, n, i) for i, (n, o, s) in enumerate(members)]
        source = self.scan(archive, ranges, "fpk")
        reasons = sorted(r["reason"] for r in source.rejected)
        self.assertEqual(reasons, ["extent_exceeds_source"])
        self.assertEqual(source.rejected[0]["member"], "b.bin")
        accepted = {w["member"]: w for w, _ in source.occurrences}
        self.assertEqual(set(accepted), {"a.bin", "c.bin"})
        self.assertEqual(accepted["a.bin"]["container_offset"], 3)
        self.assertEqual(
            accepted["a.bin"]["source_offset"],
            accepted["a.bin"]["member_offset"] + 3,
        )
        self.assertEqual(accepted["c.bin"]["container_offset"], len(second))

    def test_fpk_payload_must_not_overlap_the_table(self):
        archive = fpk_archive([("a.bin", b"1234")])
        record = 14 + 4 + 8 + 8
        for offset in (0, 13, record):
            broken = archive[: record + 4] + struct.pack("<I", offset)
            broken += archive[record + 8 :]
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                EXTRACT.parse_fpk_table(broken)
        empty = archive[:record] + struct.pack("<I", 0) + archive[record + 4 :]
        empty = empty[: record + 4] + struct.pack("<I", 0) + empty[record + 8 :]
        self.assertEqual(EXTRACT.parse_fpk_table(empty), [("a.bin", 0, 0)])

    def test_fpk_table_is_checked(self):
        archive = fpk_archive([("a.bin", b"1234")])
        self.assertEqual(
            EXTRACT.parse_fpk_table(archive), [("a.bin", len(archive) - 4, 4)]
        )
        for broken in (
            archive[:-1],
            b"\x07" + archive[1:],
            archive[:4] + b"XXXX" + archive[8:],
            archive[:10] + struct.pack("<I", 99) + archive[14:],
        ):
            with self.subTest(size=len(broken)), self.assertRaises(ValueError):
                EXTRACT.parse_fpk_table(broken)


def quiet_main(argv):
    with (
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        return EXTRACT.main(argv)


class CommandTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "fx").mkdir()
        (self.root / "pack").mkdir()

    def write_pack(self, name, stage, code):
        folder = self.root / "pack" / name
        folder.mkdir()
        (folder / f"{stage}.ucode.be.bin").write_bytes(
            struct.pack(f">{len(code)}I", *code)
        )

    def flags(self, fxobj=None, files=None, stages=None):
        """Pin the inventory flags to what the synthetic folders hold."""
        names = fxobj or [p.stem for p in sorted((self.root / "fx").glob("*.fxobj"))]
        found = list((self.root / "pack").rglob("*.ucode.be.bin"))
        distinct = {p.read_bytes() for p in found}
        return [
            "--expected-fxobj", ",".join(names),
            "--expected-fpk", "",
            "--expected-pack-files", str(len(found) if files is None else files),
            "--expected-pack-stages", str(len(distinct) if stages is None else stages),
        ]  # fmt: skip

    def run_tool(self, extra=()):
        output = self.root / f"out{len(list(self.root.glob('out*')))}"
        code = quiet_main(
            [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--pack-sources", str(self.root / "pack"),
                "--output", str(output),
                *self.flags(),
                *extra,
            ]
        )  # fmt: skip
        return code, output

    def test_coverage_statuses_and_exit_code(self):
        vs, _ = build_container("vs")
        ps, _ = build_container("ps", alu_words=((1, 2, 3), (4, 5, 6)))
        vs_other, _ = build_container("vs", floats=((0xFC, (9, 9, 9, 9)),))
        (self.root / "fx" / "a.fxobj").write_bytes(b"xx" + vs + vs_other + ps)
        (self.root / "image.bin").write_bytes(b"\0" * 16 + vs)
        vs_code = build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        patched = list(vs_code)
        patched[4] = 0x55555555
        alu_changed = list(vs_code)
        alu_changed[8] = 0x7
        self.write_pack("exact", "vs", vs_code)
        self.write_pack("fetch", "vs", patched)
        self.write_pack("alu", "vs", alu_changed)
        self.write_pack("grown", "vs", build_code("vs", [(1, 1, 1), (2, 2, 2)]))
        self.write_pack("ps", "ps", build_code("ps", [(1, 2, 3), (4, 5, 7)]))
        self.write_pack("psexact", "ps", build_code("ps", [(1, 2, 3), (4, 5, 6)]))
        code, output = self.run_tool(["--no-window-search"])
        self.assertEqual(code, 1)
        report = json.loads((output / "corpus.json").read_text())
        rows = {r["locators"][0].split("/")[0]: r for r in report["coverage"]}
        self.assertEqual(rows["exact"]["status"], "ambiguous")
        self.assertEqual(len(rows["exact"]["corpus_identities"]), 2)
        self.assertEqual(len(rows["exact"]["identity_containers"]), 2)
        self.assertEqual(rows["psexact"]["status"], "exact")
        self.assertEqual(rows["fetch"]["status"], "vertex_difference_only")
        self.assertEqual(rows["fetch"]["differences"][0]["slot"], 1)
        self.assertIn("dst_swizzle", rows["fetch"]["differences"][0]["fields"])
        self.assertEqual(rows["alu"]["status"], "other_difference")
        self.assertEqual(rows["alu"]["differences"][0]["class"], "alu")
        self.assertEqual(rows["grown"]["status"], "unresolved")
        self.assertEqual(rows["grown"]["reason"], "no_same_size_corpus_stage")
        self.assertEqual(rows["ps"]["status"], "other_difference")
        self.assertFalse(report["summary"]["coverage_complete"])
        markdown = (output / "coverage.md").read_text()
        self.assertIn("unproven candidate: fetch dwords only", markdown)
        self.assertIn("ambiguous: identical microcode", markdown)
        counts = {s["id"]: s for s in report["sources"]}
        self.assertEqual(counts["fxobj:a.fxobj"]["accepted"], 3)
        self.assertEqual(counts["image:image.bin"]["distinct_containers"], 1)
        self.assertEqual(len(report["containers"]), 3)
        shared = [c for c in report["containers"] if len(c["occurrences"]) == 2]
        self.assertEqual(len(shared), 1)
        identities = {s["identity"] for s in report["stages"] if s["stage"] == "vs"}
        microcode = {
            s["microcode_sha256"] for s in report["stages"] if s["stage"] == "vs"
        }
        self.assertEqual((len(identities), len(microcode)), (2, 1))

    def test_complete_coverage_exits_zero_and_output_must_be_new(self):
        vs, _ = build_container("vs")
        (self.root / "fx" / "a.fxobj").write_bytes(vs)
        (self.root / "image.bin").write_bytes(b"")
        self.write_pack(
            "one", "vs", build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        )
        code, output = self.run_tool()
        self.assertEqual(code, 0)
        self.assertTrue((output / "coverage.md").is_file())
        again = quiet_main(
            [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--output", str(output),
            ]
        )  # fmt: skip
        self.assertEqual(again, 2)

    def test_unresolved_stage_reports_raw_window_lead(self):
        (self.root / "fx" / "a.fxobj").write_bytes(b"")
        alu = [(n, n + 100, n + 200) for n in range(1, 7)]
        code = build_code("ps", alu)
        raw = struct.pack(f">{len(code)}I", *code)
        (self.root / "image.bin").write_bytes(
            b"\0" * 8 + b"shared_effect_name\0" + raw[12:] + b"\0" * 8
        )
        self.write_pack("lost", "ps", code)
        status, output = self.run_tool()
        self.assertEqual(status, 1)
        row = json.loads((output / "corpus.json").read_text())["coverage"][0]
        self.assertEqual(row["status"], "unresolved")
        hit = row["leads"]["raw_window_hits"][0]
        self.assertEqual(hit["source"], "image:image.bin")
        self.assertEqual(hit["near_string"], "shared_effect_name")
        self.assertEqual(hit["byte_order"], "big")
        self.assertTrue(hit["guest_address"].startswith("0x8200"))

    def test_verdict_needs_pack_sources_and_the_expected_inventory(self):
        vs, _ = build_container("vs")
        (self.root / "fx" / "a.fxobj").write_bytes(vs)
        (self.root / "image.bin").write_bytes(b"")
        self.write_pack(
            "one", "vs", build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        )
        common = ["--fxobj-dir", str(self.root / "fx"), "--image"]
        common += [str(self.root / "image.bin")]
        out = self.root / "extract-only"
        self.assertEqual(quiet_main([*common, "--output", str(out)]), 1)
        report = json.loads((out / "corpus.json").read_text())
        summary = report["summary"]
        self.assertFalse(summary["coverage_complete"])
        self.assertFalse(summary["coverage_evaluated"])
        self.assertEqual(summary["inventory"]["fxobj_names"], ["a"])
        self.assertEqual(report["inputs"]["inventory"]["image"], ["image.bin"])
        self.assertIn("extraction only", (out / "coverage.md").read_text())
        partial = self.root / "partial"
        pack = ["--pack-sources", str(self.root / "pack")]
        self.assertEqual(quiet_main([*common, *pack, "--output", str(partial)]), 1)
        report = json.loads((partial / "corpus.json").read_text())
        self.assertEqual(report["summary"]["status"], {"exact": 1})
        self.assertFalse(report["summary"]["inventory"]["complete"])
        self.assertFalse(report["summary"]["coverage_complete"])

    def test_arbitrary_names_and_a_partial_pack_inventory_are_incomplete(self):
        vs, _ = build_container("vs")
        (self.root / "fx" / "a.fxobj").write_bytes(vs)
        (self.root / "image.bin").write_bytes(b"")
        code = build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        self.write_pack("one", "vs", code)
        self.assertEqual(self.run_tool()[0], 0)
        wrong_name = self.flags(fxobj=["CivCon_Borders"])
        for label, flags in (
            ("name", wrong_name),
            ("files", self.flags(files=2)),
            ("stages", self.flags(stages=2)),
        ):
            output = self.root / f"pinned-{label}"
            args = ["--fxobj-dir", str(self.root / "fx")]
            args += ["--image", str(self.root / "image.bin")]
            args += ["--pack-sources", str(self.root / "pack")]
            args += ["--output", str(output), *flags]
            with self.subTest(label=label):
                self.assertEqual(quiet_main(args), 1)
                summary = json.loads((output / "corpus.json").read_text())["summary"]
                self.assertEqual(summary["status"], {"exact": 1})
                self.assertFalse(summary["inventory"]["complete"])
                self.assertFalse(summary["coverage_complete"])
        stray = self.root / "pack" / "one" / "extra.ucode.be.bin"
        stray.write_bytes(b"\0" * 12)
        code, output = self.run_tool()
        summary = json.loads((output / "corpus.json").read_text())["summary"]
        self.assertEqual(summary["inventory"]["pack"]["unrecognized_files"], 1)
        self.assertEqual(code, 1)

    def test_pack_sources_path_errors_differ_from_an_omitted_argument(self):
        (self.root / "fx" / "a.fxobj").write_bytes(b"")
        (self.root / "image.bin").write_bytes(b"")
        output = self.root / "missing-out"
        status = quiet_main(
            [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--pack-sources", str(self.root / "no-such-folder"),
                "--output", str(output),
            ]
        )  # fmt: skip
        self.assertEqual(status, 2)
        self.assertFalse(output.exists())
        code, empty = self.run_tool()
        self.assertEqual(code, 1)
        summary = json.loads((empty / "corpus.json").read_text())["summary"]
        self.assertTrue(summary["coverage_evaluated"])
        self.assertEqual(summary["pack_stages"], 0)

    def write_panel(self, folder, names):
        directory = self.root / "pack" / folder
        directory.mkdir(parents=True)
        for number, name in enumerate(names):
            code = build_code("vs", [(number + 1, 2, 3)])
            (directory / name).write_bytes(struct.pack(f">{len(code)}I", *code))

    def test_panel_pair_is_read_as_the_vs_and_ps_stage(self):
        self.write_pack("one", "vs", build_code("vs", [(9, 9, 9)]))
        names = ["vs-patched.be.bin", "ps.be.bin", "vs-source.be.bin"]
        self.write_panel("native-x/adapter", names + ["ps-header.be.bin"])
        stages, inventory = EXTRACT.load_pack_stages(self.root / "pack")
        found = {
            (k[0]): e["locators"]
            for k, e in stages.items()
            if "adapter" in e["locators"][0]
        }
        self.assertEqual(
            found,
            {
                "vs": ["native-x/adapter/vs-patched.be.bin"],
                "ps": ["native-x/adapter/ps.be.bin"],
            },
        )
        self.assertEqual(
            inventory,
            {
                "files": 3,
                "vs_files": 2,
                "ps_files": 1,
                "unrecognized_files": 0,
                "distinct_stages": 3,
            },
        )

    def test_panel_half_pair_is_refused(self):
        for number, name in enumerate(("vs-patched.be.bin", "ps.be.bin")):
            with self.subTest(name=name):
                self.write_panel(f"half{number}/adapter", [name])
                with self.assertRaisesRegex(ValueError, "incomplete panel pair"):
                    EXTRACT.load_pack_stages(self.root / "pack")
                (self.root / "pack" / f"half{number}" / "adapter" / name).unlink()

    def test_panel_names_outside_an_adapter_folder_are_not_stages(self):
        self.write_panel("native-x/other", ["vs-patched.be.bin", "ps.be.bin"])
        stages, inventory = EXTRACT.load_pack_stages(self.root / "pack")
        self.assertEqual((stages, inventory["files"]), ({}, 0))

    def test_leads_are_recorded_for_fetch_only_rows_too(self):
        alu = [(n, n + 100, n + 200) for n in range(1, 7)]
        candidate, _ = build_container("vs", alu_words=alu)
        (self.root / "fx" / "a.fxobj").write_bytes(candidate)
        code = build_code("vs", alu)
        code[4] ^= 0x10
        raw = struct.pack(f">{len(code)}I", *code)
        (self.root / "image.bin").write_bytes(b"\0" * 4 + b"x_label\0" + raw[24:])
        self.write_pack("fetch", "vs", code)
        status, output = self.run_tool()
        self.assertEqual(status, 1)
        row = json.loads((output / "corpus.json").read_text())["coverage"][0]
        self.assertEqual(row["status"], "vertex_difference_only")
        self.assertEqual(row["leads"]["raw_window_hits"][0]["near_string"], "x_label")

    def test_other_difference_rows_get_leads_and_unproven_wording(self):
        alu = [(n, n + 100, n + 200) for n in range(1, 7)]
        candidate, _ = build_container("ps", alu_words=alu)
        (self.root / "fx" / "a.fxobj").write_bytes(candidate)
        code = build_code("ps", alu)
        code[12] ^= 0xFF
        raw = struct.pack(f">{len(code)}I", *code)
        (self.root / "image.bin").write_bytes(b"\0" * 4 + b"label_text\0" + raw[24:])
        self.write_pack("near", "ps", code)
        status, output = self.run_tool()
        self.assertEqual(status, 1)
        row = json.loads((output / "corpus.json").read_text())["coverage"][0]
        self.assertEqual(row["status"], "other_difference")
        self.assertTrue(row["proof"].startswith("unproven"))
        self.assertIn("same_size_relatives", row["leads"])
        self.assertEqual(
            row["leads"]["raw_window_hits"][0]["source"], "image:image.bin"
        )
        text = (output / "coverage.md").read_text()
        self.assertIn("unproven candidate: other differences", text)

    def test_fetch_only_candidate_beats_a_closer_alu_candidate(self):
        base = build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        pack = list(base)
        pack[4] ^= 0x0F0F
        pack[5] ^= 0x0001
        fetch_only, _ = build_container("vs")
        closer, _ = build_container(
            "vs",
            alu_words=((0x11111111, 0x22222222, 0x33333333 ^ 7),),
            vfetch=tuple(pack[3:6]),
        )
        (self.root / "fx" / "a.fxobj").write_bytes(closer + fetch_only)
        (self.root / "image.bin").write_bytes(b"")
        self.write_pack("p", "vs", pack)
        status, output = self.run_tool(["--no-window-search"])
        self.assertEqual(status, 1)
        row = json.loads((output / "corpus.json").read_text())["coverage"][0]
        self.assertEqual(row["status"], "vertex_difference_only")
        self.assertEqual(row["differing_dwords"], 2)
        self.assertIn("same_size_relatives", row["leads"])
        self.assertEqual(len(row["candidates"]), 2)
        by_flag = {c["fetch_only"]: c["differing_dwords"] for c in row["candidates"]}
        self.assertEqual(by_flag, {True: 2, False: 1})

    def test_family_counts_include_every_referencing_folder(self):
        vs, _ = build_container("vs")
        (self.root / "fx" / "a.fxobj").write_bytes(vs)
        (self.root / "image.bin").write_bytes(b"")
        code = build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        self.write_pack("alpha", "vs", code)
        self.write_pack("beta", "vs", code)
        _, output = self.run_tool()
        summary = json.loads((output / "corpus.json").read_text())["summary"]
        self.assertEqual(summary["pack_stages"], 1)
        self.assertEqual(
            summary["by_family"],
            {"alpha": {"vs:exact": 1}, "beta": {"vs:exact": 1}},
        )

    def test_window_search_stays_inside_fpk_members_and_names_them(self):
        alu = [(n, n + 100, n + 200) for n in range(1, 7)]
        code = build_code("ps", alu)
        raw = struct.pack(f">{len(code)}I", *code)
        pieces = [(f"p{i}.bin", raw[i : i + 8]) for i in range(0, len(raw), 8)]
        archive = fpk_archive([*pieces, ("hit.bin", b"names\0" + raw)])
        (self.root / "fx").mkdir(exist_ok=True)
        (self.root / "image.bin").write_bytes(b"")
        (self.root / "a.FPK").write_bytes(archive)
        self.write_pack("lost", "ps", code)
        output = self.root / "fpk-out"
        status = quiet_main(
            [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--fpk", str(self.root / "a.FPK"),
                "--pack-sources", str(self.root / "pack"),
                "--output", str(output),
            ]
        )  # fmt: skip
        self.assertEqual(status, 1)
        row = json.loads((output / "corpus.json").read_text())["coverage"][0]
        hits = row["leads"]["raw_window_hits"]
        self.assertEqual({h["member"] for h in hits}, {"hit.bin"})
        self.assertEqual(hits[0]["container_offset"], 6 + hits[0]["slot"] * 12)

    def test_argument_order_does_not_change_the_report(self):
        vs, _ = build_container("vs")
        ps, _ = build_container("ps")
        (self.root / "image.bin").write_bytes(b"")
        (self.root / "fx" / "b.fxobj").write_bytes(ps)
        (self.root / "fx" / "a.fxobj").write_bytes(vs)
        for name, payload in (("one.FPK", vs + ps), ("two.FPK", ps + vs)):
            archive = fpk_archive([("m.bin", payload)])
            (self.root / name).write_bytes(archive)
        self.write_pack(
            "one", "vs", build_code("vs", [(0x11111111, 0x22222222, 0x33333333)])
        )
        texts = []
        for order in (("one.FPK", "two.FPK"), ("two.FPK", "one.FPK")):
            output = self.root / f"order-{order[0]}"
            args = [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--pack-sources", str(self.root / "pack"),
                "--output", str(output),
            ]  # fmt: skip
            for name in order:
                args += ["--fpk", str(self.root / name)]
            quiet_main(args)
            texts.append((output / "corpus.json").read_text())
        self.assertEqual(texts[0], texts[1])
        report = json.loads(texts[0])
        ids = [s["id"] for s in report["sources"]]
        self.assertEqual(ids, sorted(ids))
        self.assertEqual(ids[0], "fpk:one.FPK")

    def test_bad_archive_fails_without_output(self):
        (self.root / "fx" / "a.fxobj").write_bytes(b"")
        (self.root / "image.bin").write_bytes(b"")
        (self.root / "bad.FPK").write_bytes(b"not an archive at all")
        output = self.root / "out"
        status = quiet_main(
            [
                "--fxobj-dir", str(self.root / "fx"),
                "--image", str(self.root / "image.bin"),
                "--fpk", str(self.root / "bad.FPK"),
                "--output", str(output),
            ]
        )  # fmt: skip
        self.assertEqual(status, 2)
        self.assertFalse(output.exists())


def harness():
    """The checker tests' harness folder writer; that module imports this one,
    so it is loaded when first used."""
    import test_check_generated_shader_coverage as module

    return module


def sha_of(data):
    return hashlib.sha256(data).hexdigest()


def lf(data):
    return data.replace(b"\r\n", b"\n")


class GeneratedRunTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "fx").mkdir()
        (self.root / "image.bin").write_bytes(b"")
        self.count = 0

    def write_run(self, name, descriptors, boot=(), mutate=None):
        return harness().write_run(self.root / name, descriptors, boot, mutate)

    def pair_run(self, name="r0", boot=(), mutate=None):
        h = harness()
        descriptors = [
            h.descriptor(h.W1, h.one_pass(h.Own(h.V1), h.Own(h.P1))),
            h.descriptor(h.W2, h.one_pass(h.Own(h.V2.fetch(h.VF1)), h.Own(h.P2))),
        ]
        return self.write_run(name, descriptors, boot, mutate)

    def extract(self, *runs, extra=()):
        self.count += 1
        output = self.root / f"out{self.count}"
        argv = [
            "--fxobj-dir", str(self.root / "fx"),
            "--image", str(self.root / "image.bin"),
            "--expected-fxobj", "",
            "--expected-fpk", "",
            "--output", str(output),
            *extra,
        ]  # fmt: skip
        for run in runs:
            argv += ["--generated-run", run]
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()):
            with contextlib.redirect_stderr(stderr):
                code = EXTRACT.main(argv)
        report = None
        if (output / "corpus.json").exists():
            report = json.loads((output / "corpus.json").read_text(encoding="ascii"))
        return code, report, stderr.getvalue(), output

    def spec(self, name):
        return str(self.root / name)

    def refused(self, message, runs=("r0",)):
        code, report, stderr, output = self.extract(*[self.spec(r) for r in runs])
        self.assertEqual(code, 2, stderr)
        self.assertIn(message, stderr)
        self.assertFalse(output.exists())

    def capture_file(self, run, stem):
        return self.root / run / "capture" / f"{stem}.container.bin"

    def replace_container(self, run, index, data):
        """Swap a capture's file and make the manifest agree with its bytes."""
        record = json.loads(
            (self.root / run / "capture-manifest.json").read_text(encoding="ascii")
        )["captures"][index]
        stem = f"{index:04}-{record['phase']}-{record['stage']}"
        self.capture_file(run, stem).write_bytes(data)

        def patch_manifest(doc):
            container = doc["captures"][index]["container"]
            container["container_sha256"] = sha_of(data)
            container["length"] = len(data)

        path = self.root / run / "capture-manifest.json"
        doc = json.loads(path.read_text(encoding="ascii"))
        patch_manifest(doc)
        path.write_text(json.dumps(doc), encoding="ascii")

    def test_a_generated_run_becomes_a_source_with_provenance(self):
        h = harness()
        self.pair_run(boot=[h.NP])
        code, report, _, _ = self.extract(self.spec("r0"))
        self.assertEqual(code, 1)
        manifest = (self.root / "r0" / "capture-manifest.json").read_bytes()
        summary = (self.root / "r0" / "summary.json").read_bytes()
        source = {s["id"]: s for s in report["sources"]}["generated:r0"]
        self.assertEqual(
            source,
            {
                "id": "generated:r0",
                "kind": "generated",
                "name": "r0",
                "mode": "direct",
                "manifest_sha256": sha_of(manifest),
                "summary_sha256": sha_of(summary),
                "captures": {"boot": 1, "generation": 4, "background": 0},
                "excluded": {},
                "candidates": 5,
                "accepted": 5,
                "distinct_containers": 5,
                "rejected": {},
            },
        )
        found = {c["sha256"]: c for c in report["containers"]}
        self.assertEqual(len(found), 5)
        words1 = ["0x00000001", "0x00000000", "0x00000000", "0x00000000"]
        words2 = ["0x00000002", "0x00000000", "0x00000000", "0x00000000"]
        expected = {
            h.V1: dict(capture_index=1, stage="vs", descriptor_words=words1),
            h.P1: dict(capture_index=2, stage="ps", descriptor_words=words1),
            h.V2.fetch(h.VF1): dict(
                capture_index=3, stage="vs", descriptor_words=words2
            ),
            h.P2: dict(capture_index=4, stage="ps", descriptor_words=words2),
        }
        for shader, fields in expected.items():
            digest = sha_of(shader.container()[0])
            self.assertEqual(
                found[digest]["occurrences"],
                [
                    {
                        "source": "generated:r0",
                        "phase": "generation",
                        "pass_index": 0,
                        **fields,
                    }
                ],
            )
        boot = found[sha_of(h.NP.container()[0])]
        self.assertEqual(
            boot["occurrences"],
            [
                {
                    "source": "generated:r0",
                    "capture_index": 0,
                    "phase": "boot",
                    "stage": "ps",
                    "family": "error_shader",
                    "entry_function": "8257EE38",
                }
            ],
        )
        self.assertEqual(
            report["summary"]["by_source_kind"]["generated"],
            {"candidates": 5, "accepted": 5, "distinct": 5},
        )
        self.assertEqual(len(report["stages"]), 5)

    def test_a_generated_container_deduplicates_against_a_shipped_one(self):
        h = harness()
        shipped = h.V1.container()[0]
        (self.root / "fx" / "a.fxobj").write_bytes(shipped)
        self.pair_run()
        _, report, _, _ = self.extract(self.spec("r0"))
        found = {c["sha256"]: c for c in report["containers"]}
        self.assertEqual(len(found), 4)
        sources = [o["source"] for o in found[sha_of(shipped)]["occurrences"]]
        self.assertEqual(sources, ["fxobj:a.fxobj", "generated:r0"])
        stages = [s for s in report["stages"] if s["stage"] == "vs"]
        self.assertEqual(len(stages), 2)
        shared = [s for s in stages if s["container_sha256"] == [sha_of(shipped)]]
        self.assertEqual(len(shared), 1)

    def test_coverage_resolves_through_generated_stages(self):
        h = harness()
        pack = self.root / "pack" / "p"
        pack.mkdir(parents=True)
        (pack / "ps.ucode.be.bin").write_bytes(h.P1.raw())
        pack_flags = [
            "--pack-sources", str(self.root / "pack"),
            "--expected-pack-files", "1",
            "--expected-pack-stages", "1",
        ]  # fmt: skip
        self.pair_run()
        code, report, _, _ = self.extract(extra=pack_flags)
        self.assertEqual(code, 1)
        row = report["coverage"][0]
        self.assertEqual(
            (row["status"], row["reason"]), ("unresolved", "no_same_size_corpus_stage")
        )
        code, report, _, _ = self.extract(self.spec("r0"), extra=pack_flags)
        self.assertEqual(code, 0)
        self.assertEqual(report["coverage"][0]["status"], "exact")
        self.assertEqual(report["summary"]["status"], {"exact": 1})
        self.assertTrue(report["summary"]["coverage_complete"])

    def test_a_stock_run_is_refused(self):
        self.pair_run(mutate=lambda m, s: m.update(mode="stock"))
        self.refused("stock mode is refused")

    def test_a_run_that_did_not_complete_cleanly_is_refused(self):
        self.pair_run(mutate=lambda m, s: s.update(result="failed"))
        self.refused("the summary is not clean (result=failed)")
        self.pair_run("r1", mutate=lambda m, s: s.update(exit_code=3))
        self.refused("the summary is not clean (exit_code=3)", runs=("r1",))
        self.pair_run("r2", mutate=lambda m, s: s.update(failures=["boom", "bang"]))
        self.refused("the summary is not clean (failures=2)", runs=("r2",))

    def test_incomplete_captures_and_failed_compiles_are_counted_by_reason(self):
        h = harness()
        failed = h.Own(h.V2.fetch(h.VF1), hresult=h.HRESULT_FAILED)
        self.write_run(
            "r0",
            [
                h.descriptor(h.W1, h.one_pass(h.Own(h.V1), h.Own(h.P1))),
                h.descriptor(h.W2, h.one_pass(failed, h.Own(h.P2, complete=False))),
            ],
            boot=[h.NP],
        )
        _, report, _, output = self.extract(self.spec("r0"))
        source = {s["id"]: s for s in report["sources"]}["generated:r0"]
        self.assertEqual(
            source["excluded"], {"failed_compile": 1, "incomplete_in_flight": 1}
        )
        self.assertEqual(
            source["captures"], {"boot": 1, "generation": 4, "background": 0}
        )
        self.assertEqual((source["candidates"], source["accepted"]), (3, 3))
        text = (output / "coverage.md").read_text(encoding="ascii")
        self.assertIn(
            "- generated:r0: captures boot=1, generation=4, background=0; "
            "excluded failed_compile=1, incomplete_in_flight=1",
            text,
        )
        self.pair_run("clean")
        _, report, _, output = self.extract(self.spec("clean"))
        self.assertIn(
            "- generated:clean: captures boot=0, generation=4, background=0; "
            "excluded none",
            (output / "coverage.md").read_text(encoding="ascii"),
        )

    def test_a_missing_capture_file_is_refused(self):
        h = harness()
        self.pair_run(boot=[h.NP])
        self.capture_file("r0", "0003-generation-vs").unlink()
        self.refused("not a file")
        self.pair_run("r1", boot=[h.NP])
        self.capture_file("r1", "0000-boot-ps").unlink()
        self.refused("not a file", runs=("r1",))

    def test_a_capture_file_outside_the_run_folder_is_refused(self):
        h = harness()
        for phase_index, boot in ((0, [h.NP]), (1, [])):
            name = f"r{phase_index}"
            self.pair_run(
                name,
                boot=boot,
                mutate=lambda m, s, i=phase_index: m["captures"][i]["container"].update(
                    file="capture/../escape.bin"
                ),
            )
            (self.root / name / "escape.bin").write_bytes(b"x")
            self.refused("does not follow the capture stem", runs=(name,))
        self.pair_run("linked", boot=[h.NP])
        capture = self.root / "linked" / "capture"
        capture.rename(self.root / "elsewhere")
        try:
            os.symlink(self.root / "elsewhere", capture, target_is_directory=True)
        except (OSError, NotImplementedError):
            command = [
                "cmd",
                "/c",
                "mklink",
                "/J",
                str(capture),
                str(self.root / "elsewhere"),
            ]
            if (
                os.name != "nt"
                or subprocess.run(command, capture_output=True).returncode
            ):
                self.skipTest("directory links are not available")
        self.addCleanup(os.rmdir, capture)
        self.refused("path escapes its folder", runs=("linked",))

    def test_container_digests_must_agree_with_the_manifest(self):
        h = harness()
        for phase, stem, index in (
            ("boot", "0000-boot-ps", 0),
            ("generation", "0001-generation-vs", 1),
        ):
            with self.subTest(phase=phase):
                name = f"file-{phase}"
                self.pair_run(name, boot=[h.NP])
                path = self.capture_file(name, stem)
                data = path.read_bytes()
                path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
                self.refused("container SHA-256 differs", runs=(name,))
                name = f"sha-{phase}"
                self.pair_run(
                    name,
                    boot=[h.NP],
                    mutate=lambda m, s, i=index: m["captures"][i]["container"].update(
                        container_sha256="0" * 64
                    ),
                )
                self.refused("container SHA-256 differs", runs=(name,))
                name = f"words-{phase}"
                self.pair_run(
                    name,
                    boot=[h.NP],
                    mutate=lambda m, s, i=index: m["captures"][i]["container"].update(
                        microcode_word_sha256="0" * 64
                    ),
                )
                self.refused("microcode_word_sha256 differs", runs=(name,))

    def test_run_labels_must_be_unique_and_a_run_must_exist(self):
        self.pair_run("x/out")
        self.pair_run("y/out")
        self.refused("duplicate generated run label: out", runs=("x/out", "y/out"))
        code, _, stderr, _ = self.extract(
            f"same={self.spec('x/out')}", f"same={self.spec('y/out')}"
        )
        self.assertEqual(code, 2)
        self.assertIn("duplicate generated run label: same", stderr)
        self.refused("not a folder", runs=("no-such-run",))

    def test_a_label_names_the_source(self):
        self.pair_run("x/out")
        _, report, _, _ = self.extract(f"first={self.spec('x/out')}")
        self.assertEqual(
            [s["id"] for s in report["sources"] if s["kind"] == "generated"],
            ["generated:first"],
        )
        _, report, _, _ = self.extract(self.spec("x/out"))
        self.assertEqual(
            [s["id"] for s in report["sources"] if s["kind"] == "generated"],
            ["generated:out"],
        )

    def zeroed_layout_failure(self, run, index):
        """Swap a capture's container for zero bytes, recorded as the harness would."""
        self.replace_container(run, index, bytes(64))
        path = self.root / run / "capture-manifest.json"
        doc = json.loads(path.read_text(encoding="ascii"))
        doc["captures"][index]["container"].update(
            layout_ok=False,
            layout_reason="bad_flags",
            stage="",
            header=["0x00000000"] * 9,
            extent=0,
            microcode_offset=0,
            microcode_size=0,
            microcode_sha256="",
            microcode_word_sha256="",
        )
        path.write_text(json.dumps(doc), encoding="ascii")

    def test_a_boot_capture_that_does_not_parse_is_a_rejected_candidate(self):
        h = harness()
        self.pair_run(boot=[h.NP, h.V1])
        self.zeroed_layout_failure("r0", 0)
        code, report, stderr, _ = self.extract(self.spec("r0"))
        self.assertEqual(code, 1, stderr)
        digest = sha_of(bytes(64))
        self.assertEqual(
            report["rejected_candidates"],
            [
                {
                    "source": "generated:r0",
                    "capture_index": 0,
                    "phase": "boot",
                    "stage": "ps",
                    "family": "error_shader",
                    "entry_function": "8257EE38",
                    "container_sha256": digest,
                    "reason": "bad_flags",
                    "detail": {},
                }
            ],
        )
        source = {s["id"]: s for s in report["sources"]}["generated:r0"]
        self.assertEqual(
            (source["candidates"], source["accepted"], source["rejected"]),
            (6, 5, {"bad_flags": 1}),
        )
        self.assertNotIn(digest, [c["sha256"] for c in report["containers"]])

    def test_a_generation_capture_that_does_not_parse_is_a_rejected_candidate(self):
        self.pair_run()
        self.zeroed_layout_failure("r0", 0)
        code, report, stderr, _ = self.extract(self.spec("r0"))
        self.assertEqual(code, 1, stderr)
        [item] = report["rejected_candidates"]
        self.assertEqual(
            {k: item[k] for k in item if k != "container_sha256"},
            {
                "source": "generated:r0",
                "capture_index": 0,
                "phase": "generation",
                "stage": "vs",
                "descriptor_words": [
                    "0x00000001",
                    "0x00000000",
                    "0x00000000",
                    "0x00000000",
                ],
                "pass_index": 0,
                "reason": "bad_flags",
                "detail": {},
            },
        )
        source = {s["id"]: s for s in report["sources"]}["generated:r0"]
        self.assertEqual((source["candidates"], source["accepted"]), (4, 3))

    def test_a_capture_must_span_its_whole_file(self):
        h = harness()
        self.pair_run(boot=[h.NP])
        self.replace_container("r0", 0, h.NP.container()[0] + b"\0\0\0\0")
        code, report, _, _ = self.extract(self.spec("r0"))
        self.assertEqual(code, 1)
        [item] = report["rejected_candidates"]
        self.assertEqual((item["capture_index"], item["reason"]), (0, "trailing_bytes"))
        source = {s["id"]: s for s in report["sources"]}["generated:r0"]
        self.assertEqual(source["rejected"], {"trailing_bytes": 1})

    def test_a_container_with_an_unknown_status_refuses_the_run(self):
        h = harness()
        self.pair_run(boot=[h.NP])
        path = self.root / "r0" / "capture-manifest.json"
        doc = json.loads(path.read_text(encoding="ascii"))
        doc["captures"][0]["container"]["status"] = "weird"
        path.write_text(json.dumps(doc), encoding="ascii")
        code, report, stderr, _ = self.extract(self.spec("r0"))
        self.assertEqual(code, 2)
        self.assertIn("unknown container status", stderr)
        self.assertIsNone(report)

    def run_mode_run(self, name="m0", boot=(), run=(), creates=(), mutate=None):
        return harness().write_run_mode(self.root / name, boot, run, creates, mutate)

    def generated_source(self, report, label):
        return {s["id"]: s for s in report["sources"]}[f"generated:{label}"]

    def test_a_run_mode_run_becomes_a_source_with_provenance(self):
        h = harness()
        self.run_mode_run(boot=[h.NP], run=[h.V1, h.P1])
        code, report, stderr, _ = self.extract(self.spec("m0"))
        self.assertEqual(code, 1, stderr)
        manifest = (self.root / "m0" / "capture-manifest.json").read_bytes()
        summary = (self.root / "m0" / "summary.json").read_bytes()
        self.assertEqual(
            self.generated_source(report, "m0"),
            {
                "id": "generated:m0",
                "kind": "generated",
                "name": "m0",
                "mode": "run",
                "manifest_sha256": sha_of(manifest),
                "summary_sha256": sha_of(summary),
                "captures": {"boot": 1, "generation": 0, "background": 0, "run": 2},
                "excluded": {},
                "candidates": 3,
                "accepted": 3,
                "distinct_containers": 3,
                "rejected": {},
            },
        )
        found = {c["sha256"]: c["occurrences"] for c in report["containers"]}
        self.assertEqual(len(found), 3)
        common = {"source": "generated:m0", "entry_function": "8257EE38"}
        common["caller"] = "0x8254B608"
        self.assertEqual(
            found[sha_of(h.NP.container()[0])],
            [
                {
                    **common,
                    "capture_index": 0,
                    "phase": "boot",
                    "stage": "ps",
                    "family": "error_shader",
                }
            ],
        )
        for index, shader, stage in ((1, h.V1, "vs"), (2, h.P1, "ps")):
            self.assertEqual(
                found[sha_of(shader.container()[0])],
                [{**common, "capture_index": index, "phase": "run", "stage": stage}],
            )

    def test_creates_are_not_corpus_occurrences(self):
        h = harness()
        filed = h.Shader("vs", h.alu(60))
        self.run_mode_run(
            boot=[h.NP],
            run=[h.V1],
            creates=[("boot", h.NP, (0,)), ("run", h.V1, (1,)), ("run", filed, ())],
        )
        _, report, _, _ = self.extract(self.spec("m0"))
        digests = {c["sha256"] for c in report["containers"]}
        self.assertEqual(
            digests, {sha_of(h.NP.container()[0]), sha_of(h.V1.container()[0])}
        )
        self.assertEqual(self.generated_source(report, "m0")["candidates"], 2)

    def test_a_run_phase_container_deduplicates_against_a_shipped_one(self):
        h = harness()
        shipped = h.V1.container()[0]
        (self.root / "fx" / "a.fxobj").write_bytes(shipped)
        self.run_mode_run(run=[h.V1])
        _, report, _, _ = self.extract(self.spec("m0"))
        found = {c["sha256"]: c for c in report["containers"]}
        self.assertEqual(len(found), 1)
        self.assertEqual(
            [o["source"] for o in found[sha_of(shipped)]["occurrences"]],
            ["fxobj:a.fxobj", "generated:m0"],
        )

    def test_direct_and_run_mode_runs_share_a_container(self):
        h = harness()
        self.pair_run("r0")
        self.run_mode_run(run=[h.V1])
        _, report, _, _ = self.extract(self.spec("r0"), self.spec("m0"))
        found = {c["sha256"]: c for c in report["containers"]}
        self.assertEqual(len(found), 4)
        shared = found[sha_of(h.V1.container()[0])]["occurrences"]
        self.assertEqual(
            [(o["source"], o["phase"]) for o in shared],
            [("generated:m0", "run"), ("generated:r0", "generation")],
        )
        direct = self.generated_source(report, "r0")
        self.assertEqual(direct["mode"], "direct")
        self.assertEqual(
            direct["captures"], {"boot": 0, "generation": 4, "background": 0}
        )
        self.assertIn("caller", shared[0])
        self.assertNotIn("caller", shared[1])

    def test_a_run_mode_run_with_a_failed_or_incomplete_compile_is_refused(self):
        h = harness()
        cases = (
            (
                "failed boot compile",
                dict(boot=[(h.NP, {"hresult": h.HRESULT_FAILED})], run=[h.V1]),
                "is a failed compile",
            ),
            (
                "failed run compile",
                dict(run=[(h.V1, {"hresult": h.HRESULT_FAILED}), h.P1]),
                "is a failed compile",
            ),
            (
                "incomplete run compile",
                dict(run=[(h.V1, {"complete": False}), h.P1]),
                "capture is incomplete (in_flight)",
            ),
        )
        for number, (name, given, message) in enumerate(cases):
            with self.subTest(name):
                label = f"f{number}"
                self.run_mode_run(label, **given)
                self.refused(message, runs=(label,))

    def test_a_run_mode_container_the_parser_rejects_refuses_the_run(self):
        h = harness()
        self.run_mode_run(run=[h.V1, h.P1])
        self.replace_container("m0", 0, h.V1.container()[0] + bytes(4))
        self.refused("container has trailing bytes", runs=("m0",))

    def test_a_run_mode_run_that_is_not_clean_is_refused(self):
        h = harness()
        cases = (
            ("result", lambda m, s: s.update(result="failed"), "result=failed"),
            ("exit", lambda m, s: s.update(exit_code=4), "exit_code=4"),
            ("failures", lambda m, s: s.update(failures=["x"]), "failures=1"),
            (
                "point",
                lambda m, s: s["run"].update(point_reached=False),
                "the run point was not reached",
            ),
            (
                "late compile",
                lambda m, s: s["run"].update(late_compiles=2),
                "arrived after",
            ),
            (
                "late create",
                lambda m, s: s["run"].update(late_creates=1),
                "arrived after",
            ),
            (
                "compile count",
                lambda m, s: s["run"].update(compiles=7),
                "summary compile count differs",
            ),
            (
                "create count",
                lambda m, s: s["run"].update(creates=7),
                "summary create count differs",
            ),
            ("stock", lambda m, s: m.update(mode="stock"), "stock mode is refused"),
            (
                "descriptors",
                lambda m, s: m["descriptors"].append({}),
                "holds descriptors",
            ),
            (
                "generation phase",
                lambda m, s: m["captures"][0].update(phase="generation"),
                "unknown phase 'generation' for run mode",
            ),
        )
        for number, (name, mutate, message) in enumerate(cases):
            with self.subTest(name):
                label = f"m{number}"
                self.run_mode_run(label, run=[h.V1], mutate=mutate)
                self.refused(message, runs=(label,))

    def test_a_run_mode_create_that_names_a_missing_compile_is_refused(self):
        h = harness()
        self.run_mode_run(
            run=[h.V1],
            creates=[("run", h.V1, (0,))],
            mutate=lambda m, s: m["creates"][0]["compile_match"].update(
                capture=5, captures=[5]
            ),
        )
        self.refused("compile_match names a capture that does not exist", runs=("m0",))

    def test_a_run_mode_create_file_is_verified(self):
        h = harness()
        self.run_mode_run(run=[h.V1], creates=[("run", h.P1, ())])
        path = self.root / "m0" / "create" / "0000-ps.container.bin"
        data = path.read_bytes()
        path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        self.refused("container SHA-256 differs", runs=("m0",))
        path.unlink()
        self.refused("not a file", runs=("m0",))

    def test_a_recursion_error_is_an_input_error(self):
        with unittest.mock.patch.object(EXTRACT, "run", side_effect=RecursionError):
            code, _, stderr, _ = self.extract()
        self.assertEqual(code, 2)
        self.assertIn("error:", stderr)

    def test_output_without_generated_runs_is_unchanged(self):
        h = harness()
        (self.root / "fx" / "a.fxobj").write_bytes(h.V1.container()[0])
        (self.root / "image.bin").write_bytes(b"\0" * 8 + h.P1.container()[0])
        _, plain, _, out = self.extract()
        _, again, _, out_again = self.extract()
        self.assertEqual(
            (out / "corpus.json").read_bytes(), (out_again / "corpus.json").read_bytes()
        )
        self.assertEqual(
            set(plain),
            {
                "schema_version",
                "inputs",
                "sources",
                "rejected_candidates",
                "containers",
                "stages",
                "coverage",
                "summary",
            },
        )
        self.assertEqual(
            set(plain["inputs"]), {"image_base", "pack_sources", "inventory"}
        )
        self.assertEqual({s["kind"] for s in plain["sources"]}, {"fxobj", "image"})
        self.assertEqual(set(plain["summary"]["by_source_kind"]), {"fxobj", "image"})
        self.pair_run()
        _, extended, _, _ = self.extract(self.spec("r0"))
        shipped = [s for s in extended["sources"] if s["kind"] != "generated"]
        self.assertEqual(shipped, plain["sources"])
        kept = {c["sha256"]: c for c in plain["containers"]}
        for container in extended["containers"]:
            before = kept.get(container["sha256"])
            if before:
                stripped = dict(
                    container,
                    occurrences=[
                        o
                        for o in container["occurrences"]
                        if not o["source"].startswith("generated:")
                    ],
                )
                self.assertEqual(stripped, before)
        self.assertEqual(extended["rejected_candidates"], plain["rejected_candidates"])
        self.assertEqual(
            extended["summary"]["inventory"], plain["summary"]["inventory"]
        )

    def test_output_without_generated_runs_keeps_its_pre_change_bytes(self):
        h = harness()
        (self.root / "fx" / "a.fxobj").write_bytes(h.V1.container()[0])
        (self.root / "image.bin").write_bytes(b"\0" * 8 + h.P1.container()[0])
        _, _, _, out = self.extract()
        # SHA-256 of the files the extractor wrote for these inputs before it
        # accepted generated runs, with the platform newline normalised to LF.
        self.assertEqual(
            sha_of(lf((out / "corpus.json").read_bytes())),
            "1f453e953a79928aad7d0cd65dc5e965926967c2aba8b5abf24a638990d78c99",
        )
        self.assertEqual(
            sha_of(lf((out / "coverage.md").read_bytes())),
            "06d696bc0bbf1fb76772859024db3b7594e77482f0775c3ab934ff4fc196b4b3",
        )

    def test_runs_in_either_order_give_identical_corpora(self):
        h = harness()
        self.pair_run("a", boot=[h.NP])
        self.write_run(
            "b",
            [
                h.descriptor(
                    h.W3, h.one_pass(h.Own(h.STRANGER_VS), h.Own(h.STRANGER_PS))
                )
            ],
        )
        texts = []
        for order in (("a", "b"), ("b", "a"), ("a", "b")):
            _, _, _, out = self.extract(*[self.spec(r) for r in order])
            texts.append((out / "corpus.json").read_bytes())
        self.assertEqual(texts[0], texts[1])
        self.assertEqual(texts[0], texts[2])
        ids = [s["id"] for s in json.loads(texts[0])["sources"]]
        self.assertEqual(ids, ["generated:a", "generated:b", "image:image.bin"])


if __name__ == "__main__":
    unittest.main()
