"""Enumerate shader descriptors from shipped model data.

Each NIF member of the FPK archives is parsed for the scene the guest loader
builds. The four descriptor words that the guest's GenerateDescriptor (8236FAF8)
writes are derived from file bytes only, field by field, for default and named
materials alike. The derived rows are joined to the descriptors a harness run
recorded. A row whose geometry has a named technique also gets a glow variant,
the descriptor after a run-time glow map is added. GR2 members cannot be decoded
offline: their descriptors are the rows the guest's own Granny loader produced
in the harness (witnessed), plus the same glow variant. Closure is complete only
when every inventory member has a disposition, nothing is unknown and every
derived row equals the guest output. Fields that file data cannot determine fail
closure.
"""

import argparse
import hashlib
import json
import mmap
import os
import re
import struct
import sys
from pathlib import Path

SCHEMA_VERSION = 1
MAX_NAME = 4096
NIF_HEADER = b"Gamebryo File Format, Version 20.3.0.9\n"
NIF_VERSION = 0x14030009
DEFAULT_TECHNIQUE = "Default Shader"
RIG_MEMBER = "effectlights.nif"
EXPECTED_ARCHIVES = (
    "buildings,Common0,hoa,leaderhead,Level,Misc0,Misc1,pedia,Pregame,units"
)
EXPECTED_NIF = {
    "files": 260,
    "geometries": 998,
    "NiParticleSystem": 519,
    "NiMeshParticleSystem": 6,
    "NiTriShape": 421,
    "NiTriStrips": 52,
    "skinned": 31,
}
TOTAL_NAMES = frozenset(
    {
        "nif_members",
        "gr2_members",
        "files",
        "geometry_files",
        "geometries",
        "skinned",
        "named_material",
    }
) | frozenset({"NiTriShape", "NiTriStrips", "NiParticleSystem", "NiMeshParticleSystem"})
MAX_LIGHT_INDEX = 8

NODE_TYPES = frozenset({"NiNode", "NiBillboardNode"})
SKIN_NODE_TYPES = ("NiNode",)
GEOMETRY_TYPES = frozenset(
    {"NiTriShape", "NiTriStrips", "NiParticleSystem", "NiMeshParticleSystem"}
)
PARTICLE_TYPES = frozenset({"NiParticleSystem", "NiMeshParticleSystem"})
PARTICLE_SYSTEM_TYPES = ("NiParticleSystem", "NiMeshParticleSystem")
DATA_TYPES = frozenset(
    {"NiTriShapeData", "NiTriStripsData", "NiPSysData", "NiMeshPSysData"}
)
LIGHT_TYPES = frozenset({"NiAmbientLight", "NiDirectionalLight", "NiPointLight"})
PROPERTY_SLOTS = {
    "NiAlphaProperty": "alpha",
    "NiFogProperty": "fog",
    "NiMaterialProperty": "material",
    "NiSpecularProperty": "specular",
    "NiStencilProperty": "stencil",
    "NiTexturingProperty": "texturing",
    "NiVertexColorProperty": "vertex_color",
    "NiZBufferProperty": "zbuffer",
}

# Effect type passes (2, 5), (3, 6) and (4, 7) call 823E9508 at 82370388,
# 823703D4 and 82370420. Which class each pass holds matters only for a mix of
# classes above eight lights, which fails as unknown.
LIGHT_ORDER = ("NiDirectionalLight", "NiPointLight")
LIGHT_FIELD = {"NiDirectionalLight": "directional", "NiPointLight": "point"}

# name, descriptor word (1..4 is +4..+16), lsb, width, kind, guest citation
FIELDS = (
    ("skin_mode", 1, 0, 2, "derived_range", "8236FB48"),
    ("normals", 1, 2, 2, "derived_range", "8236FBA0"),
    ("specular", 1, 4, 1, "derived", "8236FCF0"),
    ("colour_stream", 1, 5, 1, "derived_range", "8236FC34"),
    ("vertex_colour_source", 1, 6, 2, "derived_range", "8236FC8C"),
    ("vertex_colour_lighting", 1, 8, 1, "derived", "8236FCE0"),
    ("lit", 1, 9, 1, "derived", "8236FE04"),
    ("fog", 1, 10, 2, "pinned", "8236FD1C"),
    ("uv_sets", 1, 12, 3, "derived_range", "82370320"),
    ("parallax_map", 1, 15, 1, "derived_range", "8236FE58"),
    ("base_map", 1, 16, 1, "derived_range", "8236FE9C"),
    ("normal_map", 1, 17, 1, "derived_range", "8236FEE0"),
    ("unwritten_18_19", 1, 18, 2, "pinned", "8236FEE0"),
    ("dark_map", 1, 20, 1, "derived_range", "8236FF3C"),
    ("detail_map", 1, 21, 1, "derived_range", "8236FF80"),
    ("bump_map", 1, 22, 1, "derived_range", "8236FFEC"),
    ("gloss_map", 1, 23, 1, "derived_range", "8237004C"),
    ("glow_map", 1, 24, 1, "derived_range", "82370090"),
    ("env_map_texgen", 1, 25, 3, "pinned", "8237049C"),
    ("shader_maps_0_3", 1, 28, 4, "derived_range", "82370228"),
    ("shader_map_4", 2, 0, 1, "derived_range", "82370268"),
    ("decal_count", 2, 1, 2, "derived_range", "82370140"),
    ("per_vertex_lighting", 2, 3, 1, "derived_range", "82370684"),
    ("point_lights", 2, 4, 4, "derived_range", "823E9508"),
    ("spot_lights", 2, 8, 4, "pinned", "823E9508"),
    ("directional_lights", 2, 12, 4, "derived_range", "823E9508"),
    ("shadow_mask", 2, 16, 8, "pinned", "823E9508"),
    ("projected_counts", 2, 24, 8, "pinned", "82370548"),
    ("projected_masks", 3, 0, 8, "pinned", "823705D4"),
    ("slot_uv_0_5", 3, 8, 24, "derived_range", "82370304"),
    ("slot_uv_6_11", 4, 0, 24, "derived_range", "82370304"),
    ("unwritten_24_27", 4, 24, 4, "pinned", "8236FAF8"),
    ("shadow_technique", 4, 28, 2, "pinned", "823E9508"),
    ("alpha_test", 4, 30, 1, "derived", "8236FD88"),
    ("unwritten_31", 4, 31, 1, "pinned", "8236FAF8"),
)
FIELD_BY_NAME = {field[0]: field for field in FIELDS}

PINNED_CONSTANTS = {
    "per_vertex_lighting_flag": (
        0,
        "this+956 read at 82370634; setters 8236E880, 8236E890 and "
        "8236E8A0 have no callers",
    ),
    "shadow_manager": (
        0,
        "singleton 0x82F8E74C stored only by 823AE6D0 and 823AEBC8; 823AE6D0 has "
        "no callers",
    ),
}

PINNED_WITNESS = {
    "fog": "NiFogProperty in the effective property state",
    "env_map_texgen": "NiTextureEffect in the scene",
    "spot_lights": "NiSpotLight in the scene",
    "unwritten_18_19": "no writer other than the normal map clear",
    "unwritten_24_27": "no writer",
    "unwritten_31": "no writer",
    "shadow_mask": "shadow manager absent",
    "shadow_technique": "shadow manager absent",
    "projected_counts": "no projected light or shadow effect",
    "projected_masks": "no projected light or shadow effect",
}


class Reject(Exception):
    def __init__(self, reason, **detail):
        super().__init__(reason)
        self.reason = reason
        self.detail = detail


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 24), b""):
            digest.update(block)
    return digest.hexdigest()


def hex32(value):
    return f"0x{value & 0xFFFFFFFF:08X}"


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
        field = bytes(buf[position + 4 : position + 4 + padded])
        name = field[:name_length].rstrip(b"\0")
        if not name or b"\0" in name:
            raise ValueError(f"FPK entry {len(members)} has a malformed name")
        name = name.decode("latin-1")
        size, offset = struct.unpack_from("<II", buf, position + 4 + padded + 8)
        if offset + size > length:
            raise ValueError("FPK member outside archive")
        members.append((name, offset, size))
        position += 4 + padded + 16
    for name, offset, size in members:
        if size and offset < position:
            raise ValueError(f"FPK member {name} overlaps the header or table")
    return members


class Cursor:
    """Bounds-checked big-endian reader over one block payload."""

    def __init__(self, data, start=0, end=None):
        self.data = data
        self.pos = start
        self.end = len(data) if end is None else end
        self.seen = []

    def take(self, count, reason="truncated"):
        if count < 0 or self.pos + count > self.end:
            raise Reject(reason, offset=self.pos, wanted=count)
        start = self.pos
        self.pos += count
        return start

    def u8(self):
        return self.data[self.take(1)]

    def u16(self):
        return struct.unpack_from(">H", self.data, self.take(2))[0]

    def u32(self):
        return struct.unpack_from(">I", self.data, self.take(4))[0]

    def skip(self, count):
        self.take(count)

    def u16s(self, count):
        return list(struct.unpack_from(f">{count}H", self.data, self.take(count * 2)))

    def skip_array(self, count, size):
        self.skip(count * size)

    def refs(self, count):
        start = self.take(count * 4)
        return list(struct.unpack_from(f">{count}I", self.data, start))

    def done(self):
        if self.pos != self.end:
            raise Reject("trailing_bytes", offset=self.pos, end=self.end)

    def block_ref(self, field, types=None, null=True):
        """Read one block reference; Nif.block validates it after the parse."""
        value = self.u32()
        self.seen.append(("block", field, value, types, null))
        return value

    def block_refs(self, field, count=None, types=None, null=True):
        count = self.u32() if count is None else count
        return [self.block_ref(field, types, null) for _ in range(count)]

    def string_ref(self, field, null=True):
        value = self.u32()
        self.seen.append(("string", field, value, None, null))
        return value

    def string_refs(self, field, count, null=True):
        return [self.string_ref(field, null) for _ in range(count)]


NO_REF = 0xFFFFFFFF


def parse_object_net(cur):
    cur.string_ref("name")
    cur.block_refs("extra_data")
    cur.block_ref("controller")


