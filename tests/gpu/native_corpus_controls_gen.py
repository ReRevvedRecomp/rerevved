"""Regenerates native_corpus_controls_fixture.h.

The fixture is a synthetic vertex stage and pixel stage built from the
adapter's own test helpers (no retail bytes), translated by the pinned raw
adapter and compiled to DXIL through scripts/build-native-shaders.py. The
behavioral D3D12 test executes that DXIL against the guest patch model.

    python -I tests/gpu/native_corpus_controls_gen.py ADAPTER_EXE DXC_DIR OUTPUT_HEADER
    python -I tests/gpu/native_corpus_controls_gen.py --check ADAPTER_EXE DXC_DIR HEADER

ADAPTER_EXE is a built raw_adapter; DXC_DIR holds dxc.exe, dxcompiler.dll and
dxil.dll. The header records the SHA-256 of all four tool files and of the
generated artifacts; --check recomputes the tool hashes and compares them with
the recorded ones, so a different compiler or validator cannot pass as the one
that produced the DXIL.
"""

import hashlib
import importlib.util
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location(
    "adapter_tests", ROOT / "scripts" / "tests" / "test_native_shader_adapter.py"
)
adapter_tests = importlib.util.module_from_spec(spec)
spec.loader.exec_module(adapter_tests)

# Guest slot layout. Slot 0 is control flow; the first clause holds the three
# stream fetches and the position export, the second the p0 setter, the
# predicated fetch and the three exports that the test observes.
FETCH_SLOTS = [1, 2, 3, 6]
POSITION_SLOT = 4
SETTER_SLOT = 5
EXPORT_SLOTS = [5, 7, 8, 9]
VERTEX_HASH = "A1B2C3D4E5F60718"
PIXEL_HASH = "0718A1B2C3D4E5F6"
TOOLS = ("adapter", "dxc", "dxcompiler", "dxil")


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def tool_files(adapter, dxc):
    return {
        "adapter": adapter,
        "dxc": dxc / "dxc.exe",
        "dxcompiler": dxc / "dxcompiler.dll",
        "dxil": dxc / "dxil.dll",
    }


def move(destination, register):
    """A vector max of a temporary register with itself, exported to
    `destination`. Source swizzles are the identity (zero) and both source
    selects name temporaries."""
    return [
        0xC80F8000 | destination,
        0x00000000,
        (3 << 30) | (2 << 24) | (register << 16) | (register << 8) | register,
    ]


def predicate_setter(destination):
    """A scalar SETP_EQ (scalar opcode 29) of constant c0.x with no register
    write, exported to `destination`: it sets p0 and writes an unobserved
    export. A disabled export that still ran would leave p0 set for the
    predicated fetch after it."""
    return [(29 << 26) | 0x8000 | destination, 0, 0]


def scale_index(destination):
    """A vector MUL (opcode 1) of r0.x by the constant c0.w, exported to
    `destination` through the x write mask: the vertex index the translation
    starts r0.x with, scaled so a small index stays inside a unorm color."""
    return [0xC8018000 | destination, 3 << 8, (1 << 31) | (1 << 24)]


def fetch(register, swizzle=0x688, flags=0):
    return [register << 12, swizzle, flags]


def build():
    # r0 holds the vertex index the fetches address by, and nothing writes it;
    # the last export reads r0.x. r4 is the position, and r1 and r2 feed the
    # exports. The predicated fetch of r3 follows the setter, so p0 decides
    # whether it ran.
    instructions = [
        fetch(4),
        fetch(1),
        fetch(2, 0x688 | (1 << 30)),
        move(0x3E, 4),
        predicate_setter(7),
        fetch(3, 0x688 | (1 << 31), 1 << 31),
        move(5, 1),
        move(6, 2),
        scale_index(8),
    ]
    flow = adapter_tests._pack_control_flow(
        [
            adapter_tests._exec(1, 4, 0b010101, opcode=1),
            adapter_tests._exec(5, 5, 0b0100, opcode=2),
        ]
    )
    vertex_words = flow + [word for item in instructions for word in item]
    # Records by usage: the r1 export, the setter, the r2 export, the index
    # export. The registers
    # differ from every pixel input the test declares, so the guest retargets.
    vertex = adapter_tests._container(
        vertex_words,
        False,
        interpolators=[0x00000101, 0x00010202, 0x00020303, 0x00030404],
        elements=[1, 2, 3, 6],
        lists=[[7 | 0x1000], [5 | 0x1000], [8 | 0x1000], [9 | 0x1000]],
    )
    # The color is the larger of interpolators 0 and 1 (MAX of r0 and r1), so
    # two linked exports can both reach it.
    pixel_move = [0xC80F8000, 0x00000000, (3 << 30) | (2 << 24) | (0 << 16) | (1 << 8)]
    pixel_words = adapter_tests._vertex_words(
        pixel_move, flow=adapter_tests._exec(1, 1, 0, opcode=2)
    )
    pixel = adapter_tests._container(
        pixel_words, True, interpolators=[0x000, 0x101], outputs=1
    )
    return vertex_words, vertex, pixel, pixel_words


