"""The payload's route: read it from a map, show it in UDK as markers, read the markers back.

The route is one Matinee movement track: key times, positions and rotations
(degrees: roll, pitch, yaw). Markers are Note actors whose Tag is Payload_<number>.
The original points are numbered 010, 020, 030..., so a duplicate retagged Payload_021
comes after 020. Two-digit tags from older marker files count as tens (02 = 020).
"""
import math
import re
import struct

from gapkg import read_tagged

MARKER = re.compile(r"Payload_(\d+)$", re.I)
STEP = 10  # numbers between two original points
EDGE = 100.0  # the payload turns and tilts within this distance of a marker
MOVED = 0.5  # units; smaller differences are rounding


def label(i):
    """Tag of original route point i"""
    return f"Payload_{(i + 1) * STEP:03d}"


def _props(p, q, end):
    """Tagged properties at q as name -> (kind, value offset, length); version 584 only."""
    d, out = p.data, {}
    while q + 8 <= end:
        name = p.names[struct.unpack_from("<i", d, q)[0]]
        q += 8
        if name == "None":
            break
        kind, _, length, _index = struct.unpack_from("<4i", d, q)
        kind = p.names[kind]
        q += 16 + (8 if kind == "StructProperty" else 0)
        out[name] = (kind, q, length)
        q += 4 if kind == "BoolProperty" else length
    return out, q


def _of(p, ref):
    size, off = p.exports[ref - 1][3:5]
    for start in range(4, 64, 2):
        try:
            out, _ = _props(p, off + start, off + size)
        except (struct.error, IndexError):
            continue
        if out:
            return out
    return {}


def _array(p, prop):
    _kind, q, length = prop
    count, end, out = struct.unpack_from("<i", p.data, q)[0], q + length, []
    q += 4
    for _ in range(count):
        item, q = _props(p, q, end)
        out.append(item)
    return out


def _get(p, props, name, fmt, default):
    if name not in props:
        return default
    v = struct.unpack_from(fmt, p.data, props[name][1])
    return v if len(v) > 1 else v[0]


def _string(p, props, name):
    n = _get(p, props, name, "<i", 0)
    at = props[name][1] + 4 if n > 0 else 0
    return p.data[at:at + n - 1].decode("latin1") if n > 0 else ""


def _refs(p, props, name):
    if name not in props:
        return ()
    q = props[name][1]
    return struct.unpack_from(f"<{struct.unpack_from('<i', p.data, q)[0]}i", p.data, q + 4)


def read_keys(p, track):
    props = _of(p, track)

    def points(name):
        _kind, q, length = props[name]
        inner, _ = _props(p, q, q + length)
        return [(_get(p, a, "InVal", "<f", 0.0), _get(p, a, "OutVal", "<3f", (0.0, 0.0, 0.0)))
                for a in _array(p, inner["Points"])]

    pos, euler = points("PosTrack"), points("EulerTrack")
    if len(pos) != len(euler):
        raise ValueError("position and rotation keys differ")
    return [(t, xyz, e[1]) for (t, xyz), e in zip(pos, euler)]


