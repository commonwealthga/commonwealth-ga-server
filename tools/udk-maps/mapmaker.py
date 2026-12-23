#!/usr/bin/env python3
"""Edit an existing Global Agenda map in UDK and put it back in the game under a new name.

  mapmaker.py open  <Map> <NewMap>   make <NewMap>.udk, an editing copy of a shipped map
  mapmaker.py check <NewMap>         list what was edited so far; changes nothing
  mapmaker.py route <NewMap>         write the payload's route as markers to import in UDK
  mapmaker.py payload <NewMap>       replace the capture points with a payload; writes a first route as markers
  mapmaker.py build <NewMap>         build the edited map and install it as <NewMap>

Paths come from mapmaker.json next to this script (see mapmaker.example.json).
On Windows, leave "launch" and "env" empty. build needs the server DLL in the
server folder; it starts the server briefly and stops it again.
"""
import argparse
import json
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import time

from gapkg import Package, index_packages
import map_changes
import payload
import transplant

HERE = os.path.dirname(os.path.abspath(__file__))
COOKED = os.path.join("tggame", "CookedPC")  # maps are in Maps, DLC/Maps, Old/Maps
MAPS = os.path.join(COOKED, "Maps")
INSTALL = os.path.join(MAPS, "TestMapsCHUK")
TIMEOUT = 300
CONFIG_COLUMNS = "map_object_id, column_name, value, variant_group, variant_id, weight"


def load_config():
    path = os.path.join(HERE, "mapmaker.json")
    if not os.path.exists(path):
        sys.exit(f"copy mapmaker.example.json to {path} and fill in your paths")
    with open(path) as f:
        cfg = json.load(f)
    for key in ("client", "server", "udk"):
        if not os.path.isdir(cfg[key]):
            sys.exit(f"mapmaker.json: {key} folder not found: {cfg[key]}")
    if " " in cfg["work"]:
        sys.exit("mapmaker.json: the work folder must not contain spaces")
    return cfg


def map_name(text):
    if not re.fullmatch(r"\w+", text, re.A):
        raise argparse.ArgumentTypeError("use only letters, digits and _")
    return text


def installed(root, name):
    """Every map file with this name in a game folder."""
    want = name.lower() + ".ut3"
    return [os.path.join(d, f) for d, _, files in os.walk(os.path.join(root, COOKED))
            for f in files if f.lower() == want]


def game_path(path):
    """Path as the game sees it: Wine maps / to Z:"""
    return path if os.name == "nt" else "Z:" + path.replace("/", "\\")


def stop(proc, marker):
    """Stop the server started by save_map, and only that one."""
    if os.name == "nt":
        proc.kill()
        proc.wait()
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    for sig in (signal.SIGTERM, signal.SIGKILL):
        for pid in filter(str.isdigit, os.listdir("/proc")):
            try:
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    if marker.encode() in f.read() and int(pid) != os.getpid():
                        os.kill(int(pid), sig)
            except (OSError, ValueError):
                pass
        time.sleep(2)
    proc.wait()


def save_map(cfg, base, folder, placements=None):
    """Have the game load a map, apply placements and save it into folder."""
    os.makedirs(folder, exist_ok=True)
    out = os.path.join(folder, f"mapsave_{base}{'_placed' if placements else ''}.ut3")
    log = os.path.join(folder, "mapsave.txt")
    for old in (out, log):  # results of an earlier run in our own work folder
        if os.path.exists(old):
            os.remove(old)
    logdir = "-logdir=" + game_path(folder)
    cmd = cfg.get("launch", []) + [
        os.path.join(cfg["server"], "Binaries", "GlobalAgenda.exe"), "server",
        "Dome3_VR_Arena_P?Game=TgGame.TgGame_Mission", "-nolog", "-noconsole", "-unattended",
        "-port=19777", "-seekfreeloading", "-tcp=19300", "-nullrhi", "-ipcport=19999",
        "-instanceid=999999", "-dbpath=" + game_path(cfg["database"]), logdir, "-mapsavetest=" + base]
    if placements:
        cmd.append("-mapplace=" + game_path(placements))
    print(f"running the game to save {base}...", flush=True)
    with open(os.path.join(folder, "game-output.txt"), "wb") as output:
        proc = subprocess.Popen(cmd, env={**os.environ, **cfg.get("env", {})}, stdin=subprocess.DEVNULL,
                                stdout=output, stderr=output, start_new_session=os.name != "nt")
        text, start = "", time.time()
        try:
            while time.time() - start < TIMEOUT:
                running = proc.poll() is None
                if os.path.exists(log):
                    with open(log, errors="replace") as f:
                        text = f.read()
                if re.search(r"SavePackage returned \d|FAILED", text) or not running:
                    break
                time.sleep(1)
        finally:
            stop(proc, logdir)
    if "SavePackage returned 1" not in text or not os.path.exists(out):
        sys.exit(f"the game did not save the map. Log {log}:\n{text or '(empty: is the current DLL installed?)'}")
    return out


