"""The worker's view of mapkit.py: one JSON answer whatever the input."""
import json
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "..")]
import mapkit
from test_hostile import package


class Steps(unittest.TestCase):
    def compare(self, edited):
        with tempfile.TemporaryDirectory() as d:
            for name, data in (("a.ut3", package()), ("b.udk", edited)):
                with open(os.path.join(d, name), "wb") as f:
                    f.write(data)
            request = {"original": d + "/a.ut3", "edited": d + "/b.udk", "map": "MyMap", "game": d,
                       "changes": d + "/changes.txt"}
            with open(d + "/r.json", "w") as f:
                json.dump(request, f)
            r = subprocess.run([sys.executable, os.path.join(HERE, "..", "mapkit.py"), "compare", d + "/r.json"],
                               capture_output=True, text=True, timeout=30)
            return r.returncode, json.loads(r.stdout), os.path.exists(d + "/changes.txt"), r.stderr

    def test_damaged_upload(self):
        for data in (b"", b"PK\x03\x04" * 100, package()[:200], package(exports=[(-3, 1, 6)])):
            code, answer, written, errors = self.compare(data)
            self.assertEqual((code, answer["ok"], answer["damaged"], written, errors), (1, False, True, False, ""))

    def test_game_arguments(self):
        args = mapkit.game_args("MyMap", 1, 2, 3, "db", "log")
        self.assertIn("-mapsavetest=MyMap", args)
        self.assertFalse([a for a in args if a.startswith("-mapplace")])
        self.assertEqual(mapkit.game_args("MyMap", 1, 2, 3, "db", "log", "c.txt")[-1], "-mapplace=c.txt")


if __name__ == "__main__":
    unittest.main()
