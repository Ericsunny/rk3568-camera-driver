"""Encode one short English query with pinned local CLIP artifacts. No downloads."""
import argparse
import json
import math
from pathlib import Path
import sys

from timeline import check, digest

TEXT = "9cd686c57d874b4f7ec8e539fecc9ac2367c4252be18d662cd7bd23e872fddee"
TOKENIZER = "b556ac8c99757ffb677208af34bc8c6721572114111a6e0aaf5fa69ff0b8d842"
SPEC = dict(schema=1, text_sha256=TEXT, tokenizer_sha256=TOKENIZER, length=20, pad=49407)


def unit(vector):
    check(type(vector) is list and len(vector) == 512 and
          all(type(x) in (int, float) and math.isfinite(x) for x in vector), "invalid CLIP vector")
    norm = math.hypot(*vector)
    check(math.isfinite(norm) and norm > 0, "empty CLIP vector")
    return [x/norm for x in vector]


def encode(text, model, tokenizer):
    check(text.strip() and text.isascii() and text.isprintable(), "expected short ASCII query")
    check(digest(model) == TEXT and digest(tokenizer) == TOKENIZER, "text model/tokenizer mismatch")
    import numpy as np
    import onnxruntime as ort
    from tokenizers import Tokenizer
    tok = Tokenizer.from_file(str(tokenizer))
    tok.no_truncation()
    tok.no_padding()
    ids = tok.encode(text).ids
    check(2 < len(ids) <= SPEC["length"] and ids[0] == 49406 and ids[-1] == SPEC["pad"]
          and max(ids[1:-1]) < 49406, "invalid tokens or query exceeds 20 tokens")
    ids.extend([SPEC["pad"]] * (SPEC["length"]-len(ids)))
    session = ort.InferenceSession(str(model), providers=["CPUExecutionProvider"])
    source, = session.get_inputs()
    target, = session.get_outputs()
    check((source.name, source.type, len(source.shape)) == ("input_ids", "tensor(int64)", 2)
          and (target.name, target.type, target.shape[1:]) == ("text_embeds", "tensor(float)", [512]),
          "unexpected text model interface")
    result, = session.run([target.name], {source.name: np.asarray([ids], dtype=np.int64)})
    check(result.shape == (1, 512), "text embedding shape")
    return dict(SPEC, vector=unit(result[0].tolist()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("text")
    parser.add_argument("model", type=Path)
    parser.add_argument("tokenizer", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(encode(args.text, args.model, args.tokenizer), allow_nan=False))
    except (ValueError, OSError, ImportError, OverflowError) as e:
        sys.exit(f"query rejected: {e}")
