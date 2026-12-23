"""Read-only parser for Global Agenda (version 584 / licensee 2) UE3 packages."""
import os
import struct

TAG = 0x9E2A83C1


class Package:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            d = self.data = f.read()
        tag, self.version, self.licensee = struct.unpack_from("<IHH", d, 0)
        if tag != TAG:
            raise ValueError(f"{path}: not an uncompressed UE3 package")
        self.flags_offset = summary_flags_offset(d)
        (self.flags, nc, no, ec, eo, ic, io, _dep) = struct.unpack_from("<I7i", d, self.flags_offset)

        self.names = []
        q = no
        for _ in range(nc):
            n = struct.unpack_from("<i", d, q)[0]
            q += 4
            if n < 0:
                self.names.append(d[q:q - 2 * n - 2].decode("utf-16le"))
                q += -2 * n
            else:
                self.names.append(d[q:q + n - 1].decode("latin1"))
                q += n
            q += 8  # name flags

        self.imports = []  # (class name, outer index, object name)
        q = io
        for _ in range(ic):
            a = struct.unpack_from("<7i", d, q)
            q += 28
            self.imports.append((self.fname(a[2], a[3]), a[4], self.fname(a[5], a[6])))

        self.exports = []  # (class index, outer index, name, size, offset)
        self.archetypes = []  # object each export takes unsaved values from
        q = eo
        for _ in range(ec):
            cls, _sup, outer, a, b, arch, _f1, _f2, size, off = struct.unpack_from("<10i", d, q)
            q += 44
            gen = struct.unpack_from("<i", d, q)[0]
            q += 4 + 4 * gen + 20
            self.exports.append((cls, outer, self.fname(a, b), size, off))
            self.archetypes.append(arch)

    def fname(self, index, number):
        return self.names[index] + (f"_{number - 1}" if number else "")

    def path_of(self, ref):
        """Object path relative to the package (exports) or full path (imports)."""
        if ref == 0:
            return "None"
        outer, name = (self.exports[ref - 1][1:3] if ref > 0 else self.imports[-ref - 1][1:3])
        return f"{self.path_of(outer)}.{name}" if outer else name

    def class_of(self, ref):
        if ref < 0:
            return self.imports[-ref - 1][0]
        cls = self.exports[ref - 1][0]
        return self.path_of(cls).split(".")[-1] if cls else "Class"

    def valid_ref(self, ref):
        return -len(self.imports) <= ref < 0 or 0 < ref <= len(self.exports)

    def tagged_refs(self, export):
        """Every object reference held in tagged properties, nested structs and arrays included."""
        _cls, _outer, _name, size, off = export
        blob = self.data[off:off + size]
        out = set()
        for kind in ("ObjectProperty", "ComponentProperty", "ArrayProperty"):
            if kind not in self.names:
                continue
            pat = struct.pack("<2i", self.names.index(kind), 0)
            q = blob.find(pat)
            while q >= 0:
                if q + 16 <= len(blob):
                    n = struct.unpack_from("<i", blob, q + 8)[0]
                    v = q + 16
                    if kind != "ArrayProperty":
                        if n == 4 and v + 4 <= len(blob):
                            out.add(struct.unpack_from("<i", blob, v)[0])
                    elif 8 <= n <= len(blob) - v:
                        count = struct.unpack_from("<i", blob, v)[0]
                        if n == 4 + 4 * count:
                            out.update(struct.unpack_from(f"<{count}i", blob, v + 4))
                q = blob.find(pat, q + 1)
        return {r for r in out if self.valid_ref(r)}

    def static_mesh_materials(self, export):
        """Material references of a StaticMesh's first LOD."""
        _cls, _outer, _name, size, off = export
        d, end = self.data, off + size
        q = off + 4
        while True:  # tagged properties
            name = self.names[struct.unpack_from("<i", d, q)[0]]
            q += 8
            if name == "None":
                break
            kind, _, n, _idx = struct.unpack_from("<4i", d, q)
            kind = self.names[kind]
            q += 16 + (8 if kind == "StructProperty" else 0) + (4 if kind == "BoolProperty" else n)
        q += 28 + 4  # Bounds, BodySetup
        for _ in range(2):  # kDOP nodes, triangles
            esize, count = struct.unpack_from("<2i", d, q)
            q += 8 + esize * count
        version = struct.unpack_from("<i", d, q)[0]
        q += 4
        if version >= 17:  # legacy content tags
            q += 4 + 8 * struct.unpack_from("<i", d, q)[0]
        q += 4  # LOD count
        flags, _count, raw_size, _raw_off = struct.unpack_from("<4i", d, q)
        q += 16 + (raw_size if not flags & 1 and raw_size > 0 else 0)
        elements = struct.unpack_from("<i", d, q)[0]
        q += 4
        if not 0 < elements < 64:
            raise ValueError("unexpected static mesh layout")
        out = set()
        for _ in range(elements):
            out.add(struct.unpack_from("<i", d, q)[0])
            q += 36
            q += 4 + 8 * struct.unpack_from("<i", d, q)[0]  # fragments
        if q > end:
            raise ValueError("static mesh overran its export")
        return {r for r in out if self.valid_ref(r)}