def parse_av_object(cur):
    parse_object_net(cur)
    obj = {"flags": cur.u16()}
    cur.skip(13 * 4)
    obj["properties"] = cur.block_refs("properties")
    obj["collision"] = cur.block_ref("collision")
    return obj


def parse_geometry_prefix(cur, kind):
    geom = parse_av_object(cur)
    geom["data"] = cur.block_ref("data", (DATA_FOR_GEOMETRY[kind],))
    geom["skin"] = cur.block_ref("skin", ("NiSkinInstance",))
    count = cur.u32()
    geom["materials"] = cur.string_refs("material", count, null=False)
    cur.skip_array(count, 4)
    geom["active_material"] = cur.u32()
    cur.skip(1)
    return geom


def parse_node(cur, kind):
    node = parse_av_object(cur)
    node["children"] = cur.block_refs("children")
    node["effects"] = cur.block_refs("effects")
    if kind == "NiBillboardNode":
        cur.skip(2)
    cur.done()
    return node


def parse_geometry_data(cur, kind):
    data = {}
    cur.skip(4)
    vertices = cur.u16()
    data["keep_flags"] = cur.u8()
    cur.skip(1)
    if cur.u8():
        cur.skip_array(vertices, 12)
    data["flags"] = cur.u16()
    data["has_normals"] = cur.u8()
    if data["has_normals"]:
        cur.skip_array(vertices, 12)
        if data["flags"] & 0xF000:
            cur.skip_array(vertices, 24)
    cur.skip(16)
    data["has_colours"] = cur.u8()
    if data["has_colours"]:
        cur.skip_array(vertices, 16)
    data["uv_sets"] = data["flags"] & 0x3F
    cur.skip_array(vertices * data["uv_sets"], 8)
    data["consistency"] = cur.u16()
    if cur.u32() != NO_REF:
        raise Reject("additional_data")
    if kind == "NiTriShapeData":
        parse_triangles(cur, vertices)
    elif kind == "NiTriStripsData":
        parse_strips(cur, vertices)
    else:
        parse_particle_data(cur, vertices)
        if kind == "NiMeshPSysData":
            parse_mesh_pools(cur)
        cur.done()
    return data


def parse_particle_data(cur, vertices):
    """NiParticlesData then NiPSysData arrays, each declared by its flag byte."""

    def flagged(per_particle):
        flag = cur.u8()
        if flag not in (0, 1):
            raise Reject("particle_flag", value=flag)
        if flag:
            cur.skip_array(vertices, per_particle)

    flagged(4)  # radii
    cur.skip(2)  # active count
    flagged(4)  # sizes
    flagged(16)  # rotations
    flagged(4)  # rotation angles
    flagged(12)  # rotation axes
    cur.skip_array(vertices, 28)  # particle info
    flagged(4)  # rotation speeds
    cur.skip(4)  # added particle count and base


def parse_mesh_pools(cur):
    """Default pool size, fill flag, generation pool sizes, then the mesh node."""
    cur.skip(5)
    cur.skip_array(cur.u32(), 4)
    cur.block_ref("particle_mesh", ("NiNode",), null=False)


def check_indices(indices, vertices):
    if indices and max(indices) >= vertices:
        raise Reject("index_range", vertices=vertices, index=max(indices))


def parse_triangles(cur, vertices):
    triangles = cur.u16()
    if cur.u32() != triangles * 3:
        raise Reject("triangle_points")
    if cur.u8():
        check_indices(cur.u16s(triangles * 3), vertices)
    for _ in range(cur.u16()):
        cur.skip_array(cur.u16(), 2)
    cur.done()


def parse_strips(cur, vertices):
    cur.u16()
    lengths = [cur.u16() for _ in range(cur.u16())]
    if cur.u8():
        check_indices(cur.u16s(sum(lengths)), vertices)
    cur.done()


def parse_tex_desc(cur):
    desc = {
        "source": cur.block_ref("texture_source", ("NiSourceTexture",)),
        "flags": cur.u16(),
        "transform": cur.u8(),
    }
    if desc["transform"] == 1:
        cur.skip(8 * 4)
    elif desc["transform"] != 0:
        raise Reject("texture_transform_flag", value=desc["transform"])
    return desc


def parse_texturing(cur):
    parse_object_net(cur)
    prop = {"flags": cur.u16()}
    count = cur.u32()
    if not 8 <= count <= 12:
        raise Reject("texture_count", value=count)
    maps = []
    for slot in range(count):
        flag = cur.u8()
        if flag not in (0, 1):
            raise Reject("texture_presence", value=flag)
        desc = parse_tex_desc(cur) if flag else None
        if desc and slot == 5:
            cur.skip(6 * 4)
        elif desc and slot == 7:
            cur.skip(4)
        maps.append(desc)
    prop["maps"] = maps
    prop["shader_maps"] = []
    for _ in range(cur.u32()):
        flag = cur.u8()
        if flag not in (0, 1):
            raise Reject("shader_map_presence", value=flag)
        desc = parse_tex_desc(cur) if flag else None
        if desc:
            cur.skip(4)
        prop["shader_maps"].append(desc)
    cur.done()
    return prop


def parse_light(cur, kind):
    light = parse_av_object(cur)
    cur.skip(1)
    cur.block_refs("affected")
    cur.skip(10 * 4)
    if kind == "NiPointLight":
        cur.skip(3 * 4)
    cur.done()
    return light


def parse_geometry(cur, kind):
    geom = parse_geometry_prefix(cur, kind)
    if kind in PARTICLE_TYPES:
        cur.skip(1)
        geom["modifiers"] = cur.block_refs("modifiers")
    cur.done()
    return geom


def parse_flags_property(cur, extra_bytes):
    parse_object_net(cur)
    prop = {"flags": cur.u16()}
    cur.skip(extra_bytes)
    cur.done()
    return prop


def parse_skin_instance(cur):
    cur.block_ref("skin_data", ("NiSkinData",), null=False)
    skin = {"partition": cur.block_ref("skin_partition", ("NiSkinPartition",))}
    cur.block_ref("skin_root", SKIN_NODE_TYPES)
    cur.block_refs("bones", types=SKIN_NODE_TYPES, null=False)
    cur.done()
    return skin


def parse_skin_partition(cur):
    partitions = []
    for _ in range(cur.u32()):
        vertices, triangles, bones, strips, weights = (cur.u16() for _ in range(5))
        part = {"vertices": vertices, "weights_per": weights, "bones": bones}
        cur.skip_array(bones, 2)
        part["vertex_map"] = cur.u8()
        if part["vertex_map"]:
            cur.skip_array(vertices, 2)
        part["weights"] = cur.u8()
        if part["weights"]:
            cur.skip_array(vertices * weights, 4)
        lengths = [cur.u16() for _ in range(strips)]
        part["faces"] = cur.u8()
        part["face_length"] = sum(lengths) if strips else triangles * 3
        if part["faces"]:
            cur.skip_array(part["face_length"], 2)
        part["bone_indices"] = cur.u8()
        if part["bone_indices"]:
            cur.skip_array(vertices * weights, 1)
        partitions.append(part)
    cur.done()
    return partitions


class Nif:
    """The header, block table and lazily parsed blocks of one NIF payload."""

    def __init__(self, data):
        self.data = data
        if not data.startswith(NIF_HEADER):
            raise Reject("signature")
        pos = len(NIF_HEADER)
        if pos + 13 > len(data):
            raise Reject("truncated")
        version, endian, user, count = struct.unpack_from("<IBII", data, pos)
        if version != NIF_VERSION or endian != 0 or user != 0:
            raise Reject("version", version=version, endian=endian, user=user)
        cur = Cursor(data, pos + 13)
        type_names = []
        for _ in range(cur.u16()):
            length = cur.u32()
            start = cur.take(length)
            type_names.append(data[start : start + length].decode("latin-1"))
        type_indices = [cur.u16() for _ in range(count)]
        if any(index >= len(type_names) for index in type_indices):
            raise Reject("block_type_index")
        sizes = [cur.u32() for _ in range(count)]
        string_count = cur.u32()
        cur.u32()
        self.strings = []
        for _ in range(string_count):
            length = cur.u32()
            start = cur.take(length)
            self.strings.append(data[start : start + length].decode("latin-1"))
        cur.skip_array(cur.u32(), 4)
        self.blocks = []
        offset = cur.pos
        for type_index, size in zip(type_indices, sizes):
            self.blocks.append((type_names[type_index], offset, size))
            offset += size
        if offset > len(data):
            raise Reject("block_bounds", end=offset)
        footer = Cursor(data, offset)
        self.roots = footer.refs(footer.u32())
        footer.done()
        self.cache = {}

    def type_of(self, index):
        if index >= len(self.blocks):
            raise Reject("block_reference", block=index)
        return self.blocks[index][0]

    def block(self, index):
        if index not in self.cache:
            self.type_of(index)
            kind, offset, size = self.blocks[index]
            cur = Cursor(self.data, offset, offset + size)
            parsed = self.parse(kind, cur)
            self.check_refs(cur.seen)
            self.cache[index] = parsed
        return self.cache[index]

    def check_refs(self, seen):
        """Range, sentinel and expected type of every reference a block read."""
        for kind, field, value, types, null in seen:
            if value == NO_REF:
                if not null:
                    raise Reject("null_reference", field=field)
            elif kind == "string":
                if value >= len(self.strings):
                    raise Reject("string_reference", field=field, string=value)
            elif value >= len(self.blocks):
                raise Reject("block_reference", field=field, block=value)
            elif types and self.blocks[value][0] not in types:
                raise Reject(
                    "block_type", field=field, block=value, type=self.blocks[value][0]
                )

    def parse(self, kind, cur):
        if kind in NODE_TYPES:
            return parse_node(cur, kind)
        if kind in GEOMETRY_TYPES:
            return parse_geometry(cur, kind)
        if kind in DATA_TYPES:
            return parse_geometry_data(cur, kind)
        if kind in LIGHT_TYPES:
            return parse_light(cur, kind)
        if kind == "NiTexturingProperty":
            return parse_texturing(cur)
        if kind in ("NiVertexColorProperty", "NiSpecularProperty"):
            return parse_flags_property(cur, 0)
        if kind == "NiAlphaProperty":
            return parse_flags_property(cur, 1)
        if kind == "NiSkinInstance":
            return parse_skin_instance(cur)
        if kind == "NiSkinPartition":
            return parse_skin_partition(cur)
        if kind == "NiPSysMeshUpdateModifier":
            return parse_mesh_update_modifier(cur)
        raise Reject("unknown_block", type=kind)

    def string(self, index):
        if index >= len(self.strings):
            raise Reject("string_reference", string=index)
        return self.strings[index]


