"""Plan or recover a closed run copy. Only scratch files are ever repaired."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile

from playback import probe
from timeline import STEM, Segment, check, digest, join, regular

FINAL = (".h264", ".packets.csv", ".json", ".mp4", ".delivery.json")
PENDING = (".part", ".packets.part", ".pending.json", ".pending.mp4", ".delivery.json.part")
JOBS = (".lock", ".raw", ".output")


def inventory(run):
    """Reject unknown files, pending retirement, symlinks and shared inodes."""
    members = {}
    stems, jobs = set(), set()
    device = run.lstat().st_dev

    def add(path, journal):
        stem, suffix = path.name.partition(".")[::2]
        check(re.fullmatch(STEM, stem) and ("." + suffix) in (JOBS if journal else FINAL + PENDING),
              f"protected or unknown member {path.name}")
        check(path.lstat().st_dev == device and regular(path) <= 0xffffffff, "unsafe member")
        (jobs if journal else stems).add(stem)
        members[path.relative_to(run)] = digest(path)

    for entry in run.iterdir():
        if entry.name == ".jobs":
            status = entry.lstat()
            check(stat.S_ISDIR(status.st_mode) and status.st_dev == device, "unsafe journal")
            for path in entry.iterdir():
                add(path, True)
        else:
            add(entry, False)
    check(stems and jobs <= stems, "empty run or orphan journal")
    return members, stems


def delivery(helper, mode, folder):
    p = subprocess.run([helper, mode, folder], capture_output=True, text=True, timeout=600)
    check(not p.returncode, (p.stderr or p.stdout or "helper failed").strip())
    return p.stdout.splitlines()


def decoded(path, fmt):
    p = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror",
                        "-protocol_whitelist", "file", "-f", fmt, "-i", path, "-map", "0:v:0",
                        "-vsync", "0", "-f", "hash", "-hash", "sha256", "-"],
                       capture_output=True, timeout=180)
    check(not p.returncode and not p.stderr and p.stdout.startswith(b"SHA256="),
          f"cannot decode {path.name}")
    return p.stdout


def audit(helper, clean, stems):
    verified = [json.loads(line) for line in delivery(helper, "--audit-copy", clean)]
    check(len(verified) == len(stems) and
          {v["stem"] for v in verified if v["status"] == "verified"} == stems, "audit mismatch")
    events = {}
    for name in sorted(stems):
        s = Segment(clean / (name + ".json"))
        check(s.complete and probe(s, "h264")[0] == probe(s, "mp4")[0]
              and decoded(s.raw, "h264") == decoded(s.mp4, "mov"),
              f"{name} decoded video conflict")
        events.setdefault(s.event, []).append(s)
    return {event: join(sorted(parts, key=lambda s: s.index))[1] for event, parts in events.items()}


def recover(source, helper, output=None):
    check(not source.is_symlink() and source.is_dir()
          and re.fullmatch("run-[0-9]{8}", source.name), "expected isolated run-NNNNNNNN")
    source = source.resolve()
    parent = output.parent.resolve() if output else Path(tempfile.gettempdir()).resolve()
    check(parent != source and source not in parent.parents, "scratch inside source")
    for path in (parent, source):
        check(not {p.name for p in (path, *path.parents)} & {"recordings", "entrance-events"},
              "managed path prohibited")
    if output:
        check(not os.path.lexists(output) and output.name, "output must be new")
    members, stems = inventory(source)
    with tempfile.TemporaryDirectory(dir=parent) as tmp:
        work = Path(tmp) / "staging"
        work.mkdir(mode=0o700)
        (work / ".jobs").mkdir(mode=0o700)
        for rel, expected in members.items():
            dest = work / rel
            shutil.copyfile(source / rel, dest)
            dest.chmod(0o600)
            check(digest(dest) == expected, "source changed")
        plan = {}
        for row in delivery(helper, "--plan", work):
            tag, name, action = row.split()
            check(tag == "[plan]" and action in {"complete", "cleanup", "resume-output",
                                                 "deliver", "resume-raw"}, "protected job")
            plan[name] = action
        check(plan.keys() == stems, "incomplete plan")
        result = dict(run=source.name, plan=plan, published=False)
        if output:
            delivery(helper, "--repair", work)
            clean = Path(tmp) / source.name
            clean.mkdir(mode=0o700)
            for name in stems:
                for ext in FINAL:
                    member = work / (name + ext)
                    regular(member)
                    member.rename(clean / member.name)
            result["gaps"] = audit(helper, clean, stems)
            check(inventory(source)[0] == members, "source changed before publication")
            # A private, exclusively created parent prevents replacing another run.
            output.mkdir(mode=0o700)
            clean.rename(output / source.name)
            result["published"] = True
        return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--delivery", type=Path, default=Path("build/host-next/camera_delivery"))
    parser.add_argument("--output", type=Path, help="publish under this new directory after audit")
    args = parser.parse_args()
    try:
        print(json.dumps(recover(args.source, args.delivery.resolve(), args.output)))
    except (ValueError, TypeError, KeyError, OSError, subprocess.SubprocessError) as e:
        sys.exit(f"copy protected: {e}")
