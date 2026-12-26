"""Optional check with real MMS and paired text outputs for the color fixture."""
import argparse
from pathlib import Path
import tempfile

from sample import TOOLS  # add the recording tools to sys.path
from playback import export
from search import search
from timeline import check, parse, query, small


def verify(run, folder, queries):
    for event, color in enumerate(("red", "blue", "green"), start=1):
        q = parse(small(queries / (color + ".json")))
        result = search(run, folder, q)
        hits = result["hits"]
        check(result["events"] == 3 and hits[0]["event"] == event
              and hits[0]["score"] > hits[1]["score"], f"unexpected ranking for {color}")
        report, segments = query(run, event, source=True)
        check(report["candidates"] == 1 and
              hits[0]["source"]["frame"] == report["spans"][0]["frame"] == 100*event+22,
              "wrong source")
        with tempfile.TemporaryDirectory() as tmp:
            export(run, report, segments, "mp4", Path(tmp)/"source.y4m")
        print(result["backend"], color, [(h["event"], round(h["score"], 6)) for h in hits],
              "source", hits[0]["source"]["frame"], "decoded", report["decoded"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("index", type=Path)
    parser.add_argument("queries", type=Path)
    args = parser.parse_args()
    verify(args.run, args.index, args.queries)