# A NiPSysData particle quad system reports these streams whatever its file
# flags say. 82380CF8 reads the data class through an unresolved virtual call, so
# particle_profile accepts only blocks with no normals and no stream flags.
PARTICLE_STREAMS = {"normals": True, "tangents": False, "colours": True, "uv_sets": 1}
MESH_PARTICLE_COLOURS = (0,)
ACCEPTED_UV_COUNTS = (0, 1, 2, 4)
MAX_DECALS = 3
VOLATILE_CONSISTENCY = 0x8000


def named_material(nif, geom):
    """The active material name, or None for the default technique."""
    materials = geom["materials"]
    active = geom["active_material"]
    if not materials and active == NO_REF:
        return None
    if active >= len(materials):
        raise Reject("material_reference", active=active, count=len(materials))
    name = nif.string(materials[active])
    return None if name == DEFAULT_TECHNIQUE else name


def particle_profile(kind, data):
    """Return a reason when a particle data block is outside the proved profile."""
    if data["has_normals"] or data["flags"]:
        return "particle stream flags"
    if kind == "NiMeshPSysData":
        if data["has_colours"] not in MESH_PARTICLE_COLOURS:
            return "mesh particle colours"
    elif data["has_colours"] not in (0, 1):
        return "particle colours"
    return None


def stream_facts(kind, data):
    if kind == "NiPSysData":
        return dict(PARTICLE_STREAMS)
    return {
        "normals": bool(data["has_normals"]),
        "tangents": bool(data["has_normals"] and data["flags"] & 0xF000),
        "colours": bool(data["has_colours"]),
        "uv_sets": data["uv_sets"],
    }


def skin_state(nif, geom):
    """Return none, populated or unknown for the first skin partition.

    A missing or empty partition list is not in the shipped data, so it is
    unknown rather than a guessed mode.
    """
    if geom["skin"] == NO_REF:
        return "none"
    skin = nif.block(geom["skin"])
    if skin["partition"] == NO_REF:
        return "unknown"
    partitions = nif.block(skin["partition"])
    if not partitions:
        return "unknown"
    first = partitions[0]
    present = all(first[n] for n in ("vertex_map", "weights", "faces", "bone_indices"))
    sized = all(first[n] for n in ("vertices", "weights_per", "bones", "face_length"))
    return "populated" if present and sized else "unknown"


def apply_properties(nif, state, refs):
    state = dict(state)
    for ref in refs:
        if ref == NO_REF:
            continue
        kind = nif.type_of(ref)
        if kind not in PROPERTY_SLOTS:
            raise Reject("unknown_block", type=kind, block=ref)
        state[PROPERTY_SLOTS[kind]] = ref
    return state


def walk_scene(nif, root=None, state=None, effects=None):
    """Preorder walk from a root: geometry, child lights and unknown blocks."""
    geometries, lights, unknown = [], {}, []

    active = set()

    def visit(index, state, effects):
        if index == NO_REF:
            return
        kind = nif.type_of(index)
        if kind in NODE_TYPES:
            if index in active:
                raise Reject("node_cycle", block=index)
            active.add(index)
            node = nif.block(index)
            state = apply_properties(nif, state, node["properties"])
            effects = list(effects)
            for ref in node["effects"]:
                if ref == NO_REF:
                    continue
                effect_type = nif.type_of(ref)
                if effect_type in LIGHT_TYPES:
                    nif.block(ref)
                    effects.append((ref, effect_type))
                else:
                    unknown.append((ref, effect_type))
            for child in node["children"]:
                visit(child, state, effects)
            active.discard(index)
        elif kind in GEOMETRY_TYPES:
            geom = nif.block(index)
            geometries.append(
                {
                    "block": index,
                    "type": kind,
                    "geom": geom,
                    "state": apply_properties(nif, state, geom["properties"]),
                    "effects": effects,
                }
            )
        elif kind in LIGHT_TYPES:
            nif.block(index)
            lights[index] = kind
        else:
            unknown.append((index, kind))

    if root is None:
        if not nif.roots:
            raise Reject("no_root")
        root = nif.roots[0]
        nif.type_of(root)
        unknown += [(extra, nif.type_of(extra)) for extra in nif.roots[1:]]
    visit(root, state or {}, effects or [])
    return geometries, lights, unknown


# Defaults NiPropertyState (823B2850) assigns to every type before a node's own
# properties apply, from the creators the guest runs at start.
DEFAULT_PROPERTIES = {
    "alpha": {"flags": 0xEC},
    "fog": {"flags": 0},
    "specular": {"flags": 0},
    "texturing": {"flags": 4, "maps": [], "shader_maps": []},
    "vertex_color": {"flags": 8},
}
DEFAULT_CITATIONS = {
    "alpha": "82366F30",
    "fog": "823985C8",
    "specular": "82399018",
    "texturing": "82354AB0",
    "vertex_color": "82368E30",
}


def put(word, shift, width, value):
    mask = ((1 << width) - 1) << shift
    return (word & ~mask & 0xFFFFFFFF) | ((value << shift) & 0xFFFFFFFF)


def or_bits(word, shift, value):
    return word | ((value << shift) & 0xFFFFFFFF)


# Standard map indices in guest slot order (8236FDC8..82370098).
STANDARD_SLOTS = (
    ("parallax_map", 7, 15),
    ("base_map", 0, 16),
    ("normal_map", 6, 17),
    ("dark_map", 1, 20),
    ("detail_map", 2, 21),
    ("bump_map", 5, 22),
    ("gloss_map", 3, 23),
    ("glow_map", 4, 24),
)
SLOT_COUNT = 16
UV_SLOTS = 12


def map_present(desc):
    return desc is not None and desc["source"] != NO_REF


def set_slot_uv(words, slot, uv, transform):
    """823E8EC8: a 3-bit index then a transform bit per slot from D3 bit 8."""
    word = 2 if slot < 6 else 3
    shift = 8 + 4 * slot if slot < 6 else 4 * (slot - 6)
    value = words[word]
    value = put(value, shift, 3, 0) | ((uv << shift) & 0xFFFFFFFF)
    words[word] = put(value, shift + 3, 1, transform)


def derive_texturing(texturing, streams, specular_on, words):
    """Map flags, decal count and per-slot UV fields (8236FDC8..82370330).

    Returns (words, unknown). The UV count and the per-slot UV index are
    accepted only inside the range the shipped data proves.
    """
    d1, d2, d3, d4 = words
    unknown = []
    flags = texturing["flags"]
    d1 = put(d1, 9, 1, 1 if flags & 0xE else 0)
    uv_count = streams["uv_sets"]
    if uv_count not in ACCEPTED_UV_COUNTS:
        unknown.append(("uv_sets", f"{uv_count} sets is not a shipped count"))
        return [d1, d2, d3, d4], unknown
    if (flags >> 4) & 0xFF > MAX_DECALS:
        unknown.append(("decal_count", "more decal maps than decal slots"))
        return [d1, d2, d3, d4], unknown
    if not uv_count:
        return [d1, d2, d3, d4], unknown
    maps = texturing["maps"]
    slots = [None] * SLOT_COUNT
    for position, (name, index, bit) in enumerate(STANDARD_SLOTS):
        desc = maps[index] if index < len(maps) else None
        if not map_present(desc) or name == "bump_map":
            continue
        if name == "gloss_map" and not specular_on:
            continue
        d1 = or_bits(d1, bit, 1)
        if name == "normal_map":
            d1 = put(put(d1, 18, 2, 0), 2, 2, 2)
        slots[position] = desc
    for position, desc in enumerate(texturing["shader_maps"][:5]):
        if map_present(desc):
            if position < 4:
                d1 = or_bits(d1, 28 + position, 1)
            else:
                d2 = or_bits(d2, 0, 1)
            slots[8 + position] = desc
    count = (flags >> 4) & 0xFF
    position = 0
    while count and position < count:
        index = 8 + position
        desc = maps[index] if index < len(maps) else None
        if not map_present(desc):
            count -= 1
        else:
            slots[13 + position] = desc
        position += 1
    d2 = (d2 & ~6 & 0xFFFFFFFF) | ((count << 1) & 0xFFFFFFFE)
    words = [d1, d2, d3, d4]
    compact = 0
    for desc in slots:
        if desc is None:
            continue
        uv = desc["flags"] & 0xFF
        if compact >= UV_SLOTS:
            unknown.append(("texture_slots", "more mapped textures than UV slots"))
        elif not (uv == 0 or (uv == 1 and uv_count == 2)):
            unknown.append(("slot_uv", f"texture UV index {uv} of {uv_count} sets"))
        else:
            set_slot_uv(words, compact, uv, 1 if desc["transform"] == 1 else 0)
        compact += 1
    words[0] = (words[0] & ~0x7000 & 0xFFFFFFFF) | ((uv_count << 12) & 0xFFFFF000)
    return words, unknown


