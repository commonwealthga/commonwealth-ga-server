"""The worker's queue, events, cancelling, restarts and distrust of its inbox. No Docker needed."""
import json
import os
import shutil
import sys
import tempfile
import threading
import time
import types
import unittest
import uuid

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import map_worker
from map_worker import Failed, Worker

BASES = {"MyMap": {"offered": True}, "Tied": {"offered": False}, "Points": {"offered": True, "payload": True}}


class Fake(Worker):
    """Containers replaced by functions; hold keeps builds busy until set."""
    hold = None
    problems = ()
    asked = ()

    def tool(self, job, step, request, inputs=()):
        self.asked = [*self.asked, (step, request, [x[1] for x in inputs])]
        if step == "prepare":
            os.makedirs(job.work + "/kit")
            open(job.work + "/kit/a.udk", "w").close()
            return {"packages": 1, "bytes": 2, "unresolved": [], "route": False, "numbers": None}
        if step == "compare":
            with open(job.work + "/changes.txt", "w") as f:
                f.write("delete Rock\n")
            return {"summary": "1 deleted", "lines": 1, "skipped": [], "markers": []}
        return {"problems": list(self.problems)}

    def build(self, job, base, changes):
        while self.hold and not self.hold.is_set():
            job.check()
            time.sleep(0.01)
        job.detail("Map saved")
        path = os.path.join(job.work, "built.ut3")
        with open(path, "w") as f:
            f.write("map")
        return path


