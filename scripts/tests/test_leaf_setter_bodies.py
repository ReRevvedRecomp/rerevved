"""The leaf D3D setters marked in the hook inventory stay leaves.

A leaf setter is left unhooked by default, so callers reach its guest body
directly and no stop check can be reached through it. That holds only while the
body, and every function it calls, makes no call other than a register
save/restore stub and no indirect call, no hook of any form touches those
functions, and no observer list names a leaf setter.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

from generated_scan import chunk_lines, chunk_paths

ROOT = Path(__file__).resolve().parents[2]
API_TABLE = ROOT / "src/gpu/guest_d3d/guest_api_entries.inc"
ROUTE_TABLE = ROOT / "src/gpu/guest_d3d/route_entries.inc"

LEAF_KINDS = ("CensusLeaf", "RouteLeaf")
STUB = re.compile(r"__(?:save|rest)(?:gpr|fpr|vmx)\w*$")
CALL = re.compile(r"(?<![\w.])([A-Za-z_]\w*)\(")
# Memory and arithmetic helpers of the generated code; any other name is a call.
PLAIN = re.compile(
    r"(?:REX_\w+|simde_\w+|__builtin_\w+|isnan|double|float|u?int\d+_t)$"
)
INDIRECT = re.compile(r"ctx\.ctr\b|REX_CALL_INDIRECT")
DEFINE = re.compile(r"DEFINE_REX_FUNC\(sub_([0-9A-F]{8})\)")
# Every form that overrides a guest function in the title sources.
OVERRIDE = re.compile(
    r"\b(?:REX_HOOK|REX_HOOK_RAW|REX_STUB|REX_STUB_LOG|REX_STUB_RETURN|REX_EXPORT)"
    r"\(\s*sub_([0-9A-F]{8})\b"
    r'|extern "C" REX_FUNC\(sub_([0-9A-F]{8})\)'
)
MIDASM_ADDRESS = re.compile(r"^address\s*=\s*(0x[0-9A-Fa-f]+)", re.M)
ADDRESS_LITERAL = re.compile(r"0[xX]([0-9A-Fa-f]{8})\b")
# Observer address lists that may name a leaf setter: the owned-state writer table, which only
# feeds the default-off owned-state compare (a leaf refresh is simply absent when unhooked).
OBSERVER_ALLOWED = {
    ("src/gpu/guest_d3d/owned_state_hooks.h", "82692E60"),
    ("src/gpu/guest_d3d/owned_state_hooks.h", "826946D8"),
}


def bodies_of(wanted: set[str]) -> dict[str, str]:
    found: dict[str, list[str]] = {}
    for lines in chunk_lines(chunk_paths()):
        current = None
        for line in lines:
            match = DEFINE.match(line)
            if match:
                current = match.group(1) if match.group(1) in wanted else None
                if current:
                    found[current] = []
            elif line.startswith("}"):
                current = None
            elif current:
                found[current].append(line)
    return {address: "".join(text) for address, text in found.items()}


def api_rows() -> list[tuple[str, str, str]]:
    return re.findall(
        r'^GUEST_API_ENTRY\(([0-9A-F]{8}), (\w+), "\w+", (\w+)\)$',
        API_TABLE.read_text(encoding="utf-8"),
        re.M,
    )


def route_rows() -> dict[str, str]:
    return dict(
        re.findall(
            r'^ROUTE_ENTRY\(([0-9A-F]{8}), "[^"]*", (\w+)\)$',
            ROUTE_TABLE.read_text(encoding="utf-8"),
            re.M,
        )
    )


def hooked_addresses() -> set[str]:
    """Functions overridden outside the inventory macros: REX_HOOK*/REX_STUB*/REX_FUNC
    overrides in src, and the mid-asm hook addresses of config (one at a function entry
    changes that function; one inside a body shows up as a call in the body scan)."""
    found: set[str] = set()
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in (".cpp", ".h"):
            for groups in OVERRIDE.findall(path.read_text(encoding="utf-8")):
                found.update(group for group in groups if group)
    for path in (ROOT / "config").glob("*.toml"):
        found.update(
            f"{int(address, 16):08X}"
            for address in MIDASM_ADDRESS.findall(path.read_text(encoding="utf-8"))
        )
    return found


def table_hooks() -> set[str]:
    """Rows of the two inventories that build a hook in every configuration."""
    found = {a for a, _, hook in api_rows() if hook not in LEAF_KINDS}
    return found | {a for a, mode in route_rows().items() if mode != "Leaf"}


class LeafSetterBodies(unittest.TestCase):
    def test_inventory_marks_agree(self) -> None:
        api = api_rows()
        route = route_rows()
        leaf_roles = {
            "SetSamplerState",
            "SetRenderState",
            "SetShaderConstants",
            "SetVertexDeclaration",
        }
        for address, role, hook in api:
            with self.subTest(address=address):
                if hook in LEAF_KINDS:
                    self.assertIn(role, leaf_roles)
                    self.assertEqual(route.get(address) == "Leaf", hook == "RouteLeaf")
                else:
                    self.assertNotEqual(route.get(address), "Leaf")
        marked = {address for address, _, hook in api if hook == "RouteLeaf"}
        self.assertEqual(marked, {a for a, mode in route.items() if mode == "Leaf"})

    def test_no_observer_list_names_a_leaf(self) -> None:
        leaves = {a for a, _, hook in api_rows() if hook in LEAF_KINDS}
        self.assertTrue(leaves)
        skipped = {
            API_TABLE,
            ROUTE_TABLE,
            ROOT / "src/gpu/guest_d3d/leaf_setter_hooks.h",
        }
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in (".cpp", ".h", ".inc") or path in skipped:
                continue
            relative = path.relative_to(ROOT).as_posix()
            text = path.read_text(encoding="utf-8")
            for number, line in enumerate(text.splitlines(), 1):
                for match in ADDRESS_LITERAL.findall(line.split("//", 1)[0]):
                    address = match.upper()
                    if address in leaves:
                        with self.subTest(file=relative, address=address):
                            self.assertIn(
                                (relative, address),
                                OBSERVER_ALLOWED,
                                f"{relative}:{number} names leaf setter {address}",
                            )

    def test_leaf_bodies_reach_nothing_but_register_stubs(self) -> None:
        if not chunk_paths():
            self.skipTest("generated sources are not available")
        leaves = {a for a, _, hook in api_rows() if hook in LEAF_KINDS}
        explicit = hooked_addresses()
        hooked = explicit | table_hooks()
        self.assertTrue(leaves)
        self.assertFalse(
            leaves & explicit, "a leaf setter has a hook outside the inventory"
        )
        pending, seen = set(leaves), set()
        while pending:
            bodies = bodies_of(pending)
            self.assertEqual(set(bodies), pending, "missing generated bodies")
            seen |= pending
            pending = set()
            for address, text in bodies.items():
                with self.subTest(address=address):
                    self.assertIsNone(INDIRECT.search(text))
                    for callee in set(CALL.findall(text)):
                        if STUB.match(callee) or PLAIN.match(callee):
                            continue
                        self.assertRegex(callee, r"^sub_[0-9A-F]{8}$")
                        target = callee.removeprefix("sub_")
                        self.assertNotIn(
                            target, hooked, f"{address} reaches hooked {target}"
                        )
                        if target not in seen:
                            pending.add(target)
        # A hook at the entry of a function a leaf reaches would also change it.
        self.assertFalse(
            (seen - leaves) & hooked, "a callee of a leaf setter is hooked"
        )
        # The closure stays small: the leaves plus the vertex declaration helper.
        self.assertLessEqual(len(seen - leaves), 4)


if __name__ == "__main__":
    unittest.main()