def derive_descriptor(nif, geometry, streams, light_types, skin_mode):
    """Return (words, unknown) for one geometry, following 8236FAF8.

    words are the descriptor words at +4, +8, +12 and +16. unknown lists
    (field, reason) for inputs that file data does not determine.
    """
    state = geometry["state"]
    unknown = []

    def prop(slot):
        return nif.block(state[slot]) if slot in state else DEFAULT_PROPERTIES[slot]

    if "fog" in state:
        unknown.append(("fog", "NiFogProperty effective"))
    vertex_colour = prop("vertex_color")
    specular = prop("specular")
    alpha = prop("alpha")
    specular_on = specular["flags"] & 1
    d1 = d2 = d3 = d4 = 0
    d1 = put(d1, 0, 2, skin_mode)
    if streams["tangents"]:
        d1 = put(d1, 2, 2, 2)
    elif streams["normals"]:
        d1 = put(d1, 2, 2, 1)
    d1 = put(d1, 5, 1, 1 if streams["colours"] else 0)
    source = (vertex_colour["flags"] >> 4) & 3 if streams["colours"] else 0
    d1 = put(d1, 6, 2, source if source in (1, 2) else 0)
    d1 = put(d1, 8, 1, (vertex_colour["flags"] >> 3) & 1)
    d1 = put(d1, 4, 1, specular["flags"] & 1)
    if (alpha["flags"] >> 9) & 1 and alpha["flags"] & 0x1C00:
        d4 = or_bits(d4, 30, 1)
    (d1, d2, d3, d4), texture_unknown = derive_texturing(
        prop("texturing"), streams, specular_on, [d1, d2, d3, d4]
    )
    unknown += texture_unknown
    if (d1 >> 9) & 1:
        counts = {"point": 0, "directional": 0}
        index = 0
        counted = [light for light in light_types if light in LIGHT_FIELD]
        if len(counted) > MAX_LIGHT_INDEX and len(set(counted)) > 1:
            unknown.append(("lights", "mixed light types above the eight light cutoff"))
        for pass_type in LIGHT_ORDER:
            for light in light_types:
                if light == pass_type:
                    if index < MAX_LIGHT_INDEX:
                        counts[LIGHT_FIELD[light]] += 1
                    index += 1
        d2 = put(put(d2, 4, 4, counts["point"]), 12, 4, counts["directional"])
    any_lights = bool((d2 >> 4) & 0xFFF)
    pixel_lighting = (d1 >> 15) & 1 or (d1 >> 17) & 1
    if not (d2 >> 16) & 0xFF and not PINNED_CONSTANTS["per_vertex_lighting_flag"][0]:
        if not any_lights or not pixel_lighting:
            d2 = put(d2, 3, 1, 1)
    if not (d1 >> 2) & 3:
        d2 = put(d2, 4, 12, 0)
    return [d1, d2, d3, d4], unknown


GLOW_BIT = 24
BEFORE_GLOW = (15, 16, 17, 20, 21, 22, 23)


def glow_variant(words):
    """The descriptor after a glow map is added, or None when it cannot be.

    Assumes the run-time glow map uses UV set 0 and no transform. The map takes
    its slot after the standard maps below it; later slot fields move up one
    slot and a field pushed past the last slot is dropped (823E8EC8).
    """
    d1, d2, d3, d4 = words
    if (d1 >> GLOW_BIT) & 1 or not (d1 >> 12) & 7:
        return None
    place = sum((d1 >> bit) & 1 for bit in BEFORE_GLOW) * 4
    packed = (d3 >> 8) | ((d4 & 0xFFFFFF) << 24)
    packed = (packed & ((1 << place) - 1)) | ((packed >> place) << (place + 4))
    d3 = put(d3, 8, 24, packed & 0xFFFFFF)
    d4 = put(d4, 0, 24, (packed >> 24) & 0xFFFFFF)
    return [or_bits(d1, GLOW_BIT, 1), d2, d3, d4]


def parse_mesh_update_modifier(cur):
    cur.string_ref("name", null=False)
    cur.skip(4)  # order
    cur.block_ref("target", PARTICLE_SYSTEM_TYPES, null=False)
    cur.skip(1)  # active
    meshes = cur.block_refs("meshes", null=False)
    cur.done()
    return meshes


DATA_FOR_GEOMETRY = {
    "NiTriShape": "NiTriShapeData",
    "NiTriStrips": "NiTriStripsData",
    "NiParticleSystem": "NiPSysData",
    "NiMeshParticleSystem": "NiMeshPSysData",
}


WITNESSED = "witnessed"
GR2_WITNESSED = "witnessed_model"
GR2_NO_MODEL = "gr2_no_model"
NO_MODEL_FAILURE = "GR2 produced no models: "
LOAD_FAILURE = "GR2 failed to load: "
CLOSED_DISPOSITIONS = (
    "default_material_geometry",
    "named_material",
    "no_geometry",
    GR2_WITNESSED,
    GR2_NO_MODEL,
)
DISPOSITION_FAILURES = (
    "decode_failed",
    "unknown_block",
    "unknown_mapping",
    "unreached_geometry",
)


def witness_text(witness):
    return f"{witness['path']} {witness['member']} @{witness['offset']}"


def failure(label, row_class, **detail):
    return {"label": label, "class": row_class, **detail}


def describe_geometry(nif, geo, label, light_types, kind="fresh"):
    """Derive the fresh row and, for skinned geometry, the prepared row."""
    geom = geo["geom"]
    rows, failures = [], []
    data_ref = geom["data"]
    if data_ref == NO_REF:
        return rows, [failure(label, "unknown_mapping", field="geometry_data")]
    data = nif.block(data_ref)
    data_kind = nif.type_of(data_ref)
    skin = skin_state(nif, geom)
    if skin == "unknown":
        return rows, [
            failure(label, "unknown_mapping", field="skin_mode", detail="partition")
        ]
    unknown = []
    if geo["type"] in PARTICLE_TYPES:
        reason = particle_profile(data_kind, data)
        if reason:
            unknown.append(("particle_streams", reason))
    if skin != "none" and data["consistency"] & 0xF000 == VOLATILE_CONSISTENCY:
        unknown.append(("skin_prepare", "volatile data skips preparation (821D0CA8)"))
    streams = stream_facts(data_kind, data)
    mode = {"none": 0, "populated": 1}[skin]
    words, found = derive_descriptor(nif, geo, streams, light_types, mode)
    unknown += found
    for field, detail in unknown:
        failures.append(failure(label, "unknown_mapping", field=field, detail=detail))
    if unknown:
        return rows, failures
    base = {
        "class": geo["type"],
        "material": named_material(nif, geom),
        "block": geo["block"],
    }
    rows.append({"label": label, "kind": kind, "words": words, **base})
    if geom["skin"] != NO_REF and kind == "fresh":
        prepared = mode
        if data["keep_flags"] == 0:
            prepared = 2
        prepared_words = list(words)
        prepared_words[0] = put(words[0], 0, 2, prepared)
        rows.append(
            {
                "label": f"{label}-prepared",
                "kind": "prepared",
                "words": prepared_words,
                **base,
            }
        )
    return rows, failures


def own_lights(child_lights, geo):
    lights = dict(child_lights)
    lights.update(dict(geo["effects"]))
    return list(lights.values())


UNEXPECTED_PARSE_ERRORS = (
    IndexError,
    KeyError,
    TypeError,
    ValueError,
    OverflowError,
    RecursionError,
    struct.error,
)


def analyse_nif(name, data, rig_types):
    """Rows, failures and the geometry inventory of one NIF member.

    Any parse failure, including an unexpected exception from malformed bytes,
    is a failing row for this member and discards the member's other rows.
    """
    result = {"rows": [], "failures": [], "geometry": [], "block_types": {}}
    base = f"nif:{name}"
    try:
        scan_nif(base, data, rig_types, result)
    except Reject as error:
        kind = "unknown_block" if error.reason == "unknown_block" else "decode_failed"
        result["failures"].append(
            failure(base, kind, reason=error.reason, **error.detail)
        )
    except UNEXPECTED_PARSE_ERRORS as error:
        result["failures"].append(
            failure(
                base, "decode_failed", reason="unexpected", error=type(error).__name__
            )
        )
    else:
        return result
    result["rows"], result["geometry"] = [], []
    return result


def scan_nif(base, data, rig_types, result):
    nif = Nif(data)
    geometries, lights, unknown = walk_scene(nif)
    types = {}
    for kind, _, _ in nif.blocks:
        types[kind] = types.get(kind, 0) + 1
    result["block_types"] = types
    for block, kind in unknown:
        result["failures"].append(
            failure(base, "unknown_block", block=block, type=kind)
        )
    reached, templates, ordinal = set(), set(), 0
    for position, geo in enumerate(geometries):
        label = f"{base}/geometry{position}"
        reached.add(geo["block"])
        light_types = rig_types + own_lights(lights, geo)
        rows, failures = describe_geometry(nif, geo, label, light_types)
        result["rows"] += rows
        result["failures"] += failures
        if geo["type"] == "NiMeshParticleSystem":
            mesh_rows = describe_mesh_system(
                nif, geo, f"{base}/meshsystem{ordinal}", light_types, templates
            )
            result["rows"] += mesh_rows[0]
            result["failures"] += mesh_rows[1]
            ordinal += 1
    for index, (kind, _, _) in enumerate(nif.blocks):
        if kind not in GEOMETRY_TYPES:
            continue
        if index not in reached | templates:
            result["failures"].append(
                failure(base, "unreached_geometry", block=index, type=kind)
            )
        geom = nif.block(index)
        result["geometry"].append(
            {
                "block": index,
                "class": kind,
                "skinned": geom["skin"] != NO_REF,
                "material": named_material(nif, geom),
                "role": "scene" if index in reached else "mesh_template",
            }
        )


def describe_mesh_system(nif, geo, label, light_types, templates):
    """Rows for the template clones a mesh particle system spawns (824E43E0)."""
    rows, failures, index = [], [], 0
    for ref in geo["geom"]["modifiers"]:
        if ref == NO_REF or nif.type_of(ref) != "NiPSysMeshUpdateModifier":
            continue
        for template in nif.block(ref):
            clones, _, unknown = walk_scene(nif, template, geo["state"], [])
            for block, kind in unknown:
                failures.append(failure(label, "unknown_block", block=block, type=kind))
            for clone in clones:
                templates.add(clone["block"])
                part_rows, part_failures = describe_geometry(
                    nif, clone, f"{label}/mesh{index}", light_types, "mesh"
                )
                rows += part_rows
                failures += part_failures
                index += 1
    return rows, failures


def discover_archives(root):
    root = Path(root)
    found = []

    def fail(error):
        raise error

    for folder, _, names in os.walk(root, onerror=fail):
        found += [Path(folder, n) for n in names if n.lower().endswith(".fpk")]
    return sorted(found, key=lambda p: (p.name.lower(), p.relative_to(root).as_posix()))


