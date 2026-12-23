#!/usr/bin/env python3
"""Make an editing copy of a game map that UDK can open.

  open_map.py <mapsave_X.ut3> <out.udk>

The input must be a map re-saved by the -mapsavetest hook: shipped maps hold
cooked data that UDK cannot read. Actors keep their names, which is how
map_changes.py later finds what was edited. In the copy:
  - baked lighting and decal geometry are dropped (UDK cannot parse the game's);
  - TgGame actors become stock UDK actors at the same place (see stand_ins.json),
    and so do the default objects their parts are based on.
"""
import argparse
import json
import os
import struct
import sys

from gapkg import Package, tagged_end

# UDK class -> game classes shown as it (from the game's UnrealScript class tree).
STAND_INS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "stand_ins.json")


def load_stand_ins():
    with open(STAND_INS) as f:
        return {cls: udk for udk, classes in json.load(f).items() for cls in classes}


def convert(src, dst):
    p = Package(src)
    if p.flags & 0x8:
        raise ValueError("this map is still cooked; re-save it with -mapsavetest first")
    d = bytearray(p.data)
    struct.pack_into("<H", d, 6, 0)  # licensee version
    at = p.flags_offset
    counts = list(struct.unpack_from("<7i", d, at + 4))
    _nc, no, ec, eo, ic, io, _dep = counts

    # Baked data straight after the tagged properties: one int32 element count,
    # or for trees four lightmaps, each starting with an int32 type (0 = none).
    q, trimmed = eo, 0
    for ref in range(1, ec + 1):
        record = q
        q += 44
        q += 4 + 4 * struct.unpack_from("<i", d, q)[0] + 20
        empty = {"StaticMeshComponent": 4, "DecalComponent": 4, "SpeedTreeComponent": 16}.get(p.class_of(ref))
        if not empty:
            continue
        size, off = p.exports[ref - 1][3:5]
        end = tagged_end(p, ref)
        if end is None:
            raise ValueError(f"could not parse {p.path_of(ref)}; UDK would crash on its baked data")
        if end + empty < off + size:
            d[end:end + empty] = bytes(empty)
            struct.pack_into("<i", d, record + 32, end + empty - off)
            trimmed += 1

    stand_ins, names, swapped = load_stand_ins(), list(p.names), {}
    engine = next(-i - 1 for i, (c, o, n) in enumerate(p.imports)
                  if c == "Package" and not o and n == "Engine")
    placed = {p.exports[r][0] for r in range(ec)
              if p.path_of(p.exports[r][1]).endswith(".PersistentLevel")}
    for ref in sorted(placed):
        path = p.path_of(ref)
        if ref >= 0 or path.split(".")[0] in ("Engine", "Core"):
            continue
        new = stand_ins.get(path.split(".")[-1])
        if not new:  # UDK would drop these, and they would later look deleted
            raise ValueError(f"no stand-in for {path}; add it to stand_ins.json")
        if new not in names:
            names.append(new)
        # Import record: class package, class name, outer, object name.
        struct.pack_into("<i2i", d, io + 28 * (-ref - 1) + 16, engine, names.index(new), 0)
        swapped[path] = new

    # Parts of these actors take their defaults from the class's default object. Left
    # pointing into TgGame, UDK mixes the parts up and static meshes stay invisible.
    for i, (_cls, outer, name) in enumerate(p.imports):
        new = stand_ins.get(name[len("Default__"):]) if name.startswith("Default__") else None
        if not new or not outer or p.path_of(outer) in ("Engine", "Core"):
            continue
        default = "Default__" + new
        for n in (new, default):
            if n not in names:
                names.append(n)
        struct.pack_into("<7i", d, io + 28 * i, names.index("Engine"), 0, names.index(new), 0,
                         engine, names.index(default), 0)

    # The extended name table goes at the end of the file, original entries first.
    if len(names) > len(p.names):
        old_end = no
        for _ in p.names:
            n = struct.unpack_from("<i", d, old_end)[0]
            old_end += 4 + (n if n > 0 else -2 * n) + 8
        table = bytes(d[no:old_end])
        for n in names[len(p.names):]:
            table += struct.pack("<i", len(n) + 1) + n.encode("latin1") + b"\0" + struct.pack("<Q", 0x0007001000000000)
        struct.pack_into("<2i", d, at + 4, len(names), len(d))
        d += table

    with open(dst + ".tmp", "wb") as f:
        f.write(d)
    os.replace(dst + ".tmp", dst)
    return trimmed, swapped


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("map")
    ap.add_argument("out")
    a = ap.parse_args()
    try:
        trimmed, swapped = convert(a.map, a.out)
    except ValueError as e:
        sys.exit(str(e))
    print(f"{trimmed} components without baked data -> {a.out}")
    for k, v in sorted(swapped.items()):
        print(f"  {k} shown as {v}")