def summary_flags_offset(data):
    n = struct.unpack_from("<i", data, 12)[0]  # folder name length
    return 16 + (n if n > 0 else -2 * n)


def index_packages(root, extensions=(".upk",)):
    """lower-case package name -> file path"""
    out = {}
    for folder, _, files in os.walk(root):
        for f in files:
            stem, ext = os.path.splitext(f)
            if ext.lower() in extensions:
                out[stem.lower()] = os.path.join(folder, f)
    return out


def read_tagged(p, ref):
    """(properties, end offset) of an export; ({}, None) when it has none that parse.

    Object references are returned as ints, vectors and rotators as tuples,
    names as strings; other values as raw bytes. Handles versions 584 and 845.
    """
    size, off = p.exports[ref - 1][3:5]
    d, end, names, new = p.data, off + size, p.names, p.version >= 700

    def name_at(q):
        i, number = struct.unpack_from("<2i", d, q)
        if not 0 <= i < len(names) or number < 0:
            raise ValueError
        return names[i] + (f"_{number - 1}" if number else "")

    for start in range(4, 64, 2):  # component and state-frame headers vary in length
        q, out = off + start, {}
        try:
            while True:
                n = name_at(q)
                if n == "None":
                    q += 8
                    break
                kind = name_at(q + 8)
                length, index = struct.unpack_from("<2i", d, q + 16)
                if not kind.endswith("Property") or length < 0 or q + 24 + length > end:
                    raise ValueError
                q += 24
                struct_name = ""
                if kind == "StructProperty" or (new and kind == "ByteProperty"):
                    struct_name = name_at(q)
                    q += 8
                if kind == "BoolProperty":
                    out[n] = d[q] if new else struct.unpack_from("<i", d, q)[0]
                    q += 1 if new else 4
                    continue
                v = d[q:q + length]
                if kind in ("ObjectProperty", "ComponentProperty"):
                    v = struct.unpack("<i", v)[0]
                elif kind == "NameProperty":
                    v = name_at(q)
                elif kind == "FloatProperty":
                    v = struct.unpack("<f", v)[0]
                elif struct_name == "Vector":
                    v = struct.unpack("<3f", v)
                elif struct_name == "Rotator":
                    v = struct.unpack("<3i", v)
                q += length
                out[n if not index else f"{n}[{index}]"] = v
            if out:
                return out, q
        except (ValueError, struct.error):
            continue
    # A component that inherits everything from its archetype has an empty list.
    if p.class_of(ref).endswith("Component") and size >= 16:
        try:
            if name_at(off + 8) == "None":
                return {}, off + 16
        except ValueError:
            pass
    return {}, None


def tagged_end(p, ref):
    return read_tagged(p, ref)[1]


class Inherited:
    """Reads properties the way the engine does: a value missing from a placed
    object comes from its archetype, which for prefab parts is in a game package."""

    def __init__(self, game):
        self.game, self.packages = game, {}

    def _package(self, name):
        if name not in self.packages:
            p = Package(self.game[name]) if name in self.game else None
            paths = {p.path_of(i + 1).lower(): i + 1 for i in range(len(p.exports))} if p else {}
            self.packages[name] = (p, paths)
        return self.packages[name]

    def get(self, p, ref, name):
        """(value, package it was read from), or (None, None)"""
        for _ in range(16):
            value = read_tagged(p, ref)[0].get(name)
            if value is not None:
                return value, p
            ref = p.archetypes[ref - 1]
            if ref < 0:
                root, _, rest = p.path_of(ref).lower().partition(".")
                p, paths = self._package(root)
                ref = paths.get(rest, 0)
            if ref <= 0:
                break
        return None, None