def project_file(cfg, name):
    return os.path.join(cfg["work"], name, "project.json")


def load_project(cfg, name):
    path = project_file(cfg, name)
    if not os.path.exists(path):
        sys.exit(f"no project called {name}; start with: mapmaker.py open <Map> {name}")
    with open(path) as f:
        return json.load(f)


def cmd_open(cfg, args):
    base = args.map
    edited = os.path.join(cfg["udk"], "UDKGame", "Content", "Maps", "GlobalAgenda", args.new + ".udk")
    if os.path.exists(edited) or os.path.exists(project_file(cfg, args.new)):
        sys.exit(f"{args.new} already exists; choose another name")
    for root in (cfg["server"], cfg["client"]):
        if installed(root, args.new):
            sys.exit(f"the game already has a map called {args.new}; choose another name")
    if not installed(cfg["server"], base):
        sys.exit(f"the server has no map called {base}")
    original = os.path.join(cfg["work"], "originals", f"mapsave_{base}.ut3")
    if not os.path.exists(original):
        saved = save_map(cfg, base, os.path.join(cfg["work"], args.new))
        os.makedirs(os.path.dirname(original), exist_ok=True)
        os.replace(saved, original)
    for script in (["prepare_packages.py", "--game", cfg["client"], "--udk", cfg["udk"], "--map", original],
                   ["open_map.py", original, edited]):
        if script[0] == "open_map.py":
            os.makedirs(os.path.dirname(edited), exist_ok=True)
        subprocess.run([sys.executable, os.path.join(HERE, script[0])] + script[1:], check=True)
    os.makedirs(os.path.dirname(project_file(cfg, args.new)), exist_ok=True)
    with open(project_file(cfg, args.new), "w") as f:
        json.dump({"map": base, "original": original, "edited": edited}, f, indent=2)
    print(f"\nOpen this file in UDK, edit and save it:\n  {edited}\nThen run: mapmaker.py build {args.new}")


def find_changes(cfg, project):
    lines, skipped = map_changes.compare(project["original"], project["edited"],
                                         index_packages(cfg["client"]), project["map"], project.get("ignore", ()),
                                         project.get("payload"))
    if project.get("ignore"):
        print(f"  (ignoring {len(project['ignore'])} actors listed in project.json)")
    shown = [x for x in lines if x.split()[0] not in ("key", "script", "frame")]
    for line in shown[:40]:
        print("  " + line)
    if len(shown) > 40:
        print(f"  ... and {len(shown) - 40} more")
    for s in skipped:
        print("  NOT INCLUDED:", s)
    print(map_changes.summary(lines))
    return lines


def verify(cfg, project, built, lines):
    """The built map must differ from the original by exactly the requested changes."""
    # A replaced capture point is deleted from the level.
    lines = lines + [f"delete {x.split()[1]}" for x in lines if x.startswith("replace ")]
    got, _ = map_changes.compare(project["original"], built, index_packages(cfg["client"]), project["map"])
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
    if project.get("payload"):
        problems += transplant.problems(built_pkg, project["payload"]["map"], lines)
    if problems:
        sys.exit(f"the built map does not match the edits, so it was not installed: {built}\n  " + "\n  ".join(problems[:20]))


def cmd_route(cfg, args):
    project = load_project(cfg, args.new)
    route = payload.find_route(Package(project["original"]))
    if not route or not route.supported():
        sys.exit(f"{project['map']} has no payload route that can be edited")
    path = os.path.join(cfg["work"], args.new, "payload_route.t3d")
    payload.write_markers(route, path)
    print(f"{len(route.keys)} markers -> {path}\n"
          f"In UDK, open {args.new} and use File > Import (into the existing map) with this file.")


