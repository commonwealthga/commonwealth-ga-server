"""Route markers written for UDK come back the same, and the numbers mapmakers can't delete stay put."""
import os
import re
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import payload
import transplant


class Markers(unittest.TestCase):
    def test_round_trip(self):
        marks = [(10, (0.0, 0.0, 0.0)), (20, (100.0, 0.0, 0.0)), (21, (150.0, 5.5, 0.0)), (21, (170.0, 0.0, 0.0)), (30, (300.0, 0.0, 9.0))]
        with tempfile.TemporaryDirectory() as d:
            payload.write_notes(marks, transplant.names_of([10, 20, 30]), d + "/r.t3d")
            with open(d + "/r.t3d") as f:
                text = f.read()
        names = re.findall(r"Class=Note Name=(\w+)", text)
        self.assertEqual(len(set(names)), len(marks))
        tags = re.findall(r'Tag="(\w+)"', text)
        places = [tuple(map(float, v)) for v in re.findall(r"X=(.*?),Y=(.*?),Z=(.*?)\)", text)]
        found = payload.markers_in({n: ("Note", {"Tag": t, "Location": at}, 0) for n, t, at in zip(names, tags, places)})
        self.assertEqual(sorted(found.values()), marks)
        self.assertEqual(re.findall(r"- ([A-Z0-9 ]+)\"", text), ["START", "CHECKPOINT 1", "END"])


if __name__ == "__main__":
    unittest.main()
