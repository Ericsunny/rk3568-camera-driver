"""Small hand-counted NV12 samples exercise the real streaming CLI."""
import json
import subprocess
import sys
import unittest
import tempfile
from pathlib import Path

BIN = sys.argv.pop(1)


def frame(y, u=128, v=128, pad=0):
    pixels = bytes([y] * 16 if isinstance(y, int) else y)
    chroma = bytes([u, v] * 4)
    return b"".join(row[i:i+4] + bytes([255] * pad)
                    for row in (pixels, chroma) for i in range(0, len(row), 4))


def measure(raw, *args, code=0, layout=(4, 4, 4, "full")):
    p = subprocess.run([BIN, *map(str, layout), *map(str, args)], input=raw,
                       capture_output=True, timeout=8)
    if p.returncode != code:
        raise AssertionError((p.returncode, p.stderr))
    rows = [json.loads(s) for s in p.stdout.splitlines()]
    if code:
        assert p.stderr and not any(r["kind"] == "summary" for r in rows)
    else:
        assert rows[-1]["kind"] == "summary"
        assert rows[-1]["frames"] == len(rows)-1
    return rows


class ImageQuality(unittest.TestCase):
    def test_padding_and_histogram(self):
        f, s = measure(frame([0, 255] * 8, 103, 169, 2), layout=(4, 4, 6, "full"))
        self.assertEqual((f["mean_y"], f["mean_u"], f["mean_v"]), (127.5, 103, 169))
        self.assertEqual((f["dark_ratio"], f["bright_ratio"]), (.5, .5))
        self.assertEqual(s["histogram_y"], [8] + [0]*254 + [8])
        self.assertEqual(s["pixels"], 16)

    def test_range_and_region(self):
        raw = frame([16, 16, 235, 235] * 4)
        self.assertEqual(measure(raw)[0]["bright_ratio"], 0)
        left, s = measure(raw, "--roi", 0, 0, 2, 4, layout=(4, 4, 4, "limited"))
        self.assertEqual((left["dark_ratio"], left["bright_ratio"], s["pixels"]), (1, 0, 8))
        right, _ = measure(raw, "--roi", 2, 0, 2, 4, layout=(4, 4, 4, "limited"))
        self.assertEqual((right["dark_ratio"], right["bright_ratio"]), (0, 1))

    def test_sharp_edge_and_blur(self):
        a, b, _ = measure(frame([0, 0, 240, 240]*4) + frame([0, 80, 160, 240]*4))
        self.assertGreater(a["gradient_energy"], b["gradient_energy"])
        self.assertIsNone(a["temporal_noise_y"])
        self.assertIsNone(b["temporal_noise_y"])
        self.assertEqual(b["mad_y"], 40)

    def test_static_patch_corrects_constant_offset(self):
        a, b, c, _ = measure(frame(50) + frame(60) + frame([62, 58]*8), "--static")
        self.assertIsNone(a["mad_y"])
        self.assertEqual((b["mad_y"], b["temporal_noise_y"]), (10, 0))
        self.assertAlmostEqual(c["temporal_noise_y"], 2**.5, places=5)

    def test_uv_region_and_row_pitch(self):
        raw = bytes([80] * 24 + [90, 92, 94, 96, 0, 0, 100, 102, 104, 106, 0, 0])
        f, _ = measure(raw, "--roi", 2, 2, 2, 2, layout=(4, 4, 6, "full"))
        self.assertEqual((f["mean_u"], f["mean_v"]), (104, 106))

    def test_empty_truncated_and_invalid_layout(self):
        for raw in (b"", frame(80)[:-1], frame(80) + b"\0"):
            measure(raw, code=2)
        for layout in [(4, 4, 3, "full"), (2**30, 4, 8, "full"), (4, 4, 4, "guess"),
                       (4, 3, 4, "full"), (2, 2, 2**31, "limited")]:
            measure(frame(60), code=2, layout=layout)
        for args in [("--roi", 1, 0, 2, 2), ("--roi", 2, 2, 4, 2),
                     ("--roi", 0, 0, 0, 2), ("--static", "--static"), ("--roi", 0)]:
            measure(frame(60), *args, code=2)


HEADER = "epoch,frame_seq,driver_sequence,capture_ns,exposure_us,analogue_gain,digital_gain\n"


def samples(seq):
    return [f"1,{100+i},{n},{1000000000+i*33000000},5500.5,1.125,2"
            for i, n in enumerate(seq)]


def annotated(levels, rows, *args, code=0):
    with tempfile.TemporaryDirectory() as tmp:
        f = Path(tmp) / "controls.csv"
        f.write_text(HEADER + "\n".join(rows) + "\n")
        return measure(b"".join(frame(level) for level in levels), "--samples", f,
                       *args, code=code)