class Jobs(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)
        self.cfg = {"inbox": self.dir + "/in", "outbox": self.dir + "/out", "work": self.dir + "/work",
                    "originals": self.dir + "/originals", "min_free_gb": 0}
        self.w = Fake(self.cfg, BASES)
        self.n = 0

    def put(self, upload=None, **request):
        name = str(uuid.uuid4())
        draft = f"{self.w.inbox}/.{name}"
        os.makedirs(draft)
        with open(draft + "/request.json", "w") as f:
            json.dump(request, f)
        if upload is not None:
            with open(draft + "/edited.udk", "wb") as f:
                f.write(upload)
        self.n += 1
        os.utime(draft, (self.n, self.n))
        os.rename(draft, f"{self.w.inbox}/{name}")
        return name

    def build(self, **more):
        return self.put(**{"kind": "build", "map": "MyMap", "name": "CM_A_v1", "changes": ["delete Rock"], **more})

    def events(self, name):
        path = f"{self.w.outbox}/{name}/events.jsonl"
        if not os.path.exists(path):
            return []
        with open(path) as f:
            rows = [json.loads(x) for x in f]
        self.assertEqual([r["seq"] for r in rows], list(range(1, len(rows) + 1)))
        return rows

    def types(self, name):
        return [r["type"] for r in self.events(name)]

    def result(self, name, worker=None):
        end = time.time() + 5
        while time.time() < end:
            (worker or self.w).scan()
            if not os.path.exists(f"{self.w.inbox}/{name}"):
                with open(f"{self.w.outbox}/{name}/result.json") as f:
                    return json.load(f)
            time.sleep(0.01)
        self.fail("the job did not finish")

    def until(self, test):
        end = time.time() + 5
        while not test():
            self.assertLess(time.time(), end)
            self.w.scan()
            time.sleep(0.01)

    def test_kinds(self):
        r = self.result(a := self.put(kind="prepare", map="MyMap", name="CM_A"))
        self.assertEqual((r["ok"], r["files"][0]["name"]), (True, "CM_A.zip"))
        self.assertEqual(self.types(a), ["started", "step", "step", "done"])
        r = self.result(self.put(b"data", kind="compare", map="MyMap"))
        self.assertEqual((r["summary"], r["files"][0]["name"]), ("1 deleted", "changes.txt"))
        r = self.result(a := self.build())
        self.assertEqual(r["files"][0]["name"], "CM_A_v1.ut3")
        steps = [e["step"] for e in self.events(a) if e["type"] == "step"]
        self.assertEqual(steps, [s["id"] for s in self.events(a)[0]["steps"]])
        self.assertEqual(os.listdir(self.w.work + "/jobs"), [])

    def test_payload_projects_and_versions(self):
        self.assertTrue(self.result(self.put(kind="prepare", map="Points", name="CM_A", payload={}))["ok"])
        self.assertEqual(self.w.asked[-1][1]["payload"], {})
        r = self.result(self.put(b"x", kind="compare", map="Points", payload={"numbers": [10, 20]}))
        self.assertEqual((r["ok"], r["markers"], self.w.asked[-1][1]["payload"]), (True, [], {"numbers": [10, 20]}))
        name = self.put(kind="prepare", map="Points", name="CM_A", version=2, markers=[[10, 1, 2.5, 3]], payload={"numbers": [10]})
        with open(f"{self.w.inbox}/{name}/source.ut3", "wb") as f:
            f.write(b"map")
        r = self.result(name)
        step, request, inputs = self.w.asked[-1]
        self.assertEqual((r["file"], request["name"], inputs), ("CM_A_from_v2.udk", "CM_A_from_v2", ["/in/source.ut3"]))
        self.assertFalse(self.result(self.put(kind="prepare", map="MyMap", name="CM_A", version=2))["ok"])  # no file
        for more in ({"map": "MyMap", "payload": {}}, {"payload": {"numbers": ["x"]}}, {"payload": {"numbers": [20, 10]}},
                     {"payload": []}, {"version": "2"}, {"version": 2, "markers": [[1, 2, 3]]},
                     {"version": 2, "markers": [[1, float("nan"), 3, 4]]}, {"version": 2, "payload": {"numbers": [10]}}):
            with self.subTest(more):
                before = len(self.w.asked)
                r = self.result(self.put(**{"kind": "prepare", "map": "Points", "name": "CM_A", **more}))
                self.assertEqual((r["ok"], len(self.w.asked)), (False, before))

    def test_original_is_made_once(self):
        made, job = [], types.SimpleNamespace(detail=lambda text: None)

        def game(_job, base, folder, changes=None):
            made.append(base)
            with open(self.dir + "/saved.ut3", "w") as f:
                f.write(f"save {len(made)}")
            return self.dir + "/saved.ut3"
        for _ in range(2):  # the second worker finds the first one's copy
            w = Fake(self.cfg, BASES)
            w.game = game
            path = w.original(job, "MyMap")
        self.assertEqual(made, ["MyMap"])
        with open(path, "a") as f:
            f.write("damaged")
        with self.assertRaises(Failed):
            Fake(self.cfg, BASES).original(job, "MyMap")

    def test_expected_time_is_learned(self):
        self.result(a := self.build())
        self.result(b := self.build())
        first, second = ([e["expected_s"] for e in self.events(x) if e["type"] == "step"] for x in (a, b))
        self.assertEqual(first, [None] * 4)
        self.assertNotIn(None, second)

    def test_queue(self):
        self.w.hold = threading.Event()
        a, b, c = self.build(), self.build(), self.build()
        self.until(lambda: "step" in self.types(a))
        self.assertEqual([e["ahead"] for e in self.events(b)] + [e["ahead"] for e in self.events(c)], [1, 2])
        self.assertTrue(self.result(self.put(kind="prepare", map="MyMap", name="CM_Q"))["ok"])  # own lane
        self.w.hold.set()
        self.assertTrue(self.result(c)["ok"])
        self.assertEqual([e["ahead"] for e in self.events(c) if e["type"] == "queued"], [2, 1])

    def test_cancel(self):
        self.w.hold = threading.Event()
        a, b = self.build(), self.build()
        self.until(lambda: self.types(a).count("step") == 2 and self.types(b))
        for x in (b, a):
            open(f"{self.w.inbox}/{x}.cancel", "w").close()
            self.assertEqual(self.result(x)["fault"], "cancelled")
            self.assertEqual(self.types(x)[-1], "cancelled")
        self.assertEqual(os.listdir(self.w.inbox), [])

    def test_restart(self):
        self.w.hold = threading.Event()
        a = self.build()
        self.until(lambda: "step" in self.types(a))
        self.w.stopping.set()
        self.w.lanes["build"][0].join()
        self.assertEqual(self.types(a)[-1], "restarted")
        with open(f"{self.w.outbox}/{a}/events.jsonl", "a") as f:
            f.write('{"seq": 99, "ty')  # the worker was killed in the middle of a line
        self.assertTrue(self.result(a, Fake(self.cfg, BASES))["ok"])
        self.assertEqual(self.types(a)[-1], "done")

    def test_gives_up_on_a_job_that_kills_the_worker(self):
        a = self.build()
        os.makedirs(f"{self.w.outbox}/{a}")
        with open(f"{self.w.outbox}/{a}/events.jsonl", "w") as f:
            f.write('{"seq": 1, "type": "started"}\n{"seq": 2, "type": "started"}\n')
        self.assertFalse(self.result(a)["ok"])
        self.assertEqual(self.types(a)[-1], "failed")

    def test_killed_before_the_last_event(self):
        a = self.build()
        os.makedirs(f"{self.w.outbox}/{a}")
        with open(f"{self.w.outbox}/{a}/result.json", "w") as f:
            json.dump({"ok": False, "error": "x", "fault": "server"}, f)
        self.result(a)
        self.assertEqual(self.types(a), ["failed"])

    def test_bad_requests(self):
        for more in ({"map": "Tied"}, {"map": "../x"}, {"map": ["MyMap"]}, {"kind": "run"}, {"name": "CM_../x"},
                     {"name": "MyMap"}, {"name": None}, {"changes": "delete"}, {"changes": [1]},
                     {"changes": ["delete Rock\nfrom x"]}, {"changes": ["x"] * 5001}, {"changes": []}):
            with self.subTest(more):
                self.assertFalse(self.result(self.build(**more))["ok"])

    def test_links_in_the_inbox(self):
        secret = self.dir + "/secret"
        with open(secret, "w") as f:
            json.dump({"kind": "build", "map": "MyMap", "name": "CM_A", "changes": ["delete Rock"]}, f)
        a = self.put(kind="compare", map="MyMap")
        os.symlink(secret, f"{self.w.inbox}/{a}/edited.udk")
        self.assertEqual(self.result(a)["fault"], "upload")
        b = str(uuid.uuid4())
        os.makedirs(f"{self.w.inbox}/{b}")
        os.symlink(secret, f"{self.w.inbox}/{b}/request.json")
        self.assertFalse(self.result(b)["ok"])
        c = str(uuid.uuid4())
        os.symlink(self.dir, f"{self.w.inbox}/{c}")
        self.assertFalse(self.result(c)["ok"])
        self.assertTrue(os.path.exists(secret))

    def test_refused_changes_never_reach_the_game(self):
        self.w.problems = ["line 1: unknown actor"]
        self.w.build = lambda *_: self.fail("built")
        r = self.result(self.build())
        self.assertEqual((r["fault"], r["detail"]), ("upload", "line 1: unknown actor"))

    def test_tidy(self):
        a = self.build()
        self.result(a)
        self.w.tidy()
        self.assertTrue(os.path.exists(f"{self.w.outbox}/{a}"))
        os.utime(f"{self.w.outbox}/{a}/result.json", (1, 1))
        self.w.tidy()
        self.assertFalse(os.path.exists(f"{self.w.outbox}/{a}"))


if __name__ == "__main__":
    unittest.main()
