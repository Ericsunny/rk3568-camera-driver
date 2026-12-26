"""Separate observed sidepath evidence and hypothetical tracked-zone alarms."""
import csv
from collections import Counter
from pathlib import Path
import sys
from recordings import check, parse, small, timeline, uint

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import analyze_frame_metrics as main_metrics

COLUMNS = ("generation,packet_generation,driver_seq,stamp_ns,epoch,frame_seq,apply_ns,hit,"
           "score,result,ready_ns,policy,dq_ns,scale_done_ns,qbuf_ns,cpu_ns,serial,skipped,"
           "dq_total,q_total,driver_breaks,send_lost,restart").split(",")
REASONS = {"generation", "age", "order", "unmatched", "timestamp", "clock"}
MAX_GAP = 100000000
MAX_AGE = 200000000


def integer(n):
    check(type(n) is int and 0 <= n <= 2**63-1, "expected nonnegative integer")
    return n


def source_frames(meta_path, meta):
    check(meta_path.suffix == ".meta", "expected frame metrics .meta")
    csv_path = meta_path.with_suffix("")
    check(timeline.regular(csv_path) <= 4*1024*1024, "oversized main metrics")
    frames = {}
    with csv_path.open(encoding="ascii", newline="") as stream:
        reader = csv.DictReader(stream, strict=True)
        check(reader.fieldnames == main_metrics.COLUMNS, "unexpected main frame columns")
        for row in reader:
            key = uint(int(row["epoch"])), uint(int(row["frame_seq"]))
            check(None not in row and all(x and x.isdecimal() for x in row.values()) and
                  key not in frames and len(frames) < 4096, "duplicate or truncated main frame input")
            check(row["completed"] in ("0", "1") and row["input_dmabuf"] in ("0", "1"),
                  "invalid frame state")
            driver = uint(int(row["driver_sequence"]))
            timestamp = integer(int(row["driver_timestamp_ns"]))
            flags = uint(int(row["buffer_flags"]))
            frames[key] = (driver, timestamp, flags & main_metrics.TIMESTAMP_MASK)
    check(0 < len(frames) == uint(meta["stored"]) == uint(meta["seen"]) <= uint(meta["capacity"]),
          "main observation count mismatch")
    return frames


def read(paths, origin, epoch, frames):
    """Accept only the current latest15 trace. A rejected row never extends a streak."""
    previous, hits, last_apply, last_stamp = None, 0, 0, 0
    accepted, rejects = {}, Counter()
    for path in paths:
        check(timeline.regular(path) <= 16*1024*1024, "oversized side trace")
        with path.open(encoding="ascii", newline="") as f:
            reader = csv.DictReader(f, strict=True)
            check(reader.fieldnames == COLUMNS, "unexpected side CSV header")
            for row in reader:
                check(None not in row and all(row.values()) and row["policy"] == "latest15",
                      "incomplete or unsupported side row")
                reason = row["result"]
                if reason != "accepted":
                    check(reason in REASONS, "invalid rejection reason")
                    previous, hits = None, 0
                    rejects[reason] += 1
                    continue
                for name in ("epoch", "frame_seq", "generation", "packet_generation",
                             "hit", "driver_seq", "restart"):
                    row[name] = uint(int(row[name]))
                for name in ("stamp_ns", "apply_ns", "serial", "skipped", "driver_breaks"):
                    row[name] = integer(int(row[name]))
                stamp, applied = row["stamp_ns"], row["apply_ns"]
                check(row["generation"] == row["packet_generation"] > 0 and
                      row["hit"] <= 1 and row["restart"] <= 1, "invalid accepted row")
                check(stamp > last_stamp and stamp >= origin and applied >= last_apply
                      and 0 <= applied-stamp <= MAX_AGE, "invalid side time or age")
                check(frames.get((row["epoch"], row["frame_seq"])) ==
                      (row["driver_seq"], stamp, main_metrics.MONOTONIC), "main frame conflict")
                last_stamp, last_apply = stamp, applied
                if row["epoch"] != epoch:
                    previous, hits = None, 0
                    continue
                seq = row["frame_seq"]
                check(seq not in accepted, "duplicate accepted frame")
                if (not previous or row["restart"] or not row["hit"]
                        or row["generation"] != previous["generation"]
                        or row["serial"] != previous["serial"]+1
                        or row["driver_breaks"] != previous["driver_breaks"]
                        or row["skipped"] != 1
                        or (row["driver_seq"]-previous["driver_seq"]) % 2**32 != 2
                        or stamp-previous["stamp_ns"] > MAX_GAP
                        or applied-previous["apply_ns"] > MAX_AGE):
                    hits = 0
                hits += row["hit"]
                accepted[seq] = dict(t=stamp-origin, applied=applied, hit=row["hit"],
                                     generation=row["generation"], streak=hits)
                previous = row
    return accepted, rejects