class Exposure(unittest.TestCase):
    def test_hold_window_and_hardware_values(self):
        rows = samples([0xfffffffe, 0xffffffff, 0, 1, 2])
        rows[0] = "1,100,4294967294,1000000000,,,"
        a, b, c, _, _, s = annotated([50, 140, 102, 99, 100], rows, "--step", 1, 100, 2, 3)
        self.assertIsNone(a["exposure_us"])
        self.assertIsNone(a["analogue_gain"])
        self.assertEqual((b["exposure_us"], b["analogue_gain"], b["digital_gain"]),
                         (5500.5, 1.125, 2))
        self.assertEqual((c["frame_seq"], c["driver_sequence"], c["epoch"]), (102, 0, 1))
        self.assertEqual(s["driver_gaps"], 0)
        self.assertEqual((s["settled_index"], s["confirmed_index"], s["settle_ns"]),
                         (2, 4, 33000000))

    def test_gap_breaks_temporal_measurements_and_censors_step(self):
        rows = samples([1, 2, 4, 5, 6])
        a, b, c, _, _, s = annotated([120, 120, 120, 120, 120], rows,
                                     "--static", "--step", 0, 120, 0, 3)
        self.assertIsNone(c["temporal_noise_y"])
        self.assertIsNone(c["mad_y"])
        self.assertEqual(s["driver_gaps"], 1)
        self.assertIsNone(s["settle_ns"])
        self.assertEqual(s["step_status"], "gap")

    def test_no_clock_never_invents_latency(self):
        _, _, _, s = measure(frame(120)*3, "--step", 0, 120, 0, 3)
        self.assertEqual(s["settled_index"], 0)
        self.assertIsNone(s["settle_ns"])
        self.assertIsNone(s["driver_gaps"])
        *_, s = measure(frame(120)*3, "--step", 0, 110, 1, 2)
        self.assertEqual(s["step_status"], "unsettled")
        self.assertIsNone(s["settled_index"])

    def test_disturbance_resets_hold(self):
        *_, s = annotated([100, 90, 100, 100], samples(range(4)), "--step", 0, 100, 0, 2)
        self.assertEqual((s["settled_index"], s["settle_ns"]), (2, 66000000))

    def test_tracked_roi_follows_subject_not_fixed_background(self):
        raw = frame([0, 240, 80, 80]*4) + frame([0, 240, 130, 150]*4)
        with tempfile.TemporaryDirectory() as d:
            f = Path(d)/"track.csv"
            header = HEADER.rstrip() + ",x,y\n"
            a, b = samples([50, 51])
            f.write_text(header+a+",0,0\n"+b+",2,0\n")
            args = ("--track", 2, 4, "--samples", f)
            first, second, summary = measure(raw, *args)
            self.assertGreater(first["gradient_energy"], second["gradient_energy"])
            self.assertEqual(second["roi"], [2, 0, 2, 4])
            self.assertEqual(second["mean_y"], 140)
            self.assertIsNone(second["mad_y"])
            self.assertIsNone(summary["roi"])
            self.assertEqual(summary["pixels"], 16)
            self.assertEqual(summary["histogram_y"][240], 4)
            for extra in [("--static",), ("--roi", 0, 0, 2, 4), ("--step", 0, 80, 3, 2)]:
                measure(raw, *args, *extra, code=2)
            f.write_text(header+a+",0,0\n"+b+",4,0\n")
            measure(raw, *args, code=2)
            f.write_text(header+a+",0,0\n"+b+",1,0\n")
            measure(raw, *args, code=2)
            measure(raw, "--track", 2, 4, code=2)

    def test_decoded_track_needs_no_invented_driver_or_clock(self):
        raw = frame(18) + frame([10, 20, 40, 60]*4)
        with tempfile.TemporaryDirectory() as d:
            f = Path(d)/"decoded.csv"
            args = ("--samples", f, "--track", 2, 4)
            f.write_text("index,x,y\n0,0,0\n1,2,0\n")
            a, b, s = measure(raw, *args)
            self.assertEqual((a["mean_y"], b["mean_y"]), (18, 50))
            self.assertEqual(b["roi"], [2, 0, 2, 4])
            self.assertIsNone(s["driver_gaps"])
            for field in ("driver_sequence", "capture_ns", "frame_seq", "epoch",
                          "exposure_us", "analogue_gain", "digital_gain", "mad_y"):
                self.assertIsNone(b.get(field))
            measure(raw, "--samples", f, code=2)
            for rows in ("0,0,0\n", "0,0,0\n0,2,0\n", "0,0,0\n2,2,0\n",
                         "0,0,0\n1,2,0\n2,0,0\n", "0,0,0\n1,1,0\n", "1,0,0\n2,2,0\n"):
                f.write_text("index,x,y\n"+rows)
                measure(raw, *args, code=2)

    def test_out_of_order_values_and_mismatched_rows(self):
        a, b = samples([4, 5])
        for bad in ([a], [a,b,b], [a,a], [a,b.replace("1,101", "2,101")],
                    [a,b.replace("1033000000", "999999999")], [a,b.replace("101", "104")],
                    [a,b.replace("5500.5", "nan")], [a,b.replace("5500.5", "1e999")],
                    [a,b.replace("1.125", "-1")], [a,b.replace(",5,", ",3,")],
                    [a,b.replace(",5,", ",4,")], [a,b+",2"], [a,""]):
            with self.subTest(rows=bad):
                annotated([40, 41], bad, code=2)
        for args in [(0, 100, 5, 0), (0, 256, 2, 1), (3, 20, 2, 1)]:
            measure(frame(60), "--step", *args, code=2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
