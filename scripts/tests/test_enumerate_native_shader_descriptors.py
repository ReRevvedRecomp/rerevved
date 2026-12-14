"""Synthetic checks for the native shader descriptor enumerator."""

import contextlib
import hashlib
import importlib.util
import io
import json
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "enumerate_native_shader_descriptors",
    Path(__file__).resolve().parents[1] / "enumerate-native-shader-descriptors.py",
)
ENUM = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ENUM)

NO = 0xFFFFFFFF
RIG = ["NiDirectionalLight", "NiAmbientLight"]
BASE_WORDS = [0x11304, 0x1008, 0, 0]


def be(fmt, *values):
    return struct.pack(">" + fmt, *values)


def object_net(name=NO):
    return be("III", name, 0, NO)


def av_object(properties=(), name=NO):
    return (
        object_net(name)
        + be("H", 0)
        + bytes(52)
        + be("I", len(properties))
        + b"".join(be("I", p) for p in properties)
        + be("I", NO)
    )


def node_payload(children, properties=(), effects=()):
    return (
        av_object(properties)
        + be("I", len(children))
        + b"".join(be("I", c) for c in children)
        + be("I", len(effects))
        + b"".join(be("I", e) for e in effects)
    )


def geometry_payload(
    data,
    properties=(),
    skin=NO,
    particle=False,
    material=None,
    active=None,
    modifiers=(),
    name=NO,
):
    names = [] if material is None else [material]
    if active is None:
        active = NO if material is None else 0
    payload = av_object(properties, name) + be("II", data, skin)
    payload += be("I", len(names)) + b"".join(be("I", n) for n in names)
    payload += b"".join(be("I", 0) for _ in names)
    payload += be("I", active) + b"\0"
    if particle:
        payload += b"\0" + be("I", len(modifiers))
        payload += b"".join(be("I", m) for m in modifiers)
    return payload


def particle_tail(
    vertices=1, radii=1, sizes=1, rotations=0, angles=0, axes=0, speeds=0
):
    """NiParticlesData and NiPSysData arrays after the additional data reference."""
    v = vertices
    return (
        bytes([radii])
        + bytes(4 * v * radii)
        + bytes(2)
        + bytes([sizes])
        + bytes(4 * v * sizes)
        + bytes([rotations])
        + bytes(16 * v * rotations)
        + bytes([angles])
        + bytes(4 * v * angles)
        + bytes([axes])
        + bytes(12 * v * axes)
        + bytes(28 * v)
        + bytes([speeds])
        + bytes(4 * v * speeds)
        + bytes(4)
    )


def mesh_tail(node, vertices=1):
    """A NiMeshPSysData tail: particle arrays, one generation pool, the mesh node."""
    return particle_tail(vertices) + be("I", 1) + bytes(1) + be("III", 1, 1, node)


def triangle_tail(indices=(0, 0, 0)):
    return (
        be("HI", len(indices) // 3, len(indices))
        + bytes([1])
        + b"".join(be("H", i) for i in indices)
        + be("H", 0)
    )


def strip_tail(indices=(0, 0, 0)):
    return (
        be("HHH", 1, 1, len(indices))
        + bytes([1])
        + b"".join(be("H", i) for i in indices)
    )


TAILS = {
    "NiTriShapeData": triangle_tail(),
    "NiTriStripsData": strip_tail(),
    "NiPSysData": particle_tail(),
}


def data_prefix(
    normals=True, colours=False, uv_sets=1, nbt=False, keep=0, consistency=0, vertices=1
):
    flags = uv_sets | (0x1000 if nbt else 0)
    payload = be("IH", 0, vertices) + bytes([keep, 0, 0]) + be("H", flags)
    payload += bytes([1 if normals else 0])
    if normals:
        payload += bytes(12) + (bytes(24) if nbt else b"")
    payload += bytes(16) + bytes([1 if colours else 0])
    payload += bytes(16) if colours else b""
    return payload + bytes(8 * uv_sets) + be("H", consistency) + be("I", NO)


def data_payload(kind="NiTriShapeData", tail=None, **kwargs):
    return data_prefix(**kwargs) + (TAILS[kind] if tail is None else tail)


def particle_data(kind="NiPSysData", **kwargs):
    kwargs = {"normals": False, "uv_sets": 0} | kwargs
    return data_payload(kind, **kwargs)


def tex_desc(flags=0, transform=False, source=0):
    return be("IHB", source, flags, 1 if transform else 0) + (
        bytes(32) if transform else b""
    )


def texturing_payload(flags=4, maps=None, shaders=(), count=9):
    maps = maps or {}
    payload = object_net() + be("HI", flags, count)
    for slot in range(count):
        if slot in maps:
            payload += b"\1" + tex_desc(*maps[slot])
            payload += {5: bytes(24), 7: bytes(4)}.get(slot, b"")
        else:
            payload += b"\0"
    payload += be("I", len(shaders))
    for entry in shaders:
        payload += b"\1" + tex_desc(*entry) + be("I", 0) if entry else b"\0"
    return payload


def flags_payload(flags, extra=0):
    return object_net() + be("H", flags) + bytes(extra)


def light_payload(point=False, affected=()):
    return (
        av_object()
        + bytes(1)
        + be("I", len(affected))
        + b"".join(be("I", a) for a in affected)
        + bytes(40 + (12 if point else 0))
    )


def partition_payload(count=1, populated=True, sizes=(1, 1, 1, 0, 1)):
    """Skin partitions; sizes are vertices, triangles, bones, strips, weights."""
    vertices, triangles, bones, strips, weights = sizes
    payload = be("I", count)
    for _ in range(count):
        payload += be("HHHHH", *sizes) + bytes(2 * bones)
        payload += bytes([1]) + bytes(2 * vertices)
        payload += bytes([1 if populated else 0])
        payload += bytes(4 * vertices * weights) if populated else b""
        payload += bytes([1]) + bytes(6 * triangles)
        payload += bytes([1]) + bytes(vertices * weights)
    return payload


class Blocks:
    def __init__(self, strings=()):
        self.items = [("NiSourceTexture", b"")]
        self.strings = strings

    def add(self, kind, payload):
        self.items.append((kind, payload))
        return len(self.items) - 1

    def nif(self, roots=None):
        roots = [len(self.items) - 1] if roots is None else roots
        kinds = sorted({kind for kind, _ in self.items})
        out = ENUM.NIF_HEADER + struct.pack(
            "<IBII", ENUM.NIF_VERSION, 0, 0, len(self.items)
        )
        out += be("H", len(kinds))
        for kind in kinds:
            out += be("I", len(kind)) + kind.encode()
        out += b"".join(be("H", kinds.index(kind)) for kind, _ in self.items)
        out += b"".join(be("I", len(payload)) for _, payload in self.items)
        out += be("II", len(self.strings), 16)
        for text in self.strings:
            out += be("I", len(text)) + text.encode()
        out += be("I", 0)
        out += b"".join(payload for _, payload in self.items)
        return out + be("I", len(roots)) + b"".join(be("I", r) for r in roots)


def scene(
    data=None,
    texturing="base",
    props=(),
    node_props=(),
    lights=(),
    skin=None,
    geometry="NiTriShape",
    strings=("Other",),
    **geometry_kwargs,
):
    """One node over one geometry; returns (blocks, NIF bytes)."""
    blocks = Blocks(strings=strings)
    particle = geometry == "NiParticleSystem"
    own = list(props)
    if texturing == "base":
        own.append(blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()})))
    elif texturing is not None:
        own.append(blocks.add("NiTexturingProperty", texturing))
    kind = {
        "NiParticleSystem": "NiPSysData",
        "NiTriStrips": "NiTriStripsData",
    }.get(geometry, "NiTriShapeData")
    if data is None:
        data = particle_data() if particle else data_payload(kind)
    data_ref = blocks.add(kind, data)
    skin_ref = NO
    if skin is not None:
        partition = blocks.add("NiSkinPartition", skin)
        skin_data = blocks.add("NiSkinData", b"")
        skin_ref = blocks.add(
            "NiSkinInstance", be("III", skin_data, partition, NO) + be("I", 0)
        )
    child = blocks.add(
        geometry,
        geometry_payload(data_ref, own, skin_ref, particle, **geometry_kwargs),
    )
    kids = [child] + [
        blocks.add(kind, light_payload(kind == "NiPointLight")) for kind in lights
    ]
    blocks.add("NiNode", node_payload(kids, node_props))
    return blocks, blocks.nif()


def mesh_particle_nif(name=0, target=None):
    """A mesh particle system whose update modifier spawns one template node."""
    blocks = Blocks(strings=("modifier",))
    tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
    template_data = blocks.add("NiTriShapeData", data_payload())
    template = blocks.add("NiTriShape", geometry_payload(template_data, []))
    node = blocks.add("NiNode", node_payload([template]))
    system_index = len(blocks.items) + 2
    target = system_index if target is None else target
    modifier = blocks.add(
        "NiPSysMeshUpdateModifier",
        be("III", name, 6500, target) + bytes([1]) + be("II", 1, node),
    )
    system_data = blocks.add(
        "NiMeshPSysData", particle_data("NiMeshPSysData", tail=mesh_tail(node))
    )
    system = blocks.add(
        "NiMeshParticleSystem",
        geometry_payload(system_data, [tex], particle=True, modifiers=[modifier]),
    )
    assert system == system_index
    blocks.add("NiNode", node_payload([system]))
    return blocks.nif()


def rows_of(data, name="t.nif"):
    result = ENUM.analyse_nif(name, data, RIG)
    return {row["label"]: row["words"] for row in result["rows"]}, result