def analyse_archives(root, expected, stack):
    """Dispositions for every NIF and GR2 member of every archive."""
    archives, members, rigs = [], [], []
    for path in discover_archives(root):
        relative = path.relative_to(root).as_posix()
        handle = stack.enter_context(open(path, "rb"))
        buf = stack.enter_context(
            mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
        )
        table = parse_fpk_table(buf)
        digest = file_sha256(path)
        archives.append(
            {
                "name": path.name,
                "path": relative,
                "sha256": digest,
                "member_count": len(table),
            }
        )
        for member, offset, size in table:
            extension = member.rsplit(".", 1)[-1].lower() if "." in member else ""
            if extension in ("nif", "gr2"):
                witness = {
                    "archive": path.name,
                    "path": relative,
                    "archive_sha256": digest,
                    "member": member,
                    "offset": offset,
                    "size": size,
                }
                payload = None
                if extension == "nif":
                    payload = bytes(buf[offset : offset + size])
                else:
                    witness["payload_sha256"] = sha256_hex(buf[offset : offset + size])
                members.append((extension, witness, payload))
                if member.lower() == RIG_MEMBER:
                    rigs.append(members[-1])
    stems = {Path(a["name"]).stem.lower() for a in archives}
    missing = [n for n in expected if n and n.lower() not in stems]
    return archives, members, rigs, missing


PINNED_WITNESS_BLOCKS = {
    "fog": ("NiFogProperty",),
    "env_map_texgen": ("NiTextureEffect",),
    "spot_lights": ("NiSpotLight",),
    "shadow_mask": ("NiShadowDirectionalLight", "NiShadowPointLight"),
    "shadow_technique": ("NiShadowDirectionalLight", "NiShadowPointLight"),
    "projected_counts": ("NiTextureEffect",),
    "projected_masks": ("NiTextureEffect",),
}


class OracleError(Exception):
    pass


SIMPLE_NAME = re.compile(r"[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*")


def simple_name(text, what):
    """A relative name made of safe components, never absolute or climbing."""
    if (
        not isinstance(text, str)
        or not SIMPLE_NAME.fullmatch(text)
        or any(part in (".", "..") for part in text.split("/"))
    ):
        raise OracleError(f"{what} is not a simple relative name")
    return text


WORD_TEXT = re.compile(r"0x[0-9A-Fa-f]{8}")


def oracle_words(raw):
    """Exactly four words, each 0x then eight hex digits, else None."""
    if not isinstance(raw, list) or len(raw) != 4:
        return None
    if not all(isinstance(item, str) and WORD_TEXT.fullmatch(item) for item in raw):
        return None
    return [int(item, 16) for item in raw]


def run_binding_problem(summary, has_no_model, held):
    """Why a run's archive list or depth counts do not bind it, else None.

    A run with GR2 scenes or no-model messages must carry both keys. Other runs
    may omit them, as older harness output does, but a key they carry is held
    to the same rule.
    """
    scenes = summary["scenes"]
    required = has_no_model or any("nif" not in s for s in scenes)
    if "archives" in summary or required:
        listed = summary.get("archives")
        if listed is None:
            return "archives missing"
        if not isinstance(listed, list) or not all(
            isinstance(a, dict)
            and isinstance(a.get("path"), str)
            and isinstance(a.get("sha256"), str)
            for a in listed
        ):
            return "archives malformed"
        pairs = sorted((a["path"], a["sha256"]) for a in listed)
        if len(set(pairs)) != len(pairs):
            return "archives duplicated"
        if pairs != held:
            return "archives differ"
    rig = summary.get("light_rig")
    # A rig that is not an object already fails the run on its own.
    for item in [*scenes, *([rig] if isinstance(rig, dict) else [])]:
        what = "light rig" if item is rig else "scene"
        if "depth_truncated" not in item and not required:
            continue
        count = item.get("depth_truncated")
        if not isinstance(count, int) or isinstance(count, bool):
            return "depth_truncated missing or malformed"
        if count:
            return f"{what} truncated at the depth limit"
    return None


def load_oracle(index_path, archives):
    """Recorded guest descriptors per source label, after digest checks.

    archives are the archives this tool read; a run that has GR2 scenes or
    no-model messages must have run on exactly those."""
    index_path = Path(index_path)
    base = index_path.parent
    index = json.loads(index_path.read_text(encoding="utf-8"))
    runs = [simple_name(run["name"], "run name") for run in index["runs"]]
    if len(set(runs)) != len(runs):
        raise OracleError("duplicate run name")
    oracle = {
        "rows": {},
        "gr2": {},
        "no_model": {},
        "load_failed": {},
        "bad_runs": set(),
        "problems": [],
        "descriptors": 0,
        "empty_captures": 0,
    }
    oracle["runs"] = sorted(runs)
    held = sorted((a["path"], a["sha256"]) for a in archives)
    for run in sorted(index["runs"], key=lambda r: r["name"]):
        loaded = {}
        for key in ("summary.json", "capture-manifest.json"):
            entry = run[key]
            location = simple_name(entry["path"], f"{run['name']} {key} path")
            data = (base / location).read_bytes()
            if sha256_hex(data) != entry["sha256"]:
                raise OracleError(f"{run['name']} {key} does not match its digest")
            loaded[key] = json.loads(data)
        summary, manifest = loaded["summary.json"], loaded["capture-manifest.json"]
        before = len(oracle["problems"])
        failures = summary.get("failures")
        failures = failures if isinstance(failures, list) else [None]
        no_model = [
            text[len(NO_MODEL_FAILURE) :]
            for text in failures
            if isinstance(text, str) and text.startswith(NO_MODEL_FAILURE)
        ]
        for name in no_model:
            oracle["no_model"].setdefault(name, set()).add(run["name"])
        for text in failures:
            if isinstance(text, str) and text.startswith(LOAD_FAILURE):
                name = text[len(LOAD_FAILURE) :]
                oracle["load_failed"].setdefault(name, set()).add(run["name"])
        rig = summary.get("light_rig")
        rig_loaded = (
            isinstance(rig, dict)
            and str(rig.get("nif")).lower() == RIG_MEMBER
            and isinstance(rig.get("loaded"), int)
            and not isinstance(rig.get("loaded"), bool)
            and rig["loaded"] > 0
        )
        if summary["scenes"] and not rig_loaded:
            oracle["problems"].append(
                failure(run["name"], "oracle_failure", detail="light rig")
            )
        problem = run_binding_problem(summary, bool(no_model), held)
        if problem:
            oracle["problems"].append(
                failure(run["name"], "oracle_failure", detail=problem)
            )
        # A GR2 that yields no model fails its run; that failure alone is per member.
        result = summary.get("result")
        clean = result == "completed" and not failures
        tolerated = bool(failures) and len(no_model) == len(failures)
        tolerated = (
            tolerated and result == f"failed: {len(failures)} required step(s) failed"
        )
        if not clean and not tolerated:
            oracle["problems"].append(
                failure(run["name"], "oracle_failure", detail="summary")
            )
        listed = {}
        for descriptor in manifest["descriptors"]:
            sources = descriptor.get("sources")
            listed[descriptor["index"]] = (
                oracle_words(descriptor.get("words")),
                sources if isinstance(sources, list) else [],
            )
            oracle["descriptors"] += 1
            if descriptor["status"] != "ok" or descriptor["failure"]:
                oracle["problems"].append(
                    failure(
                        f"{run['name']}/descriptor{descriptor['index']}",
                        "oracle_failure",
                        detail=descriptor["status"],
                    )
                )
            if not descriptor["captures"]:
                oracle["empty_captures"] += 1
        for scene in summary["scenes"]:
            add_oracle_scene(oracle, scene, run["name"], listed)
        if len(oracle["problems"]) > before:
            oracle["bad_runs"].add(run["name"])
    return oracle


def check_scene(scene):
    """Reasons a rooted GR2 scene is not whole: geometry indices, mesh clones, skins."""
    indices = [row.get("index") for row in scene["geometries"]]
    if sorted(map(str, indices)) != sorted(map(str, range(len(indices)))):
        return ["geometry indices"]
    if scene.get("mesh_particle_geometries"):
        return ["mesh particle geometry"]
    skinned = set()
    for row in scene["geometries"]:
        if "skin" not in row:
            return ["geometry row without a skin field"]
        if row["skin"] != "0x00000000":
            skinned.add(row["index"])
    rows = scene.get("prepared_geometries")
    if not isinstance(rows, list):
        return ["no prepared_geometries"]
    indices = [row.get("index") for row in rows]
    if len(indices) != len(set(indices)) or set(indices) != skinned:
        return ["prepared rows differ from the skinned geometry"]
    if any(row.get("route") != "traversal" for row in rows):
        return ["prepared rows not from traversal"]
    return []


DROPPED_ROOTS = ("roots_invalid", "roots_omitted")


def loaded_converter(raw):
    """True for a converter pointer text that is not null."""
    return isinstance(raw, str) and bool(WORD_TEXT.fullmatch(raw)) and int(raw, 16) != 0


def add_oracle_scene(oracle, scene, run, listed):
    """Add one scene's rows and, for GR2, what the run says about the member."""
    info = None
    if "nif" in scene:
        base = f"nif:{scene['nif']}"
        indices = [row.get("index") for row in scene["geometries"]]
        if sorted(map(str, indices)) != sorted(map(str, range(len(indices)))):
            oracle["problems"].append(
                failure(base, "oracle_failure", detail="geometry indices")
            )
    else:
        info = oracle["gr2"].setdefault(
            scene["gr2"], {"labels": [], "runs": {}, "reasons": []}
        )
        seen = info["runs"].setdefault(
            run, {"roots": [], "headers": set(), "empty": False}
        )
        if "root_index" not in scene:
            seen["empty"] = True
            whole = scene.get("root_count") == 0 and scene.get("root_total") == 0
            rows = ("geometries", "prepared_geometries", "mesh_particle_geometries")
            if not whole or any(scene.get(key) for key in rows):
                info["reasons"].append("empty scene is not empty")
            if not loaded_converter(scene.get("converter")):
                info["reasons"].append("no-model scene without a loaded converter")
            if any(type(scene.get(k)) is not int or scene[k] for k in DROPPED_ROOTS):
                info["reasons"].append("no-model scene with invalid or omitted roots")
            return
        keys = ("root_count", "root_total", "roots_invalid", "roots_omitted")
        header = tuple(scene.get(key) for key in keys)
        seen["headers"].add(header)
        seen["roots"].append(scene["root_index"])
        info["reasons"] += check_scene(scene)
        base = f"gr2:{scene['gr2']}/root{scene['root_index']}"
    systems = [
        g["object"] for g in scene["geometries"] if g["class"] == "NiMeshParticleSystem"
    ]
    groups = (
        ("geometries", "geometry{index}", "fresh"),
        ("prepared_geometries", "geometry{index}-prepared", "prepared"),
        ("mesh_particle_geometries", None, "mesh"),
    )
    for key, pattern, kind in groups:
        for row in scene.get(key, []):
            if pattern:
                label = f"{base}/{pattern.format(index=row['index'])}"
            else:
                ordinal = systems.index(row["mesh_system"])
                label = f"{base}/meshsystem{ordinal}/mesh{row['index']}"
            if label in oracle["rows"]:
                oracle["problems"].append(
                    failure(label, "oracle_failure", detail="duplicate")
                )
                if info:
                    info["reasons"].append("duplicate row")
            words = oracle_words(row["descriptor_words"])
            found = listed.get(row.get("descriptor_index"))
            joined = (
                words is not None
                and found is not None
                and found[0] == words
                and label in found[1]
            )
            if not joined:
                detail = "manifest join" if words else "descriptor words"
                oracle["problems"].append(
                    failure(label, "oracle_failure", detail=detail)
                )
                oracle["rows"].pop(label, None)
                if info:
                    info["reasons"].append(detail)
                continue
            oracle["rows"][label] = {
                "label": label,
                "kind": kind,
                "class": row["class"],
                "words": words,
                "run": run,
            }
            if info is not None:
                oracle["rows"][label]["gr2"] = scene["gr2"]
                info["labels"].append(label)


