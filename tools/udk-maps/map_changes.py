#!/usr/bin/env python3
"""List what was edited in UDK, for the -mapplace importer to apply to the original.

  map_changes.py <mapsave_X.ut3> <edited.udk> <out.txt> --game <client dir>

Compares by actor name with the map open_map.py was run on. Supported edits:
moving, rotating, scaling and deleting existing actors, and adding static meshes
(duplicates included), and changing the payload's route with the markers from
"mapmaker.py route". Anything else is reported and left out.
"""
import argparse
import os
import re
import struct
import sys

import payload
import transplant
from gapkg import BadPackage, Inherited, Package, index_packages, read_tagged

# Added by UDK itself, or meaningless outside it.
IGNORE = {"WorldInfo", "Brush", "Model", "Polys", "ModelComponent", "Sequence", "DefaultPhysicsVolume"}
# Linked into the bot path list, so removing one would break it.
PATH_CLASSES = ("PathNode", "PlayerStart", "AutoLadder", "CoverLink", "NavigationPoint")


def actors(p):
    """name -> (class, properties, export number) of everything placed in the level"""
    out = {}
    for ref in range(1, len(p.exports) + 1):
        outer, name = p.exports[ref - 1][1:3]
        if outer <= 0 or p.exports[outer - 1][2] != "PersistentLevel":
            continue
        cls = p.class_of(ref)
        if cls in IGNORE or cls.endswith("ReachSpec"):
            continue
        out[name] = (cls, read_tagged(p, ref)[0], ref)
    return out


def placed_actors(p):
    """actors() without those deleted from the level but kept in the file because something refers to them"""
    out, listed = actors(p), level_actors(p)
    if len(listed) < len(out) / 2:  # not a list we can read
        return out
    return {name: a for name, a in out.items() if a[2] in listed}


def level_actors(p):
    """Export numbers in the level's actor list, for maps saved by the game or UDK"""
    for ref in range(1, len(p.exports) + 1):
        if p.class_of(ref) == "Level":
            # net index, "None" (no properties), then the list: owner, count, items
            off = p.exports[ref - 1][4]
            count = struct.unpack_from("<i", p.data, off + 16)[0]
            return set(struct.unpack_from(f"<{count}i", p.data, off + 20)) - {0}
    raise ValueError("no level in " + p.path)


def transform(inherited, p, actor):
    _cls, props, ref = actor

    def value(name, default):
        v = props.get(name)
        if v is None and p.archetypes[ref - 1]:
            v = inherited.get(p, ref, name)[0]
        return default if v is None else v

    s = value("DrawScale", 1.0)
    return (value("Location", (0.0, 0.0, 0.0)), value("Rotation", (0, 0, 0)),
            tuple(s * k for k in value("DrawScale3D", (1.0, 1.0, 1.0))))


def differs(a, b, tolerance):
    return any(abs(x - y) > tolerance for x, y in zip(a, b))


def turned(a, b):
    return any(abs((x - y + 32768) % 65536 - 32768) > 2 for x, y in zip(a, b))


def nums(v):
    return " ".join(str(x) if isinstance(x, int) else f"{x:.4f}" for x in v)


def compare_upload(original, edited, game, map_name, ignore=(), plant=None):
    """compare() for a file from a stranger. Raises ValueError when it cannot be used, and
    returns only changes that check_changes.py accepts."""
    import check_changes
    try:
        lines, skipped = compare(original, edited, game, map_name, ignore, plant, strict=True)
    except ValueError:
        raise
    except Exception as e:  # values of the wrong type inside the file end up here
        raise BadPackage("the file is damaged") from e
    bad = check_changes.problems(lines, Package(original), game, map_name, plant)
    if bad:
        raise ValueError("changes that cannot be used: " + "; ".join(bad[:10]))
    return lines, skipped


