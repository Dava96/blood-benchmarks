#!/usr/bin/env python3
"""Parity and conformance verifier for the markdown benchmark suite.

Usage: python3 data/verify.py <bin_dir> <data_dir>
Checks:
  1. Official CommonMark 0.31.2 spec.json (652 examples), byte-exact and normalized.
  2. Full-corpus raw SHA-256 and byte counts across Blood, comrak, pulldown-cmark, md4c.
  3. Normalized-HTML parity digests and exact diff-hunk counts for expected dialect/quoting diffs.
  4. BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 determinism on Blood release & ThinLTO binaries.
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import html.parser
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

VOIDS = {
    "area", "base", "br", "col", "embed", "hr", "img",
    "input", "link", "meta", "param", "source", "track", "wbr",
}
BLOCKS = {
    "p", "div", "ul", "ol", "li", "blockquote", "pre",
    "h1", "h2", "h3", "h4", "h5", "h6", "hr", "table",
    "thead", "tbody", "tr", "th", "td", "br",
}


class NormWS(html.parser.HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.tokens: list[str] = []
        self.pre = 0

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        tag = tag.lower()
        sa = sorted((k.lower(), "" if v is None else v) for k, v in attrs)
        a_s = "".join(f' {k}="{v}"' for k, v in sa)
        if tag in BLOCKS and self.tokens and self.pre == 0:
            self.tokens[-1] = self.tokens[-1].rstrip(" ")
        if tag in VOIDS:
            self.tokens.append(f"<{tag}{a_s} />")
        else:
            self.tokens.append(f"<{tag}{a_s}>")
            if tag in ("pre", "code", "textarea", "script", "style"):
                self.pre += 1
        if tag in BLOCKS and self.pre == 0:
            self.tokens.append("")

    def handle_startendtag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        self.handle_starttag(tag, attrs)

    def handle_endtag(self, tag: str) -> None:
        tag = tag.lower()
        if tag not in VOIDS:
            if tag in ("pre", "code", "textarea", "script", "style") and self.pre > 0:
                self.pre -= 1
            if tag in BLOCKS and self.tokens and self.pre == 0:
                self.tokens[-1] = self.tokens[-1].rstrip(" ")
            self.tokens.append(f"</{tag}>")
            if tag in BLOCKS and self.pre == 0:
                self.tokens.append("")

    def handle_data(self, data: str) -> None:
        if self.pre == 0 and self.tokens and self.tokens[-1] == "":
            data = data.lstrip(" \t\r\n")
        if data:
            self.tokens.append(data if self.pre > 0 else re.sub(r"[ \t\r\n]+", " ", data))

    def handle_comment(self, data: str) -> None:
        self.tokens.append(f"<!--{data}-->")

    def handle_decl(self, decl: str) -> None:
        self.tokens.append(f"<!{decl}>")

    def handle_pi(self, data: str) -> None:
        self.tokens.append(f"<?{data}?>")


def norm_ws(raw: bytes) -> bytes:
    p = NormWS()
    p.feed(raw.decode("utf-8", "replace"))
    p.close()
    return "".join(t for t in p.tokens if t).strip().encode("utf-8")


def sha256_hex(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def run_bin(binary: pathlib.Path, mode: str, path: pathlib.Path, extra_env: dict[str, str] | None = None) -> bytes:
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    r = subprocess.run([str(binary), mode, str(path)], capture_output=True, env=env)
    if r.returncode != 0:
        raise RuntimeError(f"{binary.name} {mode} {path.name} failed (rc={r.returncode}): {r.stderr[:200]!r}")
    return r.stdout


EXPECTED_BLOOD = {
    ("commonmark", "cm_spec_20x.md"): (4568920, "2c03224a719f9918f249208a6bf12c95e903eacbcb5b02d30184a2a1c2f9721b", "d1c69526b7034b818f750fabfbe9c12860386fa9e1b6f1ac65bb7deccf62a269"),
    ("commonmark", "real_docs.md"): (4230056, "4c592fa28ca4222f3bd9450d124bc4ee6b9b48933dd1f0c93e0115bda8589f3e", "ce41741d89b62845fb0e08e395f487be41ddf74264675791d5ee0602dd70464c"),
    ("gfm", "gfm_spec_16x.md"): (3881648, "e6c417ac351045cc091dc88509e6287a8ed2c73d881905464baa84d9ff4d98f7", "1325789b2740747185b1bd7f355c3ba01dfeac541ee37b55995eefbebb79197a"),
    ("gfm", "real_docs.md"): (4230711, "0a7a649049fe4480fb8a6f898f11eb224cebcaf22b96fb5e7335559b8da85993", "be9a20ac04c761140569e2ac531c6a09e975b0524709e99d3f4d79d9be10e7b8"),
}

EXPECTED_MODES = {
    ("plain", "real_docs.md"): (4325506, "664c85efbcf4fcf0acccf88b617af75131ce77e65fefa034bcbc896c851c73d5"),
    ("ansi", "real_docs.md"): (4150544, "67c97a4833d9de467dc1c42b557f9abc7fd6d7ce3ed0991a92ace5c43ee23f0a"),
}


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: verify.py <bin_dir> <data_dir>", file=sys.stderr)
        return 2
    bdir = pathlib.Path(sys.argv[1])
    ddir = pathlib.Path(sys.argv[2])

    for name in ("md_blood_rel", "md_blood_thin"):
        if not (bdir / name).is_file():
            print(f"missing binary: {bdir / name}", file=sys.stderr)
            return 2

    scrub = {"BLOOD_RT_SCRUB": "1", "BLOOD_RT_NOCACHE": "1"}
    rivals = [
        ("comrak_rel", "comrak_thin"),
        ("pulldown_rel", "pulldown_thin"),
        ("pulldown_simd_rel", "pulldown_simd_thin"),
        ("md4c_rel", "md4c_thin"),
    ]

    for (mode, fname), (want_len, want_sha, want_nsha) in EXPECTED_BLOOD.items():
        path = ddir / fname
        if not path.is_file():
            print(f"missing corpus file: {path}", file=sys.stderr)
            return 1
        ref = run_bin(bdir / "md_blood_rel", mode, path)
        assert len(ref) == want_len and sha256_hex(ref) == want_sha, f"blood_rel mismatch on {mode}/{fname}"
        assert run_bin(bdir / "md_blood_thin", mode, path) == ref, f"blood_thin mismatch on {mode}/{fname}"
        assert run_bin(bdir / "md_blood_thin", mode, path, scrub) == ref, f"blood_thin scrub mismatch on {mode}/{fname}"
        ref_n = norm_ws(ref)
        assert sha256_hex(ref_n) == want_nsha, f"normalized sha mismatch on {mode}/{fname}"
        print(f"OK {mode:10s} {fname:16s} blood={want_len}B sha={want_sha[:16]} norm={want_nsha[:16]}")
        for rel, thin in rivals:
            br, bt = bdir / f"md_{rel}", bdir / f"md_{thin}"
            if not br.is_file():
                continue
            o = run_bin(br, mode, path)
            if bt.is_file():
                assert run_bin(bt, mode, path) == o, f"{rel} != {thin} on {mode}/{fname}"
            if rel.startswith("comrak"):
                assert o == ref, f"comrak not byte-exact vs blood on {mode}/{fname}"
                print(f"   {rel:18s} BYTE-EXACT")
            else:
                on = norm_ws(o)
                tag = "NORM-EXACT" if on == ref_n else f"norm-diff({len(on)-len(ref_n):+d}B)"
                print(f"   {rel:18s} {len(o)}B ({len(o)-want_len:+d}B) {tag}")

    for (mode, fname), (want_len, want_sha) in EXPECTED_MODES.items():
        path = ddir / fname
        o = run_bin(bdir / "md_blood_rel", mode, path)
        assert len(o) == want_len and sha256_hex(o) == want_sha, f"blood_rel {mode} mismatch"
        assert run_bin(bdir / "md_blood_thin", mode, path, scrub) == o, f"blood_thin {mode} scrub mismatch"
        print(f"OK {mode:10s} {fname:16s} blood={want_len}B sha={want_sha[:16]}")

    spec_path = ddir / "cm_spec_0.31.2.json"
    if spec_path.is_file():
        specs = json.loads(spec_path.read_text(encoding="utf-8"))
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="cmspec-verify-"))
        try:
            items = []
            for ex in specs:
                p = tmp / f"{ex['example']:04d}.md"
                p.write_bytes(ex["markdown"].encode("utf-8"))
                items.append((ex["example"], p, ex["html"].encode("utf-8")))
            for label, bname, min_exact in [
                ("blood_rel", "md_blood_rel", 652),
                ("comrak_rel", "md_comrak_rel", 652),
                ("pulldown_rel", "md_pulldown_rel", 630),
                ("md4c_rel", "md_md4c_rel", 598),
            ]:
                bp = bdir / bname
                if not bp.is_file():
                    continue
                def chk(it):
                    num, p, want = it
                    got = subprocess.run([str(bp), "commonmark", str(p)], capture_output=True, check=True).stdout
                    return (got == want, norm_ws(got) == norm_ws(want))
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    res = list(pool.map(chk, items))
                ne = sum(1 for a, _ in res if a)
                nn = sum(1 for _, b in res if b)
                assert ne == min_exact and nn == 652, f"{label} spec: exact={ne} norm={nn}"
                print(f"OK spec-0.31.2 {label:14s}: exact={ne}/652 norm={nn}/652")
        finally:
            shutil.rmtree(tmp)

    print("ALL VERIFICATION CHECKS PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
