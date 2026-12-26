"""Generate only disposable Annex B fixtures and use the real host delivery helper."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
os.umask(0o077)  # match private recorder files, including journal locks
TOOLS = ROOT / "tools/recording"
sys.path.insert(0, str(TOOLS))
DELIVERY = ROOT / "build/host-next/camera_delivery"
EXT = (".h264", ".packets.csv", ".json", ".mp4", ".delivery.json")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def encode(folder, color=None):
    raw = folder / "reference.h264"
    source = "testsrc2" if color is None else "color=c=" + color + ":s"
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i",
                    source + "=320x180:rate=30", "-frames:v", "45", "-c:v", "libx264",
                    "-bf", "0", "-g", "15", "-preset", "ultrafast", "-x264-params",
                    "scenecut=0:repeat-headers=1", "-f", "h264", "-n", raw], check=True)
    packets = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_packets", "-show_entries", "packet=size,flags",
        "-of", "json", raw]))["packets"]
    with raw.open("rb") as stream:
        units = [(stream.read(int(p["size"])), "K" in p["flags"]) for p in packets]
    assert len(units) == 45 and [i for i, (_, key) in enumerate(units) if key] == [0, 15, 30]
    return units


def intent(work, name):
    meta = json.loads((work / (name + ".json")).read_bytes())
    sums = " ".join(sha(work / (name + ext)) for ext in EXT[:3])
    return f"PREPARED1 {name} {meta['event_id']} {meta['segment_index']} {sums}\n"


def generate(root, run, event=1, color=None, split=True, tail=False):
    work = root / f"input-{event}"
    work.mkdir(mode=0o700)
    jobs = work / ".jobs"
    jobs.mkdir(mode=0o700)
    run.mkdir(mode=0o700, exist_ok=True)
    units = encode(work, color)
    anchor = 12 if split else 22
    first = 100 * event

    def ts(i):
        return round(10000 * event + i * 1000 / 30, 3)

    parts = [(0, 16), (15, 16 if tail else 45)] if split else [(0, 45)]
    for index, (lo, hi) in enumerate(parts):
        name = f"event-{event:02}" + ("-s1" if index else "")
        raw = work / (name + ".h264")
        with raw.open("wb") as out, (work / (name + ".packets.csv")).open("w") as csv:
            csv.write("frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start\n")
            for i in range(lo, hi):
                au, key = units[i]
                half = len(au) // 2
                chunks = [au[:half], au[half:]] if i == 15 else [au]
                for n, data in enumerate(chunks):
                    out.write(data)
                    csv.write(f"{first+i},{n},{ts(i):.3f},{ts(i):.3f},{len(data)},{int(key and not n)}\n")
        meta = dict(schema=2, file=raw.name, trigger_seq=first+anchor+1,
                    trigger_ts_ms=round(ts(anchor+1), 1), close_reason="max_duration" if hi == 16 and not index else "target_left",
                    bytes=raw.stat().st_size, duration_ms=round(ts(hi-1)-ts(lo), 1),
                    event_id=event, segment_index=index, coalesced=0, cooldown_skipped=0,
                    disk_free_mb=2000, first_ts_ms=round(ts(lo), 1), last_ts_ms=round(ts(hi-1), 1),
                    requested_pre_sec=1, requested_post_sec=1,
                    actual_preroll_ms=0 if index else round(ts(anchor+1)-ts(lo), 1),
                    timestamp_source="v4l2-monotonic", detection_pipeline=False,
                    trigger_source_frame_seq=first+anchor, trigger_source_epoch=7,
                    trigger_result_applied_ns=90000000000, detector_generation=1,
                    write_error=False, epoch=7, first_driver_seq=first+lo+50, last_driver_seq=first+hi+49,
                    source_gap_count=0, max_source_interval_ns=33334000, opened_mono_ns=90000000001)
        src = work / (name + ".json")
        src.write_text(json.dumps(meta, separators=(",", ":")) + "\n")
        if hi - lo > 1:
            (jobs / (name + ".raw")).write_text(intent(work, name))
            (jobs / (name + ".lock")).touch()
            subprocess.run([DELIVERY, src], check=True, timeout=60)
        for ext in EXT if hi - lo > 1 else EXT[:3]:
            shutil.copyfile(work / (name + ext), run / (name + ext))
    return work / "reference.h264"


if __name__ == "__main__":
    folder = Path(sys.argv[1]).resolve()
    folder.mkdir(mode=0o700)
    run = folder / "run-00000001"
    for event, color in enumerate(("red", "blue", "green"), start=1):
        generate(folder, run, event, color, split=False)
    subprocess.run([DELIVERY, "--audit-copy", run], check=True)