def toml_words(values):
    return "[" + ", ".join(str(v) for v in values) + "]"


def requirements_toml(metadata):
    """The stage's [requirements] table as the pack carries it, from the
    translator's own metadata."""
    assert metadata["textures"] == []
    assert metadata["register_lod"]["zero_descriptor_bias_slots"] == []
    lines = [
        "[requirements]",
        "uses_loops = false",
        "textures = []",
        "zero_descriptor_bias_slots = []",
    ]
    if metadata["stage"] == "vs":
        sites = ", ".join(
            "{ slot = %d, destination_register = %d, mini_fetch = %s, predicated = %s, predicate_condition = %s }"
            % (
                s["slot"],
                s["destination_register"],
                str(s["mini_fetch"]).lower(),
                str(s["predicated"]).lower(),
                str(bool(s["predicate_condition"])).lower(),
            )
            for s in metadata["fetch_sites"]
        )
        exports = ", ".join(
            "{ slot = %d, original_destination = %d }"
            % (s["slot"], s["original_destination"])
            for s in metadata["export_sites"]
        )
        lines += [
            "vertex_texture_fetch = false",
            "fetch_destination_registers = "
            + toml_words(metadata["fetch_destination_registers"]),
            "fetch_sites = [" + sites + "]",
            "export_sites = [" + exports + "]",
        ]
    else:
        outputs = metadata["outputs"]
        lines += [
            "inputs = " + toml_words(metadata["inputs"]),
            "color_targets = " + toml_words(outputs["color_targets"]),
            "depth = " + str(outputs["depth"]).lower(),
            "alpha_test_applicable = " + str(outputs["alpha_test_applicable"]).lower(),
            "supported_alpha_functions = "
            + toml_words(outputs["supported_alpha_functions"]),
        ]
    return "\\n".join(lines) + "\\n"


def reconstruction_toml(metadata):
    lists = ", ".join(toml_words(entries) for entries in metadata["linkage_lists"])
    return (
        "\\n".join(
            [
                "[reconstruction]",
                "header = " + toml_words(metadata["stage_header"]),
                "field_words = []",
                "fetch_records = "
                + toml_words([e["word"] for e in metadata["vertex_elements"]]),
                "interpolators = "
                + toml_words([i["word"] for i in metadata["interpolators"]]),
                "linkage_lists = [" + lists + "]",
                "[reconstruction.definitions]",
                "present = false",
                "header = [0, 0, 0, 0]",
                "trailing_words = []",
                "floats = []",
                "int4 = []",
            ]
        )
        + "\\n"
    )


