"""Inject interrupted publication states in independent, synthetic copies only."""
import json
import os
from pathlib import Path
import shutil
import tempfile
import unittest

from sample import DELIVERY, EXT, generate, intent, sha
from recover import PENDING, recover


def snapshot(root):
    return {p.relative_to(root): os.readlink(p) if p.is_symlink() else sha(p)
            for p in root.rglob("*") if p.is_file() or p.is_symlink()}


class Recovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name)
        cls.ref = cls.root / "reference"
        generate(cls.root, cls.ref, split=False)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def fixture(self, name, prepared=True):
        parent = self.root / (self._testMethodName + name)
        run = shutil.copytree(self.ref, parent / "run-00000001")
        jobs = run / ".jobs"
        jobs.mkdir()
        (jobs / "event-01.lock").touch()
        if prepared:
            (jobs / "event-01.raw").write_text(intent(run, "event-01"))
        return run, jobs

    def protect(self, run):
        before = snapshot(run)
        out = run.parent / "recovered"
        with self.assertRaises((ValueError, OSError)):
            recover(run, DELIVERY, out)
        self.assertEqual(snapshot(run), before)
        self.assertFalse(out.exists())

    def publish(self, run, expected):
        before = snapshot(run)
        out = run.parent / "recovered"
        self.assertEqual(recover(run, DELIVERY)["plan"]["event-01"], expected)
        self.assertFalse(out.exists())
        result = recover(run, DELIVERY, out)
        self.assertTrue(result["published"])
        self.assertEqual(snapshot(run), before)
        self.assertEqual(snapshot(out/run.name), snapshot(self.ref))
        with self.assertRaisesRegex(ValueError, "must be new"):
            recover(run, DELIVERY, out)
        return out/run.name

    def test_raw_interrupted(self):
        for published in range(4):
            run, _ = self.fixture(str(published))
            for ext in EXT[3:]:
                (run / ("event-01"+ext)).unlink()
            for old, new in list(zip(EXT, PENDING))[published:3]:
                (run / ("event-01"+old)).rename(run / ("event-01"+new))
            self.publish(run, "deliver" if published == 3 else "resume-raw")

    def test_output_and_idempotence(self):
        for step in ("pending", "published", "receipt-part", "complete", "clear-raw"):
            run, jobs = self.fixture(step, step != "clear-raw")
            receipt = run / "event-01.delivery.json"
            shutil.copyfile(receipt, jobs / "event-01.output")
            if step == "pending":
                (run / "event-01.mp4").rename(run / "event-01.pending.mp4")
            if step == "receipt-part":
                receipt.rename(run / "event-01.delivery.json.part")
            elif step in ("pending", "published"):
                receipt.unlink()
            clean = self.publish(run, "cleanup" if receipt.exists() else "resume-output")
        self.publish(clean, "complete")

    def test_protect(self):
        for case in ("raw-only", "missing-json", "missing-csv", "missing-intent", "no-output-proof",
                     "stale-intent", "corrupt-receipt", "retiring", "held", "partial", "collision",
                     "hardlink", "symlink", "unknown", "failed"):
            with self.subTest(case=case):
                run, jobs = self.fixture(case, case not in ("missing-intent", "raw-only"))
                raw = run / "event-01.h264"
                receipt = run / "event-01.delivery.json"
                if case in ("raw-only", "missing-intent", "missing-json", "missing-csv"):
                    receipt.unlink()
                    (run / "event-01.mp4").unlink()
                    if case in ("raw-only", "missing-json"):
                        (run / "event-01.json").unlink()
                    if case in ("raw-only", "missing-csv"):
                        (run / "event-01.packets.csv").unlink()
                elif case == "no-output-proof":
                    receipt.unlink()
                elif case == "stale-intent":
                    (jobs / "event-01.output").write_text("{}")
                elif case == "corrupt-receipt":
                    data = json.loads(receipt.read_bytes())
                    data["metadata_sha256"] = "0"*64
                    receipt.write_text(json.dumps(data))
                elif case == "retiring":
                    (jobs / "event-01.retire").touch()
                    raw.unlink()
                elif case == "held":
                    (jobs / "event-01.hold").touch()
                elif case == "partial":
                    raw.write_bytes(raw.read_bytes()[:-4])
                elif case == "collision":
                    shutil.copyfile(raw, run / "event-01.part")
                elif case in ("hardlink", "symlink"):
                    raw.unlink()
                    (os.link if case == "hardlink" else os.symlink)(self.ref / raw.name, raw)
                elif case == "failed":
                    receipt.write_text('{"schema":1,"status":"failed"}')
                else:
                    (run / "alien").touch()
                self.protect(run)

    def test_no_nested_or_managed_output(self):
        run, _ = self.fixture("untouched")
        for out in (run/"new", run.parent/"recordings"/"new"):
            with self.assertRaises(ValueError):
                recover(run, DELIVERY, out)
            self.assertFalse(out.exists())

    def test_wrong_media_even_with_updated_hash(self):
        run, _ = self.fixture("wrong-video", False)
        other = run.parent / "other"
        generate(run.parent, other, color="red", split=False)
        mp4 = run / "event-01.mp4"
        shutil.copyfile(other / mp4.name, mp4)
        receipt = run / "event-01.delivery.json"
        data = json.loads(receipt.read_bytes())
        data["output_sha256"] = sha(mp4)
        receipt.write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, "decoded video conflict"):
            recover(run, DELIVERY, run.parent / "new")
        self.assertFalse((run.parent / "new").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