class Route:
    """The movement track that carries a map's TgObjectiveAttachActor."""

    def __init__(self, p, payload, track):
        self.payload = p.exports[payload - 1][2]
        self.path = p.path_of(track).split("PersistentLevel.", 1)[1]
        self.keys = read_keys(p, track)
        frame = _of(p, track).get("MoveFrame")
        self.relative = bool(frame) and p.names[struct.unpack_from("<i", p.data, frame[1])[0]] == "IMF_RelativeToInitial"
        actor = read_tagged(p, payload)[0]
        self.location = actor.get("Location", (0.0, 0.0, 0.0))
        self.rotation = actor.get("Rotation", (0, 0, 0))
        stops = sorted({read_tagged(p, r)[0].get("m_fStopTime", 0.0) for r in range(1, len(p.exports) + 1)
                        if p.class_of(r) == "TgMissionObjective_Escort"
                        and read_tagged(p, r)[0].get("r_AttachedActor") == payload})
        self.checkpoints = {}  # key index -> checkpoint number
        for n, stop in enumerate(stops[:-1], 1):
            i = min(range(len(self.keys)), key=lambda k: abs(self.keys[k][0] - stop))
            if abs(self.keys[i][0] - stop) > 0.01:
                i = self._add_key(stop, n)
            self.checkpoints[i] = n

    def _add_key(self, t, checkpoint):
        """Push_IceFloe_P has a checkpoint between two route points; put one on the line there."""
        after = next((i for i, k in enumerate(self.keys) if k[0] > t), 0)
        if not after:
            raise ValueError(f"checkpoint {checkpoint} ({t} s) is outside the route")
        (t0, *a), (t1, *b) = self.keys[after - 1], self.keys[after]
        s = (t - t0) / (t1 - t0)
        self.keys.insert(after, (t, *(tuple(x + (y - x) * s for x, y in zip(u, v)) for u, v in zip(a, b))))
        return after

    def supported(self):
        """Tilted payloads would need a full 3D rotation of the route."""
        return not self.relative or not (self.rotation[0] % 65536 or self.rotation[2] % 65536)

    def _turn(self, v, sign):
        a = sign * self.rotation[1] * math.pi / 32768
        return (v[0] * math.cos(a) - v[1] * math.sin(a), v[0] * math.sin(a) + v[1] * math.cos(a), v[2])

    def world(self, offset):
        return tuple(a + b for a, b in zip(self._turn(offset, 1), self.location)) if self.relative else tuple(offset)

    def offset(self, world):
        return self._turn(tuple(a - b for a, b in zip(world, self.location)), -1) if self.relative else tuple(world)


def find_route(p):
    """The map's payload route, or None if it has no payload."""
    for ref in range(1, len(p.exports) + 1):
        if p.class_of(ref) not in ("SeqAct_Interp", "TgSeqAct_ObjectiveMatinee"):
            continue
        payload, data, group_name = 0, 0, ""
        links = _array(p, _of(p, ref)["VariableLinks"]) if "VariableLinks" in _of(p, ref) else []
        for link in links:
            for var in _refs(p, link, "LinkedVariables"):
                if p.class_of(var) == "InterpData":
                    data = var
                    continue
                obj = _get(p, _of(p, var), "ObjValue", "<i", 0)
                if obj > 0 and p.class_of(obj) == "TgObjectiveAttachActor":
                    payload, group_name = obj, _string(p, link, "LinkDesc")
        if not payload or not data:
            continue
        for group in _refs(p, _of(p, data), "InterpGroups"):
            props = _of(p, group)
            name = p.names[_get(p, props, "GroupName", "<i", 0)] if "GroupName" in props else "InterpGroup"
            for track in _refs(p, props, "InterpTracks"):
                if name == group_name and p.class_of(track) == "InterpTrackMove":
                    return Route(p, payload, track)
    return None


def write_markers(route, path):
    names = {0: "START", len(route.keys) - 1: "END",
             **{i: f"CHECKPOINT {n}" for i, n in route.checkpoints.items()}}
    write_points([route.world(k[1]) for k in route.keys], names, path)


def write_points(points, names, path):
    """One marker per route point, numbered 010, 020...; names: index -> what the point is"""
    write_notes([((i + 1) * STEP, xyz) for i, xyz in enumerate(points)],
                {(i + 1) * STEP: text for i, text in names.items()}, path)


def write_notes(markers, names, path):
    """A T3D file for UDK's File > Import. markers: [(number, xyz)]; names: number -> what the point is"""
    body, used = "", {}
    for number, (x, y, z) in order(markers):
        tag = f"Payload_{number:03d}"
        used[tag] = used.get(tag, 0) + 1
        name = tag if used[tag] == 1 else f"{tag}_{used[tag]}"  # copies share a tag, never a name
        text = tag + (f" - {names[number]}" if number in names else "")
        body += f"""      Begin Actor Class=Note Name={name} Archetype=Note'Engine.Default__Note'
         Text="{text}"
         Location=(X={x:.6f},Y={y:.6f},Z={z:.6f})
         Tag="{tag}"
         Name="{name}"
         ObjectArchetype=Note'Engine.Default__Note'
      End Actor
"""
    with open(path, "w", newline="\r\n") as f:
        f.write(f"Begin Map\n   Begin Level\n{body}   End Level\nBegin Surface\nEnd Surface\nEnd Map\n")


