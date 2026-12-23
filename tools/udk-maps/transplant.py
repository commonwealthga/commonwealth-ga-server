"""Give a map without a payload the payload of another map.

The game moves the donor's payload, escort objectives and Matinee script into the
map (see "take", "script" and "replace" in MapSaveTest.cpp). The route comes from
Note markers, as in payload.py: 010 is the start, the old capture points are the
checkpoints and the end.
"""
import heapq
import math

import payload
from gapkg import read_tagged

DONOR = "push_Ravine_P"  # whose payload the website's projects get
STEP = payload.STEP
LEVEL = "PersistentLevel"
FIRST_NUMBER = 900  # taken objects are renumbered from here, clear of the map's own names
FLOOR = 50.0  # path nodes float this far above the floor
SPACING = 400.0
RUN_UP = 1500.0  # from the drafted start to the first capture point


def _by_class(p, cls):
    return [r for r in range(1, len(p.exports) + 1) if p.class_of(r) == cls]


def _int(props, name):
    v = props.get(name, 0)
    return int.from_bytes(v, "little", signed=True) if isinstance(v, bytes) else v


def _in_level(p, ref, parent):
    outer = p.exports[ref - 1][1]
    return outer > 0 and p.exports[outer - 1][2] == parent


def capture_points(p):
    """The map's proximity objectives in capture order"""
    rows = [(_int(read_tagged(p, r)[0], "nPriority"), r) for r in _by_class(p, "TgMissionObjective_Proximity")]
    if len({n for n, _ in rows}) != len(rows):
        raise ValueError("capture points without a clear order")
    return [r for _, r in sorted(rows)]


class Donor:
    """What has to move: actors and top-level script objects of the donor map."""

    def __init__(self, p):
        route = payload.find_route(p)
        if not route:
            raise ValueError("the donor map has no payload")
        placed = {p.exports[r - 1][2]: r for r in range(1, len(p.exports) + 1) if _in_level(p, r, LEVEL)}
        carrier = placed[route.payload]
        self.location, self.route = route.location, route
        escorts = [r for r in _by_class(p, "TgMissionObjective_Escort")
                   if read_tagged(p, r)[0].get("r_AttachedActor") == carrier]
        escorts.sort(key=lambda r: _int(read_tagged(p, r)[0], "nPriority"))
        lights = [r for r in _by_class(p, "PointLightMovable") if read_tagged(p, r)[0].get("Base") == carrier]
        self.times = [0.0] + [read_tagged(p, r)[0]["m_fStopTime"] for r in escorts]

        data_name = route.path.split(".")[1]
        todo = [r for r in _by_class(p, "InterpData")
                if p.exports[r - 1][2] == data_name and _in_level(p, r, "Main_Sequence")]
        todo += [r for r in _by_class(p, "SeqAct_Interp") if set(todo) & p.tagged_refs(p.exports[r - 1])]
        todo += [r for r in _by_class(p, "TgSeqEvent_ObjectiveMatineeCommander")
                 if read_tagged(p, r)[0].get("Originator") in escorts]
        script = []
        while todo:  # everything these reach through script links
            r = todo.pop(0)
            if r not in script:
                script.append(r)
                todo += [q for q in sorted(p.tagged_refs(p.exports[r - 1])) if q > 0 and _in_level(p, q, "Main_Sequence")]
        if len(script) > 40:
            raise ValueError("the donor's payload script is tied into the rest of its map")

        used = {}

        def rename(r):
            stem = p.exports[r - 1][2].rsplit("_", 1)[0]
            used[stem] = used.get(stem, FIRST_NUMBER - 1) + 1
            return p.exports[r - 1][2], f"{stem}_{used[stem]}"

        self.actors = [(*rename(r), read_tagged(p, r)[0].get("Location", (0.0, 0.0, 0.0)))
                       for r in [carrier] + escorts + lights]
        self.escorts = [new for _old, new, _loc in self.actors[1:1 + len(escorts)]]
        self.script = [rename(r) for r in script]
        names = dict(self.script)
        parts = route.path.split(".")
        self.track = ".".join([parts[0], names[parts[1]]] + parts[2:])


