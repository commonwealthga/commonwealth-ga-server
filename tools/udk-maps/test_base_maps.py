#!/usr/bin/env python3
"""Test which game maps can be used as a base for editing; writes one JSON line per map.

  test_base_maps.py <settings.json> <results.jsonl> <Map> [<Map> ...]

For each map: save it with the game, make the UDK copy, check that the untouched copy
shows no edits, build it with a small edit of every kind, verify, and have the game read
the result back. Saved originals are kept in "originals". With "payload": true in the
settings, the map instead gets a payload on its drafted route, and an editing copy of
that version must show the same changes again. Settings:
{wine, game, client, database, home, originals, work, prefixes: [one per parallel run]}
"""
import json
import os
import queue
import shutil
import sys
import threading
import time

import check_changes
import map_changes
import mapkit
import payload
import transplant
from gapkg import Package, index_packages, read_tagged
from sandbox import Sandbox


LOCK = threading.Lock()


def sample_edits(p, game):
    """A move, a scale, a delete and an added mesh on ordinary static meshes, and a changed payload route."""
    placed, usable = map_changes.level_actors(p), []
    for name, (cls, props, ref) in sorted(map_changes.actors(p).items()):
        part = props.get("StaticMeshComponent")
        if cls != "StaticMeshActor" or ref not in placed or not isinstance(part, int) or "Location" not in props:
            continue
        mesh = read_tagged(p, part)[0].get("StaticMesh", 0)
        if mesh < 0 and p.path_of(mesh).split(".")[0].lower() in game:
            usable.append((name, props["Location"], p.path_of(mesh)))
    if len(usable) < 3:
        raise ValueError("fewer than three ordinary static meshes")
    (a, at, mesh), (b, _, _), (c, _, _) = usable[0], usable[len(usable) // 2], usable[-1]
    where = "%.4f %.4f %.4f" % (at[0] + 64, at[1], at[2] + 32)
    lines = [f"move {a} {where} 0 8192 0", f"scale {b} 1.5000 1.5000 1.5000", f"delete {c}",
             f"mesh {mesh} {where} 0 0 0 1.0000 1.0000 1.0000"]
    route = payload.find_route(p)
    if route and route.supported():  # lift every other point and drop one
        keys = [(t, (x, y, z + 16 * (i % 2)), turn) for i, (t, (x, y, z), turn) in enumerate(route.keys)]
        lines += payload.lines(route, keys[:1] + keys[2:])
    return lines


def with_markers(points, run):
    """run() as if the edited copy held these markers: only UDK can import them"""
    real = payload.markers_in
    payload.markers_in = lambda _actors: {f"Payload_{i}": m for i, m in enumerate(points)}
    try:
        return run()
    finally:
        payload.markers_in = real


def test_payload(base, s, box, game):
    r, job, step = {"map": base}, os.path.join(s["work"], base), "prepare"
    os.makedirs(job, exist_ok=True)
    try:
        original = os.path.join(s["originals"], mapkit.saved_name(base, False))
        plant = mapkit.plant_from({"payload": {}, "game": s["client"]})
        info = mapkit.prepare(original, base, "CM_Test", s["client"], os.path.join(job, "kit"), plant)
        plant["numbers"] = info["numbers"]
        points = [((i + 1) * payload.STEP, xyz) for i, xyz in enumerate(transplant.draft(Package(original))[0])]
        r["markers"] = len(points)
        step, edited = "compare", os.path.join(job, "kit", "CM_Test.udk")
        with LOCK:
            lines, skipped = with_markers(points, lambda: map_changes.compare(original, edited, game, base, (), plant))
        if skipped or not any(x.startswith("take ") for x in lines):
            raise ValueError(f"no payload: {skipped[:5]}")
        step = "check"
        lines = sample_edits(Package(original), game) + lines
        bad = check_changes.problems(lines, Package(original), game, base, plant)
        if bad:
            raise ValueError("; ".join(bad[:5]))
        step, start = "build", time.time()
        changes = os.path.join(job, "changes.txt")
        with open(changes, "w") as f:
            f.writelines(x + "\n" for x in lines)
        built = box.save(base, job, changes)
        r["build_s"] = round(time.time() - start)
        step = "verify"
        bad = mapkit.verify(original, built, base, s["client"], lines, plant)
        if bad:
            raise ValueError("; ".join(bad[:5]))
        step = "continue"
        mapkit.prepare(original, base, "CM_Again", s["client"], os.path.join(job, "again"), plant, built,
                       [[n, *xyz] for n, xyz in points])
        edited = os.path.join(job, "again", "CM_Again.udk")
        with LOCK:
            again, skipped = with_markers(points, lambda: map_changes.compare(original, edited, game, base, (), plant))
        if skipped or sorted(again) != sorted(lines):
            raise ValueError(f"differs: {(skipped + sorted(set(again) ^ set(lines)))[:6]}")
        step = "read back"
        want = base.lower() + ".ut3"
        shipped = [os.path.relpath(os.path.join(d, f), s["game"]) for d, _, files
                   in os.walk(os.path.join(s["game"], "tggame", "CookedPC")) for f in files if f.lower() == want]
        box.save(base, job, replace=[(built, path) for path in shipped])
        r["ok"] = True
    except Exception as e:
        r.update(ok=False, step=step, error=f"{type(e).__name__}: {e}"[:900])
    shutil.rmtree(job)
    return r


def test(base, s, box, game):
    r, job = {"map": base}, os.path.join(s["work"], base)
    os.makedirs(job, exist_ok=True)
    step = "save"
    try:
        start = time.time()
        original = os.path.join(s["originals"], mapkit.saved_name(base, False))
        if not os.path.exists(original):
            shutil.move(box.save(base, job), original)
        r["save_s"], r["mb"] = round(time.time() - start), round(os.path.getsize(original) / 1e6)
        step = "prepare"
        info = mapkit.prepare(original, base, "CM_Test", s["client"], os.path.join(job, "kit"))
        r.update(packages=info["packages"], package_mb=round(info["bytes"] / 1e6), route=info["route"],
                 unresolved=info["unresolved"])
        step = "compare"
        # Not mapkit.compare(): that takes only files UDK has saved.
        lines, skipped = map_changes.compare(original, os.path.join(job, "kit", "CM_Test.udk"), game, base)
        if lines or skipped:
            raise ValueError(f"the untouched copy shows edits: {(lines + skipped)[:5]}")
        step = "check"
        p = Package(original)
        lines = sample_edits(p, game)
        bad = check_changes.problems(lines, p, game, base)
        if bad:
            raise ValueError("; ".join(bad))
        step, start = "build", time.time()
        changes = os.path.join(job, "changes.txt")
        with open(changes, "w") as f:
            f.writelines(x + "\n" for x in lines)
        built = box.save(base, job, changes)
        r["build_s"] = round(time.time() - start)
        step = "verify"
        bad = mapkit.verify(original, built, base, s["client"], lines)
        if bad:
            raise ValueError("; ".join(bad[:5]))
        step = "read back"
        want = base.lower() + ".ut3"
        shipped = [os.path.relpath(os.path.join(d, f), s["game"]) for d, _, files
                   in os.walk(os.path.join(s["game"], "tggame", "CookedPC")) for f in files if f.lower() == want]
        box.save(base, job, replace=[(built, path) for path in shipped])
        r["ok"] = True
    except Exception as e:
        r.update(ok=False, step=step, error=f"{type(e).__name__}: {e}"[:600])
    shutil.rmtree(job)
    return r


def main():
    with open(sys.argv[1]) as f:
        s = json.load(f)
    game, todo, lock = index_packages(s["client"]), queue.Queue(), threading.Lock()
    for base in sys.argv[3:]:
        todo.put(base)

    def work(n, prefix):
        box = Sandbox(f"ga-maptest-{n}", s["wine"], s["game"], prefix, s["home"], s["database"])
        while True:
            try:
                base = todo.get_nowait()
            except queue.Empty:
                return
            r = (test_payload if s.get("payload") else test)(base, s, box, game)
            with lock, open(sys.argv[2], "a") as f:
                f.write(json.dumps(r) + "\n")

    runs = [threading.Thread(target=work, args=x) for x in enumerate(s["prefixes"])]
    for t in runs:
        t.start()
    for t in runs:
        t.join()


if __name__ == "__main__":
    main()
