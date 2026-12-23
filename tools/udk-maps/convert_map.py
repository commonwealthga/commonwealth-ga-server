#!/usr/bin/env python3
"""Turn a saved UDK map (.udk) into a placement list for the -mapplace importer.

  convert_map.py <map.udk> <out.txt> --game <client dir> [--offset X Y Z]

Reads placed StaticMeshActors that use Global Agenda meshes and the PlayerStart.
Everything else (UDK's own meshes, brushes, lights, fog) is reported and skipped;
one sun and one sky light are always written. The default offset lifts the layout
clear of the GreenScreenBox base map.
"""
import argparse
import struct
import sys

from gapkg import Package, index_packages


def tagged_props(p, ref):
    """Tagged properties of a version 845 export; None if it has none."""
    size, off = p.exports[ref - 1][3:5]
    d, end, names = p.data, off + size, p.names

    def name_at(q):
        i = struct.unpack_from("<i", d, q)[0]
        if not 0 <= i < len(names):
            raise ValueError
        return names[i]

    for start in range(4, 64, 2):  # component and state-frame headers vary in length
        q, out = off + start, {}
        try:
            while True:
                n = name_at(q)
                if n == "None":
                    break
                kind = name_at(q + 8)
                length = struct.unpack_from("<i", d, q + 16)[0]
                if not kind.endswith("Property") or length < 0 or q + length > end:
                    raise ValueError
                q += 24
                struct_name = ""
                if kind in ("StructProperty", "ByteProperty"):
                    struct_name = name_at(q)
                    q += 8
                if kind == "BoolProperty":
                    out[n] = d[q]
                    q += 1
                    continue
                v = d[q:q + length]
                q += length
                if kind in ("ObjectProperty", "ComponentProperty"):
                    v = struct.unpack("<i", v)[0]
                elif kind == "FloatProperty":
                    v = struct.unpack("<f", v)[0]
                elif struct_name == "Vector":
                    v = struct.unpack("<3f", v)
                elif struct_name == "Rotator":
                    v = struct.unpack("<3i", v)
                out[n] = v
            if out:
                return out
        except (ValueError, struct.error):
            continue
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("map")
    ap.add_argument("out")
    ap.add_argument("--game", required=True)
    ap.add_argument("--offset", nargs=3, type=float, default=(0, 0, 4096), metavar=("X", "Y", "Z"))
    args = ap.parse_args()

    p = Package(args.map)
    game = index_packages(args.game)
    meshes, start, skipped = [], None, []
    for ref in range(1, len(p.exports) + 1):
        cls, name = p.class_of(ref), p.exports[ref - 1][2]
        if cls == "PlayerStart" and start is None:
            a = tagged_props(p, ref) or {}
            start = (a.get("Location", (0, 0, 0)), a.get("Rotation", (0, 0, 0)))
        elif cls == "StaticMeshActor":
            a = tagged_props(p, ref) or {}
            comp = a.get("StaticMeshComponent", 0)
            c = (tagged_props(p, comp) if comp > 0 else None) or {}
            mesh = p.path_of(c.get("StaticMesh", 0))
            root = mesh.split(".")[0].lower()
            if root not in game:
                skipped.append(f"{name} (mesh {mesh} is not in the game)")
                continue
            for prop, where in (("PrePivot", a), ("Materials", c)):
                if prop in where:
                    print(f"warning: {name}: {prop} is not supported yet and was ignored")
            s = a.get("DrawScale", 1.0)
            scale = tuple(s * k for k in a.get("DrawScale3D", (1, 1, 1)))
            # The .path_of of a mesh import is Package[.Group].Name, as the game names it.
            meshes.append((mesh, a.get("Location", (0, 0, 0)), a.get("Rotation", (0, 0, 0)), scale))
        elif p.path_of(p.exports[ref - 1][1]).endswith("PersistentLevel") and cls not in (
                "WorldInfo", "Model", "Brush", "Polys"):
            skipped.append(f"{name} ({cls})")

    if not meshes:
        sys.exit("no Global Agenda meshes in this map")

    boxes = {}
    for mesh in {m[0] for m in meshes}:
        root, _, rest = mesh.partition(".")
        g = Package(game[root.lower()])
        for i in range(1, len(g.exports) + 1):
            if g.class_of(i) == "StaticMesh" and g.path_of(i).lower() == rest.lower():
                boxes[mesh] = mesh_bounds(g, i)
        if mesh not in boxes:
            sys.exit(f"{mesh} does not exist in the game's package")

    def over(pt, m):
        """Is pt above the footprint of an unrotated mesh?"""
        lo, hi = ([m[1][k] + b[k] * m[3][k] for k in range(3)] for b in boxes[m[0]])
        return lo[0] <= pt[0] <= hi[0] and lo[1] <= pt[1] <= hi[1] and pt[2] >= lo[2]

    flat = [m for m in meshes if m[2] == (0, 0, 0)]
    if start is None or not any(over(start[0], m) for m in flat):
        if not flat:
            sys.exit("no PlayerStart above an unrotated mesh")
        def area(m):
            lo, hi = boxes[m[0]]
            return (hi[0] - lo[0]) * (hi[1] - lo[1]) * m[3][0] * m[3][1]
        big = max(flat, key=lambda m: (area(m), -abs(m[1][0]) - abs(m[1][1])))
        lo, hi = boxes[big[0]]
        pt = [big[1][k] + (lo[k] + hi[k]) / 2 * big[3][k] for k in range(2)]
        pt.append(big[1][2] + hi[2] * big[3][2] + 96)
        old = start[0] if start else None
        start = (tuple(pt), start[1] if start else (0, 0, 0))
        print(f"warning: PlayerStart {old} is not above any floor; moved to {start[0]}")

    def fmt(v, move=False):
        return " ".join(f"{x + (args.offset[k] if move else 0):.4f}" for k, x in enumerate(v))

    ints = lambda v: " ".join(str(x) for x in v)
    with open(args.out, "w") as f:
        f.write(f"start {fmt(start[0], True)} {ints(start[1])}\n")
        f.write(f"sun {fmt((0, 0, 1000), True)} -10000 6000 0 1.0\n")
        f.write(f"sky {fmt((0, 0, 1000), True)} 0 0 0 0.4\n")
        for mesh, loc, rot, scale in meshes:
            f.write(f"mesh {mesh} {fmt(loc, True)} {ints(rot)} {fmt(scale)}\n")
    for s in skipped:
        print("skipped:", s)
    print(f"{len(meshes)} meshes -> {args.out}")


def mesh_bounds(p, ref):
    """(min, max) corners of a version 584 StaticMesh."""
    d, q = p.data, p.exports[ref - 1][4] + 4
    while True:
        n = p.names[struct.unpack_from("<i", d, q)[0]]
        q += 8
        if n == "None":
            break
        kind, _, length, _ = struct.unpack_from("<4i", d, q)
        kind = p.names[kind]
        q += 16 + (8 if kind == "StructProperty" else 0) + (4 if kind == "BoolProperty" else length)
    b = struct.unpack_from("<6f", d, q)
    return [b[k] - b[k + 3] for k in range(3)], [b[k] + b[k + 3] for k in range(3)]


if __name__ == "__main__":
    main()