def _walk(p, waypoints):
    """Points along the bot path network through the waypoints, or None"""
    where, links = {}, {}
    for r in range(1, len(p.exports) + 1):
        cls = p.class_of(r)
        if cls == "ReachSpec":
            props = read_tagged(p, r)[0]
            end = props.get("End", b"")
            at = 0 if len(end) <= 20 else 24  # maps saved by the game tag the struct's members
            end = int.from_bytes(end[at:at + 4], "little", signed=True)
            links.setdefault(props.get("Start"), []).append(end)
        elif cls in ("PathNode", "TgTeamPlayerStart") or cls.startswith("TgMissionObjective"):
            where[r] = read_tagged(p, r)[0].get("Location", (0.0, 0.0, 0.0))
    nodes = [r for r in links if r in where]
    if not nodes:
        return None
    stops = [min(nodes, key=lambda r: math.dist(where[r], w)) for w in waypoints]
    legs = []
    for a, b in zip(stops, stops[1:]):
        best, back, heap = {a: 0.0}, {}, [(0.0, a)]
        while heap:
            cost, r = heapq.heappop(heap)
            if r == b:
                break
            if cost > best[r]:
                continue
            for q in links.get(r, ()):
                if q in where:
                    c = cost + math.dist(where[r], where[q])
                    if c < best.get(q, math.inf):
                        best[q], back[q] = c, r
                        heapq.heappush(heap, (c, q))
        if b not in best:
            return None
        leg = [b]
        while leg[-1] != a:
            leg.append(back[leg[-1]])
        legs.append([where[r] for r in reversed(leg)])
    return legs


def draft(p):
    """(marker points, indexes of the checkpoints and end): a first route to drag into shape"""
    down = lambda v: (v[0], v[1], v[2] - FLOOR)
    goals = [read_tagged(p, r)[0]["Location"] for r in capture_points(p)]
    if len(goals) < 2:
        raise ValueError("the map needs at least two ordered capture points")
    spawns = [read_tagged(p, r)[0] for r in _by_class(p, "TgTeamPlayerStart")]
    spawns = [s["Location"] for s in spawns if _int(s, "m_nPriority") <= 1]
    points = []
    if spawns:  # the attackers' first spawn is the one on the near side of the first point
        s = min(spawns, key=lambda s: math.dist(s, goals[0]) - math.dist(s, goals[1]))
        k = min(1.0, RUN_UP / math.dist(s[:2], goals[0][:2]))
        points.append((goals[0][0] + (s[0] - goals[0][0]) * k, goals[0][1] + (s[1] - goals[0][1]) * k, goals[0][2] - FLOOR))
    else:
        points.append((goals[0][0] - RUN_UP, goals[0][1], goals[0][2] - FLOOR))
    legs = _walk(p, goals) or [[] for _ in goals[1:]]
    points.append(down(goals[0]))
    stops = [1]
    for goal, leg in zip(goals[1:], legs):
        for v in map(down, leg):
            if math.dist(v, points[-1]) >= SPACING and math.dist(v, down(goal)) >= SPACING:
                points.append(v)
        points.append(down(goal))
        stops.append(len(points) - 1)
    return points, stops


def numbers_of(stops):
    """Marker numbers of the start, the checkpoints and the end of a drafted route"""
    return [(i + 1) * STEP for i in [0] + stops]


def names_of(numbers):
    """What to call those markers"""
    middle = {n: f"CHECKPOINT {i}" for i, n in enumerate(numbers[1:-1], 1)}
    return {numbers[0]: "START", **middle, numbers[-1]: "END"}