def field_value(words, field):
    _, word, shift, width, _, _ = field
    return (words[word - 1] >> shift) & ((1 << width) - 1)


def tally_side(rows, side, tallies, failures):
    """Nonzero counts and pinned-field violations of one side, joined or not."""
    for label, row in sorted(rows.items()):
        pinned = []
        for field in FIELDS:
            value = field_value(row["words"], field)
            if value:
                tallies[field[0]][f"{side}_nonzero"] += 1
                if field[4] == "pinned":
                    pinned.append({"field": field[0], "value": value})
        if pinned:
            failures.append(
                failure(label, "pinned_field_violation", side=side, fields=pinned)
            )


def compare_rows(derived, oracle, tallies):
    """Pinned checks on each side, then the join by label.

    Pinned fields are checked per side whether or not a row joins and whatever
    its class, so the join compares only the derived fields.
    """
    failures = []
    tally_side(derived, "derived", tallies, failures)
    tally_side(oracle, "oracle", tallies, failures)
    for label in sorted(set(derived) | set(oracle)):
        mine, theirs = derived.get(label), oracle.get(label)
        if theirs is None:
            failures.append(
                failure(label, "derived_row_without_oracle", kind=mine["kind"])
            )
            continue
        if mine is None:
            failures.append(
                failure(label, "oracle_row_without_derived", kind=theirs["kind"])
            )
            continue
        differing = []
        for field in FIELDS:
            left = field_value(mine["words"], field)
            right = field_value(theirs["words"], field)
            if left != right:
                tallies[field[0]]["mismatches"] += 1
                if field[4] != "pinned":
                    differing.append(
                        {"field": field[0], "derived": left, "oracle": right}
                    )
        if mine["class"] != theirs["class"]:
            failures.append(
                failure(
                    label,
                    "class_mismatch",
                    derived=mine["class"],
                    oracle=theirs["class"],
                )
            )
        if differing:
            failures.append(failure(label, "word_mismatch", fields=differing))
    return failures


def hex_words(words):
    return [hex32(word) for word in words]


def check_totals(totals, expected):
    return [
        failure(
            "inventory",
            "inventory_total_mismatch",
            field=name,
            expected=value,
            found=totals.get(name, 0),
        )
        for name, value in expected.items()
        if totals.get(name, 0) != value
    ]


def parse_expected_totals(text):
    expected = {}
    for item in text.split(","):
        if item:
            name, _, value = item.partition("=")
            if name not in TOTAL_NAMES or name in expected:
                raise ValueError(
                    f"expected total {name!r} is unknown or repeated; known names: "
                    + ", ".join(sorted(TOTAL_NAMES))
                )
            expected[name] = int(value)
    return expected


def outcome_signature(entry, result):
    """Everything a member produced except block numbers and witnesses."""

    def plain(item):
        return {k: v for k, v in item.items() if k not in ("block", "witness")}

    outcome = {
        "disposition": entry["disposition"],
        "payload": entry.get("payload_sha256"),
        "geometry": [plain(g) for g in result["geometry"]],
        "rows": [plain(r) for r in result["rows"]],
        "failures": [plain(f) for f in result["failures"]],
    }
    return json.dumps(outcome, sort_keys=True)


def merge_members(records, derived, witnessed):
    """Fill derived and witnessed from members; same-name members must agree.

    A member name that occurs more than once keeps one set of rows carrying every
    witness when all occurrences match (GR2 members must also be the same bytes),
    otherwise each occurrence takes the conflict disposition and a failing row
    names every witness.
    """
    by_name, failures = {}, []
    for entry, result, witness in records:
        by_name.setdefault(entry["member"], []).append((entry, result, witness))
    for name, group in sorted(by_name.items()):
        witnesses = [witness_text(w) for _, _, w in group]
        if len({outcome_signature(e, r) for e, r, _ in group}) > 1:
            for entry, _, _ in group:
                entry["disposition"] = "duplicate_member_conflict"
            failures.append(
                failure(
                    f"{group[0][0]['kind']}:{name}",
                    "duplicate_member_conflict",
                    witnesses=witnesses,
                )
            )
            continue
        for row in group[0][1]["rows"]:
            basis = row.get("basis")
            if basis is None:
                basis = "derived" if row["material"] is None else "derived_named"
            target = witnessed if basis == WITNESSED else derived
            target[row["label"]] = dict(row, basis=basis, witnesses=witnesses)
    return failures


def rooted_runs(info):
    return [seen for seen in info["runs"].values() if seen["roots"]] if info else []


def empty_runs(info):
    return (
        {run for run, seen in info["runs"].items() if seen["empty"]} if info else set()
    )


def gr2_reasons(info, message_runs, bad_runs):
    """Why the oracle does not settle a GR2 member; empty when it does."""
    reasons = list(info["reasons"]) if info else []
    empties = empty_runs(info)
    if (set(info["runs"] if info else ()) | message_runs) & bad_runs:
        reasons.append("run failed")
    for seen in rooted_runs(info):
        if len(seen["headers"]) != 1:
            reasons.append("root headers differ")
            continue
        count, total, invalid, omitted = next(iter(seen["headers"]))
        ints = all(isinstance(v, int) for v in (count, total, invalid, omitted))
        if not (
            ints
            and count == total
            and not invalid
            and not omitted
            and sorted(seen["roots"]) == list(range(count))
        ):
            reasons.append("roots incomplete")
    if not rooted_runs(info):
        if empties - message_runs:
            reasons.append("empty scene without a message in its run")
        if message_runs - empties:
            reasons.append("no empty scene in the message run")
    if not info and not message_runs:
        reasons.append("no oracle scene")
    return list(dict.fromkeys(reasons))


def witness_gr2(name, size, oracle):
    """Disposition and result for a GR2 member from what the guest loader did."""
    result = {"rows": [], "failures": [], "geometry": [], "block_types": {}}
    label = f"gr2:{name}"
    info = oracle["gr2"].get(name)
    message_runs = oracle["no_model"].get(name, set())
    rooted = bool(rooted_runs(info))
    reasons = gr2_reasons(info, message_runs, oracle["bad_runs"])
    if name in oracle["load_failed"]:
        reasons.append("GR2 failed to load")
    if not size:
        disposition = "decode_failed"
        result["failures"].append(failure(label, disposition, reason="empty"))
        return disposition, result
    if rooted and (message_runs or empty_runs(info)):
        result["failures"].append(failure(label, "oracle_gr2_conflict"))
        reasons.append("rooted and no-model")
    if not reasons and rooted:
        disposition = GR2_WITNESSED
        for row_label in info["labels"]:
            row = oracle["rows"][row_label]
            result["rows"].append(
                {
                    "label": row_label,
                    "kind": row["kind"],
                    "class": row["class"],
                    "material": None,
                    "words": row["words"],
                    "basis": WITNESSED,
                }
            )
    elif not reasons:
        disposition = GR2_NO_MODEL
    else:
        disposition = "unknown_mapping"
        if message_runs:
            reasons.insert(0, "no-model message recorded")
        result["failures"].append(
            failure(label, disposition, field="gr2_not_witnessed", detail=reasons)
        )
    return disposition, result


OBSERVED = "observed"
OBSERVED_PREFIX = "observed:"
OBSERVED_KEYS = {"label", "words", "evidence"}


def load_observed(path):
    """Descriptors seen in play: strict schema 1, each with a label and evidence."""
    text = Path(path).read_text(encoding="ascii")
    try:
        doc = json.loads(text)
    except json.JSONDecodeError as error:
        raise ValueError(f"observed descriptors: not JSON ({error.msg})") from None
    if not isinstance(doc, dict) or set(doc) != {"schema", "descriptors"}:
        raise ValueError("observed descriptors: keys must be schema and descriptors")
    if doc["schema"] != 1 or isinstance(doc["schema"], bool):
        raise ValueError("observed descriptors: schema must be 1")
    if not isinstance(doc["descriptors"], list):
        raise ValueError("observed descriptors: descriptors must be a list")
    found, labels = [], set()
    for number, item in enumerate(doc["descriptors"]):
        where = f"observed descriptors[{number}]"
        if not isinstance(item, dict) or set(item) != OBSERVED_KEYS:
            raise ValueError(f"{where}: keys must be label, words and evidence")
        label, evidence = item["label"], item["evidence"]
        if (
            not isinstance(label, str)
            or not label.startswith(OBSERVED_PREFIX)
            or not OBSERVED_PREFIX < label
            or len(label) > 512
            or not all(0x20 <= ord(ch) < 0x7F for ch in label)
        ):
            raise ValueError(f"{where}: label must be observed: and a printable name")
        if label in labels:
            raise ValueError(f"{where}: duplicate label {label}")
        labels.add(label)
        words = oracle_words(item["words"])
        if words is None:
            raise ValueError(f"{where}: words must be four 0x hex words")
        if not isinstance(evidence, str) or not evidence or not evidence.isascii():
            raise ValueError(f"{where}: evidence must be non-empty ASCII text")
        found.append({"label": label, "words": words, "evidence": evidence})
    return found


