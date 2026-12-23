#!/usr/bin/env python3
"""Runs map jobs for the website, each step in its own locked-down container.

  map_worker.py run    <config.json>
  map_worker.py submit <config.json> prepare <Map> <CM_Name>
  map_worker.py submit <config.json> compare <Map> <edited.udk>
  map_worker.py submit <config.json> build   <Map> <CM_Name> <changes.txt>     (follows the job)

The website and the worker share two folders and nothing else:

  inbox/<id>/request.json   written by the website as inbox/.<id>/ and renamed when complete
  inbox/<id>/edited.udk     only for compare
  inbox/<id>/source.ut3     only for prepare with "version": that finished version
  inbox/<id>.cancel         created by the website to cancel a job
  outbox/<id>/events.jsonl  progress, one JSON object per line; mount the outbox read-only
  outbox/<id>/result.json   the outcome, written before the last event
  outbox/<id>/<files>       listed in result.json; removed after keep_days
  outbox/bases.json         the maps that can be edited, from base_maps.json
  outbox/worker.json        {"at", "running", "waiting"}, renewed every few seconds

Requests: {"kind": "prepare", "map", "name", "version"?: number, "markers"?: [[number, x, y, z]...]}
        | {"kind": "compare", "map", "ignore": [...]} | {"kind": "build", "map", "name", "changes": [...]}
A project that gets a payload adds "payload": {"numbers": [...]} to each, with the numbers from its first
prepare's result, or {} for that first prepare. "version" makes a copy that starts from source.ut3;
"markers" are that version's, from its compare's result.

Events have "seq" (1, 2, 3...; use it as the server-sent event id, so a browser can resume), "at" and "type":
  queued {ahead}, waiting {text}, started {steps: [{id, text}]}, step {step, expected_s},
  detail {step, text}, restarted, done, failed {error}, cancelled
A second "started" means the worker was restarted and the steps begin again.
A reader ignores a last line without a newline. The last three types end the stream.

Results: {"ok": true, "kind", "files": [{name, bytes, sha256}], ...} or
         {"ok": false, "kind", "error", "fault": "upload" | "server" | "cancelled", "detail"}
"""
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import zipfile

from sandbox import LABEL, Sandbox

HERE = os.path.dirname(os.path.abspath(__file__))
ID = re.compile(r"[0-9a-f\-]{8,40}", re.A)
NAME = re.compile(r"CM_[A-Za-z0-9_]{1,40}", re.A)
MAX_UPLOAD, MAX_SOURCE, MAX_REQUEST, MAX_ANSWER = 100 << 20, 200 << 20, 2 << 20, 1 << 20
ATTEMPTS = 2  # a job that takes the worker down with it is not tried forever
FINAL = ("done", "failed", "cancelled")
STEPS = {
    "prepare": [("convert", "Making your editing copy"), ("pack", "Packing the download")],
    "compare": [("receive", "Checking the file"), ("compare", "Finding your changes")],
    "build": [("check", "Checking the changes"), ("build", "Building the map in the game"),
              ("verify", "Checking the finished map"), ("finish", "Preparing the map file")],
}
GAME_LOG = [  # what the game's log means to a mapper
    ("begin map=", "The game is running and loads the original map"), ("loaded pkg=", "Original map loaded"),
    ("saving world=", "Saving the new map"), ("SavePackage returned 1", "Map saved"),
]


class Failed(Exception):
    def __init__(self, error, fault="server", detail=""):
        super().__init__(error)
        self.error, self.fault, self.detail = error, fault, detail


class Cancelled(Exception):
    pass


class Stopping(Exception):
    """The worker is shutting down; the job runs again after the restart."""


def read_file(path, limit):
    """Bytes of an ordinary file. Links are refused: others can write to these folders."""
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with open(fd, "rb") as f:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise OSError("not an ordinary file")
        data = f.read(limit + 1)
    if len(data) > limit:
        raise OSError("the file is too large")
    return data