def _length(points):
    return sum(math.dist(a, b) for a, b in zip(points, points[1:]))


def order(markers):
    """[(number, xyz)] in route order; copies of a point go where they add the least detour."""
    route, copies = [], []
    for m in sorted(markers, key=lambda m: m[0]):
        (copies if route and route[-1][0] == m[0] else route).append(m)
    for m in copies:
        same = [i for i, r in enumerate(route) if r[0] == m[0]]
        spots = range(same[0], same[-1] + 2)
        at = min(spots, key=lambda i: _length([r[1] for r in route[:i] + [m] + route[i:]]))
        route.insert(at, m)
    return route


def _tilt(up, yaw):
    """(roll, pitch) in degrees that point a payload facing yaw along the up vector"""
    c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    ahead, side = up[0] * c + up[1] * s, up[1] * c - up[0] * s
    return math.degrees(math.atan2(side, math.hypot(ahead, up[2]))), math.degrees(math.atan2(-ahead, up[2]))


def follow_path(keys, own=None):
    """Makes the payload face and tilt along each stretch, and turn within EDGE units of a
    marker, by adding a key on both sides of it. own[k] is False for keys that stay as they are."""
    def heading(k):
        d = [q - p for p, q in zip(keys[k][1], keys[k + 1][1])]
        flat = math.hypot(d[0], d[1])
        return (math.degrees(math.atan2(d[1], d[0])) if flat > 1 else None), math.degrees(math.atan2(d[2], flat))

    def near(yaw, other):
        return yaw + 360 * round((other - yaw) / 360)  # never spin the long way round

    def beside(k, other, yaw, slope):
        a, b = keys[k], keys[other]
        length = math.dist(a[1], b[1])
        s = min(EDGE, length / 3) / length
        return (a[0] + (b[0] - a[0]) * s, tuple(p + (q - p) * s for p, q in zip(a[1], b[1])), (0.0, slope, yaw))

    out, last, yaw = [], len(keys) - 1, keys[0][2][2]
    for k, (t, xyz, euler) in enumerate(keys):
        if own and not own[k]:
            yaw = near(euler[2], yaw)
            out.append((t, xyz, (euler[0], euler[1], yaw)))
            continue
        yaw_in, slope_in = heading(k - 1) if k else heading(k)
        yaw_out, slope_out = heading(k) if k < last else (yaw_in, slope_in)
        yaw_in = near(yaw if yaw_in is None else yaw_in, yaw)
        yaw_out = near(yaw_in if yaw_out is None else yaw_out, yaw_in)
        if k:
            out.append(beside(k, k - 1, yaw_in, slope_in))
        yaw = (yaw_in + yaw_out) / 2
        up = [0.0, 0.0, 0.0]
        for turn, slope in ((yaw_in, slope_in), (yaw_out, slope_out)):
            h, p = math.radians(turn), math.radians(slope)
            up = [u + v for u, v in zip(up, (-math.sin(p) * math.cos(h), -math.sin(p) * math.sin(h), math.cos(p)))]
        roll, pitch = _tilt(up, yaw)
        out.append((t, xyz, (roll, pitch, yaw) if k else euler))
        if k < last:
            out.append(beside(k, k + 1, yaw_out, slope_out))
        yaw = yaw_out
    return out