class FieldRules(unittest.TestCase):
    def check(self, expected, **kwargs):
        _, nif = scene(**kwargs)
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"], expected)

    def test_base(self):
        self.check(BASE_WORDS)

    def test_no_texturing_property_uses_the_default(self):
        self.check([0x1304, 0x1008, 0, 0], texturing=None)

    def test_replace_apply_mode_is_unlit_and_drops_lights(self):
        self.check([0x11104, 0x8, 0, 0], texturing=texturing_payload(0, {0: ()}))

    def test_normals_and_tangents(self):
        self.check([0x11308, 0x1008, 0, 0], data=data_payload(nbt=True))
        self.check([0x11300, 0x8, 0, 0], data=data_payload(normals=False))

    def test_no_uv_set_drops_every_map(self):
        self.check([0x304, 0x1008, 0, 0], data=data_payload(uv_sets=0))

    def test_texture_uv_index_below_the_set_count(self):
        self.check(
            [0x12304, 0x1008, 0x100, 0],
            data=data_payload(uv_sets=2),
            texturing=texturing_payload(4, {0: (1,)}),
        )
        self.check(
            [0x12304, 0x1008, 0x800, 0],
            data=data_payload(uv_sets=2),
            texturing=texturing_payload(4, {0: (0, True)}),
        )

    def test_vertex_colour_source_and_lighting_bit(self):
        for flags, expected in ((0x28, 0x113A4), (0x10, 0x11264), (0x8, 0x11324)):
            with self.subTest(flags=flags):
                blocks = Blocks()
                vc = blocks.add("NiVertexColorProperty", flags_payload(flags))
                tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
                data = blocks.add("NiTriShapeData", data_payload(colours=True))
                geometry = blocks.add("NiTriShape", geometry_payload(data, [vc, tex]))
                blocks.add("NiNode", node_payload([geometry]))
                rows, _ = rows_of(blocks.nif())
                self.assertEqual(rows["nif:t.nif/geometry0"], [expected, 0x1008, 0, 0])

    def test_colour_stream_without_property_keeps_source_zero(self):
        self.check([0x11324, 0x1008, 0, 0], data=data_payload(colours=True))

    def test_specular_enables_gloss_map(self):
        blocks = Blocks()
        spec = blocks.add("NiSpecularProperty", flags_payload(1))
        tex = blocks.add(
            "NiTexturingProperty", texturing_payload(4, {0: (), 3: (0, True)})
        )
        data = blocks.add("NiTriShapeData", data_payload())
        geometry = blocks.add("NiTriShape", geometry_payload(data, [spec, tex]))
        blocks.add("NiNode", node_payload([geometry]))
        rows, _ = rows_of(blocks.nif())
        self.assertEqual(rows["nif:t.nif/geometry0"], [0x811314, 0x1008, 0x8000, 0])
        self.check(BASE_WORDS, texturing=texturing_payload(4, {0: (), 3: (0, True)}))

    def test_alpha_test_needs_enable_and_function(self):
        for flags, expected in ((0x1200, 0x40000000), (0x0200, 0), (0x1000, 0)):
            with self.subTest(flags=flags):
                blocks = Blocks()
                alpha = blocks.add("NiAlphaProperty", flags_payload(flags, 1))
                tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
                data = blocks.add("NiTriShapeData", data_payload())
                shape = blocks.add("NiTriShape", geometry_payload(data, [alpha, tex]))
                blocks.add("NiNode", node_payload([shape]))
                rows, _ = rows_of(blocks.nif())
                self.assertEqual(rows["nif:t.nif/geometry0"][3], expected)

    def test_dark_and_glow_maps_compact_in_guest_order(self):
        self.check(
            [0x1111304, 0x1008, 0x8000, 0],
            texturing=texturing_payload(4, {0: (), 1: (0, True), 4: ()}),
        )

    def test_normal_map_forces_pixel_lighting(self):
        self.check([0x21308, 0x1000, 0, 0], texturing=texturing_payload(4, {6: ()}))

    def test_bump_map_needs_an_environment_map(self):
        self.check(BASE_WORDS, texturing=texturing_payload(4, {0: (), 5: ()}))

    def test_shader_maps(self):
        self.check(
            [0x10001304, 0x1009, 0, 0],
            texturing=texturing_payload(4, {}, [(0,), None, None, None, (0,)]),
        )

    def test_decal_count(self):
        blocks = Blocks()
        tex = blocks.add("NiTexturingProperty", self.decal_texturing())
        data = blocks.add("NiTriShapeData", data_payload())
        geometry = blocks.add("NiTriShape", geometry_payload(data, [tex]))
        blocks.add("NiNode", node_payload([geometry]))
        rows, _ = rows_of(blocks.nif())
        self.assertEqual(rows["nif:t.nif/geometry0"], [0x1304, 0x100A, 0, 0])

    @staticmethod
    def decal_texturing():
        payload = object_net() + be("HI", 0x14, 9) + b"\0" * 8 + b"\1" + tex_desc()
        return payload + be("I", 0)

    def test_light_counts_and_cutoff(self):
        self.check([0x11304, 0x1018, 0, 0], lights=["NiPointLight"])
        self.check([0x11304, 0x8008, 0, 0], lights=["NiDirectionalLight"] * 9)

    def test_own_light_in_the_effect_list_is_counted_once(self):
        blocks = Blocks()
        tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
        data = blocks.add("NiTriShapeData", data_payload())
        geometry = blocks.add("NiTriShape", geometry_payload(data, [tex]))
        light = blocks.add("NiPointLight", light_payload(True))
        blocks.add("NiNode", node_payload([geometry, light], (), [light]))
        rows, _ = rows_of(blocks.nif())
        self.assertEqual(rows["nif:t.nif/geometry0"], [0x11304, 0x1018, 0, 0])

    def test_particle_system_uses_the_quad_streams(self):
        self.check(
            [0x11324, 0x1008, 0, 0],
            geometry="NiParticleSystem",
        )

    def test_strips_geometry_uses_the_same_rules(self):
        self.check(BASE_WORDS, geometry="NiTriStrips")

    def test_fog_property_is_unknown(self):
        blocks = Blocks()
        fog = blocks.add("NiFogProperty", flags_payload(1, 16))
        data = blocks.add("NiTriShapeData", data_payload())
        geometry = blocks.add("NiTriShape", geometry_payload(data, [fog]))
        blocks.add("NiNode", node_payload([geometry]))
        _, result = rows_of(blocks.nif())
        self.assertEqual(
            [(f["class"], f["field"]) for f in result["failures"]],
            [("unknown_mapping", "fog")],
        )

    def test_named_material_is_marked(self):
        _, nif = scene(material=0)
        _, result = rows_of(nif)
        self.assertEqual(result["geometry"][0]["material"], "Other")

    def test_material_named_default_is_not_the_default_technique(self):
        _, nif = scene(material=0, strings=("default",))
        rows, result = rows_of(nif)
        self.assertEqual(result["geometry"][0]["material"], "default")
        self.assertEqual(result["rows"][0]["material"], "default")
        _, nif = scene(material=0, strings=(ENUM.DEFAULT_TECHNIQUE,))
        _, result = rows_of(nif)
        self.assertIsNone(result["geometry"][0]["material"])
        self.assertIsNone(result["rows"][0]["material"])


