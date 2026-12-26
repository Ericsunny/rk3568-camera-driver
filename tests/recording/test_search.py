"""CI uses fabricated embeddings in the MMS wire format. No model downloads."""
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import unittest

from sample import generate, sha
from clip_query import SPEC, encode
from playback import probe
from search import GROUP, SINGLE, model, picks, search
from timeline import Frame, Segment


def packed(obj):
    return json.dumps(obj, separators=(",", ":")).encode()


def hash_of(data):
    return hashlib.sha256(data).hexdigest()


def identity_key(obj):
    return hash_of(packed(obj)[1:-1])


def vector(x=1, y=0):
    return [x, y] + [0]*510


def write_record(folder, identity, embedding, hidden=False):
    key = identity_key(identity)
    data = dict(schema=1, key=key, **identity, attempt=1, rgb_sha256="0"*64,
                vector_sha256=hash_of(packed(embedding)), vector=embedding)
    data["record_sha256"] = hash_of(packed(data)[:-1])
    path = folder / (f".{key}.frame.json" if hidden else key+".json")
    path.write_bytes(packed(data) + b"\n")
    return dict(key=key, sha256=sha(path))


def index_one(run, folder, event, group=False, **overrides):
    stem = f"event-{event:02}"
    segment = Segment(run / (stem+".json"))
    hashes = segment.report
    pts = probe(segment, "mp4")[1]

    def source_at(n):
        return dict(run=run.name, stem=stem, event=event, segment=0, epoch=7,
                    frame=event*100+n, packet_index=0, ordinal=n,
                    capture_ns=round(segment.frames[n].ms*1e6), source_sha256=hashes["source_sha256"],
                    metadata_sha256=hashes["metadata_sha256"], packet_log_sha256=hashes["packet_log_sha256"])

    if not group:
        identity = dict(source=source_at(22), **model(SINGLE))
        identity.update(overrides)
        write_record(folder, identity, vector(2) if event == 1 else vector(30, 40))
        return
    identity = dict(anchor=source_at(22), receipt_sha256=sha(segment.receipt),
                    selection="capture-500ms-earlier-v1", left_clipped=False, right_clipped=False,
                    **model(GROUP))
    key = identity_key(identity)
    refs = []
    for ordinal in (7, 22, 37):
        fields = dict(source=source_at(ordinal), segment_key=key, pts_us=pts[ordinal], **model(GROUP))
        embedding = vector(0, 10) if ordinal == 7 and event == 2 else vector(2)
        refs.append(write_record(folder, fields, embedding, True))
    manifest = dict(schema=1, segment_key=key, **identity, frames=refs)
    (folder / (key+".segment.json")).write_bytes(packed(manifest)+b"\n")


class Retrieval(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name)
        cls.run1 = cls.root / "run-00000001"
        cls.single, cls.group = cls.root / "single", cls.root / "group"
        cls.single.mkdir()
        cls.group.mkdir()
        for event, color in ((1, "red"), (2, "blue")):
            generate(cls.root, cls.run1, event, color, split=False)
            index_one(cls.run1, cls.single, event)
            index_one(cls.run1, cls.group, event, group=True)
        cls.query = dict(SPEC, vector=vector(100))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_normalize(self):
        hits = search(self.run1, self.single, self.query)["hits"]
        self.assertEqual([h["event"] for h in hits], [1, 2])
        self.assertAlmostEqual(hits[1]["score"], .6)
        self.assertEqual(hits[0]["source"]["frame"], 122)

    def test_group_and_jump(self):
        found = search(self.run1, self.group, dict(SPEC, vector=vector(0, 1)), k=1)
        self.assertEqual((found["vectors"], found["events"], len(found["hits"])), (6, 2, 1))
        hit = found["hits"][0]
        self.assertEqual((hit["match"]["frame"], hit["source"]["frame"], hit["trigger"]),
                         (207, 222, 223))
        hits = search(self.run1, self.group, self.query)["hits"]
        self.assertEqual([h["match"]["frame"] for h in hits], [122, 222])

    def test_selection_tie_and_clip(self):
        rows = [Frame(i, t, 0, i, 0) for i, t in enumerate((0, 200, 600, 1150))]
        chosen, left, right = picks(rows, rows[2])
        self.assertEqual([f.seq for f in chosen], [0, 2, 3])
        self.assertFalse(left or right)
        chosen, left, right = picks(rows, rows[0])
        self.assertEqual([f.seq for f in chosen], [0, 2])
        self.assertTrue(left and not right)

    def test_query_mismatch(self):
        for change in (dict(length=77), dict(tokenizer_sha256="0"*64), dict(text_sha256="f"*64),
                       dict(vector=[]), dict(vector=vector(0)), dict(vector=vector(float("nan")))):
            with self.assertRaises(ValueError):
                search(self.run1, self.single, dict(self.query, **change))
        with self.assertRaisesRegex(ValueError, "ASCII"):
            encode("中文", None, None)
        wrong = self.run1 / "event-01.json"
        with self.assertRaisesRegex(ValueError, "model/tokenizer mismatch"):
            encode("red", wrong, wrong)

    def test_resealed_wrong_spec(self):
        for field in ("model", "model_sha256", "preprocessing"):
            folder = self.root / field
            folder.mkdir()
            index_one(self.run1, folder, 1, **{field: "wrong"})
            with self.assertRaisesRegex(ValueError, "identity"):
                search(self.run1, folder, self.query)

    def test_uncommitted_and_broken_checkpoint(self):
        folder = shutil.copytree(self.group, self.root / "orphan")
        path = next(folder.glob(".*.frame.json"))
        path.write_bytes(path.read_bytes().replace(b'"vector":[', b'"vector":[1,'))
        with self.assertRaises(ValueError):
            search(self.run1, folder, self.query)
        for marker in folder.glob("*.segment.json"):
            marker.unlink()
        with self.assertRaisesRegex(ValueError, "no committed"):
            search(self.run1, folder, self.query)

    def test_run_identity(self):
        run = shutil.copytree(self.run1, self.root / "run-00000002")
        with self.assertRaisesRegex(ValueError, "single identity mismatch"):
            search(run, self.single, self.query)

    def test_payload_hash(self):
        # Keep the run identity valid regardless of which index key sorts first.
        for stem in ("event-01", "event-02"):
            with self.subTest(stem=stem):
                run = shutil.copytree(self.run1, self.root / stem / self.run1.name)
                hits = search(run, self.single, self.query)["hits"]
                self.assertCountEqual([hit["event"] for hit in hits], [1, 2])
                (run / (stem + ".mp4")).write_bytes(b"broken")
                with self.assertRaisesRegex(ValueError, f"{stem} output hash conflict"):
                    search(run, self.single, self.query)


if __name__ == "__main__":
    unittest.main(verbosity=2)