def observed_row(item):
    return {
        "label": item["label"],
        "kind": OBSERVED,
        "class": OBSERVED,
        "material": None,
        "words": item["words"],
        "basis": OBSERVED,
        "witnesses": [],
    }


def glow_variants(rows):
    """Glow rows for named-technique, witnessed and observed rows."""
    found = {}
    for label, row in sorted(rows.items()):
        if row["material"] is None and row["basis"] not in (WITNESSED, OBSERVED):
            continue
        words = glow_variant(row["words"])
        if words:
            found[f"{label}+glow"] = {
                "label": f"{label}+glow",
                "variant_of": label,
                "kind": row["kind"],
                "class": row["class"],
                "material": row["material"],
                "words": words,
                "basis": "glow_variant",
                "witnesses": row["witnesses"],
            }
    return found


def build_report(args, archives, members, rigs, missing, oracle, observed=()):
    rig_types = []
    failures = []
    if not rigs:
        failures.append(failure("inventory", "rig_missing", member=RIG_MEMBER))
    else:
        if len({sha256_hex(rig[2]) for rig in rigs}) > 1:
            failures.append(
                failure(
                    "inventory",
                    "rig_ambiguous",
                    witnesses=[witness_text(rig[1]) for rig in rigs],
                )
            )
        try:
            _, rig_lights, _ = walk_scene(Nif(rigs[0][2]))
            rig_types = list(rig_lights.values())
        except Reject as error:
            failures.append(failure(RIG_MEMBER, "decode_failed", reason=error.reason))
        except UNEXPECTED_PARSE_ERRORS as error:
            failures.append(
                failure(
                    RIG_MEMBER,
                    "decode_failed",
                    reason="unexpected",
                    error=type(error).__name__,
                )
            )
    failures += [failure("inventory", "archive_missing", archive=n) for n in missing]
    entries, derived, witnessed, block_types, records = [], {}, {}, {}, []
    totals = {
        "nif_members": 0,
        "gr2_members": 0,
        "files": 0,
        "geometry_files": 0,
        "geometries": 0,
        "skinned": 0,
    }
    named = 0
    for kind, witness, payload in members:
        entry = dict(witness, kind=kind)
        name = witness["member"]
        if kind == "gr2":
            totals["gr2_members"] += 1
            entry["disposition"], result = witness_gr2(name, witness["size"], oracle)
            for item in result["failures"]:
                item["witness"] = witness
            failures += result["failures"]
            records.append((entry, result, witness))
            entries.append(entry)
            continue
        totals["nif_members"] += 1
        result = analyse_nif(name, payload, rig_types)
        for block_type, count in result["block_types"].items():
            block_types[block_type] = block_types.get(block_type, 0) + count
        for item in result["failures"]:
            item["witness"] = witness
        failures += result["failures"]
        classes = {item["class"] for item in result["failures"]}
        geometry = result["geometry"]
        entry["geometry"] = geometry
        failing = [c for c in DISPOSITION_FAILURES if c in classes]
        if failing:
            entry["disposition"] = failing[0]
        elif not geometry:
            entry["disposition"] = "no_geometry"
        elif any(item["material"] is None for item in geometry):
            entry["disposition"] = "default_material_geometry"
        else:
            entry["disposition"] = "named_material"
        if name.lower() != RIG_MEMBER:
            totals["files"] += 1
        if geometry:
            totals["geometry_files"] += 1
        for item in geometry:
            totals["geometries"] += 1
            totals[item["class"]] = totals.get(item["class"], 0) + 1
            totals["skinned"] += 1 if item["skinned"] else 0
            named += 1 if item["material"] is not None else 0
        records.append((entry, result, witness))
        entries.append(entry)
    totals["named_material"] = named
    failures += merge_members(records, derived, witnessed)
    expected_totals = parse_expected_totals(args.expected_totals)
    total_failures = check_totals(totals, expected_totals)
    failures += total_failures
    tallies = {
        field[0]: {"derived_nonzero": 0, "oracle_nonzero": 0, "mismatches": 0}
        for field in FIELDS
    }
    rows = oracle["rows"]
    failures += compare_rows(
        derived, {k: v for k, v in rows.items() if "gr2" not in v}, tallies
    )
    gr2_names = {e["member"] for e in entries if e["kind"] == "gr2"}
    shown = {k: v for k, v in rows.items() if "gr2" in v}
    tally_side(shown, "oracle", tallies, failures)
    failures += [
        failure(f"gr2:{name}", "oracle_gr2_without_member")
        for name in sorted(
            (set(oracle["gr2"]) | set(oracle["no_model"]) | set(oracle["load_failed"]))
            - gr2_names
        )
    ]
    failures += oracle["problems"]
    failed = {item["label"] for item in failures}

    held_members = {f"{e['kind']}:{e['member']}" for e in entries}

    def owner(label):
        cut = label.find("/")
        while cut >= 0:
            if label[:cut] in held_members:
                return label[:cut]
            cut = label.find("/", cut + 1)
        return label

    open_members = {
        f"{e['kind']}:{e['member']}"
        for e in entries
        if e["disposition"] not in CLOSED_DISPOSITIONS
    }
    open_members |= {owner(label) for label in failed}

    def sound(label):
        row = oracle["rows"].get(label, {})
        return owner(label) not in open_members and (
            row.get("run") not in oracle["bad_runs"]
        )

    observed_rows = {item["label"]: observed_row(item) for item in observed}
    variants = glow_variants(
        {
            **{k: v for k, v in {**derived, **witnessed}.items() if sound(k)},
            **observed_rows,
        }
    )
    return {
        "archives": archives,
        "entries": entries,
        "derived": derived,
        "witnessed": witnessed,
        "observed": observed_rows,
        "observed_inputs": list(observed),
        "variants": variants,
        "failures": failures,
        "totals": totals,
        "tallies": tallies,
        "block_types": block_types,
        "rig_types": rig_types,
        "oracle": oracle,
        "expected": {
            "archives": sorted(n for n in args.expected_archives.split(",") if n),
            "archives_held": not missing,
            "totals": dict(sorted(expected_totals.items())),
            "totals_held": not total_failures,
        },
    }


def enumerated_rows(report):
    return {
        **report["derived"],
        **report["witnessed"],
        **report["observed"],
        **report["variants"],
    }


def descriptors_document(report):
    groups = {}
    for label, row in sorted(enumerated_rows(report).items()):
        group = groups.setdefault(tuple(row["words"]), ([], set()))
        group[0].append(label)
        group[1].add(row["basis"])
    proof = []
    for name, blocks in sorted(PINNED_WITNESS_BLOCKS.items()):
        tally = report["tallies"][name]
        proof.append(
            {
                "field": name,
                "value": 0,
                "guest": FIELD_BY_NAME[name][5],
                "witness": PINNED_WITNESS[name],
                "witness_blocks": {
                    block: report["block_types"].get(block, 0) for block in blocks
                },
                "derived_nonzero": tally["derived_nonzero"],
                "oracle_nonzero": tally["oracle_nonzero"],
            }
        )
    for name in ("unwritten_18_19", "unwritten_24_27", "unwritten_31"):
        tally = report["tallies"][name]
        proof.append(
            {
                "field": name,
                "value": 0,
                "guest": FIELD_BY_NAME[name][5],
                "witness": PINNED_WITNESS[name],
                "witness_blocks": {},
                "derived_nonzero": tally["derived_nonzero"],
                "oracle_nonzero": tally["oracle_nonzero"],
            }
        )
    document = {
        "schema": SCHEMA_VERSION,
        "fields": [
            {
                "name": name,
                "word": word,
                "lsb": shift,
                "width": width,
                "kind": kind,
                "guest": guest,
            }
            for name, word, shift, width, kind, guest in FIELDS
        ],
        "pinned_constants": {
            name: {"value": value, "guest": guest}
            for name, (value, guest) in PINNED_CONSTANTS.items()
        },
        "default_properties": {
            slot: {"flags": value["flags"], "guest": DEFAULT_CITATIONS[slot]}
            for slot, value in DEFAULT_PROPERTIES.items()
        },
        "pinned_field_proof": proof,
        "descriptors": [
            {
                "words": hex_words(words),
                "sources": labels,
                "bases": sorted(bases),
            }
            for words, (labels, bases) in sorted(groups.items())
        ],
        "multi_archive_sources": {
            label: row["witnesses"]
            for label, row in sorted(
                {**report["derived"], **report["witnessed"]}.items()
            )
            if len(row["witnesses"]) > 1
        },
        "glow_variants": [
            {
                "label": label,
                "variant_of": row["variant_of"],
                "material": row["material"],
                "words": hex_words(row["words"]),
            }
            for label, row in sorted(report["variants"].items())
        ],
        "named_material_sources": [
            {
                "label": label,
                "material": row["material"],
                "words": hex_words(row["words"]),
            }
            for label, row in sorted(report["derived"].items())
            if row["material"] is not None
        ],
    }
    if report["observed_inputs"]:
        document["observed_sources"] = [
            {
                "label": item["label"],
                "words": hex_words(item["words"]),
                "evidence": item["evidence"],
            }
            for item in sorted(report["observed_inputs"], key=lambda i: i["label"])
        ]
    return document


def failure_classes(report):
    classes = {}
    for item in report["failures"]:
        classes[item["class"]] = classes.get(item["class"], 0) + 1
    return dict(sorted(classes.items()))


def inventory_document(report, descriptors_sha256, descriptor_count):
    return {
        "schema": SCHEMA_VERSION,
        "archives": report["archives"],
        "members": sorted(
            report["entries"],
            key=lambda e: (e["archive"], e["path"], e["member"], e["offset"]),
        ),
        "totals": report["totals"],
        "oracle": {
            "runs": report["oracle"]["runs"],
            "rows": len(report["oracle"]["rows"]),
            "descriptors": report["oracle"]["descriptors"],
            "empty_capture_descriptors": report["oracle"]["empty_captures"],
        },
        "rig_lights": report["rig_types"],
        "closure": {
            "complete": not report["failures"],
            "failing": failure_classes(report),
            "descriptors_sha256": descriptors_sha256,
            "descriptor_count": descriptor_count,
            "expected_archives": report["expected"]["archives"],
            "archives_held": report["expected"]["archives_held"],
            "expected_totals": report["expected"]["totals"],
            "totals_held": report["expected"]["totals_held"],
        },
    }