class GlowVariant(unittest.TestCase):
    """The word-level glow insertion against the derivation and the probes."""

    @staticmethod
    def texture(uv=0, transform=0):
        return {"source": 0, "flags": uv, "transform": transform}

    def derive(self, maps, shaders, flags=4):
        texturing = {"flags": flags, "maps": maps, "shader_maps": shaders}
        streams = {"uv_sets": 2}
        return ENUM.derive_texturing(texturing, streams, 1, [0, 0, 0, 0])

    def test_probe_words(self):
        self.assertEqual(
            ENUM.glow_variant([0xE001230A, 0x1008, 0x10000, 0x40000000]),
            [0xE101230A, 0x1008, 0x100000, 0x40000000],
        )

    def test_agrees_with_the_derivation_when_slots_shift(self):
        shaders = [None, self.texture(), self.texture(1), self.texture(0, 1)]
        maps = [self.texture(1)] + [None] * 8
        plain, unknown = self.derive(maps, shaders)
        self.assertEqual(unknown, [])
        glowing = list(maps)
        glowing[4] = self.texture()
        expected, unknown = self.derive(glowing, shaders)
        self.assertEqual(unknown, [])
        self.assertEqual(ENUM.glow_variant(plain), expected)
        self.assertNotEqual(expected[2:], plain[2:])

    def test_agrees_with_the_derivation_when_a_slot_falls_past_twelve(self):
        pattern = [self.texture(i % 2, (i // 2) % 2) for i in range(12)]
        maps = [None] * 9
        for index, desc in zip((7, 0, 6, 1, 2, 3), pattern):
            maps[index] = desc
        maps[8] = pattern[11]
        shaders = list(pattern[6:11])
        plain, unknown = self.derive(maps, shaders, flags=4 | (1 << 4))
        self.assertEqual(unknown, [])
        glowing = list(maps)
        glowing[4] = self.texture()
        expected, unknown = self.derive(glowing, shaders, flags=4 | (1 << 4))
        self.assertEqual([item[0] for item in unknown], ["texture_slots"])
        self.assertEqual(ENUM.glow_variant(plain), expected)
        self.assertEqual(expected[3] >> 24, plain[3] >> 24)

    def test_bump_map_holds_a_slot_before_the_glow_map(self):
        self.assertEqual(
            ENUM.glow_variant([0x10402000, 0, 0x8100, 0]),
            [0x11402000, 0, 0x80100, 0],
        )
        self.assertEqual(
            ENUM.glow_variant([0x10C02000, 0, 0x80000, 0]),
            [0x11C02000, 0, 0x800000, 0],
        )

    def test_gloss_map_holds_a_slot_before_the_glow_map(self):
        maps = [None] * 9
        maps[3] = self.texture(1)
        shaders = [self.texture(), self.texture(1)]
        plain, unknown = self.derive(maps, shaders)
        self.assertEqual(unknown, [])
        self.assertTrue(plain[0] >> 23 & 1)
        glowing = list(maps)
        glowing[4] = self.texture()
        expected, _ = self.derive(glowing, shaders)
        self.assertEqual(ENUM.glow_variant(plain), expected)

    def test_no_variant_with_a_glow_map_or_without_uv_sets(self):
        self.assertIsNone(ENUM.glow_variant([0x1011304, 0x1008, 0, 0]))
        self.assertIsNone(ENUM.glow_variant([0x300, 0x1008, 0, 0]))


class Inheritance(unittest.TestCase):
    def build(self, own_specular):
        blocks = Blocks()
        parent_spec = blocks.add("NiSpecularProperty", flags_payload(1))
        parent_alpha = blocks.add("NiAlphaProperty", flags_payload(0x1200, 1))
        tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
        props = [tex]
        if own_specular:
            props.append(blocks.add("NiSpecularProperty", flags_payload(0)))
        data = blocks.add("NiTriShapeData", data_payload())
        geometry = blocks.add("NiTriShape", geometry_payload(data, props))
        blocks.add("NiNode", node_payload([geometry], [parent_spec, parent_alpha]))
        return blocks.nif()

    def test_geometry_inherits_node_properties(self):
        rows, _ = rows_of(self.build(False))
        self.assertEqual(rows["nif:t.nif/geometry0"], [0x11314, 0x1008, 0, 0x40000000])

    def test_own_property_overrides_the_node(self):
        rows, _ = rows_of(self.build(True))
        self.assertEqual(rows["nif:t.nif/geometry0"], [0x11304, 0x1008, 0, 0x40000000])


class SkinRows(unittest.TestCase):
    def test_fresh_and_prepared_rows(self):
        _, nif = scene(skin=partition_payload())
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"][0], 0x11305)
        self.assertEqual(rows["nif:t.nif/geometry0-prepared"][0], 0x11306)
        self.assertEqual(
            rows["nif:t.nif/geometry0"][1:], rows["nif:t.nif/geometry0-prepared"][1:]
        )

    def test_kept_data_is_not_prepared(self):
        _, nif = scene(skin=partition_payload(), data=data_payload(keep=1))
        rows, _ = rows_of(nif)
        self.assertEqual(rows["nif:t.nif/geometry0-prepared"][0] & 3, 1)

    def test_partial_or_empty_partition_is_unknown(self):
        for payload in (partition_payload(populated=False), partition_payload(0)):
            with self.subTest(partitions=payload):
                _, nif = scene(skin=payload)
                rows, result = rows_of(nif)
                self.assertEqual(rows, {})
                self.assertEqual(result["failures"][0]["field"], "skin_mode")


class Failures(unittest.TestCase):
    def test_unknown_child_block(self):
        blocks = Blocks()
        odd = blocks.add("NiOddLeaf", b"")
        blocks.add("NiNode", node_payload([odd]))
        _, result = rows_of(blocks.nif())
        self.assertEqual(
            [(f["class"], f["type"]) for f in result["failures"]],
            [("unknown_block", "NiOddLeaf")],
        )

    def test_truncated_file_is_decode_failed(self):
        _, nif = scene()
        _, result = rows_of(nif[:-6])
        self.assertEqual(result["failures"][0]["class"], "decode_failed")


class Unproved(unittest.TestCase):
    """Inputs outside the range a rule is proved for fail as unknown_mapping."""

    def unknown(self, nif):
        rows, result = rows_of(nif)
        self.assertEqual(rows, {})
        return [(f["class"], f["field"]) for f in result["failures"]]

    def test_texture_uv_index_outside_the_proved_range(self):
        cases = (
            (data_payload(uv_sets=2), {0: (5,)}),
            (data_payload(uv_sets=4), {0: (3,)}),
            (data_payload(uv_sets=1), {0: (1,)}),
        )
        for data, maps in cases:
            with self.subTest(maps=maps):
                _, nif = scene(data=data, texturing=texturing_payload(4, maps))
                self.assertEqual(self.unknown(nif), [("unknown_mapping", "slot_uv")])

    def test_uv_set_count_above_the_shipped_range(self):
        _, nif = scene(data=data_payload(uv_sets=5))
        self.assertIn(("unknown_mapping", "uv_sets"), self.unknown(nif))

    def test_more_mapped_textures_than_uv_slots(self):
        maps = {slot: () for slot in (0, 1, 2, 3, 4, 6, 7, 8)}
        shaders = [(0,)] * 5
        blocks = Blocks()
        spec = blocks.add("NiSpecularProperty", flags_payload(1))
        tex = blocks.add("NiTexturingProperty", texturing_payload(0x14, maps, shaders))
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, [spec, tex]))
        blocks.add("NiNode", node_payload([shape]))
        self.assertEqual(
            self.unknown(blocks.nif()), [("unknown_mapping", "texture_slots")]
        )

    def test_mixed_lights_above_the_cutoff(self):
        lights = ["NiDirectionalLight"] * 5 + ["NiPointLight"] * 4
        _, nif = scene(lights=lights)
        self.assertEqual(self.unknown(nif), [("unknown_mapping", "lights")])

    def test_particle_data_outside_the_profile(self):
        cases = {
            "normals": particle_data(normals=True),
            "uv set": particle_data(uv_sets=1),
        }
        for name, data in cases.items():
            with self.subTest(case=name):
                _, nif = scene(geometry="NiParticleSystem", data=data)
                self.assertEqual(
                    self.unknown(nif), [("unknown_mapping", "particle_streams")]
                )

    def test_particle_arrays_declared_by_flags_decode_exactly(self):
        tails = (
            (1, particle_tail()),
            (1, particle_tail(angles=1, speeds=1)),
            (3, particle_tail(vertices=3, rotations=1, axes=1)),
            (2, particle_tail(vertices=2, radii=0, sizes=0)),
        )
        for vertices, tail in tails:
            with self.subTest(length=len(tail)):
                data = particle_data(tail=tail, vertices=vertices)
                _, nif = scene(geometry="NiParticleSystem", data=data)
                rows, result = rows_of(nif)
                self.assertEqual(result["failures"], [])
                self.assertEqual(len(rows), 1)

    def test_mesh_particle_data_with_colours(self):
        blocks = Blocks()
        node = blocks.add("NiNode", node_payload([]))
        system_data = blocks.add(
            "NiMeshPSysData",
            particle_data("NiMeshPSysData", colours=True, tail=mesh_tail(node)),
        )
        system = blocks.add(
            "NiMeshParticleSystem",
            geometry_payload(system_data, [], particle=True, modifiers=[]),
        )
        blocks.add("NiNode", node_payload([system]))
        self.assertEqual(
            self.unknown(blocks.nif()), [("unknown_mapping", "particle_streams")]
        )

    def test_more_than_three_decal_maps(self):
        maps = {0: (), 8: (), 9: (), 10: (), 11: ()}
        texturing = texturing_payload(0x44, maps, count=12)
        _, nif = scene(texturing=texturing)
        self.assertEqual(self.unknown(nif), [("unknown_mapping", "decal_count")])

    def test_decal_limit_applies_without_uv_sets(self):
        maps = {0: (), 8: (), 9: (), 10: (), 11: ()}
        texturing = texturing_payload(0x44, maps, count=12)
        _, nif = scene(texturing=texturing, data=data_payload(uv_sets=0))
        self.assertEqual(self.unknown(nif), [("unknown_mapping", "decal_count")])

    def test_decal_maps_up_to_the_slot_count(self):
        maps = {0: (), 8: (), 9: (), 10: ()}
        texturing = texturing_payload(0x34, maps, count=12)
        _, nif = scene(texturing=texturing)
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"][1] >> 1 & 3, 3)

    def test_uv_index_one_needs_exactly_two_sets(self):
        for sets, field in ((3, "uv_sets"), (4, "slot_uv")):
            with self.subTest(sets=sets):
                data = data_payload(uv_sets=sets)
                _, nif = scene(data=data, texturing=texturing_payload(4, {0: (1,)}))
                self.assertEqual(self.unknown(nif), [("unknown_mapping", field)])

    def test_uv_set_count_must_be_a_shipped_count(self):
        _, nif = scene(data=data_payload(uv_sets=3))
        self.assertEqual(self.unknown(nif), [("unknown_mapping", "uv_sets")])
        _, nif = scene(data=data_payload(uv_sets=4))
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual((rows["nif:t.nif/geometry0"][0] >> 12) & 7, 4)

    def test_skin_partition_with_zero_length_arrays(self):
        for sizes in (
            (0, 1, 1, 0, 1),
            (1, 0, 1, 0, 1),
            (1, 1, 0, 0, 1),
            (1, 1, 1, 0, 0),
        ):
            with self.subTest(sizes=sizes):
                _, nif = scene(skin=partition_payload(sizes=sizes))
                self.assertEqual(self.unknown(nif), [("unknown_mapping", "skin_mode")])

    def test_skin_partition_with_strips_is_sized_by_the_strip_lengths(self):
        payload = be("I", 1) + be("HHHHH", 1, 0, 1, 1, 1) + bytes(2)
        payload += bytes([1]) + bytes(2) + bytes([1]) + bytes(4)
        payload += be("H", 3) + bytes([1]) + bytes(6) + bytes([1]) + bytes(1)
        _, nif = scene(skin=payload)
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"][0] & 3, 1)

    def test_volatile_data_skips_skin_preparation(self):
        data = data_payload(consistency=0x8000)
        _, nif = scene(skin=partition_payload(), data=data)
        self.assertEqual(self.unknown(nif), [("unknown_mapping", "skin_prepare")])
        data = data_payload(consistency=0x4000)
        _, nif = scene(skin=partition_payload(), data=data)
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"][0], 0x11305)
        self.assertEqual(rows["nif:t.nif/geometry0-prepared"][0], 0x11306)
        data = data_payload(consistency=0x8000)
        _, nif = scene(data=data)
        self.assertEqual(rows_of(nif)[0]["nif:t.nif/geometry0"], BASE_WORDS)

    def test_unknown_geometry_row_is_not_emitted_with_other_rows(self):
        blocks = Blocks()
        fog = blocks.add("NiFogProperty", flags_payload(1, 16))
        data = blocks.add("NiTriShapeData", data_payload())
        fogged = blocks.add("NiTriShape", geometry_payload(data, [fog]))
        plain = blocks.add("NiTriShape", geometry_payload(data, []))
        blocks.add("NiNode", node_payload([fogged, plain]))
        rows, result = rows_of(blocks.nif())
        self.assertEqual(list(rows), ["nif:t.nif/geometry1"])
        self.assertEqual(
            [f["label"] for f in result["failures"]], ["nif:t.nif/geometry0"]
        )


class Malformed(unittest.TestCase):
    """Invalid structure is a member-specific failing row."""

    def failures(self, nif):
        _, result = rows_of(nif)
        return [
            (f["class"], f.get("reason", f.get("type"))) for f in result["failures"]
        ]

    def test_geometry_data_truncated_after_its_prefix(self):
        for kind, geometry in (
            ("NiTriShapeData", "NiTriShape"),
            ("NiTriStripsData", "NiTriStrips"),
        ):
            with self.subTest(kind=kind):
                _, nif = scene(geometry=geometry, data=data_prefix())
                self.assertEqual(self.failures(nif), [("decode_failed", "truncated")])

    def test_geometry_data_with_trailing_bytes(self):
        _, nif = scene(data=data_payload(tail=TAILS["NiTriShapeData"] + b"x"))
        self.assertEqual(self.failures(nif), [("decode_failed", "trailing_bytes")])

    def test_geometry_data_with_additional_data(self):
        data = data_prefix()[:-4] + be("I", 3) + TAILS["NiTriShapeData"]
        _, nif = scene(data=data)
        self.assertEqual(self.failures(nif), [("decode_failed", "additional_data")])

    def test_block_references_out_of_range(self):
        blocks = Blocks()
        shape = blocks.add("NiTriShape", geometry_payload(99, []))
        blocks.add("NiNode", node_payload([shape]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "block_reference")]
        )
        blocks = Blocks()
        blocks.add("NiNode", node_payload([77]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "block_reference")]
        )
        _, nif = scene()
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        skin_data = blocks.add("NiSkinData", b"")
        skin = blocks.add("NiSkinInstance", be("III", skin_data, 55, NO) + be("I", 0))
        shape = blocks.add("NiTriShape", geometry_payload(data, [], skin))
        blocks.add("NiNode", node_payload([shape]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "block_reference")]
        )

    def test_string_and_material_references(self):
        _, nif = scene(material=7)
        self.assertEqual(self.failures(nif), [("decode_failed", "string_reference")])
        _, nif = scene(material=0, active=4)
        self.assertEqual(self.failures(nif), [("decode_failed", "material_reference")])
        _, nif = scene(active=0)
        self.assertEqual(self.failures(nif), [("decode_failed", "material_reference")])

    def test_extra_roots(self):
        blocks, nif = scene()
        odd = blocks.add("NiOddLeaf", b"")
        extra = blocks.nif(roots=[odd - 1, odd])
        self.assertEqual(self.failures(extra), [("unknown_block", "NiOddLeaf")])
        node = blocks.add("NiNode", node_payload([]))
        second = blocks.nif(roots=[odd - 1, node])
        self.assertEqual(self.failures(second), [("unknown_block", "NiNode")])

    def test_missing_or_dangling_root(self):
        blocks, _ = scene()
        self.assertEqual(
            self.failures(blocks.nif(roots=[])), [("decode_failed", "no_root")]
        )
        self.assertEqual(
            self.failures(blocks.nif(roots=[500])),
            [("decode_failed", "block_reference")],
        )

    def test_texture_source_reference_and_type(self):
        for source, reason in ((99, "block_reference"), (1, "block_type")):
            with self.subTest(source=source):
                maps = {0: (0, False, source)}
                _, nif = scene(texturing=texturing_payload(4, maps))
                self.assertEqual(self.failures(nif), [("decode_failed", reason)])

    def test_unused_texture_source_sentinel_is_a_missing_map(self):
        maps = {0: (0, False, NO)}
        _, nif = scene(texturing=texturing_payload(4, maps))
        rows, result = rows_of(nif)
        self.assertEqual(result["failures"], [])
        self.assertEqual(rows["nif:t.nif/geometry0"][0] & 0x10000, 0)

    def test_node_name_string_index(self):
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, [], name=9))
        blocks.add("NiNode", node_payload([shape]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "string_reference")]
        )

    def test_skin_references_are_typed_and_present(self):
        for data, partition, reason in (
            (NO, 0, "null_reference"),
            (0, NO, "block_type"),
            (0, 0, "block_type"),
        ):
            with self.subTest(data=data, partition=partition):
                blocks = Blocks()
                shape_data = blocks.add("NiTriShapeData", data_payload())
                payload = be("III", data, partition, NO) + be("I", 0)
                skin = blocks.add("NiSkinInstance", payload)
                shape = blocks.add("NiTriShape", geometry_payload(shape_data, [], skin))
                blocks.add("NiNode", node_payload([shape]))
                self.assertEqual(
                    self.failures(blocks.nif()), [("decode_failed", reason)]
                )

    def mesh_failures(self, tail):
        blocks = Blocks()
        data = blocks.add(
            "NiMeshPSysData", particle_data("NiMeshPSysData", tail=tail(blocks))
        )
        system = blocks.add(
            "NiMeshParticleSystem", geometry_payload(data, [], particle=True)
        )
        blocks.add("NiNode", node_payload([system]))
        return self.failures(blocks.nif())

    def test_mesh_particle_data_must_decode_to_its_end(self):
        node = lambda blocks: blocks.add("NiNode", node_payload([]))  # noqa: E731
        cases = {
            "short": (lambda b: bytes(10), "truncated"),
            "no pools": (lambda b: particle_tail(), "truncated"),
            "extra trailing": (
                lambda b: mesh_tail(node(b)) + bytes(3),
                "trailing_bytes",
            ),
            "bad flag": (
                lambda b: particle_tail(radii=2) + bytes(30),
                "particle_flag",
            ),
        }
        for name, (tail, reason) in cases.items():
            with self.subTest(case=name):
                self.assertEqual(self.mesh_failures(tail), [("decode_failed", reason)])

    def test_mesh_particle_data_ending_after_the_prefix(self):
        blocks = Blocks()
        data = blocks.add("NiMeshPSysData", data_prefix(normals=False, uv_sets=0))
        system = blocks.add(
            "NiMeshParticleSystem", geometry_payload(data, [], particle=True)
        )
        blocks.add("NiNode", node_payload([system]))
        found = self.failures(blocks.nif())
        self.assertEqual(found, [("decode_failed", "truncated")])

    def test_mesh_particle_reference_is_validated_and_typed(self):
        cases = ((400, "block_reference"), (0, "block_type"), (NO, "null_reference"))
        for ref, reason in cases:
            with self.subTest(ref=ref):
                found = self.mesh_failures(lambda b, r=ref: mesh_tail(r))
                self.assertEqual(found, [("decode_failed", reason)])

    def test_node_cycle(self):
        blocks = Blocks()
        blocks.add("NiNode", node_payload([len(blocks.items)]))
        self.assertEqual(self.failures(blocks.nif()), [("decode_failed", "node_cycle")])

    def test_particle_tail_with_a_flipped_array_flag_is_rejected(self):
        tail = bytearray(particle_tail())
        # The rotations flag sits after radii (5), count (2) and sizes (5).
        tail[12] = 1
        _, nif = scene(
            geometry="NiParticleSystem", data=particle_data(tail=bytes(tail))
        )
        self.assertEqual(self.failures(nif), [("decode_failed", "truncated")])
        _, nif = scene(
            geometry="NiParticleSystem", data=particle_data(tail=particle_tail() + b"x")
        )
        self.assertEqual(self.failures(nif), [("decode_failed", "trailing_bytes")])

    def test_light_references_are_validated_wherever_the_light_is_counted(self):
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, []))
        light = blocks.add("NiPointLight", light_payload(True, affected=[99]))
        blocks.add("NiNode", node_payload([shape, light]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "block_reference")]
        )
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, []))
        light = blocks.add("NiPointLight", light_payload(True, affected=[99]))
        blocks.add("NiNode", node_payload([shape], (), [light]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "block_reference")]
        )
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, []))
        light = blocks.add("NiPointLight", light_payload(True) + bytes(2))
        blocks.add("NiNode", node_payload([shape, light]))
        self.assertEqual(
            self.failures(blocks.nif()), [("decode_failed", "trailing_bytes")]
        )

    def mesh_modifier_failures(self, **kwargs):
        return self.failures(mesh_particle_nif(**kwargs))

    def test_mesh_update_modifier_name_and_target(self):
        rows, result = rows_of(mesh_particle_nif(), "t.nif")
        self.assertEqual(result["failures"], [])
        cases = (
            ({"name": 9}, "string_reference"),
            ({"name": NO}, "null_reference"),
            ({"target": 0}, "block_type"),
            ({"target": NO}, "null_reference"),
            ({"target": 400}, "block_reference"),
        )
        for kwargs, reason in cases:
            with self.subTest(**kwargs):
                self.assertEqual(
                    self.mesh_modifier_failures(**kwargs), [("decode_failed", reason)]
                )

    def skin_failures(self, root, bones):
        blocks = Blocks()
        node = blocks.add("NiNode", node_payload([]))
        data = blocks.add("NiTriShapeData", data_payload())
        partition = blocks.add("NiSkinPartition", partition_payload())
        skin_data = blocks.add("NiSkinData", b"")
        root = node if root == "node" else root
        bones = [node if b == "node" else b for b in bones]
        payload = be("III", skin_data, partition, root) + be("I", len(bones))
        payload += b"".join(be("I", b) for b in bones)
        skin = blocks.add("NiSkinInstance", payload)
        shape = blocks.add("NiTriShape", geometry_payload(data, [], skin))
        blocks.add("NiNode", node_payload([shape]))
        return rows_of(blocks.nif())

    def test_skin_root_and_bones_must_be_nodes(self):
        rows, result = self.skin_failures("node", ["node"])
        self.assertEqual(result["failures"], [])
        self.assertEqual(
            sorted(rows), ["nif:t.nif/geometry0", "nif:t.nif/geometry0-prepared"]
        )
        for root, bones, field in ((0, ["node"], "skin_root"), ("node", [0], "bones")):
            with self.subTest(field=field):
                rows, result = self.skin_failures(root, bones)
                self.assertEqual(rows, {})
                self.assertEqual(
                    [(f["class"], f["reason"], f["field"]) for f in result["failures"]],
                    [("decode_failed", "block_type", field)],
                )

    def test_mesh_indices_must_be_below_the_vertex_count(self):
        cases = (
            ("NiTriShape", triangle_tail((0, 0, 1))),
            ("NiTriShape", triangle_tail((0, 0, 65535))),
            ("NiTriStrips", strip_tail((0, 1, 0))),
            ("NiTriStrips", strip_tail((65535, 0, 0))),
        )
        for geometry, tail in cases:
            with self.subTest(geometry=geometry, length=len(tail)):
                kind = (
                    "NiTriShapeData" if geometry == "NiTriShape" else "NiTriStripsData"
                )
                _, nif = scene(geometry=geometry, data=data_payload(kind, tail=tail))
                self.assertEqual(self.failures(nif), [("decode_failed", "index_range")])
        for geometry, tail in (
            ("NiTriShape", triangle_tail((0, 0, 0))),
            ("NiTriStrips", strip_tail((0, 0, 0))),
        ):
            kind = "NiTriShapeData" if geometry == "NiTriShape" else "NiTriStripsData"
            _, nif = scene(geometry=geometry, data=data_payload(kind, tail=tail))
            rows, result = rows_of(nif)
            self.assertEqual(result["failures"], [])
            self.assertEqual(len(rows), 1)

    def test_blocks_must_lie_inside_the_file(self):
        _, nif = scene()
        self.assertEqual(self.failures(nif[:-30]), [("decode_failed", "block_bounds")])

    def test_unexpected_parse_exception_is_a_member_failure(self):
        for error in (IndexError, KeyError, struct.error, TypeError):
            with self.subTest(error=error.__name__):
                with mock.patch.object(ENUM, "scan_nif", side_effect=error("x")):
                    result = ENUM.analyse_nif("t.nif", b"", RIG)
                self.assertEqual(result["rows"], [])
                self.assertEqual(
                    [(f["class"], f["reason"], f["error"]) for f in result["failures"]],
                    [("decode_failed", "unexpected", error.__name__)],
                )

    def test_member_failure_discards_the_members_other_rows(self):
        blocks = Blocks()
        data = blocks.add("NiTriShapeData", data_payload())
        good = blocks.add("NiTriShape", geometry_payload(data, []))
        bad = blocks.add("NiTriShape", geometry_payload(data, [], material=5))
        blocks.add("NiNode", node_payload([good, bad]))
        rows, result = rows_of(blocks.nif())
        self.assertEqual(rows, {})
        self.assertEqual(result["geometry"], [])
        self.assertEqual(result["failures"][0]["class"], "decode_failed")


