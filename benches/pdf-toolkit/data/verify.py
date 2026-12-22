#!/usr/bin/env python3
"""Parity and malformed-PDF negative-control verifier for bpdf vs qpdf/pdftotext."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

MAX_FILE_SIZE = 536_870_912


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def run(cmd: list[str], check: bool = True) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=check)


def require_file(path: Path) -> Path:
    if not path.is_file():
        print(f"ERROR: missing required corpus file: {path}", file=sys.stderr)
        raise SystemExit(1)
    return path


def build_pdf(objs: list[bytes], root: int = 1, extra_trailer: bytes = b"") -> bytes:
    out = bytearray(b"%PDF-1.4\n")
    offs = [0]
    for i, body in enumerate(objs, 1):
        offs.append(len(out))
        out.extend(f"{i} 0 obj\n".encode() + body + b"\nendobj\n")
    xref_off = len(out)
    sz = len(objs) + 1
    out.extend(f"xref\n0 {sz}\n0000000000 65535 f \n".encode())
    for o in offs[1:]:
        out.extend(f"{o:010d} 00000 n \n".encode())
    out.extend(f"trailer\n<< /Size {sz} /Root {root} 0 R {extra_trailer.decode()}>>\nstartxref\n{xref_off}\n%%EOF\n".encode())
    return bytes(out)


def build_negative_controls(data_dir: Path) -> list[tuple[str, bytes]]:
    good = require_file(data_dir / "book_200.pdf").read_bytes()
    cases: list[tuple[str, bytes]] = []
    # 1. Empty file
    cases.append(("01_empty", b""))
    # 2. Random non-PDF bytes
    cases.append(("02_non_pdf_garbage", b"This is definitely not a PDF file.\n" * 4))
    # 3. Bad PDF major version
    cases.append(("03_bad_version", b"%PDF-9.9\n" + good[9:]))
    # 4. Missing %%EOF
    cases.append(("04_missing_eof", good.replace(b"%%EOF", b"%%NOF")))
    # 5. Missing startxref
    cases.append(("05_missing_startxref", good.replace(b"startxref", b"nostartxr")))
    # 6. startxref out of bounds
    cases.append(("06_startxref_oob", b"%PDF-1.4\nstartxref\n999999999\n%%EOF\n"))
    # 7. startxref negative
    cases.append(("07_startxref_neg", b"%PDF-1.4\nstartxref\n-10\n%%EOF\n"))
    # 8. Truncated in middle of file
    cases.append(("08_truncated_mid", good[: len(good) // 2]))
    # 9. Bad xref keyword
    cases.append(("09_bad_xref_kw", good.replace(b"\nxref\n", b"\nbadr\n", 1)))
    # 10. Xref offset pointing past EOF
    cases.append(("10_xref_entry_oob", good.replace(b"0000000015 00000 n", b"0009999999 00000 n", 1)))
    # 11. Duplicate xref offset
    dup = bytearray(build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ]))
    first_n = dup.find(b" 00000 n \n")
    second_n = dup.find(b" 00000 n \n", first_n + 10)
    dup[second_n - 10 : second_n] = dup[first_n - 10 : first_n]
    cases.append(("11_duplicate_xref_offset", bytes(dup)))
    # 12. /Prev self-cycle
    base_min = build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ])
    sx = int(base_min.split(b"startxref\n")[1].split(b"\n")[0])
    cases.append(("12_prev_cycle", base_min.replace(b"/Root 1 0 R ", f"/Root 1 0 R /Prev {sx} ".encode())))
    # 13. Missing /Root in trailer
    cases.append(("13_missing_root", base_min.replace(b"/Root 1 0 R ", b"")))
    # 14. /Encrypt trailer rejected
    cases.append(("14_encrypted_pdf", base_min.replace(b"/Root 1 0 R ", b"/Root 1 0 R /Encrypt << /V 2 >> ")))
    # 15. Cycle in /Pages tree
    cases.append(("15_pages_cycle", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        b"<< /Type /Pages /Count 1 /Kids [2 0 R] >>",
    ])))
    # 16. Wrong /Pages /Count
    cases.append(("16_wrong_page_count", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 42 /Kids [3 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R >>",
    ])))
    # 17. Deep nesting (> 64 levels)
    deep = b"[" * 90 + b"]" * 90
    cases.append(("17_deep_nesting", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R /X " + deep + b" >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ])))
    # 18. Deep literal string nesting (> 256 levels)
    deep_str = b"(" * 300 + b")" * 300
    cases.append(("18_deep_string_parens", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R /S " + deep_str + b" >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ])))
    # 19. Corrupt FlateDecode stream
    bad_fl = build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>",
        b"<< /Length 12 /Filter /FlateDecode >>\nstream\nnotvalidzlib\nendstream",
    ])
    cases.append(("19_corrupt_flate", bad_fl))
    # 20. FlateDecode with flipped Adler-32 checksum byte
    z = bytearray(zlib.compress(b"BT (Hello) Tj ET"))
    z[-1] ^= 0x01
    bad_adler = build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>",
        f"<< /Length {len(z)} /Filter /FlateDecode >>\nstream\n".encode() + bytes(z) + b"\nendstream",
    ])
    cases.append(("20_bad_adler32", bad_adler))
    # 21. Stream /Length overflow past EOF
    cases.append(("21_stream_len_oob", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>",
        b"<< /Length 999999 >>\nstream\nabc\nendstream",
    ])))
    # 22. Indirect /Length self-cycle
    cases.append(("22_stream_len_cycle", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>",
        b"<< /Length 4 0 R >>\nstream\nabc\nendstream",
    ])))
    # 23. Unterminated literal string
    cases.append(("23_unterminated_string", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R /T (unterminated >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ])))
    # 24. Invalid hex string digit
    cases.append(("24_bad_hex_string", build_pdf([
        b"<< /Type /Catalog /Pages 2 0 R /H <4G42> >>",
        b"<< /Type /Pages /Count 0 /Kids [] >>",
    ])))
    return cases


def main() -> int:
    if len(sys.argv) < 3:
        print(f"usage: {sys.argv[0]} <bpdf-bin> <generated-dir> [report-json]", file=sys.stderr)
        return 2
    bpdf = sys.argv[1]
    data_dir = Path(sys.argv[2])
    report_path = Path(sys.argv[3]) if len(sys.argv) > 3 else None

    qpdf = shutil.which("qpdf")
    pdftotext = shutil.which("pdftotext")
    if qpdf is None:
        print("ERROR: qpdf not found on PATH (required for parity verification)", file=sys.stderr)
        return 2
    if pdftotext is None:
        print("ERROR: pdftotext not found on PATH (required for parity verification)", file=sys.stderr)
        return 2

    if not data_dir.is_dir():
        print(f"ERROR: generated corpus directory does not exist: {data_dir}", file=sys.stderr)
        return 1

    # Verify all required corpus files are present up front (never skip silently).
    required_files = [
        "book_200.pdf",
        "book_200.expected.txt",
        "book_2000.pdf",
        "book_2000.expected.txt",
        "book_2000_p1_500.expected.txt",
        "book_200_inc.pdf",
        "book_200_objstm.pdf",
        "merge_20.expected.txt",
        *[f"merge_20/part_{k:02d}.pdf" for k in range(1, 21)],
    ]
    for rel in required_files:
        require_file(data_dir / rel)

    report: dict[str, object] = {
        "bpdf_checked": True,
        "info_parity": [],
        "text_parity": [],
        "split_merge_qpdf_checks": [],
        "negative_controls": {"total": 0, "passed": 0, "cases": []},
    }

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)

        # 1. Info / show-npages & check parity across corpus
        for name, expected_pages, expected_ver in [
            ("book_200.pdf", 200, "1.4"),
            ("book_2000.pdf", 2000, "1.4"),
            ("book_200_inc.pdf", 200, "1.4"),
            ("book_200_objstm.pdf", 200, "1.5"),
        ]:
            p = require_file(data_dir / name)
            bn = run([bpdf, "show-npages", str(p)]).stdout.decode().strip()
            qn = run([qpdf, "--show-npages", str(p)]).stdout.decode().strip()
            assert bn == qn == str(expected_pages), f"{name}: bpdf={bn} qpdf={qn}"
            info = run([bpdf, "info", str(p)]).stdout.decode()
            assert f"version: {expected_ver}" in info, f"{name}: version mismatch in {info}"
            assert f"pages: {expected_pages}" in info
            run([bpdf, "check", str(p)])
            run([qpdf, "--check", str(p)])
            if name == "book_200_inc.pdf":
                assert "updates: 2" in info and "book200 updated" in info
            if name == "book_200_objstm.pdf":
                assert "xref: stream" in info
            report["info_parity"].append({"file": name, "pages": expected_pages, "version": expected_ver, "exact": True})

        # 2. Text extraction parity vs expected generated text and pdftotext -raw
        # Note: default `pdftotext` (without -raw) runs a geometric layout pass and is NOT output-equivalent.
        for name, exp_name in [
            ("book_200.pdf", "book_200.expected.txt"),
            ("book_200_objstm.pdf", "book_200.expected.txt"),
            ("book_200_inc.pdf", "book_200.expected.txt"),
            ("book_2000.pdf", "book_2000.expected.txt"),
        ]:
            p = require_file(data_dir / name)
            exp_sha = sha256_file(require_file(data_dir / exp_name))
            bt = run([bpdf, "text", str(p)]).stdout
            bt_sha = sha256_bytes(bt)
            assert bt_sha == exp_sha, f"{name} text mismatch: {bt_sha} != {exp_sha}"
            pt = run([pdftotext, "-raw", str(p), "-"]).stdout
            pt_sha = sha256_bytes(pt)
            assert pt_sha == exp_sha, f"{name} pdftotext -raw mismatch: {pt_sha} != {exp_sha}"
            report["text_parity"].append({
                "file": name,
                "bytes": len(bt),
                "sha256": bt_sha,
                "matches_expected": True,
                "matches_pdftotext_raw": True,
            })

        # 3. Split & merge validity (qpdf --check exit 0 + exact text parity + pdftotext -raw parity)
        merge_inputs = [str(data_dir / f"merge_20/part_{k:02d}.pdf") for k in range(1, 21)]
        ops = [
            ("split_book_2000_1_500", [bpdf, "split", str(data_dir / "book_2000.pdf"), "--pages", "1-500", "-o"], 500, "book_2000_p1_500.expected.txt"),
            ("split_book_200_1_1_dup", [bpdf, "split", str(data_dir / "book_200.pdf"), "--pages=1,1", "-o"], 2, None),
            ("split_book_200_195_z", [bpdf, "split", str(data_dir / "book_200.pdf"), "--pages", "195-z", "-o"], 6, None),
            ("split_objstm_10_25", [bpdf, "split", str(data_dir / "book_200_objstm.pdf"), "--pages", "10-25", "-o"], 16, None),
            ("merge_20_parts", [bpdf, "merge", *merge_inputs, "-o"], 1000, "merge_20.expected.txt"),
        ]
        for label, cmd_prefix, exp_pages, exp_txt in ops:
            out_pdf = tmp / f"{label}.pdf"
            run(cmd_prefix + [str(out_pdf)])
            run([qpdf, "--check", str(out_pdf)])
            run([bpdf, "check", str(out_pdf)])
            qn = run([qpdf, "--show-npages", str(out_pdf)]).stdout.decode().strip()
            assert qn == str(exp_pages), f"{label}: qpdf npages={qn} != {exp_pages}"
            bt = run([bpdf, "text", str(out_pdf)]).stdout
            bt_sha = sha256_bytes(bt)
            if exp_txt is not None:
                assert bt_sha == sha256_file(require_file(data_dir / exp_txt)), f"{label}: text mismatch"
            pt_sha = sha256_bytes(run([pdftotext, "-raw", str(out_pdf), "-"]).stdout)
            assert pt_sha == bt_sha, f"{label}: pdftotext -raw mismatch"
            report["split_merge_qpdf_checks"].append({
                "op": label,
                "output_bytes": out_pdf.stat().st_size,
                "pages": exp_pages,
                "qpdf_check_exit": 0,
                "text_sha256": bt_sha,
            })

        # 3b. Cross-page Link /Dest split pruning check with qpdf --check
        pad = b"BT (UNSELECTED_PAGE_TWO_MARKER) Tj ET % " + b"X" * 4096
        link_in = tmp / "cross_link_in.pdf"
        link_in.write_bytes(build_pdf([
            b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Count 2 /MediaBox [0 0 300 400] /Kids [3 0 R 4 0 R] >>",
            b"<< /Type /Page /Parent 2 0 R /Contents 5 0 R /Annots [7 0 R] >>",
            b"<< /Type /Page /Parent 2 0 R /Contents 6 0 R >>",
            b"<< /Length 14 >>\nstream\nBT (One) Tj ET\nendstream",
            f"<< /Length {len(pad)} >>\nstream\n".encode() + pad + b"\nendstream",
            b"<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] /Dest [4 0 R /Fit] /P 4 0 R >>",
        ]))
        link_out = tmp / "cross_link_out.pdf"
        run([bpdf, "split", str(link_in), "--pages", "1", "-o", str(link_out)])
        run([qpdf, "--check", str(link_out)])
        run([bpdf, "check", str(link_out)])
        link_bytes = link_out.read_bytes()
        assert len(link_bytes) < 2048, f"cross-page split dragged in unselected page ({len(link_bytes)} bytes)"
        assert b"UNSELECTED_PAGE_TWO_MARKER" not in link_bytes
        assert run([qpdf, "--show-npages", str(link_out)]).stdout.decode().strip() == "1"
        report["split_merge_qpdf_checks"].append({
            "op": "split_cross_page_link_prune",
            "output_bytes": len(link_bytes),
            "pages": 1,
            "qpdf_check_exit": 0,
            "text_sha256": sha256_bytes(run([bpdf, "text", str(link_out)]).stdout),
        })

        # 4. Negative controls (24 malformed PDFs + oversized sparse file + symlink + merge + Flate bomb)
        neg_cases = build_negative_controls(data_dir)
        passed = 0
        case_rows = []
        for label, payload in neg_cases:
            p = tmp / f"{label}.pdf"
            p.write_bytes(payload)
            res = run([bpdf, "check", str(p)], check=False)
            assert res.returncode == 1, f"negative control {label} exited {res.returncode} (expected 1); stderr={res.stderr!r}"
            err_line = res.stderr.decode(errors="replace").strip().splitlines()[0] if res.stderr else ""
            assert "bpdf: error:" in err_line, f"negative control {label} unexpected stderr: {err_line}"
            passed += 1
            case_rows.append({"name": label, "exit": res.returncode})

        # 25. Oversized sparse file (> MAX_FILE_SIZE = 512 MiB) rejected before read
        sparse = tmp / "25_oversized_sparse.pdf"
        with sparse.open("wb") as fh:
            fh.truncate(MAX_FILE_SIZE + 1)
        res_sparse = run([bpdf, "check", str(sparse)], check=False)
        assert res_sparse.returncode == 1 and b"safety limit exceeded: file size" in res_sparse.stderr, (
            f"oversized sparse not rejected cleanly: rc={res_sparse.returncode} stderr={res_sparse.stderr!r}"
        )
        passed += 1
        case_rows.append({"name": "25_oversized_sparse", "exit": res_sparse.returncode})

        # 26. Symlink to oversized sparse file rejected before read
        sym = tmp / "26_oversized_symlink.pdf"
        os.symlink(sparse, sym)
        res_sym = run([bpdf, "merge", "-o", str(tmp / "m_over.pdf"), str(sym)], check=False)
        assert res_sym.returncode == 1 and b"safety limit exceeded: file size" in res_sym.stderr, (
            f"oversized symlink in merge not rejected cleanly: rc={res_sym.returncode} stderr={res_sym.stderr!r}"
        )
        passed += 1
        case_rows.append({"name": "26_oversized_symlink_merge", "exit": res_sym.returncode})

        # 27. Shared Flate bomb in /Contents array rejected by cumulative decode budget
        bomb_z = zlib.compress(b" " * (1024 * 1024), level=9)
        bomb_pdf = tmp / "27_shared_flate_bomb.pdf"
        bomb_pdf.write_bytes(build_pdf([
            b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Count 1 /MediaBox [0 0 100 100] /Kids [3 0 R] >>",
            b"<< /Type /Page /Parent 2 0 R /Contents [" + b"4 0 R " * 300 + b"] >>",
            f"<< /Length {len(bomb_z)} /Filter /FlateDecode >>\nstream\n".encode() + bomb_z + b"\nendstream",
        ]))
        res_bomb = run([bpdf, "text", str(bomb_pdf)], check=False)
        assert res_bomb.returncode == 1 and b"safety limit exceeded:" in res_bomb.stderr, (
            f"shared Flate bomb not rejected cleanly: rc={res_bomb.returncode} stderr={res_bomb.stderr!r}"
        )
        passed += 1
        case_rows.append({"name": "27_shared_flate_bomb_text", "exit": res_bomb.returncode})

        total_neg = len(case_rows)
        report["negative_controls"] = {"total": total_neg, "passed": passed, "cases": case_rows}

    if report_path is not None:
        report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"PARITY OK: {len(report['info_parity'])} info, {len(report['text_parity'])} text, "
          f"{len(report['split_merge_qpdf_checks'])} split/merge (all qpdf --check exit 0), "
          f"{passed}/{total_neg} negative controls rejected cleanly")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
