"""Exact cosine retrieval of committed MMS records for one closed run."""
import argparse
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import subprocess
import sys

from clip_query import SPEC, unit
from playback import probe
from timeline import STEM, Segment, check, digest, join, parse, present, small, uint

SINGLE = "clip-image-onnx-cpu"
GROUP = "clip-onnx-half26-cpu"
MODELS = {
    SINGLE: "981517696b79c0dcd8c3b03564369213ef891f0cc9f7692e0cfa89ab58d471ff",
    GROUP: "22e146a89fa5df389eefdba3a89bed8bd6655096aaa86657eb6d266eca70347e",
}
PREPROCESSING = "ffmpeg-bicubic-short224-center-rgb24-clip-v1"


def compact(obj):
    return json.dumps(obj, separators=(",", ":"), allow_nan=False).encode()


def key_of(identity):
    # MMS hashes the comma-separated identity fields without outer braces.
    return sha256(compact(identity)[1:-1]).hexdigest()


def model(name):
    return dict(model=name, model_sha256=MODELS[name], preprocessing=PREPROCESSING)


def source(s, f):
    return dict(run=s.path.parent.name, stem=s.stem, event=s.event, segment=s.index, epoch=s.epoch,
                frame=f.seq, packet_index=0, ordinal=f.ordinal, capture_ns=round(f.ms*1e6),
                source_sha256=s.report["source_sha256"], metadata_sha256=s.report["metadata_sha256"],
                packet_log_sha256=s.report["packet_log_sha256"])


def anchor_frame(s):
    check(s.complete and s.epoch and s.source is not None, "unverified detection or source")
    m = s.meta
    check(m["detection_pipeline"] is True or
          (m["detection_pipeline"] is False and uint(m["detector_generation"])
           and 0 < m["trigger_result_applied_ns"] <= m["opened_mono_ns"]), "unconfirmed detection")
    found = next((f for f in s.frames if f.seq == s.source), None)
    check(found is not None, "source outside indexed segment")
    return found


def picks(frames, center):
    # All three positions come from the relative capture clock, never the MP4 rate.
    ns = [round(f.ms*1e6) for f in frames]
    t = ns[center.ordinal]
    lo, hi = t-500000000, t+500000000
    chosen = []
    for target in (lo, t, hi):
        ordinal = min(range(len(ns)), key=lambda i: abs(ns[i]-target))
        if not chosen or chosen[-1].ordinal != ordinal:
            chosen.append(frames[ordinal])
    return chosen, lo < ns[0], hi > ns[-1]


def record(data, identity):
    item = parse(data)
    attempt = uint(item["attempt"])
    rgb = item["rgb_sha256"]
    check(attempt and re.fullmatch("[0-9a-f]{64}", rgb), "invalid record metadata")
    # Preserve the producer's exact 9-significant-digit vector serialization.
    vector = data.split(b',"vector":', 1)[-1].split(b',"record_sha256":', 1)[0]
    check(re.fullmatch(rb"\[[0-9eE+.,-]+\]", vector), "invalid vector bytes")
    fields = dict(schema=1, key=key_of(identity), **identity, attempt=attempt,
                  rgb_sha256=rgb, vector_sha256=sha256(vector).hexdigest())
    body = compact(fields)[:-1] + b',"vector":' + vector
    check(data == body + b',"record_sha256":' + compact(sha256(body).hexdigest()) + b'}\n',
          "record, vector, model or source mismatch")
    return unit(item["vector"])


def committed(folder, path, data, s, anchor, pts):
    frames, left, right = picks(s.frames, anchor)
    identity = dict(anchor=source(s, anchor), receipt_sha256=digest(s.receipt),
                    selection="capture-500ms-earlier-v1", left_clipped=left,
                    right_clipped=right, **model(GROUP))
    key = key_of(identity)
    check(path.name == key + ".segment.json", "segment identity mismatch")
    refs, rows = [], []
    for f in frames:
        detail = dict(source=source(s, f), segment_key=key, pts_us=pts[f.ordinal], **model(GROUP))
        frame_key = key_of(detail)
        raw = small(folder / ("." + frame_key + ".frame.json"))
        refs.append(dict(key=frame_key, sha256=sha256(raw).hexdigest()))
        rows.append((f, record(raw, detail)))
    manifest = dict(schema=1, segment_key=key, **identity, frames=refs)
    check(data == compact(manifest) + b"\n", "segment manifest or checkpoint mismatch")
    return rows


def search(run, folder, query, k=5):
    check(k > 0 and re.fullmatch("run-[0-9]{8}", run.name) and run.is_dir()
          and not run.is_symlink() and folder.is_dir() and not folder.is_symlink(),
          "expected one run, one index and positive k")
    check({key: val for key, val in query.items() if key != "vector"} == SPEC, "query model mismatch")
    q = unit(query["vector"])
    winners, by_event = {}, {}
    count = 0
    backend = None
    for path in sorted(folder.glob("*.json")):
        if path.name.startswith("."):
            continue  # private checkpoints alone are never visible
        group = path.name.endswith(".segment.json")
        kind = GROUP if group else SINGLE
        check(backend in (None, kind), "mixed backends")
        backend = kind
        data = small(path)
        stem = parse(data)["anchor" if group else "source"]["stem"]
        check(re.fullmatch(STEM, stem) and not present(run / (stem + ".retiring")),
              "invalid or retiring stem")
        s = Segment(run / (stem + ".json"))
        anchor = anchor_frame(s)
        by_event.setdefault(s.event, []).append(s)
        pts = probe(s, "mp4")[1]
        if group:
            rows = committed(folder, path, data, s, anchor, pts)
        else:
            identity = dict(source=source(s, anchor), **model(SINGLE))
            check(path.name == key_of(identity) + ".json", "single identity mismatch")
            rows = [(anchor, record(data, identity))]
        for f, vector in rows:
            score = math.fsum(a*b for a, b in zip(q, vector))
            count += 1
            # On equal scores prefer the source, then the earlier frame.
            order = (-score, f != anchor, f.seq, s.index)
            if s.event not in winners or order < winners[s.event][0]:
                hit = dict(event=s.event, epoch=s.epoch, score=score, trigger=s.trigger,
                           source=s.position(anchor), match=s.position(f), pts_us=pts[f.ordinal])
                winners[s.event] = order, hit
    check(count, "no committed vectors")
    for parts in by_event.values():
        join(sorted(parts, key=lambda s: s.index))  # reject conflicting run/event identities
    ranked = sorted((hit for _, hit in winners.values()), key=lambda hit: (-hit["score"], hit["event"]))
    return dict(run=run.name, backend=backend, vectors=count, events=len(ranked), hits=ranked[:k])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("index", type=Path)
    parser.add_argument("query", type=Path)
    parser.add_argument("-k", type=int, default=5)
    args = parser.parse_args()
    try:
        print(json.dumps(search(args.run, args.index, parse(small(args.query)), args.k)))
    except (ValueError, KeyError, TypeError, OverflowError, OSError, subprocess.SubprocessError) as e:
        sys.exit(f"search rejected: {e}")