def row_text(item):
    detail = {
        key: value
        for key, value in item.items()
        if key not in ("label", "class", "witness")
    }
    witness = item.get("witness")
    where = ""
    if witness:
        where = f" [{witness_text(witness)}]"
    text = json.dumps(detail, sort_keys=True, separators=(",", ":"))
    return f"- {item['label']}: {text}{where}"


QUALIFICATIONS = (
    "Property defaults come from the guest's start-up creators (DEFAULT_CITATIONS) "
    "and apply when neither the file nor an ancestor sets the property.",
    "A NiPSysData particle quad reports normal, colour and texcoord 0 streams "
    "whatever its stream flags say; the data-class slot read by 82380CF8 is a "
    "virtual call that is not resolved. The rule is accepted only for the shipped "
    "profile: no normal, tangent or texcoord streams, colour flag 0 or 1 "
    "(NiMeshPSysData 0). The particle arrays declared by the flags, the mesh "
    "pools and the mesh node reference are decoded exactly and must end the "
    "block. Any other particle data is unknown_mapping or decode_failed. Every "
    "field that these streams feed is derived_range in the table.",
    "The per-slot UV index is read from bits 0-7 of the texture descriptor flags "
    "and is accepted only as 0, or as 1 with exactly two UV sets; the UV set "
    "count is accepted only as 0, 1, 2 or 4; more than three decal maps and "
    "more than 12 mapped textures are unknown_mapping.",
    "A skin instance's root and bones must be NiNode blocks (the only type "
    "shipped); a mesh particle system's template reference must be a NiNode and "
    "its update modifier must name a particle system. A skin instance without a "
    "partition array, with an empty first partition list or with zero-length "
    "first partition arrays is unknown_mapping; mode 1 requires every array of "
    "the first partition (tested at 8236FB6C, +16, not tied to a stream). "
    "Skinned data whose consistency flags equal 0x8000 skips preparation in "
    "821D0C68 (821D0CA8 tests the masked halfword at data +52 against 0x8000) "
    "and is unknown_mapping.",
    "Word +8 bit 3 is set by 8236FAF8 (82370684) from the light and map fields "
    "while this+956 is zero; it is not a constant zero. Only its set branch occurs "
    "in the data.",
    "A row whose geometry has a named technique also enumerates a glow variant: "
    "the descriptor after a run-time glow map is added, assumed to use UV set 0 "
    "with no transform. The map takes the slot after the standard maps below "
    "it, later slot fields move up and a field past slot 12 is dropped "
    "(823E8EC8). A descriptor with no UV sets has no variant. Variants have no "
    "oracle row.",
    "GR2 members cannot be decoded offline. A member whose scenes the guest "
    "loader produced in a trusted harness run is witnessed: its rows are the "
    "recorded descriptors. The harness output carries no technique name for GR2 "
    "geometry, so every witnessed row without a glow map gets the glow variant. "
    "A GR2 that produces no model is closed as gr2_no_model when the oracle "
    "holds both the harness message and an empty scene from a trusted run; it is "
    "counted and listed by name. Anything less is unknown_mapping.",
    "The three light passes are taken as directional, point and spot. A mix of "
    "light classes above the eight light cutoff depends on that order and is "
    "unknown_mapping; one class above eight is counted to the cutoff.",
)


def notes_lines(report):
    lines = [f"- {text}" for text in QUALIFICATIONS]
    lines.append(f"- rig lights: {', '.join(report['rig_types']) or 'none'}")
    empty = sorted(
        e["member"]
        for e in report["entries"]
        if e["kind"] == "nif" and e["disposition"] == "no_geometry"
    )
    lines.append(f"- NIF members without geometry: {', '.join(empty) or 'none'}")
    named = sorted(
        label for label, row in report["derived"].items() if row["material"] is not None
    )
    lines.append(f"- named-material rows (fresh, prepared and mesh): {len(named)}")
    no_model = sorted(
        e["member"] for e in report["entries"] if e["disposition"] == GR2_NO_MODEL
    )
    lines.append(
        f"- GR2 members that produce no model: {', '.join(no_model) or 'none'}"
    )
    templates = sorted(
        label for label, row in report["derived"].items() if row["kind"] == "mesh"
    )
    lines.append("- mesh particle clone rows: " + (", ".join(templates) or "none"))
    return lines


BASES = ("derived", "derived_named", "glow_variant", WITNESSED, OBSERVED)


def basis_counts(report, descriptors):
    """Rows and distinct descriptors per basis."""
    rows = enumerated_rows(report).values()
    for basis in BASES:
        if basis == OBSERVED and not report["observed_inputs"]:
            continue
        count = sum(row["basis"] == basis for row in rows)
        held = sum(basis in item["bases"] for item in descriptors["descriptors"])
        yield f"rows with basis {basis}", count
        yield f"descriptors with basis {basis}", held


def gr2_dispositions(report):
    found = {}
    for entry in report["entries"]:
        if entry["kind"] == "gr2":
            found[entry["disposition"]] = found.get(entry["disposition"], 0) + 1
    return found


def closure_text(report, descriptors):
    failures = sorted(
        report["failures"],
        key=lambda f: (f["class"], f["label"], str(f.get("block", ""))),
    )
    classes = {}
    for item in failures:
        key = item["class"]
        if key == "unknown_mapping":
            key = f"unknown_mapping:{item['field']}"
        classes[key] = classes.get(key, 0) + 1
    totals = report["totals"]
    lines = ["# Descriptor closure", ""]
    lines.append(f"Verdict: {'complete' if not failures else 'incomplete'}")
    lines.append("")
    lines.append("## Counts")
    lines.append("")
    for name in sorted(totals):
        lines.append(f"- {name}: {totals[name]}")
    lines.append(f"- derived rows: {len(report['derived'])}")
    for basis, count in basis_counts(report, descriptors):
        lines.append(f"- {basis}: {count}")
    for name, count in sorted(gr2_dispositions(report).items()):
        lines.append(f"- gr2 members {name}: {count}")
    if report["observed_inputs"]:
        labels = sorted(item["label"] for item in report["observed_inputs"])
        lines.append(f"- observed descriptors: {', '.join(labels)}")
    lines.append(f"- oracle rows: {len(report['oracle']['rows'])}")
    lines.append(f"- distinct derived descriptors: {len(descriptors['descriptors'])}")
    lines.append(f"- oracle manifest descriptors: {report['oracle']['descriptors']}")
    lines.append(
        f"- oracle descriptors with an empty capture list: {report['oracle']['empty_captures']}"
    )
    lines += ["", "## Failing classes", ""]
    if not classes:
        lines.append("None.")
    for key in sorted(classes):
        lines.append(f"- {key}: {classes[key]}")
    lines += ["", "## Field coverage", ""]
    lines.append(
        "| Field | Kind | Guest | Derived nonzero | Oracle nonzero | Mismatches |"
    )
    lines.append("|---|---|---|---|---|---|")
    for field in FIELDS:
        tally = report["tallies"][field[0]]
        lines.append(
            f"| {field[0]} | {field[4]} | {field[5]} | {tally['derived_nonzero']} "
            f"| {tally['oracle_nonzero']} | {tally['mismatches']} |"
        )
    lines += ["", "## Notes", ""] + notes_lines(report)
    lines += ["", "## Failing rows", ""]
    current = None
    for item in failures:
        if item["class"] != current:
            current = item["class"]
            lines += ["", f"### {current}", ""]
        lines.append(row_text(item))
    return "\n".join(lines) + "\n"


def write_outputs(out, report):
    descriptors = descriptors_document(report)
    out.mkdir(parents=True)
    dump = lambda doc: json.dumps(doc, sort_keys=True, indent=1) + "\n"  # noqa: E731
    (out / "descriptors.json").write_text(dump(descriptors), encoding="ascii")
    (out / "closure.md").write_text(closure_text(report, descriptors), encoding="ascii")
    # The inventory is the closure verdict; it exists only once every other output does.
    digest = hashlib.sha256((out / "descriptors.json").read_bytes()).hexdigest()
    inventory = inventory_document(report, digest, len(descriptors["descriptors"]))
    (out / "inventory.json").write_text(dump(inventory), encoding="ascii")


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game-root", required=True)
    parser.add_argument("--oracle-index", required=True)
    parser.add_argument("--out", required=True, help="must not exist")
    parser.add_argument("--expected-archives", default=EXPECTED_ARCHIVES)
    parser.add_argument(
        "--expected-totals",
        default=",".join(f"{k}={v}" for k, v in EXPECTED_NIF.items()),
        help="comma separated name=count NIF totals closure requires; empty for none",
    )
    parser.add_argument(
        "--observed-descriptors",
        help="JSON file of descriptors seen in play, enumerated with basis observed",
    )
    return parser.parse_args(argv)


def run(args, stack):
    out = Path(args.out)
    if out.exists():
        print(f"error: output exists: {out}", file=sys.stderr)
        return 2
    parse_expected_totals(args.expected_totals)
    observed_inputs = (
        load_observed(args.observed_descriptors) if args.observed_descriptors else []
    )
    expected = [n for n in args.expected_archives.split(",") if n]
    archives, members, rigs, missing = analyse_archives(args.game_root, expected, stack)
    oracle = load_oracle(args.oracle_index, archives)
    report = build_report(
        args, archives, members, rigs, missing, oracle, observed_inputs
    )
    write_outputs(out, report)
    classes = failure_classes(report)
    print(
        json.dumps(
            {
                "closure_complete": not report["failures"],
                "failing": classes,
                "totals": report["totals"],
            },
            sort_keys=True,
        )
    )
    return 0 if not report["failures"] else 1


def main(argv=None):
    import contextlib

    args = parse_args(sys.argv[1:] if argv is None else argv)
    with contextlib.ExitStack() as stack:
        try:
            return run(args, stack)
        except (OSError, ValueError, OracleError, KeyError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2


if __name__ == "__main__":
    sys.exit(main())