def write_json(path, value):
    with open(path + ".tmp", "w") as f:
        json.dump(value, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace(path + ".tmp", path)


class Events:
    def __init__(self, path):
        self.path, self.rows = path, []
        if os.path.exists(path):
            with open(path, "rb") as f:
                data = f.read()
            whole = data[:data.rfind(b"\n") + 1]
            if len(whole) < len(data):  # stopped in the middle of a line
                os.truncate(path, len(whole))
            self.rows = [json.loads(x) for x in whole.splitlines()]

    def add(self, kind, **more):
        row = {"seq": len(self.rows) + 1, "at": round(time.time(), 1), "type": kind, **more}
        with open(self.path, "a") as f:
            f.write(json.dumps(row) + "\n")
        self.rows.append(row)

    def count(self, kind):
        return sum(r["type"] == kind for r in self.rows)


class Job:
    def __init__(self, worker, name):
        self.w, self.id = worker, name
        self.inbox, self.out = os.path.join(worker.inbox, name), os.path.join(worker.outbox, name)
        self.work = os.path.join(worker.work, "jobs", name)
        os.makedirs(self.out, exist_ok=True)
        self.events, self.ahead = Events(os.path.join(self.out, "events.jsonl")), None
        self.step_id, self.files, self.request, self.bad = "", [], {}, ""
        try:
            if os.path.islink(self.inbox):
                raise ValueError("the job folder is a link")
            self.request = self._valid(json.loads(read_file(os.path.join(self.inbox, "request.json"), MAX_REQUEST)))
        except (OSError, ValueError, TypeError, KeyError, RecursionError) as e:
            self.bad = f"{type(e).__name__}: {e}"
        self.kind = self.request.get("kind", "")

    def _valid(self, r):
        kind, base = r["kind"], r["map"]
        if kind not in STEPS or not isinstance(base, str) or not self.w.bases.get(base, {}).get("offered"):
            raise ValueError("unknown job or map")
        out = {"kind": kind, "map": base}
        if kind != "compare":
            if not NAME.fullmatch(r["name"]):
                raise ValueError("bad map name")
            out["name"] = r["name"]
        rows = r.get("ignore", []) if kind == "compare" else r["changes"] if kind == "build" else []
        if not isinstance(rows, list) or len(rows) > 5000 or not all(isinstance(x, str) and len(x) < 1000 for x in rows):
            raise ValueError("bad list")
        if any(re.search(r"[^\x20-\x7e]", x) for x in rows):
            raise ValueError("bad characters")
        out["rows"] = rows

        def whole(v, low, high):
            return type(v) is int and low <= v <= high

        plant = r.get("payload")
        if plant is not None:
            if not isinstance(plant, dict):
                raise ValueError("bad payload")
            numbers = plant.get("numbers", [])
            if not self.w.bases[base].get("payload") or not isinstance(numbers, list) or len(numbers) > 10 \
                    or not all(whole(n, 1, 10 ** 6) for n in numbers) or numbers != sorted(set(numbers)):
                raise ValueError("bad payload")
            if not numbers and (kind == "compare" or r.get("version") is not None):
                raise ValueError("payload numbers are missing")
            out["payload"] = {"numbers": numbers} if numbers else {}
        if kind == "prepare" and r.get("version") is not None:
            marks = r.get("markers") or []
            if not whole(r["version"], 1, 10 ** 6) or not isinstance(marks, list) or len(marks) > 5000 or not all(
                    isinstance(m, list) and len(m) == 4 and whole(m[0], 0, 10 ** 6)
                    and all(type(v) in (int, float) and abs(v) < 1e6 for v in m[1:]) for m in marks):
                raise ValueError("bad version")
            if plant is not None and not marks:
                raise ValueError("payload markers are missing")
            out.update(version=r["version"], markers=marks)
        return out

    def check(self):
        if self.w.stopping.is_set():
            raise Stopping()
        if os.path.lexists(self.inbox + ".cancel"):
            raise Cancelled()

    def step(self, name):
        self.check()
        self.step_id, self.started = name, time.monotonic()
        self.events.add("step", step=name, expected_s=self.w.expected(self.kind, name, self.request["map"]))

    def step_done(self):
        self.w.took(self.kind, self.step_id, self.request["map"], time.monotonic() - self.started)

    def detail(self, text):
        self.events.add("detail", step=self.step_id, text=text)

    def publish(self, source, name):
        """Move a finished file to the outbox."""
        digest, size = hashlib.sha256(), 0
        target = os.path.join(self.out, name)
        fd = os.open(source, os.O_RDONLY | os.O_NOFOLLOW)
        with open(fd, "rb") as f, open(target + ".tmp", "wb") as g:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                raise Failed("Something went wrong on our side.", detail=f"{name} is not an ordinary file")
            while block := f.read(1 << 20):
                digest.update(block)
                size += len(block)
                g.write(block)
        os.replace(target + ".tmp", target)
        self.files.append({"name": name, "bytes": size, "sha256": digest.hexdigest()})

    def finish(self, event, result, **more):
        write_json(os.path.join(self.out, "result.json"), {"kind": self.kind, **result})
        self.events.add(event, **more)

    def run(self):
        try:
            if self.bad:
                raise Failed("The website sent a job we can't use.", detail=self.bad)
            tries = self.events.count("started") - self.events.count("restarted")
            if tries >= ATTEMPTS:
                raise Failed("This job stopped our map builder twice, so we gave up on it.")
            shutil.rmtree(self.work, ignore_errors=True)
            os.makedirs(self.work)
            self.check()
            self.events.add("started", steps=[{"id": i, "text": t} for i, t in STEPS[self.kind]])
            if shutil.disk_usage(self.w.work).free < self.w.cfg.get("min_free_gb", 5) * 1e9:
                raise Failed("The server is low on disk space. Please try again later.")
            result = getattr(self, "do_" + self.kind)()
            self.finish("done", {"ok": True, "files": self.files, **result})
        except Stopping:
            self.events.add("restarted")
            return
        except Cancelled:
            self.finish("cancelled", {"ok": False, "error": "Cancelled.", "fault": "cancelled", "detail": ""})
        except Failed as e:
            self.finish("failed", {"ok": False, "error": e.error, "fault": e.fault, "detail": e.detail}, error=e.error)
        except Exception as e:  # our own bug: tell the user, keep the worker alive
            error = "Something went wrong on our side."
            self.finish("failed", {"ok": False, "error": error, "fault": "server",
                                   "detail": f"{type(e).__name__}: {e}"}, error=error)
        shutil.rmtree(self.work, ignore_errors=True)

    # The three kinds of job. Inside a container /job is this job's folder and /in holds the inputs.

    def _request(self, **more):
        return {"map": self.request["map"], "game": "/game/tggame/CookedPC",
                "original": f"/in/mapsave_{self.request['map']}.ut3", "changes": "/job/changes.txt",
                **({"payload": self.request["payload"]} if "payload" in self.request else {}), **more}

    def _changes(self):
        with open(os.path.join(self.work, "changes.txt"), "w") as f:
            f.writelines(x + "\n" for x in self.request["rows"])

    def do_prepare(self):
        name, version = self.request["name"], self.request.get("version")
        self.step("convert")
        # Its own file name: setup keeps an existing copy, so one with the same name would be ignored.
        file, more, inputs = name, {}, []
        if version:
            source, file = os.path.join(self.work, "source.ut3"), f"{name}_from_v{version}"
            try:
                data = read_file(os.path.join(self.inbox, "source.ut3"), MAX_SOURCE)
            except OSError as e:
                raise Failed("We couldn't read that version.", detail=str(e)) from e
            with open(source, "wb") as f:
                f.write(data)
            more, inputs = {"source": "/in/source.ut3", "markers": self.request["markers"]}, [(source, "/in/source.ut3")]
        info = self.w.tool(self, "prepare", self._request(game="/game", name=file, out="/job/kit", **more), inputs)
        self.step_done()
        self.step("pack")
        kit, archive = os.path.join(self.work, "kit"), os.path.join(self.work, name + ".zip")
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=5) as z:
            for f in sorted(os.listdir(kit)):
                self.check()
                z.write(os.path.join(kit, f), f"{name}/{f}")
        self.publish(archive, name + ".zip")
        self.step_done()
        return {k: info[k] for k in ("packages", "bytes", "unresolved", "route", "numbers")} | {"file": file + ".udk"}

    def do_compare(self):
        self.step("receive")
        try:
            data = read_file(os.path.join(self.inbox, "edited.udk"), MAX_UPLOAD)
        except OSError as e:
            raise Failed("We couldn't read the uploaded file.", "upload", str(e)) from e
        upload = os.path.join(self.work, "edited.udk")
        with open(upload, "wb") as f:
            f.write(data)
        digest = hashlib.sha256(data).hexdigest()
        self.step_done()
        self.step("compare")
        info = self.w.tool(self, "compare", self._request(edited="/in/edited.udk", ignore=self.request["rows"]),
                           [(upload, "/in/edited.udk")])
        self.publish(os.path.join(self.work, "changes.txt"), "changes.txt")
        self.step_done()
        return {"summary": info["summary"], "lines": info["lines"], "skipped": info["skipped"],
                "markers": info["markers"], "upload_sha256": digest}

    def do_build(self):
        base, name = self.request["map"], self.request["name"]
        if not self.request["rows"]:
            raise Failed("There are no changes to build.", "upload")
        self.step("check")
        self._changes()
        info = self.w.tool(self, "check", self._request())
        if info["problems"]:
            raise Failed("Some changes can't be used.", "upload", "; ".join(info["problems"][:10]))
        self._changes()  # not what the container may have left there
        self.step_done()
        self.w.wait_until_quiet(self)
        self.step("build")
        built = self.w.build(self, base, os.path.join(self.work, "changes.txt"))
        self.step_done()
        self.step("verify")
        info = self.w.tool(self, "verify", self._request(built="/in/built.ut3"), [(built, "/in/built.ut3")])
        if info["problems"]:
            raise Failed("The finished map didn't match your changes, so we stopped.", "server",
                         "; ".join(info["problems"][:10]))
        self.step_done()
        self.step("finish")
        self.publish(built, name + ".ut3")
        self.step_done()
        return {"summary": self.w.summary(self.request["rows"])}


