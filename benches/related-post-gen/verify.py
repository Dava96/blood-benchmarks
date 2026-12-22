#!/usr/bin/env python3
"""Strict verifier for related-post-gen outputs.

Checks JSON schema, post count, uniqueness of post IDs, absence of self-references
or duplicate recommendations, exact 5 related posts per post, shared-tag optimality
against either a precomputed correct_related.json or a reference output JSON, and
optional SHA-256 byte-exact parity against a reference output.

Note: matching upstream jinyus/related_post_gen, Blood initializes top-5 slots to
post index 0 and only overwrites them when shared-tag count > 0. If fewer than 5
other posts share a tag with post 0, post 0 can recommend itself, which this
verifier intentionally flags on such degenerate sparse inputs.
"""

import hashlib
import json
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def shared_tag_scores(data: list[dict], posts_by_id: dict[str, dict] | None) -> dict[str, int]:
    scores: dict[str, int] = {}
    for post in data:
        for key in ("_id", "tags", "related"):
            if key not in post:
                raise SystemExit(f"error: missing key {key!r} in post {post!r}")
        pid = post["_id"]
        if pid in scores:
            raise SystemExit(f"error: duplicate post _id {pid!r}")
        tags = set(post["tags"])
        rel = post["related"]
        if len(rel) != 5:
            raise SystemExit(f"error: post {pid!r} has {len(rel)} related posts (expected 5)")
        seen_rel: set[str] = set()
        total = 0
        for r in rel:
            for key in ("_id", "title", "tags"):
                if key not in r:
                    raise SystemExit(f"error: missing key {key!r} in related post of {pid!r}")
            rid = r["_id"]
            if rid == pid:
                raise SystemExit(f"error: post {pid!r} recommends itself")
            if rid in seen_rel:
                raise SystemExit(f"error: post {pid!r} recommends {rid!r} more than once")
            seen_rel.add(rid)
            if posts_by_id is not None:
                orig = posts_by_id.get(rid)
                if orig is None or orig != r:
                    raise SystemExit(f"error: related post {rid!r} payload does not match input")
            total += len(tags & set(r["tags"]))
        scores[pid] = total
    return scores


def main() -> int:
    if len(sys.argv) < 3 or len(sys.argv) > 4:
        print("usage: verify.py <output.json> <reference_or_correct.json> [posts.json]", file=sys.stderr)
        return 2

    out_path = Path(sys.argv[1])
    ref_path = Path(sys.argv[2])
    posts_by_id = None
    if len(sys.argv) == 4:
        posts = json.loads(Path(sys.argv[3]).read_text())
        posts_by_id = {p["_id"]: p for p in posts}

    out_data = json.loads(out_path.read_text())
    ref_data = json.loads(ref_path.read_text())
    out_scores = shared_tag_scores(out_data, posts_by_id)

    if isinstance(ref_data, dict):
        ref_scores = ref_data
        ref_is_output = False
    else:
        ref_scores = shared_tag_scores(ref_data, posts_by_id)
        ref_is_output = True

    if len(out_scores) != len(ref_scores):
        raise SystemExit(f"error: count mismatch: got {len(out_scores)}, expected {len(ref_scores)}")

    for pid, expected in ref_scores.items():
        actual = out_scores.get(pid)
        if actual != expected:
            raise SystemExit(f"error: post {pid!r} shared-tag sum {actual} != expected {expected}")

    out_hash = sha256_file(out_path)
    if ref_is_output:
        ref_hash = sha256_file(ref_path)
        byte_eq = "byte-exact" if out_hash == ref_hash else "tie-equivalent"
        print(f"ok: {out_path.name} ({len(out_scores)} posts, {byte_eq}, sha256={out_hash})")
    else:
        print(f"ok: {out_path.name} ({len(out_scores)} posts, exact shared-tag totals, sha256={out_hash})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())