def new_keys(route, markers):
    """Track keys for the markers, or None when nothing was changed. Raises ValueError."""
    points = order(markers)
    old = {(i + 1) * STEP: route.world(k[1]) for i, k in enumerate(route.keys)}
    kept = [n in old and math.dist(xyz, old[n]) <= MOVED for n, xyz in points]
    if len(points) == len(old) and all(kept):
        return None
    if not points or not kept[0] or points[0][0] != STEP:
        raise ValueError(f"{label(0)} marks where the payload starts; it must stay where it is")

    # Sections run from checkpoint to checkpoint and keep their total time.
    fixed = [0] + sorted(route.checkpoints) + [len(old) - 1]
    at = []
    for i in fixed:
        found = [k for k, m in enumerate(points) if m[0] == (i + 1) * STEP]
        if not found:
            raise ValueError(f"{label(i)} is a checkpoint or the end of the route; it cannot be deleted")
        at.append(found[-1])
    if at[-1] != len(points) - 1 or at != sorted(at):
        raise ValueError("the last marker must be the end of the route")

    times = [0.0] * len(points)
    for (a, b), (ka, kb) in zip(zip(at, at[1:]), zip(fixed, fixed[1:])):
        t0, t1 = route.keys[ka][0], route.keys[kb][0]
        same = all(kept[a:b + 1]) and [m[0] for m in points[a:b + 1]] == list(range((ka + 1) * STEP, (kb + 1) * STEP + 1, STEP))
        total, done = _length([m[1] for m in points[a:b + 1]]), 0.0
        for k in range(a, b + 1):
            if k > a:
                done += math.dist(points[k - 1][1], points[k][1])
            times[k] = route.keys[points[k][0] // STEP - 1][0] if same else t0 + (t1 - t0) * done / total
    if any(b - a < 0.05 for a, b in zip(times, times[1:])):
        raise ValueError("two markers are almost on top of each other")

    offsets = [route.keys[n // STEP - 1][1] if ok else route.offset(xyz) for (n, xyz), ok in zip(points, kept)]
    out, own, yaw = [], [], route.keys[0][2][2]
    for k, xyz in enumerate(offsets):
        n = points[k][0]
        around = [j for j in (k - 1, k, k + 1) if 0 <= j < len(points)]
        own.append(not all(kept[j] and points[j][0] == n + (j - k) * STEP for j in around))
        if not own[-1]:
            roll, pitch, turn = route.keys[n // STEP - 1][2]
        else:  # face along the route; the longer neighbouring stretch counts more
            d = [b - a for a, b in zip(offsets[around[0]], offsets[around[-1]])]
            flat = math.hypot(d[0], d[1])
            roll, pitch = 0.0, math.degrees(math.atan2(d[2], flat))
            turn = math.degrees(math.atan2(d[1], d[0])) if flat > 1 else yaw
        yaw = turn + 360 * round((yaw - turn) / 360)  # never spin the long way round
        out.append((times[k], xyz, (roll, pitch, yaw)))
    return follow_path(out, own)


def markers_in(actors):
    """actors: name -> (class, properties, ref), as from map_changes.actors()"""
    out = {}
    for name, (cls, props, _ref) in actors.items():
        m = MARKER.match(str(props.get("Tag", ""))) if cls == "Note" else None
        if m:
            number = int(m.group(1)) * (STEP if len(m.group(1)) < 3 else 1)
            out[name] = (number, props.get("Location", (0.0, 0.0, 0.0)))
    return out


def track_lines(path, keys, location=(0.0, 0.0, 0.0), yaw=0.0):
    """Placement lines for a route. Keys relative to location and yaw (radians) become map
    coordinates: the game re-anchors a relative track on every restart, which makes the payload lean."""
    c, s = math.cos(yaw), math.sin(yaw)
    out = [f"route {path}", "frame world"]
    for t, (x, y, z), (roll, pitch, turn) in keys:
        v = (t, location[0] + x * c - y * s, location[1] + x * s + y * c, location[2] + z,
             roll, pitch, turn + math.degrees(yaw))
        out.append("key " + " ".join(f"{n:.4f}" for n in v))
    return out


def lines(route, keys):
    if not route.relative:
        return track_lines(route.path, keys)
    return track_lines(route.path, keys, route.location, route.rotation[1] * math.pi / 32768)
