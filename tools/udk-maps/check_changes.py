"""Second, independent check of a change list before the game sees it.

map_changes.py writes the list from a file a stranger may have made, so nothing in it is
taken on trust here: every line must have a known form, every number must be sane, and
every actor and asset must exist in our own copies of the original map and the game.
"""
import re

import transplant
from gapkg import Package

MAX_LINES, MAX_MESHES = 5000, 2000
MAX_POSITION, MAX_ANGLE, MAX_SCALE = 262144.0, 2 ** 30, 1000.0
NAME = r"[A-Za-z0-9_\-]{1,64}"
PATH = r"[A-Za-z0-9_\-]{1,64}(?:\.[A-Za-z0-9_\-]{1,64}){1,8}"
F, I = r"(-?\d{1,10}\.\d{4})", r"(-?\d{1,10})"
FORMS = {kind: re.compile(kind + "".join(" " + a for a in args), re.A) for kind, args in {
    "mesh": [f"({PATH})", F, F, F, I, I, I, F, F, F],
    "mat": [r"(\d{1,2})", f"({PATH})"],
    "move": [f"({NAME})", F, F, F, I, I, I],
    "scale": [f"({NAME})", F, F, F],
    "delete": [f"({NAME})"],
    "route": [f"({PATH})"],
    "frame": ["world"],
    "key": [F] * 7,
    "from": [f"({NAME})"],
    "take": [f"({NAME})", f"({NAME})", F, F, F, I, I, I],
    "script": [f"({NAME})", f"({NAME})"],
    "replace": [f"({NAME})", f"({NAME})"],
}.items()}


class Assets:
    """Class of an object in the game's packages, or in the original map under its own name."""

    def __init__(self, game, map_name, original):
        self.game, self.known = game, {map_name.lower(): self._classes(original)}

    @staticmethod
    def _classes(p):
        return {p.path_of(i + 1).lower(): p.class_of(i + 1) for i in range(len(p.exports))}

    def class_of(self, path):
        root, _, rest = path.lower().partition(".")
        if root not in self.known:
            self.known[root] = self._classes(Package(self.game[root])) if root in self.game else {}
        return self.known[root].get(rest, "")


def problems(lines, original, game, map_name, plant=None):
    """Reasons to refuse the list; empty when it is safe. original is a Package of our own
    copy; plant is the project's "payload" entry, set by us, never taken from the upload."""
    if len(lines) > MAX_LINES or sum(x.startswith("mesh") for x in lines) > MAX_MESHES:
        return ["too many changes"]
    actors = {name for _c, outer, name, _s, _o in original.exports
              if outer > 0 and original.exports[outer - 1][2] == "PersistentLevel"}
    tracks = [original.path_of(i + 1) for i in range(len(original.exports))
              if original.class_of(i + 1) == "InterpTrackMove"]
    assets, bad = Assets(game, map_name, original), []
    donor = transplant.Donor(Package(plant["donor"])) if plant else None
    scripts = {f"script {a} {b}" for a, b in donor.script} if donor else set()
    if {x for x in lines if x.startswith("script")} != scripts:
        bad.append("the payload script does not match the donor map")
    previous, clock = "", -1.0
    for number, line in enumerate(lines, 1):
        kind = line.split(" ")[0]
        m = FORMS[kind].fullmatch(line) if kind in FORMS else None
        if not m:
            bad.append(f"line {number}: not a valid change")
            continue
        g, why = m.groups(), ""
        n = [float(v) for v in g if re.fullmatch(r"-?\d+(\.\d+)?", v)]

        def placed(v):
            return all(abs(x) <= MAX_POSITION for x in v[:3]) and all(abs(x) <= MAX_ANGLE for x in v[3:6])

        def scaled(v):
            return all(0 < abs(x) <= MAX_SCALE for x in v)

        if kind == "mesh":
            v = [float(x) for x in g[1:]]
            why = ("" if assets.class_of(g[0]) == "StaticMesh" else "unknown mesh") or \
                  ("" if placed(v) and scaled(v[6:]) else "bad position or size")
        elif kind == "mat":
            ok = previous in ("mesh", "mat") and int(g[0]) < 64
            why = "" if ok and assets.class_of(g[1]).startswith("Material") else "unknown material"
        elif kind in ("move", "scale", "delete"):
            v = [float(x) for x in g[1:]]
            why = "" if g[0] in actors else "unknown actor"
            if kind != "delete" and not (placed(v) if kind == "move" else scaled(v)):
                why = why or "bad position or size"
        elif kind == "route":
            ours = donor and g[0] == donor.track
            why = "" if ours or any(t.endswith("." + g[0]) for t in tracks) else "unknown route"
            clock = -1.0
        elif kind == "frame":
            why = "" if previous == "route" else "out of place"
        elif kind == "key":
            ok = previous in ("frame", "key") and clock < n[0] <= 3600 and placed(n[1:4])
            why = "" if ok and all(abs(x) <= 100000 for x in n[4:]) else "bad route point"
            clock = n[0]
        elif not donor:
            why = "not allowed in this project"
        elif kind == "from":
            why = "" if g[0] == plant["map"] else "wrong donor map"
        elif kind == "take":
            why = "" if (g[0], g[1]) in {a[:2] for a in donor.actors} and placed([float(x) for x in g[2:]]) else "wrong payload part"
        elif kind == "replace":
            why = "" if g[0] in actors and g[1] in donor.escorts else "wrong objective"
        if why:
            bad.append(f"line {number}: {why}")
        previous = kind
    return bad
