#!/usr/bin/env python3
"""Reproducibly assemble the pinned C and JavaScript concatenated corpora.

Builds the exact `bench_c.c` (13 files, 344,251 B) and `bench_js.js`
(27 files, 1,245,037 B) inputs measured in `results/v0.0.12/tree-sitter.json`,
appending a single LF (`\\n`, 0x0a) after each file, and verifies both exact
byte length and SHA-256 against the pinned receipt digests.

Usage:
  # From existing shallow clones under $TS_REF (see BUILD.md for commits):
  python3 benches/tree-sitter/data/build_corpus.py --ref "$TS_REF" \\
      --out benches/tree-sitter/data/generated

  # Or fetch the exact pinned files directly from GitHub:
  python3 benches/tree-sitter/data/build_corpus.py --fetch \\
      --out benches/tree-sitter/data/generated
"""

from __future__ import annotations

import argparse
import hashlib
import os
import sys
import urllib.request
from pathlib import Path

REPOS: dict[str, tuple[str, str]] = {
    "tree-sitter": (
        "tree-sitter/tree-sitter",
        "dd909459af39a0dabdbbf3762626f5bbd10bd7bb",
    ),
    "tree-sitter-json": (
        "tree-sitter/tree-sitter-json",
        "254c42a6476413b776221e03982ac8ae159eeb72",
    ),
    "tree-sitter-regex": (
        "tree-sitter/tree-sitter-regex",
        "b2ac15e27fce703d2f37a79ccd94a5c0cbe9720b",
    ),
    "tree-sitter-c": (
        "tree-sitter/tree-sitter-c",
        "b780e47fc780ddc8da13afa35a3f4ed5c157823d",
    ),
    "tree-sitter-javascript": (
        "tree-sitter/tree-sitter-javascript",
        "58404d8cf191d69f2674a8fd507bd5776f46cb11",
    ),
    "lodash": (
        "lodash/lodash",
        "2b5e6f7399a7b48005140b5d5c6bc6c0e62919a8",
    ),
    "acorn": (
        "acornjs/acorn",
        "9e3a9ebf2e4d94bb74dc8fcbd3804654c59c85a8",
    ),
    "lua": (
        "lua/lua",
        "febad3d2559631411aaa9916597617ed5a76a185",
    ),
}

# Exact file order for bench_c.c (13 files, 344,238 B raw + 13 LF = 344,251 B).
C_FILES: list[tuple[str, str]] = [
    ("tree-sitter-c", "examples/cluster.c"),
    ("tree-sitter-c", "examples/malloc.c"),
    ("tree-sitter-c", "examples/parser.c"),
    ("tree-sitter-javascript", "src/scanner.c"),
    ("tree-sitter", "lib/src/get_changed_ranges.c"),
    ("tree-sitter", "lib/src/lib.c"),
    ("tree-sitter", "lib/src/point.c"),
    ("tree-sitter", "lib/src/tree.c"),
    ("lua", "ldump.c"),
    ("lua", "llex.c"),
    ("lua", "lmem.c"),
    ("lua", "lzio.c"),
    ("lua", "onelua.c"),
]
C_EXPECTED_BYTES = 344_251
C_EXPECTED_SHA256 = "396e0618e38856f24b7f3a0c618d6d7c65fe17ee9cfa3c3f90392470182d51d4"

# Exact file order for bench_js.js (27 files, 1,245,010 B raw + 27 LF = 1,245,037 B).
JS_FILES: list[tuple[str, str]] = [
    ("tree-sitter-javascript", "examples/jquery.js"),
    ("tree-sitter-javascript", "examples/text-editor-component.js"),
    ("tree-sitter-javascript", "grammar.js"),
    ("tree-sitter-c", "grammar.js"),
    ("tree-sitter-json", "grammar.js"),
    ("tree-sitter-regex", "grammar.js"),
    ("acorn", "acorn/src/expression.js"),
    ("acorn", "acorn/src/identifier.js"),
    ("acorn", "acorn/src/index.js"),
    ("acorn", "acorn/src/location.js"),
    ("acorn", "acorn/src/locutil.js"),
    ("acorn", "acorn/src/lval.js"),
    ("acorn", "acorn/src/node.js"),
    ("acorn", "acorn/src/options.js"),
    ("acorn", "acorn/src/parseutil.js"),
    ("acorn", "acorn/src/regexp.js"),
    ("acorn", "acorn/src/scope.js"),
    ("acorn", "acorn/src/scopeflags.js"),
    ("acorn", "acorn/src/state.js"),
    ("acorn", "acorn/src/statement.js"),
    ("acorn", "acorn/src/tokencontext.js"),
    ("acorn", "acorn/src/tokenize.js"),
    ("acorn", "acorn/src/tokentype.js"),
    ("acorn", "acorn/src/unicode-property-data.js"),
    ("acorn", "acorn/src/util.js"),
    ("acorn", "acorn/src/whitespace.js"),
    ("lodash", "lodash.js"),
]
JS_EXPECTED_BYTES = 1_245_037
JS_EXPECTED_SHA256 = "7c1ea6952c8a6da90950c64329cfba8589d2cdf9e8d7391a55394e17fbaaffe0"

