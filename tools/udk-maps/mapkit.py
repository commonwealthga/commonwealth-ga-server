"""The steps from a game map to an edited one, for mapmaker.py and the map worker.

Problems are raised as ValueError with a message for the mapper. Nothing here knows
where the game, UDK or a database are; callers pass paths. As a command, each step
prints one JSON object, which is how the worker runs it inside a container:

  mapkit.py prepare <request.json>   {original, map, name, game, out, payload?, source?, markers?}
  mapkit.py compare <request.json>   {original, edited, map, game, changes, ignore?, payload?}
  mapkit.py check   <request.json>   {original, map, game, changes, payload?}
  mapkit.py verify  <request.json>   {original, built, map, game, changes, payload?}

payload: {"numbers": [start, checkpoints..., end]} (from prepare's answer) when the map gets the
payload of transplant.DONOR; {} for its first prepare. source: a finished version to continue from,
with markers, its route as [[number, x, y, z]...] from compare's answer, if it changed the route.
"""
import json
import os
import re
import shutil
import sys

import check_changes
import map_changes
import open_map
import payload
import prepare_packages
import transplant
from gapkg import BadPackage, Package, index_packages

HERE = os.path.dirname(os.path.abspath(__file__))
STOCK = os.path.join(HERE, "udk_stock_packages.txt")
SAVED = re.compile(r"SavePackage returned \d|FAILED")


def stock_packages():
    """Game package names that UDK already has under the same name."""
    with open(STOCK) as f:
        return set(f.read().split())


def game_args(base, port, tcp, ipc, database, logdir, placements=None):
    """Arguments that make the game load a map, apply placements, save it and log to
    <logdir>/mapsave.txt. Paths as the game sees them."""
    args = ["server", "Dome3_VR_Arena_P?Game=TgGame.TgGame_Mission", "-nolog", "-noconsole", "-unattended",
            f"-port={port}", "-seekfreeloading", f"-tcp={tcp}", "-nullrhi", f"-ipcport={ipc}",
            "-instanceid=999999", "-dbpath=" + database, "-logdir=" + logdir, "-mapsavetest=" + base]
    return args + (["-mapplace=" + placements] if placements else [])


def saved_name(base, placed):
    return f"mapsave_{base}{'_placed' if placed else ''}.ut3"


def plant_from(r):
    """The payload entry of a request with the donor map's file filled in"""
    if r.get("payload") is None:
        return None
    maps = index_packages(r["game"], (".ut3",))
    return {"map": transplant.DONOR, "donor": maps[transplant.DONOR.lower()], **r["payload"]}


def prepare(original, base, name, game, out, plant=None, source=None, markers=None):
    """Make the folder a mapper downloads. original: the map as saved by the game."""
    os.makedirs(out, exist_ok=True)
    p = Package(original)
    open_map.convert(source or original, os.path.join(out, name + ".udk"))
    cooked = os.path.join(game, "tggame", "CookedPC")
    needed, unresolved = prepare_packages.for_map(p, index_packages(cooked), stock_packages())
    with open(os.path.join(out, "packages.txt"), "w") as f:
        f.writelines(os.path.relpath(path, cooked).replace(os.sep, "/") + "\n" for path in needed)
    route, t3d = payload.find_route(p), os.path.join(out, "payload_route.t3d")
    editable, numbers = bool(route and route.supported()), None
    own = [(int(m[0]), tuple(m[1:])) for m in markers or ()]
    if plant:
        if route:
            raise ValueError("this map already has a payload")
        if own:
            numbers = plant["numbers"]
        else:
            points, stops = transplant.draft(p)
            stages = len(transplant.Donor(Package(plant["donor"])).escorts)
            if len(stops) != stages:
                raise ValueError(f"this map has {len(stops)} capture points; a payload needs {stages}")
            own, numbers = [((i + 1) * payload.STEP, xyz) for i, xyz in enumerate(points)], transplant.numbers_of(stops)
        payload.write_notes(own, transplant.names_of(numbers), t3d)
    elif editable and own:
        last = len(route.keys) - 1
        names = {i: f"CHECKPOINT {n}" for i, n in route.checkpoints.items()} | {0: "START", last: "END"}
        payload.write_notes(own, {(i + 1) * payload.STEP: text for i, text in names.items()}, t3d)
    elif editable:
        payload.write_markers(route, t3d)
    for f in ("windows/setup.bat", "windows/setup.ps1", "linux/setup.py"):
        shutil.copyfile(os.path.join(HERE, f), os.path.join(out, os.path.basename(f)))
    return {"map": base, "packages": len(needed), "bytes": sum(map(os.path.getsize, needed)),
            "unresolved": sorted(unresolved), "route": editable or bool(plant), "numbers": numbers}