class Worker:
    def __init__(self, cfg, bases=None):
        self.cfg = cfg
        cfg.setdefault("database", os.path.join(os.path.dirname(HERE), "base.db"))  # packed with a release
        self.inbox, self.outbox, self.work = (os.path.abspath(cfg[k]) for k in ("inbox", "outbox", "work"))
        for d in (self.inbox, self.outbox, self.work, os.path.join(self.work, "prefix"), os.path.join(self.work, "home"),
                  cfg["originals"]):
            os.makedirs(d, exist_ok=True)
        if bases is None:
            with open(os.path.join(HERE, "base_maps.json")) as f:
                bases = {m["map"]: m for m in json.load(f)}
        self.bases, self.stopping, self.good = bases, threading.Event(), set()
        self.lanes, self.jobs, self.lock = {}, {}, threading.Lock()  # lane -> (thread, job)
        self.game_free = threading.Lock()  # one game at a time: they share a Wine prefix
        write_json(os.path.join(self.outbox, "bases.json"),
                   [{k: m.get(k) for k in ("map", "modes", "route", "packages", "package_mb")}
                    | {"map": n, "payload": bool(m.get("payload"))} for n, m in bases.items() if m.get("offered")])
        self.times_file = os.path.join(self.work, "times.json")
        try:
            with open(self.times_file) as f:
                self.times = json.load(f)
        except (OSError, ValueError):
            self.times = {}

    @staticmethod
    def summary(lines):
        import map_changes
        return map_changes.summary(lines)

    def expected(self, kind, step, base):
        """Seconds this step took last time, for a progress bar; None when never run."""
        return self.times.get(f"{kind} {step} {base}", self.times.get(f"{kind} {step}"))

    def took(self, kind, step, base, seconds):
        with self.lock:
            self.times[f"{kind} {step} {base}"] = self.times[f"{kind} {step}"] = round(seconds, 1)
            write_json(self.times_file, self.times)

    def original(self, job, base):
        """Our saved copy of a base map; checked once per run of the worker. The game makes it when a
        map is first used. It is never made again: a second save differs, and projects were started from the first."""
        path, sums = (os.path.join(self.cfg["originals"], x) for x in (f"mapsave_{base}.ut3", "sha256.json"))
        if base not in self.good:
            made = {}
            if os.path.exists(sums):
                with open(sums) as f:
                    made = json.load(f)
            if base not in made and not os.path.exists(path):
                job.detail("First use of this map: the game saves a clean copy")
                saved = self.game(job, base, "original")
                with open(saved, "rb") as f:
                    made[base] = hashlib.sha256(f.read()).hexdigest()
                shutil.copyfile(saved, path + ".tmp")
                os.replace(path + ".tmp", path)
                write_json(sums, made)
            with open(path, "rb") as f:
                if hashlib.sha256(f.read()).hexdigest() != (made.get(base) or self.bases[base].get("original_sha256")):
                    raise Failed("Something went wrong on our side.", detail=f"{path} is not the original this list was made with")
            self.good.add(base)
        return path

    def tool(self, job, step, request, inputs=()):
        """Run a mapkit.py step in a container and return its answer."""
        write_json(os.path.join(job.work, "step.json"), request)
        name = f"{LABEL}-{job.id}"
        inputs = [(self.original(job, request["map"]), request["original"])] + list(inputs)
        cmd = ["docker", "run", "--rm", "--name", name, "--label", LABEL, "--init", "--network", "none", "--read-only",
               "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit", "64", "--memory", "1g",
               "--memory-swap", "1g", "--cpus", "1", "--cpu-shares", "128", "--ulimit", f"fsize={200 << 20}",
               "--log-driver", "none", "--user", f"{os.getuid()}:{os.getgid()}", "-e", "PYTHONDONTWRITEBYTECODE=1",
               "-v", f"{HERE}:/tools:ro", "-v", f"{self.cfg['game']}:/game:ro", "-v", f"{job.work}:/job"]
        cmd += ["--cpuset-cpus", self.cfg["cpuset"]] if self.cfg.get("cpuset") else []
        cmd += [x for ours, theirs in inputs for x in ("-v", f"{ours}:{theirs}:ro")]
        cmd += [self.cfg.get("tool_image", "python:3.11-slim"), "python3", "/tools/mapkit.py", step, "/job/step.json"]
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            proc, end, why = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=out, stderr=err), time.monotonic() + 60, ""
            try:
                while proc.poll() is None:
                    job.check()
                    if time.monotonic() > end or os.fstat(out.fileno()).st_size + os.fstat(err.fileno()).st_size > MAX_ANSWER:
                        why = "took too long or answered too much"
                        break
                    time.sleep(0.1)
            finally:
                if proc.poll() is None:
                    remove(name)
                    proc.wait()
            out.seek(0)
            err.seek(0)
            text, errors = out.read(MAX_ANSWER), err.read(4000).decode(errors="replace")
        try:
            answer = json.loads(text) if not why else None
        except ValueError:
            answer = None
        if not isinstance(answer, dict):
            detail = f"{step}: {why or 'no answer'}, exit {proc.returncode}: {errors[-1500:]}"
            if step == "compare" and (why or proc.returncode == 137):
                raise Failed("This file is too complicated for us to read.", "upload", detail)
            raise Failed("Something went wrong on our side.", detail=detail)
        if not answer.get("ok"):
            raise Failed(str(answer.get("error"))[:2000], "upload" if step in ("compare", "check") else "server")
        return answer

    def build(self, job, base, changes):
        return self.game(job, base, "build", changes)

    def game(self, job, base, folder, changes=None):
        """Let the game save a map, with changes if given; returns the file."""
        while not self.game_free.acquire(timeout=0.5):
            job.check()
        try:
            return self._game(job, base, folder, changes)
        finally:
            self.game_free.release()

    def _game(self, job, base, folder, changes):
        database, saved = os.path.join(job.work, folder + "-db"), os.path.join(job.work, folder)
        os.makedirs(database)
        os.makedirs(saved)
        shutil.copyfile(self.cfg["database"], os.path.join(database, "content.db"))
        box = Sandbox(LABEL + "-game", self.cfg["wine"], self.cfg["game"], os.path.join(self.work, "prefix"),
                      os.path.join(self.work, "home"), database, timeout=self.cfg.get("build_timeout_s", 300),
                      image=self.cfg.get("game_image", "ga-server:latest"), cpuset=self.cfg.get("cpuset", ""))
        dll = [(self.cfg["dll"], "Binaries/version.dll")] if self.cfg.get("dll") else []

        def on_line(line):
            for mark, text in GAME_LOG:
                if mark in line:
                    job.detail(text)

        try:
            return box.save(base, saved, changes, dll, on_line, job.check)
        except ValueError as e:
            raise Failed("The game couldn't build this map.", detail=str(e)) from e

    def wait_until_quiet(self, job):
        """Matches come first, but a build never waits longer than max_wait_s."""
        limit, end = self.cfg.get("max_load"), time.monotonic() + self.cfg.get("max_wait_s", 900)
        if limit is None or os.getloadavg()[0] <= limit:
            return
        job.events.add("waiting", text="The server is busy with matches; your build starts when it calms down")
        while os.getloadavg()[0] > limit and time.monotonic() < end:
            job.check()
            time.sleep(1)

    def scan(self):
        """Start waiting jobs and tell the others how many are ahead of them."""
        waiting, seen = [], set()
        for entry in os.scandir(self.inbox):
            if not ID.fullmatch(entry.name):
                continue
            seen.add(entry.name)
            if os.path.exists(os.path.join(self.outbox, entry.name, "result.json")):
                self.close(entry)
                continue
            if entry.name not in self.jobs:
                self.jobs[entry.name] = Job(self, entry.name)
            waiting.append((entry.stat(follow_symlinks=False).st_mtime, entry.name))
        for lane in [k for k, (thread, _job) in self.lanes.items() if not thread.is_alive()]:
            del self.lanes[lane]
        running = {job.id for _t, job in self.lanes.values()}
        self.jobs = {k: v for k, v in self.jobs.items() if k in seen or k in running}
        line = {}
        for _at, name in sorted(waiting):
            job = self.jobs[name]
            if name in running:
                continue
            lane = "build" if job.kind == "build" else "quick"
            if job.bad or os.path.lexists(job.inbox + ".cancel"):
                job.run()  # ends at once
            elif lane not in self.lanes:
                thread = threading.Thread(target=job.run)
                self.lanes[lane] = (thread, job)
                thread.start()
            else:
                line[lane] = line.get(lane, 0) + 1
                if job.ahead != line[lane]:
                    job.ahead = line[lane]
                    job.events.add("queued", ahead=job.ahead)
        return len(running), sum(line.values())

    def close(self, entry):
        """Remove a finished job's inputs. The worker may have stopped just before the last event."""
        job = self.jobs.pop(entry.name, None)
        if job and any(j is job and t.is_alive() for t, j in self.lanes.values()):
            self.jobs[entry.name] = job
            return
        events = Events(os.path.join(self.outbox, entry.name, "events.jsonl"))
        if not events.rows or events.rows[-1]["type"] not in FINAL:
            with open(os.path.join(self.outbox, entry.name, "result.json")) as f:
                result = json.load(f)
            kind = "done" if result["ok"] else "cancelled" if result["fault"] == "cancelled" else "failed"
            events.add(kind, **({"error": result["error"]} if kind == "failed" else {}))
        if entry.is_dir(follow_symlinks=False):
            shutil.rmtree(entry.path, ignore_errors=True)
        else:
            os.unlink(entry.path)
        try:
            os.unlink(entry.path + ".cancel")
        except OSError:
            pass

    def tidy(self):
        """Remove old results, which the website has copied by then."""
        old = time.time() - self.cfg.get("keep_days", 7) * 86400
        for entry in os.scandir(self.outbox):
            result = os.path.join(entry.path, "result.json")
            if ID.fullmatch(entry.name) and entry.name not in self.jobs and os.path.exists(result) \
                    and os.path.getmtime(result) < old:
                shutil.rmtree(entry.path, ignore_errors=True)

    def run(self):
        beat = tidied = -1e9
        while not self.stopping.is_set():
            running, waiting = self.scan()
            now = time.monotonic()
            if now - beat > 5:
                write_json(os.path.join(self.outbox, "worker.json"), {"at": round(time.time()), "running": running, "waiting": waiting})
                beat = now
            if now - tidied > 3600:
                self.tidy()
                tidied = now
            self.stopping.wait(0.3)
        for thread, _job in self.lanes.values():
            thread.join()


