"""Inspect immutable REC-02 copies. Never infer playback from a filename."""
from collections import defaultdict
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "recording"))
import timeline
from timeline import check, parse, small, uint
from playback import probe

BAD_INPUT = (ValueError, KeyError, TypeError, OverflowError, OSError, IndexError)


def ns(frame):
    # Packet timestamps are recorder-relative milliseconds with three decimals.
    return round(frame.ms * 1000) * 1000


def pixels(path, container, expected):
    # Decode every access unit, including an IDR shared between two segments.
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
           "-f", container, "-protocol_whitelist", "file", "-i", path.resolve(),
           "-map", "0:v:0", "-vsync", "0", "-pix_fmt", "yuv420p",
           "-f", "framehash", "-hash", "sha256", "-"]
    p = subprocess.run(cmd, timeout=120, capture_output=True)
    check(not p.returncode and not p.stderr, "strict decode failed")
    hashes = [row.rsplit(b",", 1)[-1].strip() for row in p.stdout.splitlines()
              if row and not row.startswith(b"#")]
    check(len(hashes) == expected and all(re.fullmatch(b"[a-f0-9]{64}", h) for h in hashes),
          "frame count or digest mismatch")
    return hashes


def verify(segments):
    shape = None
    for s in segments:
        for kind in ("h264", "mp4"):
            size, _ = probe(s, kind)
            check(shape is None or size == shape, "resolution changed")
            shape = size
        n = len(s.frames)
        check(pixels(s.raw, "h264", n) == pixels(s.mp4, "mov", n), "decoded pixels differ")


class TraceConflict(Exception):
    """Conflicting clock evidence cannot be attributed to a single recording."""


def inspect(paths, event, limit, main, origin):
    for p in paths:
        for suffix in (".retiring", ".pending.mp4", ".delivery.json.part",
                       ".pending.json", ".part", ".packets.part"):
            check(not timeline.present(p.with_suffix(suffix)), "unfinished artifact "+suffix)
    segs = sorted((timeline.Segment(p) for p in paths), key=lambda s: s.index)
    rows, gaps, _ = timeline.join(segs)
    first = segs[0]
    check(first.event == event, "event identity changed")
    issues = [g["reason"] for g in gaps]
    by_seq = {f.seq: ns(f) for _, f in rows}
    source = by_seq.get(first.source)
    trigger = by_seq.get(first.trigger)
    if first.source is not None and (source is None or trigger is None):
        issues.append("missing-anchor")
    if trigger is not None:
        check(abs(first.meta["trigger_ts_ms"] * 1000000 - trigger) <= 51000,
              "trigger timestamp conflict")
    if any(ns(b)-ns(a) > limit for (_, a), (_, b) in zip(rows, rows[1:])):
        issues.append("time-gap")
    for seg in segs:
        m = seg.meta
        for key in ("trigger_ts_ms", "trigger_result_applied_ns", "detector_generation",
                    "trigger_source_epoch", "trigger_source_frame_seq", "detection_pipeline"):
            check(m[key] == first.meta[key], "conflicting trigger provenance")
        applied = m["trigger_result_applied_ns"]
        check(type(applied) is int and 0 <= applied < 2**64 and type(m["detection_pipeline"]) is bool,
              "invalid detector metadata")
        generation = uint(m["detector_generation"])
        if first.source is not None:
            opened = m["opened_mono_ns"]
            check(type(opened) is int and 0 < applied <= opened < 2**64,
                  "detector not applied before opening")
            # Packet times are relative to a nonnegative monotonic origin and
            # rounded to the nearest microsecond. Never credit impossible times.
            if source is not None:
                check(applied + 500 >= origin + source, "detector applied before capture")
            check((m["detection_pipeline"] and not generation) or
                  (not m["detection_pipeline"] and generation and
                   m["timestamp_source"] == "v4l2-monotonic"), "invalid detection mode")
        a, b = uint(m["first_driver_seq"]), uint(m["last_driver_seq"])
        if (b-a) % 2**32 != len(seg.frames)-1:
            issues.append("driver-gap")
        elif main and not m["source_gap_count"]:
            for i, frame in enumerate(seg.frames):
                actual = main.get((seg.epoch, frame.seq))
                if actual is not None and (actual[0] != (a+i) % 2**32 or
                                           abs(actual[1]-ns(frame)) > 500):
                    raise TraceConflict(f"main and packet table disagree at frame {frame.seq}")
    for prev, cur in zip(segs, segs[1:]):
        check(prev.meta["close_reason"] == "max_duration", "unexpected continuation")
        delta = cur.frames[0].seq - prev.frames[-1].seq
        if (cur.meta["first_driver_seq"] - prev.meta["last_driver_seq"]) % 2**32 != delta:
            issues.append("driver-gap")
    record = dict(id=event, segments=len(segs), source_ns=source, source_seq=first.source,
                  trigger_frame_ns=trigger, start_ns=ns(rows[0][1]), last_ns=ns(rows[-1][1]),
                  applied_ns=first.meta.get("trigger_result_applied_ns"),
                  generation=first.meta.get("detector_generation"),
                  issues=sorted(set(issues)), verified_frames=0)
    if issues:
        record["status"] = "discontinuous"
    elif not all(s.complete for s in segs):
        record["status"] = "unsealed"
    else:
        try:
            verify(segs)
        except BAD_INPUT + (subprocess.SubprocessError,) as e:
            record.update(status="decode_failed", issues=[str(e)])
        else:
            record.update(status="playable", verified_frames=len(rows))
    return record


def collect(run, labels, main=None):
    check(run.is_dir() and not run.is_symlink() and run.name == labels["run"],
          "run identity mismatch")
    groups = defaultdict(list)
    # A receipt, payload or pending file can survive a lost metadata file.
    members = list(run.glob("event*"))
    indexed = set()
    for path in sorted(p for p in members if p.suffix == ".json"):
        if not re.fullmatch(timeline.STEM, path.stem):
            continue
        meta = parse(small(path))
        indexed.add(path.stem)
        if uint(meta.get("epoch")) != labels["epoch"]:
            continue
        check(meta["timestamp_source"] == labels["timestamp_source"], "clock mismatch")
        groups[uint(meta["event_id"])].append(path)
    results = []
    for event, paths in sorted(groups.items()):
        try:
            results.append(inspect(paths, event, labels.get("max_interval_ns", 100000000),
                                   main, labels.get("media_origin_ns", 0)))
        except BAD_INPUT as e:
            results.append(dict(id=event, status="invalid", source_ns=None, issues=[str(e)],
                                verified_frames=0, segments=len(paths)))
    unindexed = sorted(p.name for p in members if p.name.partition(".")[0] not in indexed)
    return results, unindexed
