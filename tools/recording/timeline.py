"""Index one immutable copy of a recording run. Never follow paths from JSON."""
import argparse
from dataclasses import dataclass
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import stat
import subprocess
import sys

HEADER = "frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start"
STEM = r"event[-_][-a-zA-Z0-9_]{0,154}"


def check(ok, why):
    if not ok:
        raise ValueError(why)


def regular(path):
    mode = path.lstat()
    check(stat.S_ISREG(mode.st_mode) and mode.st_nlink == 1, f"unsafe member {path.name}")
    return mode.st_size


def present(path):
    if path.is_symlink() or path.exists():
        regular(path)
        return True
    return False


def digest(path, offset=0, length=None):
    size = regular(path)
    length = size - offset if length is None else length
    check(0 <= length <= size - offset, "invalid byte extent")
    result = sha256()
    with path.open("rb") as f:
        f.seek(offset)
        while length:
            block = f.read(min(length, 1024 * 1024))
            check(block, "short read")
            result.update(block)
            length -= len(block)
    return result.hexdigest()


def small(path):
    check(regular(path) <= 1048576, "oversized document")
    return path.read_bytes()


def parse(data):
    def unique(items):
        check(len(items) == len(dict(items)), "duplicate JSON key")
        return dict(items)
    value = json.loads(data, object_pairs_hook=unique)
    check(type(value) is dict, "expected object")
    return value


def uint(value):
    check(type(value) is int and 0 <= value <= 0xffffffff, "invalid unsigned field")
    return value


@dataclass
class Frame:
    seq: int
    ms: float
    offset: int
    ordinal: int
    idr: int
    size: int = 0
    packets: int = 0


def ledger(path):
    check(regular(path) <= 4 * 1024 * 1024, "oversized packet table")
    frames = []
    offset = 0
    with path.open(encoding="ascii") as f:
        check(f.readline().rstrip("\n") == HEADER, "bad packet header")
        for line in f:
            seq, packet, media, capture, size, key = line.rstrip("\n").split(",")
            seq, packet, size = map(lambda x: uint(int(x)), (seq, packet, size))
            ms = float(capture)
            check(0 <= ms < 9e12 and abs(float(media)-ms) <= .001001
                  and size > 0 and key in ("0", "1"), "bad packet timing, size or key")
            if not frames or frames[-1].seq != seq:
                if frames:
                    check(seq > frames[-1].seq and ms > frames[-1].ms, "frame order conflict")
                else:
                    check(key == "1", "segment has no initial IDR")
                idr = len(frames) if key == "1" else frames[-1].idr
                frames.append(Frame(seq, ms, offset, len(frames), idr))
            frame = frames[-1]
            check(packet == frame.packets and ms == frame.ms, "packet cursor conflict")
            frame.size += size
            frame.packets += 1
            offset += size
    check(frames, "empty packet table")
    return frames


class Segment:
    def __init__(self, path):
        self.path, self.stem = path, path.stem
        self.meta = m = parse(small(path))
        self.event, self.index = uint(m["event_id"]), uint(m["segment_index"])
        self.epoch = uint(m.get("epoch", 0))
        self.trigger = uint(m["trigger_seq"])
        self.source = None
        if m.get("trigger_source_epoch"):
            check(self.epoch == uint(m["trigger_source_epoch"]), "trigger epoch conflict")
            self.source = uint(m["trigger_source_frame_seq"])
            check(self.source <= self.trigger, "source after trigger")
        self.raw = path.with_suffix(".h264")
        self.mp4 = path.with_suffix(".mp4")
        self.csv = path.with_suffix(".packets.csv")
        self.receipt = path.with_suffix(".delivery.json")
        check(m["schema"] == 2 and m["write_error"] is False
              and isinstance(m["file"], str) and m["file"].split("/")[-1] == self.raw.name
              and m["timestamp_source"] in ("v4l2-monotonic", "dqbuf-monotonic"),
              f"invalid source {self.stem}")
        self.frames = f = ledger(self.csv)
        check(f[-1].offset + f[-1].size == uint(m["bytes"])
              and abs(f[0].ms - m["first_ts_ms"]) <= .051
              and abs(f[-1].ms - m["last_ts_ms"]) <= .051, "packet extent mismatch")
        self.has_raw, self.has_mp4 = present(self.raw), present(self.mp4)
        if self.has_raw:
            check(regular(self.raw) == m["bytes"], "raw size mismatch")
        self.report = None
        if present(self.receipt):
            self.report = r = parse(small(self.receipt))
            check(r["schema"] == 1 and r["status"] == "complete"
                  and r["source_json"] == path.name and r["source_video"] == self.raw.name
                  and r["output_video"] == self.mp4.name and r["close_reason"] == m["close_reason"]
                  and uint(r["event_id"]) == self.event and uint(r["segment_index"]) == self.index
                  and uint(r["video_frames"]) == len(f), "receipt conflict")
            for key, member in (("source", self.raw), ("metadata", path), ("packet_log", self.csv),
                                ("output", self.mp4)):
                expected = r[key + "_sha256"]
                check(re.fullmatch("[0-9a-f]{64}", expected)
                      and (not present(member) or digest(member) == expected),
                      f"{self.stem} {key} hash conflict")
        self.complete = bool(self.report and self.has_raw and self.has_mp4)

    def evidence(self):
        if self.complete:
            return "four-hashes"
        if self.has_raw:
            return "raw-hash" if self.report else "raw-unsealed"
        return "ledger-hashes" if self.report else "ledger-only"

    def position(self, frame):
        key = self.frames[frame.idr]
        return dict(stem=self.stem, segment_index=self.index, frame=frame.seq,
                    ordinal=frame.ordinal, capture_ms=frame.ms, packets=frame.packets,
                    decode_frame=key.seq, decode_ordinal=key.ordinal, raw_offset=key.offset,
                    evidence=self.evidence())