def load_trace(doc, meta_path, paths):
    meta = parse(small(meta_path))
    origin = integer(meta["media_origin_ns"])
    check(uint(meta["schema"]) == 1 and meta["clock"] == "CLOCK_MONOTONIC" and origin and
          meta["write_error"] is False and meta["truncated"] is False and
          uint(meta["epochs"]) >= doc["epoch"], "incomplete metrics metadata")
    check(doc["timestamp_source"] == "v4l2-monotonic", "driver time required")
    check(integer(doc["media_origin_ns"]) == origin, "run origin mismatch")
    frames = source_frames(meta_path, meta)
    accepted, rejected = read(paths, origin, doc["epoch"], frames)
    main = {}
    for key, (driver, timestamp, flags) in frames.items():
        if key[0] == doc["epoch"]:
            check(flags == main_metrics.MONOTONIC and timestamp >= origin,
                  "wrong main clock or origin")
            main[key] = driver, timestamp-origin
    check(main, "missing requested epoch")
    return main, accepted, rejected


def explain(report, origin, accepted, rejected):
    used = set()
    for item in report["recordings"]:
        if item["source_ns"] is None:
            continue
        row = accepted.get(item["source_seq"])
        if row:
            check(row["generation"] == item["generation"] and row["hit"] and
                  row["applied"] == item["applied_ns"] and
                  abs(row["t"]-item["source_ns"]) <= 500, "side anchor conflict")
        item["side_anchor"] = "matched" if row else "unobserved"
        if row:
            used.add(row["t"])
    report["side"] = dict(accepted=len(accepted), rejected_rows_all_epochs=rejected,
                          media_origin_ns=origin, policy="latest15")
    for event in report["events"]:
        t = event["start_ns"]
        seen = [r for r in accepted.values() if t <= r["t"] < event["end_ns"]]
        if not seen:
            continue
        hits = [r for r in seen if r["hit"]]
        confirmed = next((r for r in hits if r["streak"] == 3), None)
        if not event["recordings"] and event["trigger_id"] is None:
            if confirmed:
                t0 = confirmed["t"]
                overlaps = sum(e["start_ns"] <= t0 < e["end_ns"] for e in report["events"])
                if t0 in used or overlaps > 1:
                    stage = "shared_confirmation"
                else:
                    stage = ("confirmed_no_recording" if report["alarm_inventory_complete"]
                             else "confirmation_unverified")
            else:
                stage = "positive" if hits else "accepted_negative"
            event["last_observed_stage"] = stage
        event["detection"] = dict(
            accepted=len(seen), hits=len(hits),
            first_hit_delay_ns=hits[0]["t"]-t if hits else None,
            confirmed_ns=confirmed["t"] if confirmed else None,
            apply_delay_ns=confirmed["applied"]-origin-t if confirmed else None)


def simulate(doc, path):
    cfg = parse(small(path))
    check(uint(cfg["schema"]) == 1 and cfg["run"] == doc["run"] and
          uint(cfg["epoch"]) == doc["epoch"], "wrong track input")
    zone = cfg["zone"]
    check(type(zone) is str and zone.strip() and type(cfg["frames"]) is list,
          "missing zone or observation frames")
    x0, y0, x1, y1 = map(uint, cfg["roi"])
    check(x0 < x1 <= 640 and y0 < y1 <= 360, "expected 640x360 coordinates")
    prev_time, prev_seq, generation = -1, None, None
    streaks, alarms = {}, []
    for f in cfg["frames"]:
        t, seq, gen = integer(f["source_ns"]), uint(f["frame_seq"]), uint(f["generation"])
        check(t > prev_time and gen and type(f["points"]) is list, "track frame order or points")
        if (gen != generation or t-prev_time > MAX_GAP or
                (seq-prev_seq) % 2**32 != 2):
            streaks = {}
        inside, seen = {}, set()
        for point in f["points"]:
            identity, x, y = map(uint, point)
            check(x < 640 and y < 360 and identity and identity not in seen, "invalid track")
            seen.add(identity)
            if x0 <= x < x1 and y0 <= y < y1:
                inside[identity] = streaks.get(identity, 0) + 1
                if inside[identity] == 3 and doc["start_ns"] <= t < doc["end_ns"]:
                    alarms.append(dict(id=len(alarms)+1, source_ns=t, track=identity))
        prev_time, prev_seq, generation = t, seq, gen
        streaks = inside
    return zone, alarms