class Compare(unittest.TestCase):
    def row(self, words, kind="fresh", cls="NiTriShape"):
        return {"label": "x", "kind": kind, "class": cls, "words": words}

    def tallies(self):
        return {
            field[0]: {"derived_nonzero": 0, "oracle_nonzero": 0, "mismatches": 0}
            for field in ENUM.FIELDS
        }

    def test_nonzero_pinned_field_fails_even_when_both_sides_agree(self):
        spot = [0x11304, 0x1008 | (1 << 8), 0, 0]
        failures = ENUM.compare_rows(
            {"x": self.row(spot)}, {"x": self.row(spot)}, self.tallies()
        )
        self.assertEqual(
            [(f["class"], f["side"]) for f in failures],
            [
                ("pinned_field_violation", "derived"),
                ("pinned_field_violation", "oracle"),
            ],
        )
        self.assertEqual(failures[0]["fields"], [{"field": "spot_lights", "value": 1}])

    def test_one_sided_pinned_field_fails(self):
        left, right = [0x11304, 0x1008, 0, 0], [0x11304, 0x1008, 0, 1 << 31]
        failures = ENUM.compare_rows(
            {"x": self.row(left)}, {"x": self.row(right)}, self.tallies()
        )
        self.assertEqual(
            [(f["class"], f["side"]) for f in failures],
            [("pinned_field_violation", "oracle")],
        )

    def test_pinned_oracle_row_without_a_derived_row_is_tallied_and_reported(self):
        tallies = self.tallies()
        spot = [0x11304, 0x1008 | (1 << 8), 0, 0]
        failures = ENUM.compare_rows({}, {"x": self.row(spot)}, tallies)
        self.assertEqual(
            [f["class"] for f in failures],
            ["pinned_field_violation", "oracle_row_without_derived"],
        )
        self.assertEqual(tallies["spot_lights"]["oracle_nonzero"], 1)
        self.assertEqual(tallies["spot_lights"]["derived_nonzero"], 0)

    def test_pinned_violation_is_reported_beside_a_class_mismatch(self):
        spot = [0x11304, 0x1008 | (1 << 8), 0, 0]
        failures = ENUM.compare_rows(
            {"x": self.row(spot)},
            {"x": self.row(spot, cls="NiTriStrips")},
            self.tallies(),
        )
        self.assertEqual(
            sorted(f["class"] for f in failures),
            ["class_mismatch", "pinned_field_violation", "pinned_field_violation"],
        )

    def test_class_mismatch(self):
        failures = ENUM.compare_rows(
            {"x": self.row(BASE_WORDS)},
            {"x": self.row(BASE_WORDS, cls="NiTriStrips")},
            self.tallies(),
        )
        self.assertEqual([f["class"] for f in failures], ["class_mismatch"])

    def test_matching_row_passes_and_is_tallied(self):
        tallies = self.tallies()
        failures = ENUM.compare_rows(
            {"x": self.row(BASE_WORDS)}, {"x": self.row(BASE_WORDS)}, tallies
        )
        self.assertEqual(failures, [])
        self.assertEqual(tallies["base_map"]["derived_nonzero"], 1)
        self.assertEqual(tallies["base_map"]["mismatches"], 0)

    def test_oracle_words_need_four_unsigned_32_bit_values(self):
        good = ["0x00000001", "0x0000000A", "0xFFFFFFFF", "0x0000abcd"]
        self.assertEqual(ENUM.oracle_words(good), [1, 10, NO, 0xABCD])
        for raw in (
            good[:3],
            good + ["0x00000000"],
            ["0x100000000", "0x00000000", "0x00000000", "0x00000000"],
            ["0x1", "0x00000000", "0x00000000", "0x00000000"],
            ["-0", "0x00000000", "0x00000000", "0x00000000"],
            ["0x1_0", "0x00000000", "0x00000000", "0x00000000"],
            ["0x0000000g", "0x00000000", "0x00000000", "0x00000000"],
            ["0X00000001", "0x00000000", "0x00000000", "0x00000000"],
            ["0x00000001 ", "0x00000000", "0x00000000", "0x00000000"],
            ["00000001", "0x00000000", "0x00000000", "0x00000000"],
            [None, "0x00000000", "0x00000000", "0x00000000"],
            [1, 0, 0, 0],
            "0x1 0x2 0x3 0x4",
        ):
            with self.subTest(raw=raw):
                self.assertIsNone(ENUM.oracle_words(raw))

    def test_coverage_kinds_mark_every_bounded_rule(self):
        bounded = (
            "skin_mode normals colour_stream vertex_colour_source uv_sets "
            "parallax_map base_map normal_map dark_map detail_map bump_map "
            "gloss_map glow_map shader_maps_0_3 shader_map_4 decal_count "
            "per_vertex_lighting point_lights directional_lights "
            "slot_uv_0_5 slot_uv_6_11"
        ).split()
        for name in bounded:
            with self.subTest(field=name):
                self.assertEqual(ENUM.FIELD_BY_NAME[name][4], "derived_range")
        plain = ("specular", "vertex_colour_lighting", "lit", "alpha_test")
        for name in plain:
            with self.subTest(field=name):
                self.assertEqual(ENUM.FIELD_BY_NAME[name][4], "derived")


