import json
import sys
import unittest

from exposure import report


def step(i=0, delay=2):
    start = 1_000_000_000+i*500_000_000
    low, high = (200, 400) if i%2 == 0 else (400, 200)
    frames = []
    for j in range(8):
        y = 60+(low if j < 2+delay else high)/10
        sof = (0xfffffffd+i*8+j) % (1<<32)
        ns = start+j*33333333
        frames.append(dict(epoch=1, sof=sof, sequence=(sof+7) % (1<<32), sof_ns=ns,
                           dq_ns=ns+48000000, y=y, stats_y=y-2, stats_sof=sof,
                           gain=1, light=400, vts=2250))
    return dict(epoch=1, clock="monotonic_ns", mapping_verified=True, period_ns=33333333,
                single_controller=True, mode="imx415_linear", request_ns=start+70000000,
                return_ns=start+74000000, rc=0, from_lines=low, to_lines=high,
                write=dict(done_ns=start+73000000, rc=0, shr0=2250-high),
                predicted_sof=frames[4]["sof"], frames=frames)


class Trace(unittest.TestCase):
    def test_histogram(self):
        trials = [step(i) for i in range(40)]
        result = report(trials)
        self.assertEqual(result["steps"][0]["request_sof"], 0xffffffff)
        self.assertEqual(result["steps"][0]["response_sof"], 1)
        group = result["groups"][0]
        self.assertEqual(group["two_sof_intervals_to_visible_y"], "consistent")
        for d in ("up", "down"):
            self.assertEqual(group[d]["write_to_y"], {2: 20})
            self.assertEqual(group[d]["matched"], 20)
        trials[-1] = step(39, 3)
        group = report(trials)["groups"][0]
        self.assertEqual(group["two_sof_intervals_to_visible_y"], "not_uniformly_two")
        self.assertEqual(group["down"]["matched"], 19)
        self.assertEqual(group["down"]["write_to_y"], {2: 19, 3: 1})
        trials[-1].pop("write")
        self.assertEqual(report(trials)["groups"][0]["two_sof_intervals_to_visible_y"],
                         "insufficient")

    def test_unknown(self):
        t = step()
        del t["write"], t["predicted_sof"], t["frames"][3]["stats_y"]
        r = report([t])["steps"][0]
        self.assertIsNone(r["prediction_hit"])
        self.assertIsNone(r["write_to_y"])
        self.assertEqual(r["stats_issue"], "missing_stats")
        self.assertEqual(r["request_to_y"], 2)
        t = step()
        t["frames"][3]["stats_sof"] = 123
        self.assertEqual(report([t])["steps"][0]["stats_issue"], "stats_mapping")

    def test_different_anchors(self):
        t = step()
        t["write"]["done_ns"] += 33000000
        t["return_ns"] += 33000000
        r = report([t])["steps"][0]
        self.assertEqual((r["request_to_y"], r["write_to_y"]), (2, 1))

    def test_bad_windows(self):
        for field, value, reason in [
                ("gain", 2, "gain_light_or_vts_changed"), ("vts", 2251, "gain_light_or_vts_changed"),
                ("light", 315, "gain_light_or_vts_changed"), ("sof", 123, "sof_gap_or_duplicate"),
                ("sequence", 9, "sequence_mapping_changed"), ("epoch", 2, "reopen"),
                ("sof_ns", 100, "time_order"), ("dq_ns", 1, "dq_time"),
                ("y", 235, "clipped"), ("y", None, "invalid_y")]:
            t = step()
            t["frames"][3][field] = value
            self.assertEqual(report([t])["rejected"], {reason: 1})
        for key, value, reason in [
                ("mapping_verified", False, "unverified_mapping"), ("rc", -1, "control_failed"),
                ("single_controller", False, "controller"), ("clock", "wall", "clock"),
                ("period_ns", 16000000, "frame_period_changed"), ("write", {"rc": -5}, "write_failed"),
                ("write", {"rc": 0, "shr0": 300}, "shr0_mismatch")]:
            t = step()
            t[key] = value
            self.assertEqual(report([t])["rejected"], {reason: 1})
        t = step(delay=9)
        t["frames"][4]["y"] = 105
        self.assertEqual(report([t])["rejected"], {"no_sustained_response": 1})
        self.assertEqual(report([step(), step()])["rejected"], {"overlap_or_reorder": 1})

    def test_restart(self):
        t = step()
        for f in t["frames"]:
            f["epoch"] = 2
            f["sequence"] += 8
        t["epoch"] = 2
        r = report([step(), t, step(1)])
        self.assertEqual(r["rejected"], {"old_epoch": 1})
        self.assertEqual(r["groups"][0]["up"]["valid"], 2)


if __name__ == "__main__":
    if sys.argv[1:] == ["--demo"]:
        for i in range(40):
            print(json.dumps(step(i)))
    else:
        unittest.main()