def compare(original, edited, base, game, ignore=(), plant=None):
    """(checked placement lines, edits that cannot be carried over)"""
    lines, skipped = map_changes.compare_upload(original, edited, index_packages(game), base, ignore, plant)
    if plant and not any(x.startswith("take ") for x in lines):
        skipped = skipped + ["the payload cannot be added yet"]
    return lines, skipped


def verify(original, built, base, game, lines, plant=None):
    """Ways in which the built map differs from original + lines; empty when it is exactly that."""
    # A replaced capture point is deleted from the level.
    lines = lines + [f"delete {x.split()[1]}" for x in lines if x.startswith("replace ")]
    got, _ = map_changes.compare(original, built, index_packages(game), base)
    built_pkg = Package(built)
    placed = map_changes.level_actors(built_pkg)
    # Something may still refer to a deleted actor and keep it in the file; what counts is the level's list.
    got += [f"delete {name}" for name, (_cls, _props, ref) in map_changes.actors(built_pkg).items()
            if f"delete {name}" in lines and ref not in placed]

    def kinds(rows):
        return sorted(r for r in rows if r.split()[0] in ("move", "scale", "delete"))

    def meshes(rows):
        return sorted(r.split()[1].lower() for r in rows if r.startswith("mesh "))

    keys = [[float(v) for v in x.split()[1:]] for x in lines if x.startswith("key ")]
    route_ok = True
    if keys:
        route = payload.find_route(built_pkg)
        found = [[t, *xyz, *euler] for t, xyz, euler in route.keys] if route else []
        route_ok = bool(route) and not route.relative and len(found) == len(keys) and all(
            abs(a - b) < 0.01 for x, y in zip(found, keys) for a, b in zip(x, y))
    problems = [f"missing: {x}" for x in kinds(lines) if x not in got]
    problems += [f"unexpected: {x}" for x in kinds(got) if x not in lines]
    if meshes(got) != meshes(lines):
        problems.append(f"added meshes: expected {meshes(lines)}, found {meshes(got)}")
    if not route_ok:
        problems.append("the payload route differs")
    if plant:
        problems += transplant.problems(built_pkg, plant["map"], lines)
    return problems


def route_markers(edited, lines):
    """The markers behind a changed route, to put back when somebody continues from this version"""
    if not any(x.startswith("route ") for x in lines):
        return []
    found = payload.markers_in(map_changes.actors(Package(edited, True)))
    return [[n, *(round(v, 4) for v in xyz)] for n, xyz in sorted(found.values())]


def run(step, r):
    plant = plant_from(r)
    if step == "prepare":
        return prepare(r["original"], r["map"], r["name"], r["game"], r["out"], plant, r.get("source"), r.get("markers"))
    if step == "compare":
        lines, skipped = compare(r["original"], r["edited"], r["map"], r["game"], r.get("ignore", ()), plant)
        with open(r["changes"], "w") as f:
            f.writelines(x + "\n" for x in lines)
        return {"summary": map_changes.summary(lines), "lines": len(lines), "skipped": skipped,
                "markers": route_markers(r["edited"], lines)}
    with open(r["changes"]) as f:
        lines = f.read().splitlines()
    if step == "check":
        return {"problems": check_changes.problems(lines, Package(r["original"]), index_packages(r["game"]), r["map"], plant),
                "summary": map_changes.summary(lines)}
    return {"problems": verify(r["original"], r["built"], r["map"], r["game"], lines, plant)}


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("prepare", "compare", "check", "verify"):
        sys.exit(__doc__)
    with open(sys.argv[2]) as f:
        request = json.load(f)
    try:
        print(json.dumps({"ok": True, **run(sys.argv[1], request)}))
    except ValueError as e:
        print(json.dumps({"ok": False, "error": str(e), "damaged": isinstance(e, BadPackage)}))
        sys.exit(1)