class Pipeline(unittest.TestCase):
    """The archive scan, oracle join and outputs, end to end."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.counter = 0

    def fpk(self, members):
        head = struct.pack("<I4sHI", 6, b"FPK_", 0, len(members))
        named = [
            (n if isinstance(n, bytes) else n.encode(), data) for n, data in members
        ]
        table_size = sum(4 + ((len(n) + 3) & ~3) + 16 for n, _ in named)
        offset = len(head) + table_size
        table, payload = b"", b""
        for name, data in named:
            padded = (len(name) + 3) & ~3
            table += struct.pack("<I", len(name)) + name.ljust(padded, b"\0")
            table += bytes(8) + struct.pack("<II", len(data), offset + len(payload))
            payload += data
        return head + table + payload

    def game(self, archives):
        """archives is a member list for Test.FPK or a {file name: members} map."""
        if not isinstance(archives, dict):
            archives = {"Test.FPK": archives}
        folder = self.root / "game" / "Resource" / "Common"
        folder.mkdir(parents=True, exist_ok=True)
        for name, members in archives.items():
            (folder / name).parent.mkdir(parents=True, exist_ok=True)
            (folder / name).write_bytes(self.fpk(members))
        return self.root / "game"

    @staticmethod
    def words(values):
        return [f"0x{w:08X}" for w in values]

    def plain(self, nif, geometries=(), prepared=(), mesh=()):
        """One oracle scene; geometries, prepared and mesh rows as word lists."""
        scene_rows = {
            "nif": nif,
            "geometries": [
                {
                    "index": i,
                    "class": cls,
                    "object": f"object{i}",
                    "skin": "0x00000000",
                    "descriptor_words": self.words(w),
                }
                for i, (cls, w) in enumerate(geometries)
            ],
            "prepared_geometries": [
                {"index": i, "class": cls, "descriptor_words": self.words(w)}
                for i, cls, w in prepared
            ],
            "mesh_particle_geometries": [
                {
                    "mesh_system": system,
                    "index": i,
                    "class": cls,
                    "descriptor_words": self.words(w),
                }
                for system, i, cls, w in mesh
            ],
        }
        return scene_rows

    def shape(self, nif="model.nif", words=BASE_WORDS):
        return self.plain(nif, [("NiTriShape", words)])

    def oracle(
        self,
        runs,
        descriptors=(),
        summary=None,
        flip=None,
        archives=None,
        index_archives=None,
        run_summaries=None,
    ):
        """runs is a list of scene lists or a {run name: scenes} map.

        archives is the list every run's summary records; index_archives is
        the legacy index-level key.
        """
        if not isinstance(runs, dict):
            runs = {"run0": runs}
        folder = self.root / "oracle"
        folder.mkdir(exist_ok=True)
        entries = []
        for position, (name, scenes) in enumerate(runs.items()):
            scenes = json.loads(json.dumps(scenes))
            listed = list(descriptors)
            for scene in scenes:
                for key in (
                    "geometries",
                    "prepared_geometries",
                    "mesh_particle_geometries",
                ):
                    for row in scene.get(key, []):
                        if "descriptor_index" not in row:
                            row["descriptor_index"] = len(listed)
                            label = self.row_label(scene, key, row)
                            listed.append(self.descriptor(len(listed), row, [label]))
            rig = {"nif": "effectlights.nif", "loaded": 1}
            if archives is not None:
                rig["depth_truncated"] = 0
            body = {
                "result": "completed",
                "failures": [],
                "scenes": scenes,
                "light_rig": rig,
            }
            if archives is not None:
                body["archives"] = archives
            body.update(summary or {})
            body.update((run_summaries or {}).get(name, {}))
            files = {
                "summary.json": json.dumps(body),
                "capture-manifest.json": json.dumps({"descriptors": listed}),
            }
            entry = {"name": name}
            for key, text in files.items():
                path = f"{position}-{key}"
                (folder / path).write_text(text)
                digest = hashlib.sha256(text.encode()).hexdigest()
                if flip == key and position == 0:
                    digest = "0" * 64
                entry[key] = {"path": path, "sha256": digest}
            entries.append(entry)
        path = folder / "index.json"
        index = {"runs": entries}
        if index_archives is not None:
            index["archives"] = index_archives
        path.write_text(json.dumps(index))
        return path

    @staticmethod
    def row_label(scene, key, row):
        if "nif" in scene:
            base = f"nif:{scene['nif']}"
        else:
            base = f"gr2:{scene['gr2']}/root{scene.get('root_index', 0)}"
        if key == "geometries":
            return f"{base}/geometry{row['index']}"
        if key == "prepared_geometries":
            return f"{base}/geometry{row['index']}-prepared"
        systems = [
            g["object"]
            for g in scene["geometries"]
            if g["class"] == "NiMeshParticleSystem"
        ]
        ordinal = systems.index(row["mesh_system"]) if systems else 0
        return f"{base}/meshsystem{ordinal}/mesh{row['index']}"

    @staticmethod
    def descriptor(index, row, sources=()):
        return {
            "index": index,
            "words": row["descriptor_words"],
            "sources": list(sources),
            "status": "ok",
            "failure": "",
            "captures": ["capture"],
        }

    def binding(self, game):
        return [
            {"path": p.relative_to(game).as_posix(), "sha256": ENUM.file_sha256(p)}
            for p in ENUM.discover_archives(game)
        ]

    def run_tool(self, game, index, out=None, extra=()):
        self.counter += 1
        out = out or self.root / f"out{self.counter}"
        args = [
            "--game-root",
            str(game),
            "--oracle-index",
            str(index),
            "--out",
            str(out),
            "--expected-archives",
            "",
            "--expected-totals",
            "",
            *extra,
        ]
        with (
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            code = ENUM.main(args)
        return code, out

    def rig(self):
        blocks = Blocks()
        lights = [
            blocks.add("NiDirectionalLight", light_payload()),
            blocks.add("NiAmbientLight", light_payload()),
        ]
        blocks.add("NiNode", node_payload(lights))
        return ("effectlights.nif", blocks.nif())

    def members(self, model=None):
        _, model_nif = scene()
        return [self.rig(), ("model.nif", model or model_nif)]

    def closure(self, out):
        return (out / "closure.md").read_text()

    def dispositions(self, out):
        """Inventory dispositions per member name, in inventory order."""
        inventory = json.loads((out / "inventory.json").read_text())
        found = {}
        for item in inventory["members"]:
            found.setdefault(item["member"], []).append(item["disposition"])
        return found

    def failing(self, out):
        """The failing class lines of closure.md as a {class: count} map."""
        lines = self.closure(out).split("## Failing classes")[1].split("\n## ")[0]
        found = {}
        for line in lines.splitlines():
            if line.startswith("- "):
                key, _, count = line[2:].partition(": ")
                found[key] = int(count)
        return found

    def fail_with(self, game, index, classes, extra=()):
        code, out = self.run_tool(game, index, extra=extra)
        self.assertEqual(code, 1, self.closure(out))
        self.assertEqual(self.failing(out), classes)
        return out

    def test_complete_closure_exits_zero(self):
        game = self.game(self.members())
        code, out = self.run_tool(game, self.oracle([self.shape()]))
        self.assertEqual(code, 0, self.closure(out))
        self.assertIn("Verdict: complete", self.closure(out))
        descriptors = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(
            descriptors["descriptors"],
            [
                {
                    "words": ["0x00011304", "0x00001008", "0x00000000", "0x00000000"],
                    "sources": ["nif:model.nif/geometry0"],
                    "bases": ["derived"],
                }
            ],
        )
        self.assertEqual(descriptors["glow_variants"], [])
        self.assertEqual(descriptors["multi_archive_sources"], {})
        inventory = json.loads((out / "inventory.json").read_text())
        dispositions = {m["member"]: m["disposition"] for m in inventory["members"]}
        self.assertEqual(
            dispositions,
            {
                "effectlights.nif": "no_geometry",
                "model.nif": "default_material_geometry",
            },
        )
        self.assertEqual(len(inventory["archives"][0]["sha256"]), 64)
        self.assertEqual(
            inventory["closure"],
            {
                "complete": True,
                "failing": {},
                "descriptors_sha256": hashlib.sha256(
                    (out / "descriptors.json").read_bytes()
                ).hexdigest(),
                "descriptor_count": 1,
                "expected_archives": [],
                "archives_held": True,
                "expected_totals": {},
                "totals_held": True,
            },
        )

    def test_word_mismatch_fails(self):
        game = self.game(self.members())
        oracle = self.oracle([self.shape(words=[0x11304, 0x1008, 0, 4])])
        self.fail_with(game, oracle, {"word_mismatch": 1})

    def test_pinned_field_violation_fails(self):
        game = self.game(self.members())
        oracle = self.oracle([self.shape(words=[0x11304 | 0x400, 0x1008, 0, 0])])
        self.fail_with(game, oracle, {"pinned_field_violation": 1})

    def test_class_mismatch_fails(self):
        game = self.game(self.members())
        oracle = self.oracle([self.plain("model.nif", [("NiTriStrips", BASE_WORDS)])])
        self.fail_with(game, oracle, {"class_mismatch": 1})

    def test_missing_and_extra_oracle_rows_fail(self):
        game = self.game(self.members())
        self.fail_with(
            game,
            self.oracle([self.plain("model.nif")]),
            {"derived_row_without_oracle": 1},
        )
        two = self.plain("model.nif", [("NiTriShape", BASE_WORDS)] * 2)
        self.fail_with(game, self.oracle([two]), {"oracle_row_without_derived": 1})

    def test_duplicate_oracle_labels_fail(self):
        game = self.game(self.members())
        oracle = self.oracle([self.shape(), self.shape()])
        self.fail_with(game, oracle, {"oracle_failure": 1})

    def test_oracle_descriptor_words_must_be_four_32_bit_values(self):
        game = self.game(self.members())
        for raw in (
            ["0x11304", "0x1008", "0"],
            ["0x11304", "0x1008", "0", "0x100000000"],
        ):
            with self.subTest(raw=raw):
                one = self.shape()
                one["geometries"][0]["descriptor_words"] = raw
                out = self.fail_with(
                    game,
                    self.oracle([one]),
                    {"derived_row_without_oracle": 1, "oracle_failure": 1},
                )
                self.assertIn("descriptor words", self.closure(out))

    def test_summary_and_manifest_failures(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()], summary={"result": "failed"})
        self.fail_with(game, index, {"oracle_failure": 1})
        index = self.oracle([self.shape()], summary={"failures": ["x"]})
        self.fail_with(game, index, {"oracle_failure": 1})
        bad = {"index": 0, "status": "error", "failure": "boom", "captures": []}
        index = self.oracle([self.shape()], [bad])
        self.fail_with(game, index, {"oracle_failure": 1})
        silent = {"index": 0, "status": "ok", "failure": "boom", "captures": [1]}
        self.fail_with(
            game, self.oracle([self.shape()], [silent]), {"oracle_failure": 1}
        )

    def test_unknown_block_fails_closure(self):
        blocks = Blocks()
        odd = blocks.add("NiOddLeaf", b"")
        blocks.add("NiNode", node_payload([odd]))
        game = self.game(self.members(blocks.nif()))
        out = self.fail_with(
            game, self.oracle([self.plain("model.nif")]), {"unknown_block": 1}
        )
        inventory = json.loads((out / "inventory.json").read_text())
        model = [m for m in inventory["members"] if m["member"] == "model.nif"]
        self.assertEqual(model[0]["disposition"], "unknown_block")

    def test_inventory_records_the_failing_classes_sorted(self):
        game = self.game(self.members())
        out = self.fail_with(
            game,
            self.oracle([self.shape()]),
            {"archive_missing": 1, "inventory_total_mismatch": 1},
            extra=["--expected-archives", "Test,Other", "--expected-totals", "files=3"],
        )
        text = (out / "inventory.json").read_text()
        inventory = json.loads(text)
        closure = inventory["closure"]
        self.assertIs(closure["complete"], False)
        self.assertEqual(
            closure["failing"], {"archive_missing": 1, "inventory_total_mismatch": 1}
        )
        self.assertLess(
            text.index('"archive_missing"'), text.index('"inventory_total_mismatch"')
        )
        self.assertEqual(closure["expected_archives"], ["Other", "Test"])
        self.assertIs(closure["archives_held"], False)
        self.assertEqual(closure["expected_totals"], {"files": 3})
        self.assertIs(closure["totals_held"], False)

    def test_inventory_records_expected_archives_and_totals_that_held(self):
        game = self.game(self.members())
        code, out = self.run_tool(
            game,
            self.oracle([self.shape()]),
            extra=["--expected-archives", "Test", "--expected-totals", "files=1"],
        )
        self.assertEqual(code, 0, self.closure(out))
        closure = json.loads((out / "inventory.json").read_text())["closure"]
        self.assertEqual(closure["expected_archives"], ["Test"])
        self.assertIs(closure["archives_held"], True)
        self.assertEqual(closure["expected_totals"], {"files": 1})
        self.assertIs(closure["totals_held"], True)

    def test_unknown_mapping_member_is_not_a_default_material_member(self):
        blocks = Blocks()
        fog = blocks.add("NiFogProperty", flags_payload(1, 16))
        data = blocks.add("NiTriShapeData", data_payload())
        shape = blocks.add("NiTriShape", geometry_payload(data, [fog]))
        blocks.add("NiNode", node_payload([shape]))
        game = self.game(self.members(blocks.nif()))
        out = self.fail_with(
            game,
            self.oracle([self.shape()]),
            {"oracle_row_without_derived": 1, "unknown_mapping:fog": 1},
        )
        inventory = json.loads((out / "inventory.json").read_text())
        model = [m for m in inventory["members"] if m["member"] == "model.nif"]
        self.assertEqual(model[0]["disposition"], "unknown_mapping")
        descriptors = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(descriptors["descriptors"], [])

    def gr2_scene(self, name="thing.gr2", skinned=False, root=0, count=1, **over):
        rows = [("NiTriShape", BASE_WORDS)]
        scene = self.plain(name, rows)
        del scene["nif"]
        if skinned:
            scene["geometries"][0]["skin"] = "0x40000000"
            scene["prepared_geometries"] = [
                {
                    "index": 0,
                    "class": "NiTriShape",
                    "route": "traversal",
                    "descriptor_words": self.words(BASE_WORDS),
                }
            ]
        header = {
            "gr2": name,
            "root_index": root,
            "root_count": count,
            "root_total": count,
            "roots_invalid": 0,
            "roots_omitted": 0,
            "depth_truncated": 0,
        }
        return {**scene, **header, **over}

    def gr2_game(self, **named):
        return self.game(
            {"A.FPK": [self.rig(), ("thing.gr2", b"one")], **named},
        )

    def no_model_scene(self, name="thing.gr2"):
        return {
            "gr2": name,
            "converter": "0x82001234",
            "root_count": 0,
            "root_total": 0,
            "roots_invalid": 0,
            "roots_omitted": 0,
            "geometries": [],
            "depth_truncated": 0,
        }

    def no_model_run(self, *names, extra=()):
        failures = [f"GR2 produced no models: {n}" for n in names] + list(extra)
        verdict = f"failed: {len(failures)} required step(s) failed"
        return {"result": verdict, "failures": failures}

    def witness(self, game, scenes, **kwargs):
        return self.oracle(scenes, archives=self.binding(game), **kwargs)

    def not_witnessed(self, game, scenes, extra=None, **kwargs):
        classes = {"unknown_mapping:gr2_not_witnessed": 1, **(extra or {})}
        index = self.witness(game, scenes, **kwargs)
        return self.fail_with(game, index, classes)

    def test_gr2_member_is_an_unknown_mapping(self):
        game = self.game(self.members() + [("thing.gr2", b"granny")])
        classes = {"unknown_mapping:gr2_not_witnessed": 1}
        self.fail_with(game, self.oracle([self.shape()]), classes)

    def test_named_material_row_is_enumerated_with_its_glow_variant(self):
        _, named = scene(material=0)
        game = self.game([self.rig(), ("model.nif", named)])
        code, out = self.run_tool(game, self.oracle([self.shape()]))
        self.assertEqual(code, 0, self.closure(out))
        found = json.loads((out / "descriptors.json").read_text())
        bases = {d["sources"][0]: d["bases"] for d in found["descriptors"]}
        self.assertEqual(
            bases,
            {
                "nif:model.nif/geometry0": ["derived_named"],
                "nif:model.nif/geometry0+glow": ["glow_variant"],
            },
        )
        self.assertEqual(
            [(v["label"], v["variant_of"]) for v in found["glow_variants"]],
            [("nif:model.nif/geometry0+glow", "nif:model.nif/geometry0")],
        )
        self.assertEqual(found["descriptors"][0]["words"][0], "0x00011304")
        self.assertEqual(found["descriptors"][1]["words"][0], "0x01011304")
        self.assertEqual(found["named_material_sources"][0]["material"], "Other")
        inventory = json.loads((out / "inventory.json").read_text())
        self.assertEqual(inventory["oracle"]["rows"], 1)
        self.assertEqual(inventory["closure"]["descriptor_count"], 2)
        self.assertIn("- descriptors with basis derived_named: 1", self.closure(out))
        self.assertIn("- rows with basis glow_variant: 1", self.closure(out))
        oracle = self.oracle([self.shape(words=[0x11304, 0x1008, 0, 4])])
        out = self.fail_with(game, oracle, {"word_mismatch": 1})
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(found["glow_variants"], [])
        self.assertEqual(len(found["descriptors"]), 1)

    def test_gr2_member_with_oracle_scenes_is_witnessed(self):
        game = self.gr2_game()
        code, out = self.run_tool(game, self.witness(game, [self.gr2_scene()]))
        self.assertEqual(code, 0, self.closure(out))
        self.assertEqual(self.dispositions(out)["thing.gr2"], ["witnessed_model"])
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(
            {d["sources"][0]: d["bases"] for d in found["descriptors"]},
            {
                "gr2:thing.gr2/root0/geometry0": ["witnessed"],
                "gr2:thing.gr2/root0/geometry0+glow": ["glow_variant"],
            },
        )
        self.assertIn("- descriptors with basis witnessed: 1", self.closure(out))

    def unbound_gr2(self, game, detail, scenes=None, archives=None, **kwargs):
        """A GR2 run that the per-run binding rejects, with the reason shown."""
        classes = {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1}
        scenes = [self.gr2_scene()] if scenes is None else scenes
        archives = self.binding(game) if archives is None else archives
        index = self.oracle(scenes, archives=archives, **kwargs)
        out = self.fail_with(game, index, classes)
        self.assertIn(detail, self.closure(out))
        self.assertEqual(self.dispositions(out)["thing.gr2"], ["unknown_mapping"])

    def test_gr2_run_must_record_the_archives_the_tool_read(self):
        game = self.gr2_game(**{"B.FPK": [("notes.txt", b"two")]})
        held = self.binding(game)
        wrong = dict(held[0], sha256="0" * 64)
        self.unbound_gr2(game, "archives differ", archives=[wrong, held[1]])
        self.unbound_gr2(game, "archives differ", archives=held[:1])
        extra = {"path": "Resource/Common/C.FPK", "sha256": "1" * 64}
        self.unbound_gr2(game, "archives differ", archives=[*held, extra])
        self.unbound_gr2(game, "archives duplicated", archives=[*held, held[0]])
        self.unbound_gr2(game, "archives malformed", archives=[{"path": "x"}, *held])
        self.unbound_gr2(game, "archives malformed", archives="none")
        out = self.fail_with(
            game,
            self.oracle([self.gr2_scene()]),
            {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1},
        )
        self.assertIn("archives missing", self.closure(out))

    def test_gr2_run_binds_a_no_model_message(self):
        game = self.gr2_game()
        self.unbound_gr2(
            game,
            "archives differ",
            scenes=[self.no_model_scene()],
            archives=[{"path": "Resource/Common/A.FPK", "sha256": "0" * 64}],
            summary=self.no_model_run("thing.gr2"),
        )

    def test_gr2_run_must_report_no_depth_truncation(self):
        game = self.gr2_game()
        truncated = self.gr2_scene(depth_truncated=2)
        self.unbound_gr2(game, "scene truncated", scenes=[truncated])
        for bad in (True, "0", None):
            with self.subTest(bad=bad):
                scene = self.gr2_scene(depth_truncated=bad)
                self.unbound_gr2(game, "missing or malformed", scenes=[scene])
        absent = self.gr2_scene()
        del absent["depth_truncated"]
        self.unbound_gr2(game, "missing or malformed", scenes=[absent])
        empty = self.no_model_scene()
        empty["depth_truncated"] = 1
        self.unbound_gr2(
            game,
            "scene truncated",
            scenes=[empty],
            summary=self.no_model_run("thing.gr2"),
        )

    def test_gr2_run_must_report_a_whole_light_rig(self):
        game = self.gr2_game()
        base = {"nif": "effectlights.nif", "loaded": 1}
        for bad in (2, True, "0", None):
            with self.subTest(bad=bad):
                rig = dict(base, depth_truncated=bad)
                detail = "truncated" if bad == 2 else "missing or malformed"
                self.unbound_gr2(game, detail, summary={"light_rig": rig})
        self.unbound_gr2(game, "missing or malformed", summary={"light_rig": base})

    def test_nif_run_light_rig_depth_is_enforced_only_when_present(self):
        game = self.game(self.members())
        base = {"nif": "effectlights.nif", "loaded": 1}
        code, out = self.run_tool(
            game, self.oracle([self.shape()], summary={"light_rig": base})
        )
        self.assertEqual(code, 0, self.closure(out))
        rig = dict(base, depth_truncated=1)
        index = self.oracle([self.shape()], summary={"light_rig": rig})
        out = self.fail_with(game, index, {"oracle_failure": 1})
        self.assertIn("light rig truncated", self.closure(out))

    def test_archive_order_does_not_matter(self):
        game = self.gr2_game(**{"B.FPK": [("notes.txt", b"two")]})
        held = self.binding(game)[::-1]
        code, out = self.run_tool(game, self.oracle([self.gr2_scene()], archives=held))
        self.assertEqual(code, 0, self.closure(out))

    def test_archive_path_must_match_exactly(self):
        game = self.gr2_game()
        held = self.binding(game)
        for path in ("resource/common/a.fpk", "Resource\\Common\\A.FPK"):
            with self.subTest(path=path):
                other = [dict(held[0], path=path)]
                self.unbound_gr2(game, "archives differ", archives=other)

    def test_message_only_run_is_subject_to_the_archive_and_depth_rules(self):
        game = self.gr2_game()
        verdict = self.no_model_run("thing.gr2")
        held = self.binding(game)
        for archives in (None, [dict(held[0], sha256="0" * 64)]):
            with self.subTest(archives=archives):
                index = self.oracle([], archives=archives, summary=verdict)
                classes = {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1}
                self.fail_with(game, index, classes)
        rig = {"nif": "effectlights.nif", "loaded": 1, "depth_truncated": 1}
        summary = dict(verdict, light_rig=rig)
        index = self.oracle([], archives=held, summary=summary)
        out = self.fail_with(game, index, classes)
        self.assertIn("truncated", self.closure(out))

    def test_a_truncated_scene_only_spoils_its_own_run(self):
        members = [self.rig(), ("thing.gr2", b"one"), ("b.gr2", b"2")]
        game = self.game({"A.FPK": members})
        runs = {
            "run0": [self.gr2_scene(depth_truncated=1)],
            "run1": [self.gr2_scene("b.gr2")],
        }
        out = self.fail_with(
            game,
            self.witness(game, runs),
            {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1},
        )
        self.assertEqual(self.dispositions(out)["b.gr2"], ["witnessed_model"])

    def test_index_level_archives_key_is_ignored(self):
        game = self.gr2_game()
        stale = [{"path": "Resource/Common/A.FPK", "sha256": "0" * 64}]
        index = self.witness(game, [self.gr2_scene()], index_archives=stale)
        code, out = self.run_tool(game, index)
        self.assertEqual(code, 0, self.closure(out))

    def test_nif_run_without_the_keys_is_accepted_and_with_them_is_enforced(self):
        game = self.game(self.members())
        held = self.binding(game)
        code, out = self.run_tool(game, self.oracle([self.shape()], archives=held))
        self.assertEqual(code, 0, self.closure(out))
        wrong = [dict(held[0], sha256="0" * 64)]
        index = self.oracle([self.shape()], archives=wrong)
        out = self.fail_with(game, index, {"oracle_failure": 1})
        self.assertIn("archives differ", self.closure(out))
        truncated = dict(self.shape(), depth_truncated=1)
        index = self.oracle([truncated], archives=held)
        out = self.fail_with(game, index, {"oracle_failure": 1})
        self.assertIn("scene truncated", self.closure(out))
        index = self.oracle([dict(self.shape(), depth_truncated=True)])
        out = self.fail_with(game, index, {"oracle_failure": 1})
        self.assertIn("missing or malformed", self.closure(out))

    def test_gr2_scene_from_a_failed_run_is_not_a_witness(self):
        game = self.gr2_game()
        out = self.not_witnessed(
            game,
            [self.gr2_scene()],
            {"oracle_failure": 1},
            summary={"failures": ["boom"]},
        )
        self.assertEqual(self.dispositions(out)["thing.gr2"], ["unknown_mapping"])

    def test_gr2_oracle_names_without_a_member_fail(self):
        game = self.game([self.rig()])
        index = self.witness(
            game, [self.gr2_scene()], summary=self.no_model_run("ghost.gr2")
        )
        self.fail_with(game, index, {"oracle_gr2_without_member": 2})

    def test_gr2_roots_must_all_be_present_exactly_once(self):
        game = self.gr2_game()
        both = [self.gr2_scene(root=0, count=2), self.gr2_scene(root=1, count=2)]
        code, out = self.run_tool(game, self.witness(game, both))
        self.assertEqual(code, 0, self.closure(out))
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(len(found["descriptors"][0]["sources"]), 2)
        out = self.not_witnessed(game, [self.gr2_scene(root=0, count=2)])
        self.assertIn("roots incomplete", self.closure(out))
        self.not_witnessed(game, [self.gr2_scene(roots_omitted=1)])
        self.not_witnessed(game, [self.gr2_scene(roots_invalid=1)])
        self.not_witnessed(game, [self.gr2_scene(root=1, count=1)])

    def test_gr2_skinned_geometry_needs_its_traversal_prepared_rows(self):
        game = self.gr2_game()
        code, out = self.run_tool(
            game, self.witness(game, [self.gr2_scene(skinned=True)])
        )
        self.assertEqual(code, 0, self.closure(out))
        self.assertEqual(
            len(json.loads((out / "inventory.json").read_text())["members"]), 2
        )
        fresh_only = self.gr2_scene(skinned=True)
        del fresh_only["prepared_geometries"]
        self.not_witnessed(game, [fresh_only])
        released = self.gr2_scene(skinned=True)
        released["prepared_geometries"][0]["route"] = "release"
        self.not_witnessed(game, [released])
        unprepared = self.gr2_scene()
        del unprepared["prepared_geometries"]
        self.not_witnessed(game, [unprepared])

    def test_gr2_that_produces_no_model_is_closed_but_counted_and_listed(self):
        game = self.gr2_game()
        verdict = self.no_model_run("thing.gr2")
        index = self.witness(game, [self.no_model_scene()], summary=verdict)
        code, out = self.run_tool(game, index)
        self.assertEqual(code, 0, self.closure(out))
        self.assertEqual(self.dispositions(out)["thing.gr2"], ["gr2_no_model"])
        self.assertIn("- gr2 members gr2_no_model: 1", self.closure(out))
        self.assertIn(
            "- GR2 members that produce no model: thing.gr2", self.closure(out)
        )
        unbound = self.oracle([self.no_model_scene()], summary=verdict)
        classes = {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1}
        out = self.fail_with(game, unbound, classes)
        self.assertIn("archives missing", self.closure(out))

    def test_a_failing_run_closes_no_member_in_it(self):
        members = [("thing.gr2", b"one"), ("b.gr2", b"two"), ("c.gr2", b"three")]
        game = self.game({"A.FPK": [self.rig(), *members]})
        bad = self.gr2_scene("b.gr2")
        bad["geometries"][0]["descriptor_index"] = 99
        scenes = [self.gr2_scene(), bad, self.no_model_scene("c.gr2")]
        index = self.witness(game, scenes, summary=self.no_model_run("c.gr2"))
        classes = {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 3}
        out = self.fail_with(game, index, classes)
        self.assertEqual(
            self.dispositions(out),
            {
                "effectlights.nif": ["no_geometry"],
                "thing.gr2": ["unknown_mapping"],
                "b.gr2": ["unknown_mapping"],
                "c.gr2": ["unknown_mapping"],
            },
        )

    def test_no_model_message_and_empty_scene_must_share_a_run(self):
        game = self.gr2_game()
        runs = {"run0": [], "run1": [self.no_model_scene()]}
        verdict = {"run0": self.no_model_run("thing.gr2")}
        index = self.witness(game, runs, run_summaries=verdict)
        out = self.fail_with(game, index, {"unknown_mapping:gr2_not_witnessed": 1})
        self.assertIn("empty scene without a message in its run", self.closure(out))
        self.assertIn("no empty scene in the message run", self.closure(out))
        same = {"run0": [self.no_model_scene()], "run1": []}
        verdict = {"run0": self.no_model_run("thing.gr2")}
        index = self.witness(game, same, run_summaries=verdict)
        code, out = self.run_tool(game, index)
        self.assertEqual(code, 0, self.closure(out))

    def test_empty_scene_needs_zero_counts_and_no_geometry_rows(self):
        game = self.gr2_game()
        verdict = self.no_model_run("thing.gr2")
        row = self.shape()["geometries"]
        cases = (
            {"root_count": 1},
            {"root_total": 1},
            {"root_total": None},
            {"geometries": row},
            {"prepared_geometries": row},
            {"mesh_particle_geometries": row},
        )
        for over in cases:
            with self.subTest(over=over):
                scene = {**self.no_model_scene(), **over}
                out = self.not_witnessed(game, [scene], summary=verdict)
                self.assertIn("empty scene is not empty", self.closure(out))

    def test_no_model_needs_a_loaded_converter_and_no_dropped_roots(self):
        game = self.gr2_game()
        verdict = self.no_model_run("thing.gr2")
        cases = (
            ("null converter", {"converter": "0x00000000"}, "loaded converter"),
            ("malformed converter", {"converter": "0"}, "loaded converter"),
            ("unreported converter", {"converter": None}, "loaded converter"),
            ("invalid roots", {"roots_invalid": 1}, "invalid or omitted roots"),
            ("omitted roots", {"roots_omitted": 2}, "invalid or omitted roots"),
            ("unreported roots", {"roots_omitted": None}, "invalid or omitted roots"),
        )
        for name, over, reason in cases:
            with self.subTest(name):
                scene = {**self.no_model_scene(), **over}
                out = self.not_witnessed(game, [scene], summary=verdict)
                self.assertIn(reason, self.closure(out))

    def test_every_run_reporting_a_no_model_member_must_hold_a_loaded_converter(self):
        game = self.gr2_game()
        verdict = self.no_model_run("thing.gr2")
        null = {**self.no_model_scene(), "converter": "0x00000000"}
        runs = {"run0": [self.no_model_scene()], "run1": [null]}
        both = {"run0": verdict, "run1": verdict}
        out = self.not_witnessed(game, runs, run_summaries=both)
        self.assertIn("loaded converter", self.closure(out))

    def test_a_gr2_load_failure_message_fails_the_member(self):
        game = self.gr2_game()
        failures = ["GR2 failed to load: thing.gr2"]
        verdict = {"result": "failed: 1 required step(s) failed", "failures": failures}
        out = self.not_witnessed(
            game,
            [self.no_model_scene()],
            {"oracle_failure": 1},
            summary=verdict,
        )
        self.assertIn("GR2 failed to load", self.closure(out))

    def test_gr2_roots_from_different_runs_are_not_combined(self):
        game = self.gr2_game()
        split = {
            "run0": [self.gr2_scene(root=0, count=2)],
            "run1": [self.gr2_scene(root=1, count=2)],
        }
        out = self.not_witnessed(game, split)
        self.assertIn("roots incomplete", self.closure(out))
        twice = {"run0": [self.gr2_scene()], "run1": [self.gr2_scene()]}
        classes = {"oracle_failure": 1, "unknown_mapping:gr2_not_witnessed": 1}
        self.fail_with(game, self.witness(game, twice), classes)

    def test_gr2_scene_with_mesh_particle_geometry_is_not_witnessed(self):
        game = self.gr2_game()
        scene = self.gr2_scene()
        scene["geometries"][0]["class"] = "NiMeshParticleSystem"
        scene["mesh_particle_geometries"] = [
            {
                "mesh_system": "object0",
                "index": 0,
                "class": "NiTriShape",
                "descriptor_words": self.words(BASE_WORDS),
            }
        ]
        out = self.not_witnessed(game, [scene])
        self.assertIn("mesh particle geometry", self.closure(out))

    def test_gr2_geometry_indices_must_run_from_zero_without_gaps(self):
        game = self.gr2_game()
        late = self.gr2_scene()
        late["geometries"][0]["index"] = 1
        out = self.not_witnessed(game, [late])
        self.assertIn("geometry indices", self.closure(out))

    def test_nif_geometry_indices_must_run_from_zero_without_gaps(self):
        late_nif = self.shape()
        late_nif["geometries"][0]["index"] = 1
        game = self.game(self.members())
        self.fail_with(
            game,
            self.oracle([late_nif]),
            {
                "derived_row_without_oracle": 1,
                "oracle_failure": 1,
                "oracle_row_without_derived": 1,
            },
        )

    def named_game(self):
        _, named = scene(material=0)
        return self.game([self.rig(), ("model.nif", named)])

    def no_variants(self, out):
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(found["glow_variants"], [])
        self.assertEqual(len(found["descriptors"]), 1)

    def test_glow_variant_needs_a_sound_member_and_run(self):
        game = self.named_game()
        gap = self.plain("model.nif", [("NiTriShape", BASE_WORDS)] * 2)
        gap["geometries"][1]["index"] = 5
        classes = {"oracle_row_without_derived": 1, "oracle_failure": 1}
        self.no_variants(self.fail_with(game, self.oracle([gap]), classes))
        failed = self.oracle([self.shape()], summary={"failures": ["boom"]})
        self.no_variants(self.fail_with(game, failed, {"oracle_failure": 1}))
        stray = self.shape()
        stray["geometries"][0]["index"] = 5
        two = self.oracle({"run0": [self.shape()], "run1": [stray]})
        self.no_variants(self.fail_with(game, two, classes))

    def test_a_failing_sibling_row_blocks_every_variant_of_the_member(self):
        blocks = Blocks(strings=("Other",))
        kids = []
        for material in (0, None):
            tex = blocks.add("NiTexturingProperty", texturing_payload(4, {0: ()}))
            data = blocks.add("NiTriShapeData", data_payload())
            shape = geometry_payload(data, [tex], material=material)
            kids.append(blocks.add("NiTriShape", shape))
        blocks.add("NiNode", node_payload(kids))
        game = self.game([self.rig(), ("model.nif", blocks.nif())])
        both = [("NiTriShape", BASE_WORDS), ("NiTriShape", [0x11304, 0x1008, 0, 4])]
        index = self.oracle([self.plain("model.nif", both)])
        out = self.fail_with(game, index, {"word_mismatch": 1})
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(found["glow_variants"], [])
        sound = self.oracle([self.plain("model.nif", [("NiTriShape", BASE_WORDS)] * 2)])
        code, out = self.run_tool(game, sound)
        self.assertEqual(code, 0, self.closure(out))
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(len(found["glow_variants"]), 1)

    def test_light_rig_must_be_loaded_in_the_run(self):
        game = self.named_game()
        bad = ({"nif": "effectlights.nif", "loaded": x} for x in (0, -1, True, "1"))
        for rig in (None, {"loaded": 1}, *bad):
            with self.subTest(rig=rig):
                index = self.oracle([self.shape()], summary={"light_rig": rig})
                self.no_variants(self.fail_with(game, index, {"oracle_failure": 1}))

    def test_light_rig_loaded_may_be_any_positive_count(self):
        game = self.named_game()
        rig = {"nif": "effectlights.nif", "loaded": 255}
        code, out = self.run_tool(
            game, self.oracle([self.shape()], summary={"light_rig": rig})
        )
        self.assertEqual(code, 0, self.closure(out))

    def test_gr2_witness_needs_the_light_rig_loaded(self):
        game = self.gr2_game()
        out = self.not_witnessed(
            game,
            [self.gr2_scene()],
            {"oracle_failure": 1},
            summary={"light_rig": None},
        )
        self.assertIn("light rig", self.closure(out))

    def test_scene_rows_must_join_the_manifest_by_index_and_words(self):
        game = self.game(self.members())
        row = self.shape()["geometries"][0]
        other = {**row, "descriptor_words": self.words([1, 2, 3, 4])}
        label = "nif:model.nif/geometry0"
        wrong_words = [self.descriptor(0, other, [label])]
        missing = [self.descriptor(1, row, [label])]
        elsewhere = [self.descriptor(0, row, ["nif:other.nif/geometry0"])]
        expected = {"derived_row_without_oracle": 1, "oracle_failure": 1}
        for listed in (wrong_words, missing, elsewhere):
            with self.subTest(listed=listed):
                scene = self.shape()
                scene["geometries"][0]["descriptor_index"] = 0
                index = self.oracle([scene], descriptors=listed)
                self.fail_with(game, index, expected)

    def test_gr2_rows_must_join_the_manifest(self):
        game = self.gr2_game()
        row = self.shape()["geometries"][0]
        other = {**row, "descriptor_words": self.words([1, 2, 3, 4])}
        label = "gr2:thing.gr2/root0/geometry0"
        scene = self.gr2_scene()
        scene["geometries"][0]["descriptor_index"] = 0
        for listed in (
            [self.descriptor(0, other, [label])],
            [self.descriptor(0, row, ["gr2:other.gr2/root0/geometry0"])],
            [self.descriptor(0, row, [])],
        ):
            with self.subTest(listed=listed):
                out = self.not_witnessed(
                    game, [scene], {"oracle_failure": 1}, descriptors=listed
                )
                self.assertIn("manifest join", self.closure(out))
        good = [self.descriptor(0, row, [label, "other"])]
        code, out = self.run_tool(game, self.witness(game, [scene], descriptors=good))
        self.assertEqual(code, 0, self.closure(out))

    def test_no_model_messages_are_recorded_independently_of_scenes(self):
        game = self.gr2_game()
        other = self.no_model_run("other.gr2")
        self.not_witnessed(
            game,
            [self.no_model_scene()],
            {"oracle_gr2_without_member": 1},
            summary=other,
        )
        message_only = self.no_model_run("thing.gr2")
        self.not_witnessed(game, [], summary=message_only)
        out = self.not_witnessed(
            game,
            [self.gr2_scene()],
            {"oracle_gr2_conflict": 1},
            summary=message_only,
        )
        self.assertIn("rooted and no-model", self.closure(out))
        both = [self.gr2_scene(), self.no_model_scene()]
        self.not_witnessed(game, both, {"oracle_gr2_conflict": 1})

    def test_no_model_diagnosis_stays_visible_beside_another_failure(self):
        game = self.gr2_game()
        mixed = self.no_model_run("thing.gr2", extra=["boom"])
        out = self.not_witnessed(
            game, [self.no_model_scene()], {"oracle_failure": 1}, summary=mixed
        )
        self.assertIn("no-model message recorded", self.closure(out))

    def test_duplicate_gr2_members_must_be_the_same_bytes(self):
        same = self.gr2_game(**{"B.FPK": [("thing.gr2", b"one")]})
        code, out = self.run_tool(same, self.witness(same, [self.gr2_scene()]))
        self.assertEqual(code, 0, self.closure(out))
        found = json.loads((out / "descriptors.json").read_text())
        self.assertEqual(
            list(found["multi_archive_sources"]), ["gr2:thing.gr2/root0/geometry0"]
        )
        other = self.gr2_game(**{"B.FPK": [("thing.gr2", b"two")]})
        out = self.fail_with(
            other,
            self.witness(other, [self.gr2_scene()]),
            {"duplicate_member_conflict": 1},
        )
        self.assertEqual(
            self.dispositions(out)["thing.gr2"], ["duplicate_member_conflict"] * 2
        )

    def test_duplicate_member_names_with_identical_rows(self):
        members = self.members()
        game = self.game({"A.FPK": members, "B.FPK": members[1:]})
        code, out = self.run_tool(game, self.oracle([self.shape()]))
        self.assertEqual(code, 0, self.closure(out))
        descriptors = json.loads((out / "descriptors.json").read_text())
        inventory = json.loads((out / "inventory.json").read_text())
        offsets = {
            m["archive"]: m["offset"]
            for m in inventory["members"]
            if m["member"] == "model.nif"
        }
        folder = "Resource/Common"
        self.assertEqual(
            descriptors["multi_archive_sources"],
            {
                "nif:model.nif/geometry0": [
                    f"{folder}/A.FPK model.nif @{offsets['A.FPK']}",
                    f"{folder}/B.FPK model.nif @{offsets['B.FPK']}",
                ]
            },
        )
        self.assertEqual(len(descriptors["descriptors"][0]["sources"]), 1)

    def test_same_basename_in_two_folders_has_distinct_witnesses(self):
        members = self.members()
        game = self.game({"a/Same.FPK": members, "b/Same.FPK": members[1:]})
        code, out = self.run_tool(game, self.oracle([self.shape()]))
        self.assertEqual(code, 0, self.closure(out))
        descriptors = json.loads((out / "descriptors.json").read_text())
        witnesses = descriptors["multi_archive_sources"]["nif:model.nif/geometry0"]
        self.assertEqual(len(set(witnesses)), 2)
        self.assertTrue(
            witnesses[0].startswith("Resource/Common/a/Same.FPK model.nif @")
        )
        self.assertTrue(
            witnesses[1].startswith("Resource/Common/b/Same.FPK model.nif @")
        )
        inventory = json.loads((out / "inventory.json").read_text())
        paths = sorted(a["path"] for a in inventory["archives"])
        self.assertEqual(
            paths, ["Resource/Common/a/Same.FPK", "Resource/Common/b/Same.FPK"]
        )

    def test_failure_rows_print_the_relative_archive_path(self):
        blocks = Blocks()
        odd = blocks.add("NiOddLeaf", bytes(0))
        blocks.add("NiNode", node_payload([odd]))
        game = self.game(
            {"a/Same.FPK": [self.rig(), ("model.nif", blocks.nif())]},
        )
        out = self.fail_with(
            game, self.oracle([self.plain("model.nif")]), {"unknown_block": 1}
        )
        self.assertIn("[Resource/Common/a/Same.FPK model.nif @", self.closure(out))
        self.assertNotIn("[Same.FPK", self.closure(out))

    def test_duplicate_member_names_with_differing_rows_fail(self):
        _, other = scene(data=data_payload(colours=True))
        game = self.game({"A.FPK": self.members(), "B.FPK": [("model.nif", other)]})
        out = self.fail_with(
            game,
            self.oracle([self.shape()]),
            {"duplicate_member_conflict": 1, "oracle_row_without_derived": 1},
        )
        self.assertIn("A.FPK model.nif", self.closure(out))
        self.assertIn("B.FPK model.nif", self.closure(out))
        self.assertEqual(
            self.dispositions(out)["model.nif"], ["duplicate_member_conflict"] * 2
        )

    def test_duplicate_member_with_geometry_in_one_archive_only_fails(self):
        blocks = Blocks()
        blocks.add("NiNode", node_payload([]))
        empty = ("model.nif", blocks.nif())
        game = self.game({"A.FPK": self.members(), "B.FPK": [empty]})
        out = self.fail_with(
            game,
            self.oracle([self.shape()]),
            {"duplicate_member_conflict": 1, "oracle_row_without_derived": 1},
        )
        self.assertEqual(
            self.dispositions(out)["model.nif"], ["duplicate_member_conflict"] * 2
        )

    def test_malformed_fpk_name_is_a_hard_error(self):
        game = self.game(self.members() + [(b"a\0b.nif", b"")])
        code, out = self.run_tool(game, self.oracle([self.shape()]))
        self.assertEqual(code, 2)
        self.assertFalse(out.exists())

    def test_missing_game_root_is_a_hard_error(self):
        code, out = self.run_tool(self.root / "absent", self.oracle([self.shape()]))
        self.assertEqual(code, 2)
        self.assertFalse(out.exists())

    def test_missing_and_ambiguous_rig(self):
        _, model = scene()
        game = self.game([("model.nif", model)])
        self.fail_with(
            game,
            self.oracle([self.shape()]),
            {"rig_missing": 1, "word_mismatch": 1},
        )
        blocks = Blocks()
        blocks.add("NiNode", node_payload([]))
        other = ("effectlights.nif", blocks.nif())
        game = self.game({"A.FPK": self.members(), "B.FPK": [other]})
        self.fail_with(game, self.oracle([self.shape()]), {"rig_ambiguous": 1})

    def test_missing_archive_and_total_mismatch(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        self.fail_with(
            game,
            index,
            {"archive_missing": 1},
            extra=["--expected-archives", "Test,Other"],
        )
        self.fail_with(
            game,
            index,
            {"inventory_total_mismatch": 1},
            extra=["--expected-totals", "files=3"],
        )

    def test_digest_mismatch_is_refused(self):
        game = self.game(self.members())
        for key in ("summary.json", "capture-manifest.json"):
            with self.subTest(key=key):
                code, out = self.run_tool(game, self.oracle([self.shape()], flip=key))
                self.assertEqual(code, 2)
                self.assertFalse(out.exists())

    def test_unsafe_run_names_are_refused(self):
        game = self.game(self.members())
        for name in ("/abs/run", "C:/run", "../run", "a/../b", "back\\slash", ""):
            with self.subTest(name=name):
                code, out = self.run_tool(game, self.oracle({name: [self.shape()]}))
                self.assertEqual(code, 2)
                self.assertFalse(out.exists())

    def test_run_names_are_sorted_in_the_inventory(self):
        game = self.game(self.members())
        scenes = {"zeta": [self.shape()], "alpha": [self.shape("other.nif")]}
        code, out = self.run_tool(game, self.oracle(scenes))
        self.assertEqual(code, 1)
        inventory = json.loads((out / "inventory.json").read_text())
        self.assertEqual(inventory["oracle"]["runs"], ["alpha", "zeta"])

    def test_prepared_and_mesh_rows_join_the_oracle(self):
        _, skinned = scene(skin=partition_payload())
        members = [
            self.rig(),
            ("skinned.nif", skinned),
            ("particles.nif", mesh_particle_nif()),
        ]
        game = self.game(members)
        # Words worked out by hand from the field table: the mesh system has no
        # streams (normals 0, lit, vertex colour lighting, lights cleared, per
        # vertex lighting set); the clone has normals, one UV set and a base map.
        system = [0x300, 0x8, 0, 0]
        clone = [0x11304, 0x1008, 0, 0]
        scenes = [
            self.plain(
                "skinned.nif",
                [("NiTriShape", [0x11305, 0x1008, 0, 0])],
                prepared=[(0, "NiTriShape", [0x11306, 0x1008, 0, 0])],
            ),
            self.plain(
                "particles.nif",
                [("NiMeshParticleSystem", system)],
                mesh=[("object0", 0, "NiTriShape", clone)],
            ),
        ]
        code, out = self.run_tool(game, self.oracle(scenes))
        self.assertEqual(code, 0, self.closure(out))
        inventory = json.loads((out / "inventory.json").read_text())
        self.assertEqual(inventory["oracle"]["rows"], 4)
        scenes[0]["prepared_geometries"][0]["descriptor_words"][0] = "0x00011305"
        self.fail_with(game, self.oracle(scenes), {"word_mismatch": 1})
        scenes[0]["prepared_geometries"] = []
        self.fail_with(game, self.oracle(scenes), {"derived_row_without_oracle": 1})
        scenes[1]["mesh_particle_geometries"][0]["descriptor_words"][0] = "0x00000304"
        self.fail_with(
            game,
            self.oracle(scenes),
            {"derived_row_without_oracle": 1, "word_mismatch": 1},
        )

    def test_outputs_are_deterministic(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        _, first = self.run_tool(game, index)
        _, second = self.run_tool(game, index)
        for name in ("descriptors.json", "inventory.json", "closure.md"):
            self.assertEqual((first / name).read_bytes(), (second / name).read_bytes())

    def test_inventory_binds_the_descriptor_bytes_and_count(self):
        game = self.game(self.members())
        _, out = self.run_tool(game, self.oracle([self.shape()]))
        closure = json.loads((out / "inventory.json").read_text())["closure"]
        raw = (out / "descriptors.json").read_bytes()
        self.assertEqual(closure["descriptors_sha256"], hashlib.sha256(raw).hexdigest())
        self.assertEqual(
            closure["descriptor_count"], len(json.loads(raw)["descriptors"])
        )

    def test_failed_output_leaves_no_inventory(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        with mock.patch.object(ENUM, "closure_text", side_effect=OSError("disk")):
            code, out = self.run_tool(game, index)
        self.assertEqual(code, 2)
        self.assertFalse((out / "inventory.json").exists())

    def test_unknown_expected_total_name_is_refused(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        for text in ("fiels=0", "files=1,files=1", "files"):
            with self.subTest(text):
                out = self.root / f"refused{self.counter}"
                self.counter += 1
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    code = ENUM.main(
                        [
                            *("--game-root", str(game)),
                            *("--oracle-index", str(index)),
                            *("--out", str(out)),
                            *("--expected-archives", ""),
                            *("--expected-totals", text),
                        ]
                    )
                self.assertEqual(code, 2)
                self.assertFalse(out.exists())
                if text == "fiels=0":
                    self.assertIn("known names: ", stderr.getvalue())
                    self.assertIn("NiTriShape", stderr.getvalue())

    def test_expected_archive_names_match_by_stem_ignoring_case(self):
        game = self.game(self.members())
        code, out = self.run_tool(
            game,
            self.oracle([self.shape()]),
            extra=["--expected-archives", "TEST"],
        )
        self.assertEqual(code, 0, self.closure(out))
        closure = json.loads((out / "inventory.json").read_text())["closure"]
        self.assertIs(closure["archives_held"], True)

    def test_existing_out_is_refused(self):
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        existing = self.root / "taken"
        existing.mkdir()
        code, _ = self.run_tool(game, index, existing)
        self.assertEqual(code, 2)
        self.assertEqual(list(existing.iterdir()), [])

    def observed_file(self, descriptors, schema=1):
        self.counter += 1
        path = self.root / f"observed{self.counter}.json"
        path.write_text(json.dumps({"schema": schema, "descriptors": descriptors}))
        return path

    @staticmethod
    def observed_entry(words, label="observed:play"):
        return {
            "label": label,
            "words": [f"0x{w:08X}" for w in words],
            "evidence": "seen in play",
        }

    def run_observed(self, descriptors):
        game = self.game(self.members())
        path = self.observed_file(descriptors)
        code, out = self.run_tool(
            game,
            self.oracle([self.shape()]),
            extra=["--observed-descriptors", str(path)],
        )
        self.assertEqual(code, 0, self.closure(out))
        return out

    def test_observed_row_and_glow_variant_are_enumerated(self):
        words = [0xE001230A, 0x1008, 0x20000, 0x40000000]
        out = self.run_observed([self.observed_entry(words)])
        found = json.loads((out / "descriptors.json").read_text())
        bases = {d["sources"][0]: d["bases"] for d in found["descriptors"]}
        self.assertEqual(bases["observed:play"], ["observed"])
        self.assertEqual(bases["observed:play+glow"], ["glow_variant"])
        self.assertEqual(
            found["observed_sources"],
            [
                {
                    "label": "observed:play",
                    "words": ["0xE001230A", "0x00001008", "0x00020000", "0x40000000"],
                    "evidence": "seen in play",
                }
            ],
        )
        self.assertEqual(found["glow_variants"][0]["variant_of"], "observed:play")
        text = self.closure(out)
        self.assertIn("- rows with basis observed: 1", text)
        self.assertIn("- observed descriptors: observed:play", text)
        inventory = json.loads((out / "inventory.json").read_text())
        self.assertEqual(
            inventory["closure"]["descriptor_count"], len(found["descriptors"])
        )
        self.assertTrue(inventory["closure"]["complete"])

    def test_observed_words_merge_with_a_derived_descriptor(self):
        out = self.run_observed([self.observed_entry(BASE_WORDS)])
        found = json.loads((out / "descriptors.json").read_text())
        merged = [d for d in found["descriptors"] if "observed:play" in d["sources"]]
        self.assertEqual(len(merged), 1)
        self.assertEqual(merged[0]["bases"], ["derived", "observed"])

    def test_malformed_observed_file_is_refused(self):
        good = self.observed_entry(BASE_WORDS)
        cases = {
            "schema": ([good], 2),
            "label": ([dict(good, label="play")], 1),
            "duplicate": ([good, good], 1),
            "words": ([dict(good, words=["0x1", "0x0", "0x0", "0x0"])], 1),
            "evidence": ([dict(good, evidence="")], 1),
            "keys": ([dict(good, extra=1)], 1),
        }
        game = self.game(self.members())
        index = self.oracle([self.shape()])
        for name, (descriptors, schema) in cases.items():
            with self.subTest(name):
                path = self.observed_file(descriptors, schema)
                stderr = io.StringIO()
                out = self.root / f"refused{self.counter}"
                with contextlib.redirect_stderr(stderr):
                    code = ENUM.main(
                        [
                            *("--game-root", str(game)),
                            *("--oracle-index", str(index)),
                            *("--out", str(out)),
                            *("--expected-archives", ""),
                            *("--expected-totals", ""),
                            *("--observed-descriptors", str(path)),
                        ]
                    )
                self.assertEqual(code, 2)
                self.assertTrue(stderr.getvalue().startswith("error:"))
                self.assertFalse(out.exists())

    def test_outputs_without_observed_descriptors_carry_no_observed_trace(self):
        game = self.game(self.members())
        _, out = self.run_tool(game, self.oracle([self.shape()]))
        found = json.loads((out / "descriptors.json").read_text())
        self.assertNotIn("observed_sources", found)
        self.assertNotIn("observed", self.closure(out))


if __name__ == "__main__":
    unittest.main()