def compare(original, edited, game, map_name, ignore=(), plant=None, strict=False):
    """(placement lines, skipped edits); game is index_packages() of the client.
    Edits to the actors named in ignore are left out. plant is the project's
    "payload" entry when the map gets a payload from another map."""
    old_pkg, new_pkg = Package(original), Package(edited, strict)
    old, new = actors(old_pkg), placed_actors(new_pkg)
    if len(set(old) & set(new)) < len(old) / 4:
        raise ValueError("these two maps do not belong together")
    for name in ignore:
        old.pop(name, None)
        new.pop(name, None)
    inherited = Inherited(game)
    lines, skipped = [], []

    def game_path(p, ref):
        """Path the game can load, or None. Objects stored in the map get its name."""
        path = p.path_of(ref)
        if ref > 0:
            root = map_name if p is new_pkg else os.path.splitext(os.path.basename(p.path))[0]
            return f"{root}.{path}"
        return path if path.split(".")[0].lower() in game else None

    def add_mesh(name, actor):
        _cls, props, _ref = actor
        comp = props.get("StaticMeshComponent", 0)
        ref, owner = inherited.get(new_pkg, comp, "StaticMesh") if comp > 0 else (None, None)
        mesh = game_path(owner, ref) if ref else None
        if not mesh:
            skipped.append(f"{name}: its mesh is not in the game")
            return
        if "PrePivot" in props:
            skipped.append(f"{name}: added without its pivot offset (PrePivot)")
        loc, rot, scale = transform(inherited, new_pkg, actor)
        lines.append(f"mesh {mesh} {nums(loc)} {nums(rot)} {nums(scale)}")
        raw, owner = inherited.get(new_pkg, comp, "Materials")
        if raw and len(raw) >= 4:
            for i, m in enumerate(struct.unpack_from(f"<{struct.unpack_from('<i', raw)[0]}i", raw, 4)):
                if m and game_path(owner, m):
                    lines.append(f"mat {i} {game_path(owner, m)}")

    for name, actor in old.items():
        cls, props, _ref = actor
        if name not in new:
            if cls.endswith("Light") or cls == "Note":
                skipped.append(f"{name} ({cls}): cannot be deleted yet")
            elif "PathList" in props or "nextNavigationPoint" in props or cls in PATH_CLASSES:
                skipped.append(f"{name} ({cls}): bot path points cannot be deleted yet")
            else:
                lines.append(f"delete {name}")
            continue
        a, b = transform(inherited, old_pkg, actor), transform(inherited, new_pkg, new[name])
        if differs(a[0], b[0], 0.01) or turned(a[1], b[1]):
            lines.append(f"move {name} {nums(b[0])} {nums(b[1])}")
        if differs(a[2], b[2], 0.0001):
            lines.append(f"scale {name} {nums(b[2])}")
    markers = payload.markers_in(new)
    planted = set()
    if plant and not markers:
        skipped.append("payload: the route markers are missing; import payload_route.t3d into the map in UDK")
    elif plant:
        try:
            donor = transplant.Donor(Package(plant["donor"]))
            planted = {new_name for _old, new_name, _at in donor.actors}  # in a copy of a finished version
            rows = transplant.lines(old_pkg, donor, plant["map"], plant["numbers"], list(markers.values()))
            replaced = {r.split()[1] for r in rows if r.startswith("replace ")}
            lines = [x for x in lines if x.split()[1] not in replaced] + rows
        except ValueError as e:
            skipped.append(f"payload: {e}")
    elif markers:
        route = payload.find_route(old_pkg)
        carrier = new.get(route.payload) if route else None
        if not route or not route.supported():
            skipped.append("payload markers: this map's payload route cannot be edited yet")
        elif not carrier or differs(transform(inherited, new_pkg, carrier)[0], route.location, 0.01):
            skipped.append("payload markers: the payload itself was moved or deleted; put it back first")
        else:
            try:
                keys = payload.new_keys(route, list(markers.values()))
                lines += payload.lines(route, keys) if keys else []
            except ValueError as e:
                skipped.append(f"payload markers: {e}")

    for name, actor in new.items():
        if name in old or name in markers or name in planted:
            continue
        if actor[0] == "StaticMeshActor":
            add_mesh(name, actor)
        else:
            skipped.append(f"{name} ({actor[0]}): only static meshes can be added yet")
    return lines, skipped


def summary(lines):
    n = {k: sum(x.startswith(k + " ") for x in lines) for k in ("move", "scale", "delete", "mesh")}
    route = ", payload route changed" if any(x.startswith("route ") for x in lines) else ""
    route = ", payload added" if any(x.startswith("take ") for x in lines) else route
    return f"{n['move']} moved, {n['scale']} scaled, {n['delete']} deleted, {n['mesh']} added{route}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("original")
    ap.add_argument("edited")
    ap.add_argument("out")
    ap.add_argument("--game", required=True)
    args = ap.parse_args()

    map_name = re.sub(r"^mapsave_", "", os.path.splitext(os.path.basename(args.original))[0])
    lines, skipped = compare(args.original, args.edited, index_packages(args.game), map_name)
    with open(args.out, "w") as f:
        f.write("\n".join(lines) + "\n")
    for s in skipped:
        print("skipped:", s)
    print(f"{summary(lines)} -> {args.out}")


if __name__ == "__main__":
    main()
