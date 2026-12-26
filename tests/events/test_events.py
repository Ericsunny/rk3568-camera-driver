"""Evaluate actual REC-02 H.264 segments, journals and MP4 receipts."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/recording"))
from sample import generate

CLI = ROOT / "tools/events/evaluate.py"
MS = 1000000


def label(name, start, end, scene="night", zone="door"):
    return dict(id=name, start_ns=start*MS, end_ns=end*MS, scene=scene, zone=zone)


def store(path, doc):
    path.write_text(json.dumps(doc))


def amend(run, stem, **values):
    path = run / (stem+".json")
    data = json.loads(path.read_bytes())
    data.update(values)
    store(path, data)
    receipt = run / (stem+".delivery.json")
    seal = json.loads(receipt.read_bytes())
    seal["metadata_sha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
    store(receipt, seal)


class Evaluation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.suite = tempfile.TemporaryDirectory()
        cls.original = Path(cls.suite.name)/"original"
        generate(Path(cls.suite.name), cls.original)

    @classmethod
    def tearDownClass(cls):
        cls.suite.cleanup()

    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.path = Path(d.name)
        self.run_dir = shutil.copytree(self.original, self.path/"run-00000001")
        self.manual = dict(schema=1, run=self.run_dir.name, epoch=7, expected_event_ids=[1],
                           timestamp_source="v4l2-monotonic",
                           start_ns=0, end_ns=3600*1000*MS,
                           events=[label("A", 10200, 10600)])
        self.labels = self.path/"truth.json"

    def evaluate(self, *args, code=0):
        store(self.labels, self.manual)
        p = subprocess.run([sys.executable, CLI, self.labels, self.run_dir, *args],
                           timeout=40, capture_output=True)
        self.assertEqual(code, p.returncode, p.stderr.decode())
        if code:
            self.assertFalse(p.stdout)
            self.assertIn(b"rejected", p.stderr)
            return
        return json.loads(p.stdout)

    def test_two_people_one_trigger_and_two_playable_intervals(self):
        self.manual["events"].extend([label("B", 10300, 11200, "day", "aisle"),
                                      label("C", 15000, 17000)])
        out = self.evaluate()
        self.assertEqual(out["total"]["truth"], 3)
        self.assertEqual(out["total"]["triggered"], 1)
        self.assertEqual(out["total"]["recorded"], 2)
        self.assertAlmostEqual(out["total"]["recording_rate"], 2/3)
        self.assertEqual(out["scenes"]["day"]["recorded"], 1)
        self.assertEqual(out["zones"]["door"]["truth"], 2)
        self.assertEqual(out["events"][0]["source_delay_ns"], 200*MS)
        self.assertEqual(out["events"][0]["trigger_frame_delay_ns"], 233333000)
        self.assertEqual(out["events"][1]["outcome"], "covered_without_own_trigger")
        self.assertEqual(out["events"][2]["outcome"], "no_matching_recording")
        self.assertIsNone(out["events"][2]["detection"])
        self.assertEqual(out["recordings"][0]["verified_frames"], 45)
        self.assertEqual(out["recordings"][0]["segments"], 2)

    def test_empty_truth_and_unattended_hour(self):
        self.manual["events"] = []
        out = self.evaluate()
        self.assertIsNone(out["total"]["trigger_recall"])
        self.assertIsNone(out["total"]["recording_rate"])
        self.assertEqual(out["false_triggers"], [1])
        self.assertEqual(out["false_per_hour"], 1)
        self.assertEqual(out["false_per_empty_hour"], 1)

    def test_interval_end_is_exclusive_and_window_limits_alarm_count(self):
        self.manual["events"] = [label("A", 10100, 10400)]
        self.assertEqual(self.evaluate()["false_triggers"], [1])
        self.manual["end_ns"] = 10400*MS
        result = self.evaluate()
        self.assertEqual(result["false_triggers"], [])
        self.assertEqual(result["total"]["recorded"], 1)

    def test_last_frame_cannot_prove_future_coverage(self):
        self.manual["events"] = [label("A", 10300, 11467)]
        result = self.evaluate()
        self.assertEqual(result["total"]["triggered"], 1)
        self.assertEqual(result["total"]["recorded"], 0)
        self.assertEqual(result["events"][0]["outcome"], "partial_or_unverified")

    def test_manual_or_unattributed_not_automatic(self):
        for stem in ("event-01", "event-01-s1"):
            amend(self.run_dir, stem, trigger_source_epoch=0, trigger_source_frame_seq=0)
        out = self.evaluate()
        self.assertEqual((out["total"]["triggered"], out["total"]["recorded"]), (0, 0))
        self.assertEqual(out["unattributed"], [1])
        self.assertEqual(out["false_triggers"], [])

    def test_incomplete_receipt_or_continuation(self):
        (self.run_dir/"event-01-s1.delivery.json").unlink()
        result = self.evaluate()
        self.assertEqual(result["total"]["recorded"], 0)
        self.assertEqual(result["recordings"][0]["status"], "unsealed")
        (self.run_dir/"event-01-s1.json").unlink()
        self.assertIn("continuation-unavailable", self.evaluate()["recordings"][0]["issues"])

    def test_integrity_failure_is_visible_and_does_not_change_denominator(self):
        (self.run_dir/"event-01.mp4").write_bytes(b"truncated")
        out = self.evaluate()
        self.assertEqual((out["total"]["truth"], out["total"]["recorded"]), (1, 0))
        self.assertEqual(out["recordings"][0]["status"], "invalid")
        self.assertEqual(out["inconclusive"], [1])

    def test_resealed_damaged_movie_still_fails_decode(self):
        path = self.run_dir/"event-01.mp4"
        path.write_bytes(b"broken mp4")
        receipt = self.run_dir/"event-01.delivery.json"
        data = json.loads(receipt.read_bytes())
        data["output_sha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
        store(receipt, data)
        result = self.evaluate()
        self.assertEqual(result["total"]["recorded"], 0)
        self.assertEqual(result["recordings"][0]["status"], "decode_failed")

    def test_driver_gap_or_missing_trigger_not_counted(self):
        amend(self.run_dir, "event-01-s1", source_gap_count=1)
        self.assertIn("driver-gap", self.evaluate()["recordings"][0]["issues"])
        for stem in ("event-01", "event-01-s1"):
            amend(self.run_dir, stem, trigger_source_frame_seq=99)
        self.assertEqual(self.evaluate()["total"]["triggered"], 0)

    def test_no_recordings_still_counts_misses(self):
        self.run_dir = self.path/"other"
        self.run_dir.mkdir()
        self.manual["run"] = "other"
        self.assertEqual(self.evaluate()["total"]["recording_rate"], 0)

    def test_bad_labels_and_clock_are_rejected(self):
        original = self.manual
        for change in [dict(run="another"), dict(epoch=True), dict(start_ns=-1),
                       dict(events=[label("a", 3, 2)]), dict(events=[label("a", 3, 3)]),
                       dict(events=original["events"]*2), dict(start_ns=20000*MS),
                       dict(timestamp_source="dqbuf-monotonic")]:
            self.manual = dict(original, **change)
            with self.subTest(change=change):
                self.evaluate(code=2)

    def test_independent_triggers_duplicate_and_earliest_deadline(self):
        generate(self.path, self.run_dir, event=2, split=False)
        self.manual["events"] = [label("long", 10000, 22000)]
        self.assertEqual(self.evaluate()["duplicates"], [2])
        self.manual["events"].append(label("brief", 10300, 10600))
        result = self.evaluate()
        self.assertEqual(result["total"]["triggered"], 2)
        self.assertEqual([e["trigger_id"] for e in result["events"]], [2, 1])
        self.assertEqual(result["duplicates"], [])


    def side(self, rows):
        base = self.path/"frames.csv"
        subprocess.run([ROOT/"build/host-next/events_metrics", base], check=True)
        meta = json.loads((self.path/"frames.csv.meta").read_bytes())
        self.assertEqual(meta["media_origin_ns"], 79550000000)
        self.manual["media_origin_ns"] = 79550000000
        header = ("generation,packet_generation,driver_seq,stamp_ns,epoch,frame_seq,apply_ns,"
                  "hit,score,result,ready_ns,policy,dq_ns,scale_done_ns,qbuf_ns,cpu_ns,"
                  "serial,skipped,dq_total,q_total,driver_breaks,send_lost,restart\n")
        sides = self.path/"frames.csv.side.csv"
        sides.write_text(header + "".join(rows))
        return ("--side", sides, "--meta", self.path/"frames.csv.meta")

    @staticmethod
    def row(i, hit=1, reason="accepted", restart=0, packet=1, offset=0, serial=None):
        stamp = 89550000000 + ((8+2*i)*1000000+15)//30*1000 + offset
        return (f"1,{packet},{158+2*i},{stamp},7,{108+2*i},{stamp+50000000},"
                f"{hit},0.9,{reason},{stamp+41000000},latest15,0,0,0,0,"
                f"{i+1 if serial is None else serial},1,0,0,0,0,{restart}\n")

    def test_funnel_verifies_source_and_origin(self):
        args = self.side([self.row(i) for i in range(3)])
        out = self.evaluate(*args)
        self.assertEqual(out["events"][0]["detection"]["hits"], 3)
        self.assertEqual(out["events"][0]["detection"]["first_hit_delay_ns"], 66667000)
        self.assertEqual(out["events"][0]["detection"]["confirmed_ns"], 10400*MS)
        self.assertEqual(out["events"][0]["detection"]["apply_delay_ns"], 250*MS)
        self.assertEqual(out["recordings"][0]["side_anchor"], "matched")
        meta = json.loads(args[-1].read_bytes())
        meta["media_origin_ns"] += 1000000
        store(args[-1], meta)
        self.evaluate(*args, code=2)

    def test_reject_restart_and_negative_break_streak(self):
        for change in (dict(hit=0), dict(reason="age"), dict(restart=1), dict(serial=7)):
            directory = tempfile.TemporaryDirectory()
            self.addCleanup(directory.cleanup)
            self.path = Path(directory.name)
            args = self.side([self.row(0), self.row(1, **change), self.row(2)])
            result = self.evaluate(*args)
            self.assertIsNone(result["events"][0]["detection"]["confirmed_ns"])

    def test_no_hits_and_missing_evidence_are_different(self):
        args = self.side([self.row(0, hit=0)])
        self.manual["events"].append(label("none", 20000, 20500))
        out = self.evaluate(*args)
        self.assertEqual(out["events"][0]["detection"]["accepted"], 1)
        self.assertEqual(out["events"][0]["detection"]["hits"], 0)
        self.assertIsNone(out["events"][1]["detection"])
        self.assertEqual(out["recordings"][0]["side_anchor"], "unobserved")

    def test_accepted_side_rows_must_have_main_frame_evidence_even_when_missed(self):
        self.run_dir = self.path/"empty"
        self.run_dir.mkdir()
        self.manual["run"] = "empty"
        args = self.side([self.row(0), self.row(1), self.row(2)])
        out = self.evaluate(*args)
        self.assertEqual(out["events"][0]["detection"]["confirmed_ns"], 10400*MS)
        main = self.path/"frames.csv"
        original = main.read_text()
        for bad in [original.replace("7,108,158,", "7,108,321,"),
                    original.replace("89816667000", "89816668000"),
                    original.replace("7,108,", "6,108,"), original.splitlines()[0]+"\n"]:
            main.write_text(bad)
            self.evaluate(*args, code=2)

    def test_confirmation_does_not_prove_recording_admission(self):
        self.run_dir=self.path/"empty"
        self.run_dir.mkdir()
        self.manual.update(run="empty", expected_event_ids=[])
        args=self.side([self.row(0),self.row(1),self.row(2)])
        out=self.evaluate(*args)
        self.assertEqual(out["events"][0]["last_observed_stage"], "confirmed_no_recording")

    def test_unattended_metrics_with_overlap(self):
        self.manual["events"] = [label("A", 10200, 10600), label("B", 10400, 10800)]
        out = self.evaluate()
        self.assertEqual(out["empty_ns"], (3600000-600)*MS)
        self.manual["events"] = [label("full", 0, 3600000)]
        self.assertIsNone(self.evaluate()["false_per_empty_hour"])

    def test_inconclusive_alarm_rates_are_marked(self):
        (self.run_dir/"event-01.mp4").write_bytes(b"broken")
        out = self.evaluate()
        self.assertFalse(out["alarm_inventory_complete"])
        self.assertIsNone(out["false_per_hour"])

    def test_alarm_inventory_requires_an_independent_cross_check(self):
        self.manual["events"] = []
        self.manual.pop("expected_event_ids")
        data = self.evaluate()
        self.assertFalse(data["alarm_inventory_complete"])
        self.assertIsNone(data["false_per_empty_hour"])
        self.manual["expected_event_ids"] = [1, 2]
        data = self.evaluate()
        self.assertEqual(data["missing_event_ids"], [2])
        self.assertIsNone(data["false_per_hour"])
        self.manual["expected_event_ids"] = [1, 1]
        self.evaluate(code=2)

    def test_no_metadata_cannot_certify_a_zero_alarm_rate(self):
        for p in self.run_dir.glob("*.json"):
            p.unlink()
        data = self.evaluate()
        self.assertIsNone(data["false_per_hour"])
        self.assertEqual(data["missing_event_ids"], [1])
        self.manual["expected_event_ids"] = []
        self.assertFalse(self.evaluate()["alarm_inventory_complete"])
        self.run_dir = self.path/"empty"
        self.run_dir.mkdir()
        self.manual["run"] = "empty"
        self.assertEqual(self.evaluate()["false_per_hour"], 0)

    def test_continuation_must_keep_trigger_identity(self):
        for fields in (dict(trigger_ts_ms=0), dict(trigger_result_applied_ns=1),
                       dict(detector_generation=2)):
            amend(self.run_dir, "event-01-s1", **fields)
            out = self.evaluate()
            self.assertEqual(out["total"]["recorded"], 0)
            self.assertEqual(out["recordings"][0]["status"], "invalid")
            amend(self.run_dir, "event-01-s1", detector_generation=1,
                  trigger_result_applied_ns=90000000000, trigger_ts_ms=10433.3)

    def test_malformed_automatic_source_is_inconclusive(self):
        for stem in ("event-01", "event-01-s1"):
            amend(self.run_dir, stem, trigger_result_applied_ns=0)
        out = self.evaluate()
        self.assertEqual(out["total"]["recorded"], 0)
        self.assertFalse(out["alarm_inventory_complete"])

    def test_cannot_reuse_a_detector_source_under_a_second_id(self):
        for suffix in ("", "-s1"):
            old, new = "event-01"+suffix, "event-02"+suffix
            for ext in (".json", ".h264", ".mp4", ".packets.csv", ".delivery.json"):
                shutil.copyfile(self.run_dir/(old+ext), self.run_dir/(new+ext))
            amend(self.run_dir, new, event_id=2, file=new+".h264")
            receipt = self.run_dir/(new+".delivery.json")
            seal = json.loads(receipt.read_bytes())
            seal.update(event_id=2, source_json=new+".json", source_video=new+".h264",
                        output_video=new+".mp4")
            store(receipt, seal)
        self.manual["expected_event_ids"] = [1, 2]
        self.manual["events"].append(label("B", 10300, 10800))
        self.evaluate(code=2)

    def test_unbound_or_shifted_origin_cannot_explain_a_miss(self):
        self.run_dir = self.path/"empty"
        self.run_dir.mkdir()
        self.manual.update(run="empty", expected_event_ids=[])
        args = self.side([self.row(i) for i in range(3)])
        self.manual["media_origin_ns"] += 100*MS
        self.evaluate(*args, code=2)
        del self.manual["media_origin_ns"]
        self.evaluate(*args, code=2)

    def test_incomplete_csv_and_nonanchor_ledger_conflicts(self):
        args = self.side([self.row(i) for i in range(3)])
        main = self.path/"frames.csv"
        for path in (main, args[1]):
            full = path.read_text()
            rows = full.splitlines()
            rows[1] = ",".join(rows[1].split(",")[:-1])
            path.write_text("\n".join(rows)+"\n")
            with self.subTest(truncated=path.name):
                self.evaluate(*args, code=2)
            path.write_text(full)
        rows = main.read_text().splitlines()
        # Frame 109 has no detection but is also present in the packet ledger.
        fields = rows[2].split(",")
        fields[5] = str(int(fields[5])+MS)
        rows[2] = ",".join(fields)
        main.write_text("\n".join(rows)+"\n")
        self.evaluate(*args, code=2)

    def test_trigger_mode_and_open_time_must_be_possible(self):
        for change in (dict(trigger_result_applied_ns=90000000002),
                       dict(detection_pipeline=True),
                       dict(timestamp_source="dqbuf-monotonic")):
            for stem in ("event-01", "event-01-s1"):
                amend(self.run_dir, stem, **change)
            self.manual["timestamp_source"] = change.get("timestamp_source", "v4l2-monotonic")
            out = self.evaluate()
            with self.subTest(field=change):
                self.assertEqual(out["total"]["triggered"], 0)
                self.assertEqual(out["total"]["recorded"], 0)
                self.assertFalse(out["alarm_inventory_complete"])
            for stem in ("event-01", "event-01-s1"):
                amend(self.run_dir, stem, detection_pipeline=False,
                      trigger_result_applied_ns=90000000000, timestamp_source="v4l2-monotonic")
        self.manual["timestamp_source"] = "v4l2-monotonic"
        for stem in ("event-01", "event-01-s1"):
            amend(self.run_dir, stem, detection_pipeline=True, detector_generation=0)
        self.assertEqual(self.evaluate()["total"]["recorded"], 1)

    def test_application_cannot_predate_its_source_without_a_side_trace(self):
        # The packet table rounds to microseconds. An unbound origin is at least zero.
        for origin, applied, expected in ((None, 1, 0), (79550000000, 89949999499, 0),
                                          (79550000000, 89949999500, 1),
                                          (79550000000, 89950000000, 1)):
            if origin is not None:
                self.manual["media_origin_ns"] = origin
            for stem in ("event-01", "event-01-s1"):
                amend(self.run_dir, stem, trigger_result_applied_ns=applied)
            out = self.evaluate()
            with self.subTest(origin=origin, applied=applied):
                self.assertEqual(out["total"]["triggered"], expected)
                self.assertEqual(out["total"]["recorded"], expected)
                self.assertEqual(out["alarm_inventory_complete"], bool(expected))
        for malformed in (True, -1, 0, "79550000000", 2**64):
            self.manual["media_origin_ns"] = malformed
            with self.subTest(origin=malformed):
                self.evaluate(code=2)

    def test_pending_artifacts_block_an_otherwise_valid_receipt(self):
        for ext in (".pending.mp4", ".delivery.json.part", ".pending.json", ".packets.part", ".part"):
            f = self.run_dir/("event-01-s1"+ext)
            f.write_bytes(b"interrupted")
            out = self.evaluate()
            with self.subTest(ext=ext):
                self.assertEqual(out["total"]["recorded"], 0)
                self.assertEqual(out["inconclusive"], [1])
            f.unlink()

    def test_a_shared_confirmation_does_not_diagnose_an_individual(self):
        (self.run_dir/"event-01.delivery.json").unlink()
        self.manual["events"] = [label("A", 10395, 10500), label("B", 10395, 10600)]
        data = self.evaluate(*self.side([self.row(i) for i in range(3)]))
        a, b = data["events"]
        self.assertEqual(a["trigger_id"], 1)
        self.assertIsNone(b["trigger_id"])
        self.assertEqual(b["last_observed_stage"], "shared_confirmation")
        self.assertEqual(b["detection"]["confirmed_ns"], 10400*MS)

    def test_generation_age_and_duplicate_rows(self):
        args = self.side([self.row(0, packet=2)])
        self.evaluate(*args, code=2)
        for rows in ([self.row(0), self.row(0)], [self.row(2, hit=0)],
                     [self.row(0).replace("89866667000", "90166667000")]):
            path = args[1]
            path.write_text(path.read_text().splitlines()[0]+"\n"+"".join(rows))
            self.evaluate(*args, code=2)

    def tracks(self, observations):
        path = self.path/"tracks.json"
        frames = [dict(source_ns=t*MS, frame_seq=100+2*i, generation=1, points=p)
                  for i, (t, p) in enumerate(observations)]
        data = dict(schema=1, run=self.run_dir.name, epoch=7, zone="door",
                    roi=[0, 0, 100, 100], frames=frames)
        store(path, data)
        return path

    def test_zone_triggers_are_separate_and_deduplicated(self):
        track = self.tracks([(10200+60*i, [[9, 40, 70], [2, 100, 40]]) for i in range(6)])
        result = self.evaluate("--tracks", track)
        self.assertEqual(result["zone_replay"]["matched"], 1)
        self.assertEqual(result["zone_replay"]["triggers"],
                         [dict(id=1, source_ns=10320*MS, track=9)])
        self.assertEqual(result["events"][0]["source_delay_ns"], 200*MS)

    def test_zone_identity_gap_and_boundary(self):
        a, b = [[1, 10, 30]], [[2, 10, 30]]
        track = self.tracks([(10200, a), (10250, b), (10300, a), (10500, a), (10550, a)])
        self.assertEqual(self.evaluate("--tracks", track)["zone_replay"]["triggers"], [])
        doc = json.loads(track.read_bytes())
        doc["frames"][0]["points"] = a+a
        store(track, doc)
        self.evaluate("--tracks", track, code=2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
