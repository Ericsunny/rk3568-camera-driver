"""One isolated, pre-associated exposure step per JSON line. Offline only."""
from bisect import bisect_right
from collections import Counter
import json
import math
import statistics
import sys

MASK = (1 << 32)-1


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def integer(value, name, low=0, high=2**63-1):
    require(type(value) is int and low <= value <= high, name)
    return value


def sample(value, name):
    require(type(value) in (int, float) and 0 < value < 1e12 and math.isfinite(value), name)
    return value


def first_response(values, anchor, sign):
    baseline = values[anchor-2:anchor+1]
    require(max(baseline)-min(baseline) <= 2, "unstable_baseline")
    midpoint = statistics.median(baseline)
    for i in range(anchor+1, len(values)-1):
        steps = [sign*(v-midpoint) for v in values[i:i+2]]
        require(steps[0] > -6, "opposite_response")
        if min(steps) >= 6:
            return i
    raise ValueError("no_sustained_response")


def brightness(values):
    require(all(16 < sample(v, "invalid_y") < 235 for v in values), "clipped")
    return values


def analyze(t):
    epoch = integer(t["epoch"], "epoch")
    require(t["clock"] == "monotonic_ns", "clock")
    require(t["mapping_verified"] is True, "unverified_mapping")
    require(t["single_controller"] is True, "controller")
    require(t["mode"] == "imx415_linear", "mode")
    start = integer(t["request_ns"], "request_time")
    end = integer(t["return_ns"], "return_time", start)
    require(type(t["rc"]) is int and t["rc"] == 0, "control_failed")
    frames = t["frames"]
    require(isinstance(frames, list) and len(frames) >= 5, "short_window")
    sof, seq, dq = [], [], []
    constant, relation = set(), set()
    for f in frames:
        require(integer(f["epoch"], "frame_epoch") == epoch, "reopen")
        sof.append(integer(f["sof_ns"], "sof_time"))
        dq.append(integer(f["dq_ns"], "dq_time", sof[-1]))
        seq.append(integer(f["sof"], "sof", 0, MASK))
        video = integer(f["sequence"], "sequence", 0, MASK)
        if len(seq) > 1:
            require((seq[-1]-seq[-2]) & MASK == 1, "sof_gap_or_duplicate")
            require(sof[-1] > sof[-2] and dq[-1] > dq[-2], "time_order")
        relation.add((video-seq[-1]) & MASK)
        constant.add((integer(f["vts"], "vts", 1), sample(f["gain"], "gain"),
                      sample(f["light"], "light")))
    require(len(relation) == 1, "sequence_mapping_changed")
    require(len(constant) == 1, "gain_light_or_vts_changed")
    vts, gain, light = constant.pop()
    period = integer(t["period_ns"], "period", 1)
    require(all(abs(b-a-period) <= period*.05 for a, b in zip(sof, sof[1:])),
            "frame_period_changed")
    before = integer(t["from_lines"], "from_lines", 1, vts-1)
    after = integer(t["to_lines"], "to_lines", 1, vts-1)
    require(before != after, "no_step")
    sign = 1 if after > before else -1
    req = bisect_right(sof, start)-1
    ret = bisect_right(sof, end)-1
    require(req >= 2 and end < sof[-1], "outside_window")
    write = t.get("write")
    wr = None
    if write is not None:
        require(type(write["rc"]) is int and write["rc"] == 0, "write_failed")
        require(integer(write["shr0"], "shr0") == vts-after, "shr0_mismatch")
        stamp = integer(write["done_ns"], "write_time", start, end)
        wr = bisect_right(sof, stamp)-1
    pred = t.get("predicted_sof")
    if pred is not None:
        integer(pred, "prediction", 0, MASK)
    idx = first_response(brightness([f["y"] for f in frames]), req, sign)
    if wr is not None:
        require(idx > wr, "response_before_or_during_write")
    # Statistics are independent evidence. Never fill in missing stats with NV12.
    stat_idx, stat_issue = None, None
    try:
        require(all(f.get("stats_y") is not None for f in frames), "missing_stats")
        require(all(integer(f.get("stats_sof"), "stats_mapping", 0, MASK) == s
                    for f, s in zip(frames, seq)), "stats_mapping")
        stat_idx = first_response(brightness([f["stats_y"] for f in frames]), req, sign)
        require(wr is None or stat_idx > wr, "stats_before_or_during_write")
    except ValueError as exc:
        stat_idx, stat_issue = None, str(exc)
    return dict(epoch=epoch, video_offset=relation.pop(), direction="up" if sign>0 else "down",
                request_ns=start, return_ns=end, request_sof=seq[req], return_sof=seq[ret],
                predicted_sof=pred, write_sof=seq[wr] if wr is not None else None,
                write_done_ns=stamp if wr is not None else None,
                response_sof=seq[idx], response_sequence=frames[idx]["sequence"],
                response_dq_ns=dq[idx], response_sof_ns=sof[idx],
                request_to_y=idx-req, return_to_y=idx-ret,
                write_to_y=idx-wr if wr is not None else None,
                prediction_hit=seq[idx] == pred if pred is not None else None,
                stats_sof=seq[stat_idx] if stat_idx is not None else None, stats_issue=stat_issue,
                setting=(min(before, after), max(before, after), vts, gain, light, period))


def report(trials):
    rows, rejected, seen, offsets = [], Counter(), {}, {}
    for line, trial in enumerate(trials, 1):
        try:
            row = analyze(trial)
            # Never count one window twice, even under a new step label.
            epoch = row["epoch"]
            require(epoch >= max(seen, default=0), "old_epoch")
            require(trial["frames"][0]["sof_ns"] > seen.get(epoch, -1), "overlap_or_reorder")
            require(offsets.setdefault(epoch, row["video_offset"]) == row["video_offset"],
                    "mapping_drift")
            seen[epoch] = trial["frames"][-1]["sof_ns"]
            rows.append(dict(line=line, **row))
        except (KeyError, TypeError, ValueError) as exc:
            reason = str(exc) if isinstance(exc, ValueError) else "missing_or_malformed"
            rejected[reason] += 1
            rows.append(dict(line=line, rejected=reason))
    groups = []
    for setting in sorted({r["setting"] for r in rows if "setting" in r}):
        group = dict(setting=setting)
        for name in ("up", "down"):
            valid = [r for r in rows if r.get("setting")==setting and r["direction"]==name]
            writes = Counter(r["write_to_y"] for r in valid if r["write_to_y"] is not None)
            group[name] = dict(valid=len(valid), request_to_y=Counter(r["request_to_y"] for r in valid),
                               write_to_y=writes, unknown_write=len(valid)-sum(writes.values()),
                               predicted=sum(r["prediction_hit"] is not None for r in valid),
                               matched=sum(r["prediction_hit"] is True for r in valid),
                               with_stats=sum(r["stats_sof"] is not None for r in valid))
        counts = [group[d]["write_to_y"] for d in ("up", "down")]
        group["two_sof_intervals_to_visible_y"] = (
            "insufficient" if any(sum(c.values()) < 20 for c in counts)
            else "consistent" if all(set(c)=={2} for c in counts) else "not_uniformly_two")
        groups.append(group)
    return dict(total=len(rows), rejected=rejected, groups=groups, steps=rows)


if __name__ == "__main__":
    try:
        result = report(json.loads(line) for line in sys.stdin)
        print(json.dumps(result, indent=2, allow_nan=False))
        sys.exit(0 if result["groups"] and not result["rejected"] else 1)
    except ValueError as exc:
        sys.exit("invalid JSON input: "+str(exc))
