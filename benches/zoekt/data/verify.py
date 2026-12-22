#!/usr/bin/env python3
"""Parity verifier comparing bzoekt against upstream github.com/sourcegraph/zoekt."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

try:
    import tomllib  # Python 3.11+
except ImportError:  # pragma: no cover
    tomllib = None  # type: ignore[assignment]


def parse_dump(text: str) -> dict[int, tuple[str, list[str]]]:
    out: dict[int, tuple[str, list[str]]] = {}
    cur_id = None
    cur_q = ""
    cur_items: list[str] = []
    for line in text.splitlines():
        if line.startswith("=== Q ") and line.endswith(" ==="):
            if cur_id is not None:
                out[cur_id] = (cur_q, cur_items)
            inner = line[6:-4]
            sp = inner.find(" ")
            if sp < 0:
                raise ValueError(f"malformed dump header: {line!r}")
            cur_id = int(inner[:sp])
            cur_q = inner[sp + 1 :]
            cur_items = []
        elif cur_id is not None:
            cur_items.append(line)
    if cur_id is not None:
        out[cur_id] = (cur_q, cur_items)
    return out


def parse_summary(text: str) -> dict[int, tuple[int, int, str, str]]:
    out: dict[int, tuple[int, int, str, str]] = {}
    for line in text.splitlines():
        if not line.strip():
            continue
        parts = line.split("\t", 4)
        if len(parts) != 5:
            raise ValueError(f"malformed summary row: {line!r}")
        out[int(parts[0])] = (int(parts[1]), int(parts[2]), parts[3], parts[4])
    return out


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load_bench_toml_queries_sha(toml_path: Path) -> tuple[str | None, str | None]:
    raw = toml_path.read_text(encoding="utf-8")
    if tomllib is not None:
        doc = tomllib.loads(raw)
        data = doc.get("data")
        if isinstance(data, dict):
            return data.get("queries"), data.get("queries_sha256")
        return None, None
    q_match = re.search(r'(?m)^\s*queries\s*=\s*"([^"]+)"', raw)
    s_match = re.search(r'(?m)^\s*queries_sha256\s*=\s*"([0-9a-fA-F]{64})"', raw)
    return (q_match.group(1) if q_match else None, s_match.group(1) if s_match else None)


def resolve_expected_queries_sha(queries_path: Path, explicit_sha: str, bench_toml: str) -> str | None:
    if explicit_sha:
        return explicit_sha.strip().lower()
    if bench_toml:
        tp = Path(bench_toml)
        _, sha = load_bench_toml_queries_sha(tp)
        return sha.strip().lower() if sha else None
    default_toml = Path(__file__).resolve().parent.parent / "bench.toml"
    if default_toml.is_file():
        rel_q, sha = load_bench_toml_queries_sha(default_toml)
        if sha and rel_q:
            pinned = (default_toml.parent / rel_q).resolve()
            if pinned.exists() and queries_path.exists():
                try:
                    if os.path.samefile(pinned, queries_path):
                        return sha.strip().lower()
                except OSError:
                    pass
    return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bzoekt", required=True)
    ap.add_argument("--zoekt-batch", required=True)
    ap.add_argument("--bzoekt-idx", required=True)
    ap.add_argument("--zoekt-idx", required=True)
    ap.add_argument("--queries", required=True)
    ap.add_argument("--queries-sha256", default="", help="Expected SHA-256 hex digest of --queries")
    ap.add_argument("--bench-toml", default="", help="Optional bench.toml to read [data].queries_sha256 from")
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    queries_path = Path(args.queries)
    expected_sha = resolve_expected_queries_sha(queries_path, args.queries_sha256, args.bench_toml)
    actual_sha = sha256_file(queries_path)
    if expected_sha is not None and actual_sha != expected_sha:
        print(
            f"ERROR: queries_sha256 mismatch for {args.queries}: expected {expected_sha}, got {actual_sha}",
            file=sys.stderr,
        )
        return 1

    b_sum = subprocess.check_output(
        [args.bzoekt, "batch", args.bzoekt_idx, args.queries, "--repeat", "1"],
        text=True,
    )
    z_sum = subprocess.check_output(
        [args.zoekt_batch, "-index_dir", args.zoekt_idx, "-queries", args.queries, "-repeat", "1"],
        text=True,
    )
    bs = parse_summary(b_sum)
    zs = parse_summary(z_sum)

    b_files = parse_dump(
        subprocess.check_output(
            [args.bzoekt, "batch", args.bzoekt_idx, args.queries, "--dump-files"],
            text=True,
        )
    )
    z_files = parse_dump(
        subprocess.check_output(
            [args.zoekt_batch, "-index_dir", args.zoekt_idx, "-queries", args.queries, "-dump-files"],
            text=True,
        )
    )
    b_lines = parse_dump(
        subprocess.check_output(
            [args.bzoekt, "batch", args.bzoekt_idx, args.queries, "--dump-lines"],
            text=True,
        )
    )
    z_lines = parse_dump(
        subprocess.check_output(
            [args.zoekt_batch, "-index_dir", args.zoekt_idx, "-queries", args.queries, "-dump-lines"],
            text=True,
        )
    )

    report = []
    file_exact = 0
    line_exact = 0
    csum_exact = 0
    all_ids = sorted(
        set(bs.keys())
        | set(zs.keys())
        | set(b_files.keys())
        | set(z_files.keys())
        | set(b_lines.keys())
        | set(z_lines.keys())
    )
    for qi in all_ids:
        b_row = bs.get(qi)
        z_row = zs.get(qi)
        bf_entry = b_files.get(qi)
        zf_entry = z_files.get(qi)
        bl_entry = b_lines.get(qi)
        zl_entry = z_lines.get(qi)
        missing = []
        if b_row is None:
            missing.append("bzoekt_summary")
        if z_row is None:
            missing.append("zoekt_summary")
        if bf_entry is None:
            missing.append("bzoekt_files")
        if zf_entry is None:
            missing.append("zoekt_files")
        if bl_entry is None:
            missing.append("bzoekt_lines")
        if zl_entry is None:
            missing.append("zoekt_lines")
        if missing:
            q_label = z_row[3] if z_row is not None else (b_row[3] if b_row is not None else "<missing>")
            print(f"[DIFF] Q{qi:02d} missing={','.join(missing)}  {q_label}")
            report.append({
                "id": qi,
                "query": q_label,
                "missing": missing,
                "file_set_exact": False,
                "line_set_exact": False,
                "checksum_exact": False,
            })
            continue

        assert b_row is not None and z_row is not None
        assert bf_entry is not None and zf_entry is not None
        assert bl_entry is not None and zl_entry is not None
        bf, bl, bc, _bq = b_row
        zf, zl, zc, zq = z_row
        bf_set = set(bf_entry[1])
        zf_set = set(zf_entry[1])
        bl_set = set(bl_entry[1])
        zl_set = set(zl_entry[1])
        f_ok = bf_set == zf_set
        l_ok = bl_set == zl_set
        c_ok = (bc == zc) and (bf == zf) and (bl == zl)
        if f_ok:
            file_exact += 1
        if l_ok:
            line_exact += 1
        if c_ok:
            csum_exact += 1
        status = "OK" if (f_ok and l_ok and c_ok) else "DIFF"
        print(f"[{status:4s}] Q{qi:02d} files={bf}/{zf} lines={bl}/{zl} csum={'=' if c_ok else '!='}  {zq}")
        if not f_ok:
            only_b = sorted(bf_set - zf_set)[:5]
            only_z = sorted(zf_set - bf_set)[:5]
            print(f"       files only_bzoekt({len(bf_set - zf_set)}): {only_b}")
            print(f"       files only_zoekt ({len(zf_set - bf_set)}): {only_z}")
        if not l_ok:
            only_b = sorted(bl_set - zl_set)[:5]
            only_z = sorted(zl_set - bl_set)[:5]
            print(f"       lines only_bzoekt({len(bl_set - zl_set)}): {only_b}")
            print(f"       lines only_zoekt ({len(zl_set - bl_set)}): {only_z}")
        if not c_ok:
            print(f"       checksum bzoekt={bc} (files={bf}, lines={bl}) vs zoekt={zc} (files={zf}, lines={zl})")
        report.append({
            "id": qi,
            "query": zq,
            "bzoekt_files": bf,
            "zoekt_files": zf,
            "bzoekt_lines": bl,
            "zoekt_lines": zl,
            "file_set_exact": f_ok,
            "line_set_exact": l_ok,
            "checksum_exact": c_ok,
            "bzoekt_checksum": bc,
            "zoekt_checksum": zc,
            "files_only_bzoekt": len(bf_set - zf_set),
            "files_only_zoekt": len(zf_set - bf_set),
            "lines_only_bzoekt": len(bl_set - zl_set),
            "lines_only_zoekt": len(zl_set - bl_set),
        })

    print(
        f"\nSUMMARY: {len(all_ids)} queries | queries_sha256={actual_sha[:16]} | "
        f"file_set_exact={file_exact}/{len(all_ids)} | "
        f"line_set_exact={line_exact}/{len(all_ids)} | "
        f"checksum_exact={csum_exact}/{len(all_ids)}"
    )
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as fh:
            json.dump({
                "total": len(all_ids),
                "queries_sha256": actual_sha,
                "queries_sha256_checked": expected_sha is not None,
                "file_set_exact": file_exact,
                "line_set_exact": line_exact,
                "checksum_exact": csum_exact,
                "queries": report,
            }, fh, indent=2)
    return 0 if (
        len(all_ids) > 0
        and file_exact == len(all_ids)
        and line_exact == len(all_ids)
        and csum_exact == len(all_ids)
    ) else 1


if __name__ == "__main__":
    sys.exit(main())