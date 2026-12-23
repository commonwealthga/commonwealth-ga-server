"""Runs the game in a locked-down container to save or build a map.

The container has no network, no privileges and a read-only file system. It can write
only to its Wine prefix and the job folder, and never sees server.db or the uploaded file.
"""
import os
import subprocess
import time

import mapkit

IMAGE = "ga-server:latest"
LABEL = "ga-map-builder"


class Sandbox:
    """wine: folder of the Wine build; game: server game folder; prefix: Wine prefix used
    by this sandbox alone; database: folder with a content-only content.db."""

    def __init__(self, name, wine, game, prefix, home, database, memory="3g", timeout=300,
                 image=IMAGE, cpuset=""):
        self.name, self.wine, self.game, self.prefix, self.image = name, wine, game, prefix, image
        self.home, self.database, self.memory, self.timeout = home, database, memory, timeout
        self.cpuset = cpuset

    def _remove(self):
        subprocess.run(["docker", "rm", "-f", self.name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def save(self, base, job, changes=None, replace=(), on_line=None, check=None):
        """Save the base map, with changes if given, into the job folder; returns the file.
        replace: (file, path in the game folder) pairs shown to the game instead of its own.
        on_line gets each finished line of the game's log; check is called every second and may raise to stop."""
        out, log = os.path.join(job, mapkit.saved_name(base, changes)), os.path.join(job, "mapsave.txt")
        for old in (out, log):
            if os.path.exists(old):
                os.remove(old)
        mounts = [f"{self.wine}:{self.wine}:ro", f"{self.game}:{self.game}:ro", f"{self.prefix}:/prefix",
                  f"{self.home}:/buildhome", f"{self.database}:/db", f"{job}:/job"]
        mounts += [f"{changes}:/in/changes.txt:ro"] if changes else []
        mounts += [f"{ours}:{os.path.join(self.game, path)}:ro" for ours, path in replace]
        env = {"HOME": "/buildhome", "WINEPREFIX": "/prefix", "WINEDEBUG": "-all",
               "WINEDLLOVERRIDES": "version=n,b;mscoree,mshtml="}
        binaries = os.path.join(self.game, "Binaries")
        cmd = ["docker", "run", "-d", "--name", self.name, "--label", LABEL, "--init", "--network", "none", "--read-only",
               "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit", "256",
               "--memory", self.memory, "--memory-swap", self.memory, "--cpus", "1", "--cpu-shares", "128",
               "--user", f"{os.getuid()}:{os.getgid()}", "--shm-size", "512m", "--tmpfs", "/tmp:size=256m,mode=1777"]
        cmd += ["--cpuset-cpus", self.cpuset] if self.cpuset else []
        cmd += [x for m in mounts for x in ("-v", m)] + [x for k, v in env.items() for x in ("-e", f"{k}={v}")]
        cmd += ["-w", binaries, self.image, "xvfb-run", "-a", os.path.join(self.wine, "bin", "wine"),
                os.path.join(binaries, "GlobalAgenda.exe")]
        cmd += mapkit.game_args(base, 19777, 19300, 19999, r"Z:\db\content.db", r"Z:\job",
                                r"Z:\in\changes.txt" if changes else None)
        self._remove()  # left over from a worker that was stopped
        try:
            subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
            text, shown, end, why = "", 0, time.monotonic() + self.timeout, "took too long"
            while time.monotonic() < end:
                state = subprocess.run(["docker", "inspect", "-f", "{{.State.Running}}", self.name],
                                       capture_output=True, text=True).stdout.strip()
                if os.path.exists(log):
                    with open(log, errors="replace") as f:
                        text = f.read()
                    whole = text.split("\n")[:-1]
                    for line in whole[shown:] if on_line else ():
                        on_line(line)
                    shown = len(whole)
                if mapkit.SAVED.search(text):
                    why = "could not save the map"
                    break
                if state != "true":
                    why = "stopped unexpectedly"
                    break
                if check:
                    check()
                time.sleep(1)
        finally:
            self._remove()
        if "SavePackage returned 1" not in text or not os.path.exists(out):
            raise ValueError(f"the game {why}: " + " | ".join(text.splitlines()[-3:]))
        return out
