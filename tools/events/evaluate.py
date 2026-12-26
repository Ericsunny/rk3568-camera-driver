"""Score one fully annotated monotonic observation window against one frozen run."""
import argparse
import csv
from collections import defaultdict
import heapq
import json
from pathlib import Path

from recordings import BAD_INPUT, TraceConflict, check, collect, parse, small, uint
from traces import explain, integer, load_trace, simulate

HOUR_NS = 3600 * 10**9


def validate(doc):
    check(uint(doc["schema"]) == 1 and uint(doc["epoch"]) > 0, "invalid schema or epoch")
    check(doc["timestamp_source"] in ("v4l2-monotonic", "dqbuf-monotonic"), "clock required")
    check(integer(doc["max_interval_ns"] if "max_interval_ns" in doc else 100000000) > 0,
          "invalid cadence")
    check(integer(doc["start_ns"]) < integer(doc["end_ns"]), "empty observation window")
    check(type(doc["events"]) is list, "expected list of annotated intervals")
    if "media_origin_ns" in doc:
        check(integer(doc["media_origin_ns"]) > 0, "invalid media origin")
    if "expected_event_ids" in doc:
        ids = doc["expected_event_ids"]
        check(type(ids) is list and all(uint(x) > 0 for x in ids) and len(ids) == len(set(ids)),
              "expected unique positive event identifiers")
    ids = set()
    for item in doc["events"]:
        check(type(item) is dict, "expected annotation object")
        for field in ("id", "scene", "zone"):
            check(type(item[field]) is str and item[field].strip(), "missing annotation key")
        check(item["id"] not in ids, "duplicate annotation")
        ids.add(item["id"])
        check(doc["start_ns"] <= integer(item["start_ns"]) < integer(item["end_ns"])
              <= doc["end_ns"], "annotation outside observation window")
    return doc


def assign(doc, triggers):
    """Maximum cardinality point/interval matching, earliest expiry first."""
    truth = sorted(doc["events"], key=lambda e: (e["start_ns"], e["end_ns"], e["id"]))
    pending, matched, duplicate, false = [], {}, [], []
    i, latest_end = 0, 0
    for item in sorted(triggers, key=lambda r: (r["source_ns"], r["id"])):
        t = item["source_ns"]
        if not doc["start_ns"] <= t < doc["end_ns"]:
            continue
        while i < len(truth) and truth[i]["start_ns"] <= t:
            e = truth[i]
            latest_end = max(latest_end, e["end_ns"])
            heapq.heappush(pending, (e["end_ns"], e["start_ns"], e["id"]))
            i += 1
        while pending and pending[0][0] <= t:
            heapq.heappop(pending)
        if pending:
            matched[heapq.heappop(pending)[2]] = item
        elif t < latest_end:
            duplicate.append(item["id"])
        else:
            false.append(item["id"])
    return matched, duplicate, false


def empty_duration(doc):
    cursor = doc["start_ns"]
    vacant = 0
    for e in sorted(doc["events"], key=lambda e: e["start_ns"]):
        vacant += max(e["start_ns"] - cursor, 0)
        cursor = max(cursor, e["end_ns"])
    return vacant + doc["end_ns"] - cursor


def summarize(rows):
    n = len(rows)
    hits = sum(row["trigger_id"] is not None for row in rows)
    saved = sum(bool(row["recordings"]) for row in rows)
    return dict(truth=n, triggered=hits, recorded=saved, missed=n-saved,
                trigger_recall=hits/n if n else None, recording_rate=saved/n if n else None)


def grouped(rows, key):
    groups = defaultdict(list)
    for row in rows:
        groups[row[key]].append(row)
    return {name: summarize(items) for name, items in groups.items()}


def evaluate(doc, records, unindexed):
    usable = [r for r in records if r["source_ns"] is not None and r["trigger_frame_ns"] is not None]
    # An observation uses one run and epoch. A confirmed frame is consumed once.
    check(len({r["source_seq"] for r in usable}) == len(usable),
          "reused automatic trigger source")
    matched, duplicates, false = assign(doc, usable)
    events = []
    for e in doc["events"]:
        start, end = e["start_ns"], e["end_ns"]
        m = matched.get(e["id"])
        # A long recording can save multiple people. It is still only one trigger.
        coverage = [r["id"] for r in usable if r["status"] == "playable"
                    and r["start_ns"] <= start and r["last_ns"] >= end]
        if coverage:
            outcome = "recorded" if m else "covered_without_own_trigger"
        elif m:
            outcome = "partial_or_unverified"
        else:
            outcome = "no_matching_recording"
        stage = "playable" if coverage else "trigger" if m else "unknown"
        events.append(dict(e, trigger_id=m["id"] if m else None, recordings=coverage,
                           last_observed_stage=stage,
                           source_delay_ns=m["source_ns"]-start if m else None,
                           trigger_frame_delay_ns=m["trigger_frame_ns"]-start if m else None,
                           detection=None, outcome=outcome))
    duration = doc["end_ns"] - doc["start_ns"]
    vacant = empty_duration(doc)
    # Report only observed triggers when the source/trigger inventory is incomplete.
    expected = doc.get("expected_event_ids")
    actual = {r["id"] for r in records}
    missing = sorted(set(expected)-actual) if expected is not None else None
    unexpected = sorted(actual-set(expected)) if expected is not None else None
    complete = (expected is not None and not missing and not unexpected and not unindexed
                and len(usable) == len(records))
    return dict(schema=1, run=doc["run"], epoch=doc["epoch"], timestamp_source=doc["timestamp_source"],
                observation_ns=duration, empty_ns=vacant, total=summarize(events),
                scenes=grouped(events, "scene"), zones=grouped(events, "zone"),
                false_triggers=false, duplicates=duplicates,
                alarm_inventory_complete=complete, missing_event_ids=missing,
                unexpected_event_ids=unexpected, unindexed_members=unindexed,
                false_per_hour=len(false)*HOUR_NS/duration if complete else None,
                false_per_empty_hour=len(false)*HOUR_NS/vacant if vacant and complete else None,
                unattributed=[r["id"] for r in records if r.get("source_seq") is None
                              and r["status"] != "invalid"],
                inconclusive=[r["id"] for r in records if r["status"] != "playable"],
                events=events, recordings=records)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("labels", type=Path)
    parser.add_argument("run", type=Path)
    parser.add_argument("--side", type=Path, action="append", help="ordered latest15 CSV files")
    parser.add_argument("--meta", type=Path, help="frame metrics .meta with media_origin_ns")
    parser.add_argument("--tracks", type=Path, help="external track points for zone replay")
    args = parser.parse_args()
    try:
        labels = validate(parse(small(args.labels)))
        check(bool(args.side) == bool(args.meta), "--side and --meta are paired")
        main_frames = None
        if args.side:
            main_frames, accepted, rejected = load_trace(labels, args.meta, args.side)
        report = evaluate(labels, *collect(args.run, labels, main_frames))
        if args.side:
            explain(report, labels["media_origin_ns"], accepted, rejected)
        if args.tracks:
            zone, triggers = simulate(labels, args.tracks)
            truth = [e for e in labels["events"] if e["zone"] == zone]
            match, dup, false = assign(dict(labels, events=truth), triggers)
            report["zone_replay"] = dict(zone=zone, triggers=triggers, truth=len(truth),
                                         matched=len(match), duplicates=dup, false_triggers=false)
        print(json.dumps(report, ensure_ascii=False, allow_nan=False))
    except BAD_INPUT + (TraceConflict, csv.Error) as error:
        parser.error(f"rejected: {error}")


if __name__ == "__main__":
    main()