def array(name, values, kind, width):
    lines = [f"inline constexpr {kind} {name}[] = {{"]
    for start in range(0, len(values), 12):
        chunk = values[start : start + 12]
        lines.append("    " + ", ".join(f"0x{v:0{width}X}" for v in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def string_constant(name, text):
    return f'inline constexpr const char {name}[] = "{text}";'


def generate(adapter, dxc, output):
    vertex_words, vertex, pixel, pixel_words = build()
    tools = tool_files(adapter, dxc)
    with tempfile.TemporaryDirectory(prefix="corpus-controls-") as name:
        work = Path(name)
        (work / "vs.bin").write_bytes(vertex)
        (work / "ps.bin").write_bytes(pixel)
        header = adapter_tests.COMMON_HEADER
        recipe = {
            "schema_version": 2,
            "output": str(work / "out"),
            "tools": {k: {"file": str(v), "sha256": sha(v)} for k, v in tools.items()},
            "shared_header": {"file": str(header), "sha256": sha(header)},
            "containers": [
                {
                    "stage": stage,
                    "hash": digest,
                    "container": {
                        "file": str(work / f"{stage}.bin"),
                        "sha256": sha(work / f"{stage}.bin"),
                    },
                }
                for stage, digest in (("vs", VERTEX_HASH), ("ps", PIXEL_HASH))
            ],
        }
        (work / "recipe.json").write_text(json.dumps(recipe), encoding="ascii")
        subprocess.run(
            [
                sys.executable,
                "-I",
                str(ROOT / "scripts" / "build-native-shaders.py"),
                str(work / "recipe.json"),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        out = work / "out"
        vs_meta = json.loads((out / f"vs_{VERTEX_HASH}.metadata.json").read_text())
        ps_meta = json.loads((out / f"ps_{PIXEL_HASH}.metadata.json").read_text())
        assert [s["slot"] for s in vs_meta["fetch_sites"]] == FETCH_SLOTS
        assert sorted(s["slot"] for s in vs_meta["export_sites"]) == EXPORT_SLOTS
        assert vs_meta["fetch_destination_registers"] == [1, 2, 3, 4]
        assert ps_meta["inputs"] == [0, 1]
        vertex_dxil = (out / f"vs_{VERTEX_HASH}.dxil").read_bytes()
        pixel_dxil = (out / f"ps_{PIXEL_HASH}.dxil").read_bytes()

    lines = [
        "#pragma once",
        "",
        "// Generated by native_corpus_controls_gen.py from synthetic guest words;",
        "// no retail bytes. Regenerate with that script, not by hand, and check the",
        "// recorded tool hashes with its --check mode.",
    ]
    for key, path in tools.items():
        lines.append(f"// {key} sha256 {sha(path)}")
    lines += [
        f"// vertex dxil sha256 {hashlib.sha256(vertex_dxil).hexdigest()}",
        f"// pixel dxil sha256 {hashlib.sha256(pixel_dxil).hexdigest()}",
        "",
        "#include <cstdint>",
        "",
        "namespace corpus_controls",
        "{",
        "",
        "// clang-format off",
        "// The vertex stage's original guest words. Slot 0 is control flow. The first",
        "// clause holds fetches at slots 1..3 (writing r4, r1 and r2, slot 3 a mini",
        "// fetch) and the position export of r4 at slot 4. The second holds the p0",
        "// setter export at slot 5, the fetch of r3 at slot 6 predicated on p0 set,",
        "// moves of r1 and r2 exported to interpolators 5 and 6 at slots 7 and 8, and",
        "// r0.x times c0.w exported to interpolator 8 at slot 9.",
        array("kVertexWords", vertex_words, "std::uint32_t", 8),
        "",
        "// The pixel stage exports the larger of interpolators 0 and 1 as color 0.",
        array("kPixelWords", pixel_words, "std::uint32_t", 8),
        "",
        "// The stage tables of the pack, from the translator's own metadata.",
        string_constant("kVertexRequirements", requirements_toml(vs_meta)),
        string_constant("kVertexReconstruction", reconstruction_toml(vs_meta)),
        string_constant("kPixelRequirements", requirements_toml(ps_meta)),
        "",
        array("kVertexDxil", list(vertex_dxil), "std::uint8_t", 2),
        "",
        array("kPixelDxil", list(pixel_dxil), "std::uint8_t", 2),
        "",
        string_constant("kVertexDxilSha256", hashlib.sha256(vertex_dxil).hexdigest()),
        string_constant("kPixelDxilSha256", hashlib.sha256(pixel_dxil).hexdigest()),
        "// clang-format on",
        "",
        "} // namespace corpus_controls",
        "",
    ]
    output.write_text("\n".join(lines), encoding="ascii", newline="\n")


def array_bytes(initializer):
    """The bytes of a C array initializer of integer literals (hexadecimal,
    octal or decimal). Anything else in it is an error rather than skipped."""
    values = []
    for token in initializer.split(","):
        token = token.strip()
        if not token:
            continue
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", token):
            value = int(token, 16)
        elif re.fullmatch(r"0[0-7]*", token):
            value = int(token, 8)
        elif re.fullmatch(r"[1-9][0-9]*", token):
            value = int(token, 10)
        else:
            raise ValueError(f"unsupported array element {token!r}")
        if value > 255:
            raise ValueError(f"array element {token} is not a byte")
        values.append(value)
    return bytes(values)


def check(adapter, dxc, header):
    """Compares the tool hashes the header records with the files in use, and
    the recorded DXIL hashes with the DXIL arrays the header embeds."""
    text = header.read_text(encoding="ascii")
    failures = []
    for key, path in tool_files(adapter, dxc).items():
        match = re.search(rf"^// {key} sha256 ([0-9a-f]{{64}})$", text, re.MULTILINE)
        if not match:
            failures.append(f"{key}: no recorded hash")
        elif match.group(1) != sha(path):
            failures.append(f"{key}: recorded {match.group(1)}, found {sha(path)}")
    for key in ("vertex", "pixel"):
        name = key.capitalize()
        comment = re.search(
            rf"^// {key} dxil sha256 ([0-9a-f]{{64}})$", text, re.MULTILINE
        )
        constant = re.search(rf'k{name}DxilSha256\[\] = "([0-9a-f]{{64}})"', text)
        array_text = re.search(rf"k{name}Dxil\[\] = \{{(.*?)\}};", text, re.DOTALL)
        if not comment or not constant or not array_text:
            failures.append(f"{key} dxil: a recorded hash or the array is missing")
            continue
        try:
            embedded = hashlib.sha256(array_bytes(array_text.group(1))).hexdigest()
        except ValueError as failure:
            failures.append(f"{key} dxil: {failure}")
            continue
        if not comment.group(1) == constant.group(1) == embedded:
            failures.append(
                f"{key} dxil: comment {comment.group(1)}, "
                f"constant {constant.group(1)}, embedded array {embedded}"
            )
    if failures:
        sys.exit("\n".join(failures))
    print("recorded tool hashes and embedded DXIL match")


def main():
    arguments = sys.argv[1:]
    if arguments and arguments[0] == "--check":
        adapter, dxc, header = (Path(argument) for argument in arguments[1:4])
        check(adapter, dxc, header)
        return
    adapter, dxc, output = (Path(argument) for argument in arguments[0:3])
    generate(adapter, dxc, output)


main()