def plan(donor, numbers, markers):
    """(payload location, yaw, track keys) from the markers. Raises ValueError.
    numbers: marker numbers of the start, the checkpoints and the end."""
    points = payload.order(markers)
    at = []
    for n in numbers:
        found = [i for i, m in enumerate(points) if m[0] == n]
        if not found:
            raise ValueError(f"Payload_{n:03d} is the start, a checkpoint or the end; it cannot be deleted")
        at.append(found[-1])
    if at[0] != 0 or at[-1] != len(points) - 1:
        raise ValueError("markers must be numbered between the start and the end")
    xyz = [m[1] for m in points]
    times = [0.0] * len(xyz)
    for (a, b), (t0, t1) in zip(zip(at, at[1:]), zip(donor.times, donor.times[1:])):
        total, done = payload._length(xyz[a:b + 1]), 0.0
        for k in range(a + 1, b + 1):
            done += math.dist(xyz[k - 1], xyz[k])
            times[k] = t0 + (t1 - t0) * done / max(total, 1.0)
    if any(b - a < 0.05 for a, b in zip(times, times[1:])):
        raise ValueError("two markers are almost on top of each other")

    start = xyz[0]
    face = math.atan2(xyz[1][1] - start[1], xyz[1][0] - start[0])
    c, s = math.cos(face), math.sin(face)
    offsets = [((x - start[0]) * c + (y - start[1]) * s, (y - start[1]) * c - (x - start[0]) * s, z - start[2])
               for x, y, z in xyz]
    keys, yaw = [], 0.0
    for k, v in enumerate(offsets):
        a, b = offsets[max(k - 1, 0)], offsets[min(k + 1, len(offsets) - 1)]
        flat = math.hypot(b[0] - a[0], b[1] - a[1])
        turn = math.degrees(math.atan2(b[1] - a[1], b[0] - a[0])) if flat > 1 else yaw
        yaw = turn + 360 * round((yaw - turn) / 360)  # never spin the long way round
        pitch = math.degrees(math.atan2(b[2] - a[2], flat)) if k else 0.0
        keys.append((times[k], v, (0.0, pitch, yaw)))
    return start, face, payload.follow_path(keys)


def lines(p, donor, donor_map, numbers, markers):
    """Placement lines that add the payload and replace the map's capture points"""
    start, face, keys = plan(donor, numbers, markers)
    points = [p.exports[r - 1][2] for r in capture_points(p)]
    if len(points) != len(donor.escorts):
        raise ValueError(f"the map has {len(points)} capture points, the payload has {len(donor.escorts)} stages")
    c, s = math.cos(face), math.sin(face)
    out = [f"from {donor_map}"]
    # Attached actors get the payload's change in pitch and yaw added, so they must start with its yaw.
    turn = round(face * 32768 / math.pi)
    for old, new, loc in donor.actors:
        x, y, z = (a - b for a, b in zip(loc, donor.location))
        at = (start[0] + x * c - y * s, start[1] + x * s + y * c, start[2] + z)
        out.append(f"take {old} {new} " + " ".join(f"{v:.4f}" for v in at)
                   + f" 0 {turn} 0")
    out += [f"script {old} {new}" for old, new in donor.script]
    out += [f"replace {old} {new}" for old, new in zip(points, donor.escorts)]
    return out + payload.track_lines(donor.track, keys, start, face)


def problems(built, donor_map, rows):
    """What is wrong with a built map, given the lines it was built from"""
    from map_changes import level_actors
    out = []
    refs = {built.path_of(r).split(LEVEL + ".", 1)[-1]: r for r in range(1, len(built.exports) + 1)}
    listed = level_actors(built)
    for i in range(len(built.imports)):
        if built.path_of(-i - 1).split(".")[0].lower() == donor_map.lower():
            out.append(f"still refers to {built.path_of(-i - 1)}")
    main = refs["Main_Sequence"]
    in_script = built.tagged_refs(built.exports[main - 1])
    for row in rows:
        kind, *a = row.split()
        if kind == "take":
            ref = refs.get(a[1])
            if ref not in listed:
                out.append(f"{a[1]} is not in the level")
            elif math.dist(read_tagged(built, ref)[0].get("Location", (0, 0, 0)), [float(v) for v in a[2:5]]) > 0.1:
                out.append(f"{a[1]} is in the wrong place")
            elif read_tagged(built, ref)[0].get("Rotation", (0, 0, 0))[1] != int(a[6]):
                out.append(f"{a[1]} faces the wrong way")
        elif kind == "script":
            ref = refs.get("Main_Sequence." + a[1])
            if ref not in in_script or read_tagged(built, ref)[0].get("ParentSequence") != main:
                out.append(f"{a[1]} is not in the level script")
        elif kind == "replace" and refs.get(a[0]) in listed:
            out.append(f"{a[0]} is still in the level")
    return out