# Pinned per-file digests checked on load for the primary headline/example inputs.
PINNED_SINGLES: dict[tuple[str, str], tuple[int, str]] = {
    ("tree-sitter-c", "examples/cluster.c"): (
        216_674,
        "6be2385d2c5cc453479e99dc89e881e58d5cca6f4bbb08198bc09af3931d8486",
    ),
    ("lodash", "lodash.js"): (
        545_953,
        "9bd765def21a6704a6d7e54ecf76004811ba7df19b387b60e04740785794e376",
    ),
    ("tree-sitter-javascript", "examples/jquery.js"): (
        247_351,
        "140ff438eaaede046f1ceba27579d16dc980595709391873fa9bf74d7dbe53ac",
    ),
    ("tree-sitter-javascript", "examples/text-editor-component.js"): (
        151_531,
        "abe4f0e324382be35a6c11a659d3de1133017178f9a45113502f345cee00f76a",
    ),
}


def load_file(ref_dir: Path | None, fetch: bool, repo_key: str, rel_path: str) -> bytes:
    if ref_dir is not None:
        local = ref_dir / repo_key / rel_path
        if local.is_file():
            raw = local.read_bytes()
        elif not fetch:
            raise FileNotFoundError(f"missing {local} (pass --fetch or clone {repo_key} into --ref)")
        else:
            raw = _fetch_raw(repo_key, rel_path)
    else:
        raw = _fetch_raw(repo_key, rel_path)
    pin = PINNED_SINGLES.get((repo_key, rel_path))
    if pin is not None:
        exp_len, exp_sha = pin
        got_sha = hashlib.sha256(raw).hexdigest()
        if len(raw) != exp_len or got_sha != exp_sha:
            raise RuntimeError(
                f"{repo_key}/{rel_path}: pinned digest mismatch "
                f"(got {len(raw)} B {got_sha}, expected {exp_len} B {exp_sha})"
            )
    return raw


def _fetch_raw(repo_key: str, rel_path: str) -> bytes:
    slug, commit = REPOS[repo_key]
    url = f"https://raw.githubusercontent.com/{slug}/{commit}/{rel_path}"
    req = urllib.request.Request(url, headers={"User-Agent": "blood-benchmarks-fetch/1.0"})
    with urllib.request.urlopen(req, timeout=30) as resp:
        return resp.read()


def build_concat(
    name: str,
    entries: list[tuple[str, str]],
    expected_bytes: int,
    expected_sha256: str,
    ref_dir: Path | None,
    fetch: bool,
    out_dir: Path,
) -> None:
    out_path = out_dir / name
    hasher = hashlib.sha256()
    buf = bytearray()
    for repo_key, rel_path in entries:
        chunk = load_file(ref_dir, fetch, repo_key, rel_path)
        buf.extend(chunk)
        buf.append(0x0A)
        hasher.update(chunk)
        hasher.update(b"\n")
    actual_bytes = len(buf)
    actual_sha256 = hasher.hexdigest()
    if actual_bytes != expected_bytes or actual_sha256 != expected_sha256:
        raise RuntimeError(
            f"{name}: mismatch! got {actual_bytes} B ({actual_sha256}), "
            f"expected {expected_bytes} B ({expected_sha256}). "
            "Check that upstream clones are at the exact pinned commits in bench.toml."
        )
    out_path.write_bytes(buf)
    print(f"OK  {out_path}  ({actual_bytes} B, sha256={actual_sha256})")


def main() -> int:
    parser = argparse.ArgumentParser(description="Build pinned tree-sitter C and JS corpora.")
    parser.add_argument(
        "--ref",
        type=Path,
        default=Path(os.environ["TS_REF"]) if os.environ.get("TS_REF") else None,
        help="Directory holding shallow clones of the pinned upstream repos (default: $TS_REF).",
    )
    parser.add_argument(
        "--fetch",
        action="store_true",
        help="Fetch pinned raw files from GitHub if missing from --ref (or without --ref).",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=Path(__file__).resolve().parent / "generated",
        help="Output directory for bench_c.c and bench_js.js (default: data/generated).",
    )
    args = parser.parse_args()
    if args.ref is None and not args.fetch:
        parser.error("provide --ref <TS_REF> (or set $TS_REF) or pass --fetch")
    args.out.mkdir(parents=True, exist_ok=True)
    build_concat("bench_c.c", C_FILES, C_EXPECTED_BYTES, C_EXPECTED_SHA256, args.ref, args.fetch, args.out)
    build_concat("bench_js.js", JS_FILES, JS_EXPECTED_BYTES, JS_EXPECTED_SHA256, args.ref, args.fetch, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