def event_segments(run, event):
    check(run.is_dir() and not run.is_symlink(), "expected one run directory")
    segments = []
    for path in sorted(run.glob("event*.json")):
        if not re.fullmatch(STEM, path.stem):
            continue
        if parse(small(path))["event_id"] == event:
            check(not present(path.with_suffix(".retiring")), "retirement in progress")
            segments.append(Segment(path))
    return sorted(segments, key=lambda s: s.index)


def join(segments):
    rows, gaps, overlap = [], [], []
    expected = 0
    for s in segments:
        first = segments[0]
        check((s.event, s.epoch, s.trigger, s.source, s.meta["timestamp_source"]) ==
              (first.event, first.epoch, first.trigger, first.source, first.meta["timestamp_source"]),
              "event or epoch conflict")
        check(s.index >= expected, "duplicate segment index")
        if s.index > expected:
            gaps.append(dict(reason="missing-segment", start=expected, stop=s.index))
        expected = s.index + 1
        if s.meta.get("source_gap_count"):
            gaps.append(dict(reason="driver-gap", segment=s.index, count=uint(s.meta["source_gap_count"])))
        for f in s.frames:
            if rows:
                prev, last = rows[-1]
                if f.seq == last.seq:
                    check(s.index == prev.index+1 and f.ordinal == 0 and f.ms == last.ms
                          and f.size == last.size and last.idr == last.ordinal,
                          "overlap identity conflict")
                    proof = prev.has_raw and s.has_raw
                    overlap.append(dict(frame=f.seq, bytes=f.size, verified=proof))
                    if proof:
                        check(digest(prev.raw, last.offset, last.size) == digest(s.raw, 0, f.size),
                              "overlap payload conflict")
                        continue
                    gaps.append(dict(reason="overlap-unverified", frame=f.seq))
                else:
                    check(f.seq > last.seq and f.ms > last.ms, "cross-segment order conflict")
                    if f.seq > last.seq+1:
                        gaps.append(dict(reason="missing-frame", start=last.seq+1, stop=f.seq))
            rows.append((s, f))
    if segments and segments[-1].meta["close_reason"] == "max_duration":
        gaps.append(dict(reason="continuation-unavailable", start=expected))
    return rows, gaps, overlap


def query(run, event, frame=None, source=False, start=None, end=None):
    check((start is None and end is None) or (start is not None and end is not None
          and math.isfinite(start) and math.isfinite(end) and start < end),
          "expected a finite half-open range")
    segments = event_segments(run, event)
    rows, gaps, overlap = join(segments)
    first = segments[0] if segments else None
    anchor = first.source if first else None
    if source and anchor is None:
        gaps.append(dict(reason="no-confirmed-source"))
    selected = [(s, f) for s, f in rows if (frame is None or f.seq == frame)
                and (not source or f.seq == anchor) and (start is None or start <= f.ms < end)]
    if not selected:
        gaps.append(dict(reason="not-recorded-or-retired"))
    spans = []
    for s, f in selected:
        if not spans or spans[-1]["stem"] != s.stem or spans[-1]["last_frame"]+1 != f.seq:
            spans.append(s.position(f))
        spans[-1].update(last_frame=f.seq, last_ms=f.ms, stop_ordinal=f.ordinal+1)
    report = dict(run=run.name, event=event, epoch=(first.epoch or None) if first else None,
                  trigger=first.trigger if first else None, source=anchor,
                  candidates=len(selected), spans=spans, gaps=gaps, overlaps=overlap)
    if rows:
        report["available_ms"] = [rows[0][1].ms, rows[-1][1].ms]
    return report, {s.stem: s for s in segments}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--event", required=True, type=int)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--frame", type=int)
    group.add_argument("--source", action="store_true")
    group.add_argument("--range-ms", nargs=2, type=float, metavar=("START", "END"))
    parser.add_argument("--y4m", type=Path, help="new output outside run, 30 fps preview")
    parser.add_argument("--media", choices=("h264", "mp4"), default="h264")
    args = parser.parse_args()
    report, segments = query(args.run, args.event, args.frame, args.source,
                             *(args.range_ms or (None, None)))
    if args.y4m:
        from playback import export
        export(args.run, report, segments, args.media, args.y4m)
    print(json.dumps(report, ensure_ascii=False))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, TypeError, KeyError, OSError, subprocess.SubprocessError) as e:
        sys.exit(f"timeline rejected: {e}")