def cmd_payload(cfg, args):
    project = load_project(cfg, args.new)
    base = Package(project["original"])
    if payload.find_route(base):
        sys.exit(f"{project['map']} already has a payload; use: mapmaker.py route {args.new}")
    found = installed(cfg["client"], args.donor)
    if not found or not installed(cfg["server"], args.donor):
        sys.exit(f"{args.donor} must be in both game folders")
    try:
        donor = transplant.Donor(Package(found[0]))
        points, stops = transplant.draft(base)
        if len(stops) != len(donor.escorts):
            sys.exit(f"{project['map']} has {len(stops)} capture points, {args.donor} has {len(donor.escorts)} stages")
    except ValueError as e:
        sys.exit(str(e))
    path = os.path.join(cfg["work"], args.new, "payload_route.t3d")
    names = {0: "START", stops[-1]: "END", **{i: f"CHECKPOINT {n}" for n, i in enumerate(stops[:-1], 1)}}
    payload.write_points(points, names, path)
    project["payload"] = {"map": args.donor, "donor": found[0],
                          "numbers": [(i + 1) * payload.STEP for i in [0] + stops]}
    with open(project_file(cfg, args.new), "w") as f:
        json.dump(project, f, indent=2)
    print(f"{len(points)} markers -> {path}\n"
          f"In UDK, open {args.new} and use File > Import (into the existing map) with this file.\n"
          f"The START, CHECKPOINT and END markers can be moved but not deleted. Play the map as TgGame.TgGame_Escort.")


def copy_object_config(cfg, base, new):
    if not cfg.get("database"):
        return
    db = sqlite3.connect(cfg["database"], timeout=10)
    try:
        with db:
            db.execute("BEGIN IMMEDIATE")
            have = db.execute("SELECT COUNT(*) FROM map_object_config WHERE map_name = ?", (new,)).fetchone()[0]
            if have:
                print(f"object config: kept the {have} rows {new} already has")
                return
            n = db.execute(
                f"INSERT INTO map_object_config ({CONFIG_COLUMNS}, map_name) SELECT {CONFIG_COLUMNS}, ? "
                "FROM map_object_config WHERE map_name = ? ORDER BY id", (new, base)).rowcount
            print(f"object config: copied {n} rows from {base}")
    finally:
        db.close()


def cmd_build(cfg, args):
    project = load_project(cfg, args.new)
    lines = find_changes(cfg, project)
    if project.get("payload") and not any(x.startswith("take ") for x in lines):
        sys.exit("the payload cannot be added yet; see NOT INCLUDED above")
    if not lines:
        sys.exit("nothing to build")
    # Only replace a file that this tool installed before.
    targets = [os.path.join(cfg[r], INSTALL, args.new + ".ut3") for r in ("server", "client")]
    for root in ("server", "client"):
        for path in installed(cfg[root], args.new):
            if not project.get("installed") or path not in targets:
                sys.exit(f"{path} was not made by this project; not replacing it")
    folder = os.path.join(cfg["work"], args.new)
    placements = os.path.join(folder, "changes.txt")
    with open(placements, "w") as f:
        f.write("\n".join(lines) + "\n")
    built = save_map(cfg, project["map"], folder, placements)
    verify(cfg, project, built, lines)
    print("built map checked: it contains exactly these edits")
    if args.no_install:
        print(f"not installed: {built}")
        return
    project["installed"] = True
    with open(project_file(cfg, args.new), "w") as f:
        json.dump(project, f, indent=2)
    for path in targets:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        shutil.copyfile(built, path + ".tmp")
        os.replace(path + ".tmp", path)
        print("installed", path)
    copy_object_config(cfg, project["map"], args.new)
    print(f"done: load the map as {args.new}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("open")
    p.add_argument("map", type=map_name)
    p.add_argument("new", type=map_name)
    p = sub.add_parser("check")
    p.add_argument("new", type=map_name)
    p = sub.add_parser("route")
    p.add_argument("new", type=map_name)
    p = sub.add_parser("payload")
    p.add_argument("new", type=map_name)
    p.add_argument("--from", dest="donor", type=map_name, default="push_Ravine_P", help="map to take the payload from")
    p = sub.add_parser("build")
    p.add_argument("new", type=map_name)
    p.add_argument("--no-install", action="store_true", help="build and check only")
    args = ap.parse_args()
    cfg = load_config()
    if args.command == "open":
        cmd_open(cfg, args)
    elif args.command == "route":
        cmd_route(cfg, args)
    elif args.command == "payload":
        cmd_payload(cfg, args)
    elif args.command == "check":
        find_changes(cfg, load_project(cfg, args.new))
    else:
        cmd_build(cfg, args)


if __name__ == "__main__":
    main()