def remove(name):
    subprocess.run(["docker", "rm", "-f", name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def run(cfg):
    worker = Worker(cfg)
    lock = open(os.path.join(worker.work, "lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        sys.exit("another map worker is already running")
    left = subprocess.run(["docker", "ps", "-aq", "--filter", f"label={LABEL}"], capture_output=True, text=True, check=True)
    for c in left.stdout.split():  # from a worker that was killed
        remove(c)
    shutil.rmtree(os.path.join(worker.work, "jobs"), ignore_errors=True)
    for s in (signal.SIGTERM, signal.SIGINT):
        signal.signal(s, lambda *_: worker.stopping.set())
    print("map worker ready", flush=True)
    worker.run()


def submit(cfg, kind, base, *rest):
    """Hand in a job the way the website does and print its events as they come."""
    request, name = {"kind": kind, "map": base}, str(uuid.uuid4())
    draft = os.path.join(cfg["inbox"], "." + name)
    os.makedirs(draft)
    if kind == "compare":
        shutil.copyfile(rest[0], os.path.join(draft, "edited.udk"))
    else:
        request["name"] = rest[0]
    if kind == "build":
        with open(rest[1]) as f:
            request["changes"] = f.read().splitlines()
    write_json(os.path.join(draft, "request.json"), request)
    os.rename(draft, os.path.join(cfg["inbox"], name))
    path, shown = os.path.join(cfg["outbox"], name, "events.jsonl"), 0
    while True:
        rows = []
        if os.path.exists(path):
            with open(path) as f:
                rows = [json.loads(x) for x in f.read().split("\n")[:-1]]
        for r in rows[shown:]:
            print(json.dumps(r), flush=True)
        shown = len(rows)
        if rows and rows[-1]["type"] in FINAL:
            break
        time.sleep(0.1)
    with open(os.path.join(cfg["outbox"], name, "result.json")) as f:
        result = json.load(f)
    print(json.dumps(result, indent=1))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] not in ("run", "submit") or (sys.argv[1] == "submit" and len(sys.argv) < 6):
        sys.exit(__doc__)
    with open(sys.argv[2]) as f:
        config = json.load(f)
    sys.exit(run(config) if sys.argv[1] == "run" else submit(config, *sys.argv[3:]))
