from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from sample import ROOT, generate, sha
from timeline import query
from playback import RESERVE, export


def pixels(path):
    return subprocess.check_output(["ffmpeg", "-nostdin", "-v", "error", "-i", path,
                                    "-vsync", "0", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"])


class Replay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name)
        cls.run1 = cls.root / "run-00000001"
        cls.ref = pixels(generate(cls.root, cls.run1))
        cls.length = 320 * 180 * 3 // 2
        assert len(cls.ref) == cls.length * 45

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def copy(self):
        return shutil.copytree(self.run1, self.root / self._testMethodName)

    def test_decode(self):
        for media in ("h264", "mp4"):
            for i, (lo, hi, args) in enumerate(((0, 45, {}), (11, 21, dict(start=10350, end=10700)),
                                               (12, 13, dict(source=True)), (36, 37, dict(frame=136)))):
                result, segments = query(self.run1, 1, **args)
                self.assertEqual((result["source"], result["trigger"]), (112, 113))
                self.assertEqual(result["candidates"], hi-lo)
                self.assertTrue(result["overlaps"][0]["verified"])
                path = self.root / (media + str(i) + ".y4m")
                export(self.run1, result, segments, media, path)
                self.assertEqual(pixels(path), self.ref[lo*self.length:hi*self.length])
                if i == 1:
                    self.assertEqual([s["frame"] for s in result["spans"]], [111, 116])
                if i == 3:
                    self.assertEqual(result["spans"][0]["decode_frame"], 130)
                    if media == "mp4":
                        self.assertGreater(result["spans"][0]["display_pts_us"], 0)
            a, b = [pixels(self.run1 / (name + "." + media)) for name in ("event-01", "event-01-s1")]
            self.assertEqual(a[-self.length:], b[:self.length])
            self.assertEqual(a+b[self.length:], self.ref)
        with self.assertRaises(FileExistsError):
            export(self.run1, result, segments, media, path)
        with self.assertRaisesRegex(ValueError, "inside run"):
            export(self.run1, result, segments, media, self.run1 / "new")

    def test_overlap_only(self):
        run = self.root / "run-00000002"
        generate(self.root, run, event=2, tail=True)
        result, segments = query(run, 2, frame=215)
        self.assertEqual(result["candidates"], 1)
        self.assertEqual(result["spans"][0]["packets"], 2)
        self.assertFalse(segments["event-02-s1"].complete)
        self.assertEqual(len(query(run, 2)[0]["spans"]), 1)

    def test_space_before_writing(self):
        before = {p.name: sha(p) for p in self.run1.iterdir()}
        result, segments = query(self.run1, 1)
        path = self.root / "space.y4m"
        required = len(b"YUV4MPEG2 W320 H180 F30:1 Ip A1:1 C420jpeg\n") + 45*(self.length+6)
        with patch("playback.shutil.disk_usage") as disk:
            disk.return_value.free = required + RESERVE - 1
            with patch("playback.tempfile.NamedTemporaryFile") as create:
                with self.assertRaisesRegex(ValueError, "insufficient space"):
                    export(self.run1, result, segments, "h264", path)
                create.assert_not_called()
            self.assertFalse(path.exists())
            disk.return_value.free += 1
            export(self.run1, result, segments, "h264", path)
            self.assertEqual(path.stat().st_size, required)
        self.assertEqual(before, {p.name: sha(p) for p in self.run1.iterdir()})

    def test_unverified_candidate_never_exports(self):
        run = self.copy()
        (run / "event-01.h264").unlink()
        result, segments = query(run, 1, frame=115)
        self.assertEqual(result["candidates"], 2)
        self.assertEqual(result["gaps"][0]["reason"], "overlap-unverified")
        with self.assertRaisesRegex(ValueError, "discontinuous"):
            export(run, result, segments, "mp4", self.root / "unverified.y4m")

    def test_second_packet_conflict(self):
        run = self.copy()
        path = run / "event-01-s1.h264"
        size = query(run, 1)[0]["overlaps"][0]["bytes"]
        data = bytearray(path.read_bytes())
        data[size-1] ^= 1
        path.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "hash conflict"):
            query(run, 1)
        (run / "event-01-s1.delivery.json").unlink()
        with self.assertRaisesRegex(ValueError, "payload conflict"):
            query(run, 1)

    def test_packet_cursor_and_extent(self):
        run = self.copy()
        (run / "event-01.delivery.json").unlink()
        csv = run / "event-01.packets.csv"
        data = csv.read_text()
        csv.write_text(data.replace("115,1,", "115,2,"))
        with self.assertRaisesRegex(ValueError, "cursor"):
            query(run, 1)
        csv.write_text(data[:data.rstrip().rfind("\n")])
        with self.assertRaisesRegex(ValueError, "extent"):
            query(run, 1)

    def test_absence(self):
        run = self.copy()
        self.assertFalse(query(run, 1, start=0, end=1)[0]["spans"])
        self.assertFalse(query(run, 99)[0]["spans"])
        (run / "event-01.retiring").touch()
        with self.assertRaisesRegex(ValueError, "retirement"):
            query(run, 1)
        (run / "event-01.json").unlink()
        result, segments = query(run, 1)
        self.assertEqual(result["gaps"][0]["reason"], "missing-segment")
        with self.assertRaisesRegex(ValueError, "discontinuous"):
            export(run, result, segments, "h264", self.root / "gap.y4m")

    def test_restart(self):
        run = self.copy()
        (run / "event-01-s1.delivery.json").unlink()
        path = run / "event-01-s1.json"
        path.write_text(path.read_text().replace('epoch":7', 'epoch":8'))
        with self.assertRaisesRegex(ValueError, "epoch conflict"):
            query(run, 1)
        self.assertEqual(query(self.run1, 1)[0]["epoch"], 7)

    def test_missing_end_or_driver_gap(self):
        run = self.copy()
        (run / "event-01-s1.json").unlink()
        self.assertEqual(query(run, 1)[0]["gaps"][0]["reason"], "continuation-unavailable")
        (run / "event-01.delivery.json").unlink()
        path = run / "event-01.json"
        path.write_text(path.read_text().replace('gap_count":0', 'gap_count":1'))
        self.assertEqual(query(run, 1)[0]["gaps"][0]["reason"], "driver-gap")

    def test_historical_tables(self):
        run = ROOT / "evidence/2026-11-11-dual-followup/dual-event-verified-20261111/run/imx415"
        result, segments = query(run, 1, start=111500, end=112700)
        self.assertEqual(sum(len(s.frames) for s in segments.values()), 809)
        self.assertEqual(result["candidates"], 11)
        self.assertEqual([o["frame"] for o in result["overlaps"]], [945, 1200, 1455])
        self.assertFalse(any(o["verified"] for o in result["overlaps"]))
        span = result["spans"][0]
        self.assertEqual((span["decode_frame"], span["raw_offset"]), (930, 7947465))
        self.assertFalse(query(run, 1, source=True)[0]["spans"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
