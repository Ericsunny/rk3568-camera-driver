"""Read local AVC only. Keep decoder entry and visible frame separate."""
from contextlib import nullcontext
import json
import os
import shutil
import subprocess
import tempfile

from timeline import check

RESERVE = 256 * 1024 * 1024


def probe(segment, media):
    raw = media == "h264"
    member = segment.raw if raw else segment.mp4
    cmd = ["ffprobe", "-v", "error", "-f", "h264" if raw else "mov", "-protocol_whitelist",
           "file", "-select_streams", "v:0", "-show_entries",
           "stream=codec_name,width,height,has_b_frames:packet=pos,size,flags,pts_time",
           "-of", "json", member.resolve()]
    p = subprocess.run(cmd, capture_output=True, timeout=90)
    check(not p.returncode and not p.stderr, f"probe failed for {member.name}")
    result = json.loads(p.stdout)
    stream, = result["streams"]
    packets = result["packets"]
    check(stream["codec_name"] == "h264" and stream["has_b_frames"] == 0
          and len(packets) == len(segment.frames), "unsupported codec, reorder or packet count")
    pts = []
    for frame, packet in zip(segment.frames, packets):
        if frame.idr == frame.ordinal:
            check("K" in packet["flags"], "not a random access packet")
        if raw:
            check((int(packet["pos"]), int(packet["size"])) == (frame.offset, frame.size),
                  "access unit and ledger disagree")
        else:
            stamp = round(float(packet["pts_time"]) * 1000000)
            check(stamp >= 0 and (not pts or stamp > pts[-1]), "MP4 timestamp order")
            pts.append(stamp)
    size = (stream["width"], stream["height"])
    check(all(0 < n <= 8192 and n % 2 == 0 for n in size), "invalid frame size")
    return size, pts


def decode(segment, span, media, output, size, pts):
    start = span["decode_ordinal"]
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-xerror"]
    if media == "mp4":
        span.update(decode_pts_us=pts[start], display_pts_us=pts[span["ordinal"]])
        cmd += ["-f", "mov", "-protocol_whitelist", "file", "-ss",
                "%.6f" % ((pts[start]-pts[0])/1e6), "-i", segment.mp4.resolve()]
        source = nullcontext(None)
    else:
        cmd += ["-f", "h264", "-i", "pipe:0"]
        source = segment.raw.open("rb")
    begin = span["ordinal"] - start
    count = span["stop_ordinal"] - span["ordinal"]
    cmd += ["-map", "0:v:0", "-vf", f"trim=start_frame={begin}:end_frame={begin+count}",
            "-vsync", "0", "-pix_fmt", "yuv420p", "-f", "rawvideo", "pipe:1"]
    length = size[0] * size[1] * 3 // 2
    with source as src:
        if src:
            src.seek(span["raw_offset"])
        with subprocess.Popen(cmd, stdin=src, stdout=subprocess.PIPE) as proc:
            try:
                for _ in range(count):
                    pixels = proc.stdout.read(length)
                    check(len(pixels) == length, "short decode")
                    output.write(b"FRAME\n")
                    output.write(pixels)
                check(not proc.stdout.read(1) and proc.wait() == 0, "decode mismatch")
            finally:
                if proc.poll() is None:
                    proc.kill()


def export(run, report, segments, media, path):
    check(run.resolve() not in path.resolve().parents, "output inside run")
    check(report["spans"] and not report["gaps"], "empty or discontinuous event, inspect timeline")
    if os.path.lexists(path):
        raise FileExistsError(path)
    size = None
    plan = []
    for span in report["spans"]:
        s = segments[span["stem"]]
        check(s.complete, "export requires all four verified hashes")
        current, pts = probe(s, media)
        if not size:
            size = current
        check(size == current, "resolution change")
        plan.append((s, span, pts))
    header = f"YUV4MPEG2 W{size[0]} H{size[1]} F30:1 Ip A1:1 C420jpeg\n".encode()
    required = len(header) + report["candidates"] * (size[0] * size[1] * 3 // 2 + len(b"FRAME\n"))
    free = shutil.disk_usage(path.parent).free
    check(free >= required + RESERVE,
          f"insufficient space: bytes={required} reserve={RESERVE} available={free}")
    with tempfile.NamedTemporaryFile(dir=path.parent) as out:
        out.write(header)
        for s, span, pts in plan:
            decode(s, span, media, out, size, pts)
        check(out.tell() == required, "unexpected preview size")
        out.flush()
        os.link(out.name, path)  # same filesystem, exclusive publication after successful decode
    report.update(media=media, decoded=report["candidates"], preview_fps=30, output_bytes=required)
