"""Files and change lists from strangers. Run: python3 -m unittest discover -s tests"""
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import check_changes
from gapkg import BadPackage, Package

NAMES = ["Core", "Package", "Engine", "StaticMeshActor", "Class", "World", "PersistentLevel", "Rock", "InterpTrackMove"]
IMPORTS = [(0, 1, 0, 2), (0, 4, -1, 3), (0, 4, -1, 5), (0, 4, -1, 8)]  # class package, class, outer, name
EXPORTS = [(-3, 0, 6), (-2, 1, 7), (-4, 1, 8)]  # class, outer, name


def package(version=845, names=NAMES, imports=IMPORTS, exports=EXPORTS, size=4, offset=None, counts=None):
    body = 16 + 5 + 4 + 28 + 64
    table = b"".join(struct.pack("<i", len(n) + 1) + n.encode("latin1") + b"\0" + bytes(8) for n in names)
    imp = b"".join(struct.pack("<7i", a, 0, b, 0, o, n, 0) for a, b, o, n in imports)
    at_i = body + len(table)
    at_e = at_i + len(imp)
    data = at_e + 68 * len(exports)
    exp = b"".join(struct.pack("<10i", c, 0, o, n, 0, 0, 0, 0, size, data if offset is None else offset)
                   + bytes(28) for c, o, n in exports)
    c = counts or (len(names), body, len(exports), at_e, len(imports), at_i)
    head = struct.pack("<IHHii", 0x9E2A83C1, version, 0, 0, 5) + b"None\0" + struct.pack("<I6ii", 0, *c, 0)
    return head.ljust(body, b"\0") + table + imp + exp + bytes(64)


def load(data, strict=True):
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(data)
    try:
        return Package(f.name, strict)
    finally:
        os.unlink(f.name)


class Reader(unittest.TestCase):
    def test_good_file(self):
        self.assertEqual(load(package()).path_of(2), "PersistentLevel.Rock")

    def test_refused(self):
        n = len(NAMES)
        cases = {
            "empty": b"", "text": b"hello" * 50, "game version": package(version=584),
            "loop": package(exports=[(-3, 2, 6), (-2, 1, 7)]), "own parent": package(exports=[(-3, 1, 6)]),
            "import loop": package(imports=[(0, 1, -2, 2), (0, 4, -1, 3), (0, 4, -1, 5), (0, 4, -1, 8)]),
            "too deep": package(exports=[(-3, i, 6) for i in range(40)]),
            "name index": package(exports=[(-3, 0, 99)]), "negative name": package(exports=[(-3, 0, -1)]),
            "missing outer": package(exports=[(-3, 50, 6)]),
            "object too big": package(size=10 ** 6), "negative size": package(size=-4), "offset": package(offset=-8),
            "huge counts": package(counts=(2 ** 31 - 1, 117, 3, 117, 4, 117)),
            "negative counts": package(counts=(-1, 117, 3, 117, 4, 117)),
            "negative offset": package(counts=(n, -100, 3, 117, 4, 117)),
        }
        cases.update({f"cut at {i}": package()[:i] for i in range(0, 400, 7)})
        for name, data in cases.items():
            with self.subTest(name), self.assertRaises(BadPackage):
                load(data)


class Checker(unittest.TestCase):
    def problems(self, *lines):
        return check_changes.problems(list(lines), load(package()), {}, "MyMap")

    def test_accepted(self):
        self.assertEqual(self.problems(
            "move Rock 1.0000 -2.0000 3.0000 0 -16384 0", "scale Rock 1.0000 -1.0000 2.5000", "delete Rock"), [])

    def test_refused(self):
        for line in (
                "", "#", "exec Rock", "delete Rock\nfrom Other", "delete Rock\n", "delete Rock extra", "delete Nobody",
                "delete ..\\Rock", " delete Rock", "DELETE Rock",
                "move Rock nan 0.0000 0.0000 0 0 0", "move Rock inf 0.0000 0.0000 0 0 0",
                "move Rock 9999999.0000 0.0000 0.0000 0 0 0", "move Rock 1.0000 0.0000 0.0000 9999999999 0 0",
                "scale Rock 0.0000 1.0000 1.0000", "scale Rock 5000.0000 1.0000 1.0000",
                "mesh MyMap.PersistentLevel.Rock 0.0000 0.0000 0.0000 0 0 0 1.0000 1.0000 1.0000",
                "mesh Missing.Mesh 0.0000 0.0000 0.0000 0 0 0 1.0000 1.0000 1.0000",
                "mat 0 Missing.Material", "frame world", "key 0.0000 0.0000 0.0000 0.0000 0.0000 0.0000 0.0000",
                "route Nothing.Here", "from push_Ravine_P", "script A B", "replace Rock B",
                "take A B 0.0000 0.0000 0.0000 0 0 0", "start 0 0 0 0 0 0", "sun 0 0 0 0 0 0 1"):
            with self.subTest(line):
                self.assertTrue(self.problems(line))

    def test_too_many(self):
        self.assertTrue(self.problems(*["delete Rock"] * 5001))


if __name__ == "__main__":
    unittest.main()
