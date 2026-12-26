"""Check four complete runs of roi-mpp. Input stems are in acquisition order."""
import csv
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys


def p99(values):
    return sorted(values)[math.ceil(len(values)*.99)-1]


def measure(rows, errors, count, on, size):
    if not 1 <= count <= 3600 or len(rows) != count or len(errors) != count:
        raise ValueError("unexpected frame count")
    areas = [640*640, 1920*1080-640*640]
    quality = []
    total = 0
    for i, (row, score) in enumerate(zip(rows, errors)):
        index, mode, pts, length, packet, returned = row
        idx, inside, outside = score
        if (index, mode, pts, idx) != (i, on, i*1000000//30, i):
            raise ValueError("sequence/PTS/ROI mismatch")
        if length <= 0 or not 0 <= packet <= returned:
            raise ValueError("invalid size/time")
        total += length
        if any(not 0 < s <= a*255**2 for s, a in zip((inside, outside), areas)):
            raise ValueError("empty, lossless or invalid error sample")
        quality.append([10*math.log10(255**2*a/s)
                        for s, a in zip((inside, outside), areas)])
    if total != size:
        raise ValueError("incomplete stream")
    return dict(bps=total*8*30/count, peak_bytes=max(r[3] for r in rows),
                packet_p99_us=p99([r[4] for r in rows]),
                return_p99_us=p99([r[5] for r in rows])), quality


def compare(a, b):
    delta = [statistics.median(y[k]-x[k] for x, y in zip(a[1], b[1])) for k in range(2)]
    ratio = b[0]["bps"]/a[0]["bps"]
    return dict(b_over_a=ratio, roi_db=delta[0], bg_db=delta[1],
                meets_pair_gate=.97 <= ratio <= 1.03 and delta[0] >= 1 and delta[1] >= -.5)


def load(stem, n, on):
    path = Path(stem+".h264").resolve(strict=True)
    with open(stem+".csv", encoding="ascii", newline="") as f:
        rows = [list(map(int, r)) for r in csv.reader(f)]
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-f", "h264", "-i", str(path),
           "-vsync", "0", "-pix_fmt", "nv12", "-f", "rawvideo", "-"]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as decoder:
        result = subprocess.run([str(Path(__file__).parent/"out/roi"), "--score", str(n)],
                                stdin=decoder.stdout, stdout=subprocess.PIPE, text=True)
        decoder.stdout.close()
        if decoder.wait() or result.returncode:
            raise ValueError("decode or size mismatch")
    errors = [list(map(int, r)) for r in csv.reader(result.stdout.splitlines())]
    return measure(rows, errors, n, on, path.stat().st_size)


def test():
    rows = [[0, 0, 0, 12, 10, 12], [1, 0, 33333, 20, 10, 20]]
    errors = [[0, 100, 200], [1, 100, 200]]
    a = measure(rows, errors, 2, 0, 32)
    assert a[0]["return_p99_us"] == 20 and not compare(a, a)["meets_pair_gate"]
    b = measure(rows, [[0, 50, 200], [1, 50, 200]], 2, 0, 32)
    assert compare(a, b)["meets_pair_gate"]
    for key, value in (("bps", 2*a[0]["bps"]), ("bps", .96*a[0]["bps"])):
        assert not compare(a, ({key: value}, b[1]))["meets_pair_gate"]
    for args in [(rows, errors, 2, 0, 33), (rows, errors, 2, 1, 32),
                 (rows, errors[:1], 2, 0, 32), (rows[::-1], errors, 2, 0, 32),
                 (rows, [[0, 0, 0]]*2, 2, 0, 32)]:
        try:
            measure(*args)
        except ValueError:
            continue
        raise AssertionError(args)
    print("ABBA sample pairing, quality and bitrate gates OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        test()
    elif len(sys.argv) == 6:
        stems = sys.argv[2:]
        if len({Path(s+".h264").resolve() for s in stems}) != 4:
            raise SystemExit("four independent runs required")
        runs = [load(s, int(sys.argv[1]), mode) for s, mode in zip(stems, (0, 1, 1, 0))]
        pairs = [compare(runs[a], runs[b]) for a, b in ((0, 1), (3, 2))]
        print(json.dumps(dict(runs=[r[0] for r in runs], pairs=pairs), indent=2))
        sys.exit(0 if all(p["meets_pair_gate"] for p in pairs) else 1)
    else:
        raise SystemExit("roi_compare.py N A1 B1 B2 A2 (file stems)")
