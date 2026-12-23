#!/usr/bin/env python3
"""Copy Global Agenda content packages into UDK so its editor can open them.

UDK reads version 584 packages but rejects the game's licensee version (2) and
treats cooked packages as read-only. The COPIES get both header fields cleared;
the game's own files are only ever read. Materials and textures used by the
requested packages' static meshes are followed into other packages.

  prepare_packages.py --game <client dir> --udk <UDK dir> [--dry-run] [--map <map.ut3>] [package ...]
"""
import argparse
import os
import shutil
import struct
import sys

from gapkg import Package, index_packages, summary_flags_offset

PKG_COOKED = 0x8

LAB_KIT = [
    "CP_Lab_Architecture01", "CP_Lab_Architecture_B", "CP_Lab_Architecture_C",
    "CP_Lab_Architecture_D", "CP_Lab_Architecture_Elevator", "CP_Lab_Props",
    "CMW_Lab_Ext_Arch01", "CP_Lab_RoofTop_Arch", "Commonwealth_CoverProps",
]

FOLLOW = ("Material", "Texture")


def find_needed(seeds, game, udk_own):
    loaded, by_path = {}, {}

    def load(name):
        if name not in loaded:
            p = loaded[name] = Package(game[name])
            by_path[name] = {p.path_of(i + 1).lower(): i + 1 for i in range(len(p.exports))}
        return loaded[name]

    todo, seen, unresolved = [], set(), set()
    for s in seeds:
        p = load(s)
        todo += [(s, i + 1) for i in range(len(p.exports)) if p.class_of(i + 1) == "StaticMesh"]
    meshes = len(todo)
    while todo:
        name, ref = todo.pop()
        if (name, ref) in seen:
            continue
        seen.add((name, ref))
        p = load(name)
        export = p.exports[ref - 1]
        refs = (p.static_mesh_materials(export) if p.class_of(ref) == "StaticMesh"
                else p.tagged_refs(export))
        for r in refs:
            if not p.class_of(r).startswith(FOLLOW):
                continue
            if r > 0:
                todo.append((name, r))
                continue
            root, _, rest = p.path_of(r).partition(".")
            root = root.lower()
            if root in udk_own:
                continue
            target = by_path[root].get(rest.lower()) if root in game and load(root) else None
            if target:
                todo.append((root, target))
            else:
                unresolved.add(p.path_of(r))
    return sorted({n for n, _ in seen}), meshes, unresolved


def map_seeds(m, game, udk_own):
    """Game packages a map refers to directly, leaving out those UDK has itself."""
    roots = {m.path_of(-i - 1).split(".")[0].lower() for i in range(len(m.imports))}
    return sorted(n for n in roots if n in game and n not in udk_own)


def for_map(m, game, udk_own):
    """(paths of all packages needed to edit the map, unresolved references)"""
    seeds = map_seeds(m, game, udk_own)
    needed, _meshes, unresolved = find_needed(seeds, game, udk_own)
    return [game[n] for n in sorted(set(needed) | set(seeds))], unresolved


def write_patched(src, dst):
    with open(src, "rb") as f:
        data = bytearray(f.read())
    struct.pack_into("<H", data, 6, 0)  # licensee version
    at = summary_flags_offset(data)
    flags = struct.unpack_from("<I", data, at)[0]
    struct.pack_into("<I", data, at, flags & ~PKG_COOKED)
    tmp = dst + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, dst)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", required=True, help="Global Agenda client folder (read only)")
    ap.add_argument("--udk", required=True, help="UDK install folder")
    ap.add_argument("--dry-run", action="store_true", help="only list what would be copied")
    ap.add_argument("--map", help="copy everything this map uses instead of naming packages")
    ap.add_argument("packages", nargs="*", default=LAB_KIT, help="default: the Commonwealth lab kit")
    args = ap.parse_args()

    out = os.path.join(args.udk, "UDKGame", "Content", "GlobalAgenda")
    game = index_packages(os.path.join(args.game, "tggame", "CookedPC"))
    udk_own = {}
    for part in ("Engine", "UDKGame"):
        udk_own.update(index_packages(os.path.join(args.udk, part), (".upk", ".u", ".udk")))
    udk_own = {n for n, p in udk_own.items() if not p.startswith(out + os.sep)}

    seeds = [p.lower() for p in args.packages]
    if args.map:
        seeds = map_seeds(Package(args.map), game, udk_own)
    bad = [s for s in seeds if s not in game or s in udk_own]
    if bad:
        sys.exit(f"not in the game, or clashes with a UDK package: {', '.join(bad)}")

    needed, meshes, unresolved = find_needed(seeds, game, udk_own)
    print(f"{meshes} static meshes; {len(needed)} packages needed")
    if args.map:
        needed = sorted(set(needed) | set(seeds))
        needed = [n for n in needed if not os.path.exists(os.path.join(out, os.path.basename(game[n])))]
    size = sum(os.path.getsize(game[n]) for n in needed)
    print(f"{len(needed)} to copy, {size / 1e6:.0f} MB")
    for n in needed:
        print(f"  {'kit ' if n in seeds else 'dep '} {os.path.basename(game[n])}")
    for u in sorted(unresolved):
        print(f"  unresolved reference: {u}")
    if args.dry_run:
        return

    if shutil.disk_usage(args.udk).free < size + 1_000_000_000:
        sys.exit("less than 1 GB would be left free on the UDK disk; nothing copied")
    os.makedirs(out, exist_ok=True)
    for n in needed:
        write_patched(game[n], os.path.join(out, os.path.basename(game[n])))
    print(f"copied to {out}")


if __name__ == "__main__":
    main()
