#!/usr/bin/env python3
"""Deterministic, stdlib-only PDF corpus generator for the pdf-toolkit benchmark.

Generates valid PDF 1.4 documents (FlateDecode content streams, vector paths,
multi-level /Pages trees with inherited /MediaBox and /Resources, and optional
qpdf-repacked xref-stream + object-stream and incremental-update variants),
plus expected verbatim extracted text for parity verification.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

VOCAB = [
    "systems", "compiler", "archive", "document", "stream", "object",
    "catalog", "reference", "layout", "vector", "matrix", "glyph",
    "buffer", "arena", "cursor", "parser", "lexer", "trailer",
    "header", "offset", "table", "index", "codec", "deflate",
    "filter", "predictor", "kernel", "module", "packet", "frame",
    "metric", "budget", "sample", "median", "digest", "verify",
    "strict", "safety", "bounds", "memory", "linear", "region",
    "branch", "record", "worker", "thread", "signal", "socket",
    "window", "raster", "canvas", "shader", "bridge", "portal",
    "beacon", "cipher", "schema", "column", "vector", "prefix",
    "suffix", "sparse", "packed", "sorted", "stable", "steady",
]


def pdf_escape_literal(s: str) -> bytes:
    out = bytearray()
    for ch in s.encode("ascii"):
        if ch in (0x28, 0x29, 0x5C):  # ( ) \
            out.append(0x5C)
        out.append(ch)
    return bytes(out)


def make_page_lines(doc_tag: str, page_no: int, lines_per_page: int) -> list[str]:
    lines = [
        f"Chapter {(page_no - 1) // 10 + 1} - Section {doc_tag} - Page {page_no:04d} (v1.4)"
    ]
    n_vocab = len(VOCAB)
    for row in range(lines_per_page - 1):
        seed = (page_no * 131 + row * 37 + sum(ord(c) for c in doc_tag)) & 0xFFFFFFFF
        words = []
        for k in range(10):
            idx = (seed + k * 17 + k * k * 3) % n_vocab
            words.append(VOCAB[idx])
        if row % 7 == 2:
            line = f"Line {row + 1:02d}: " + " ".join(words[:5]) + " [note: (ok) \\ ref]"
        else:
            line = f"Line {row + 1:02d}: " + " ".join(words)
        lines.append(line)
    return lines


def make_content_stream(lines: list[str], page_no: int) -> bytes:
    # Mix vector paths and text operators (BT/ET, Tf, Td, TL, Tj, TJ, T*)
    parts: list[bytes] = []
    # Top rule and subtle border rectangle
    y_top = 740 - (page_no % 5)
    parts.append(f"q 0.5 w 0.2 0.2 0.2 RG 72 {y_top} m 540 {y_top} l S 72 60 468 {y_top - 60} re S Q\n".encode("ascii"))
    # Text block
    parts.append(b"BT\n/F1 11 Tf\n14 TL\n80 712 Td\n")
    for i, line in enumerate(lines):
        if i == 0:
            # Header via TJ array with slight kerning (no space inserted since |-15| < 180)
            mid = len(line) // 2
            a = pdf_escape_literal(line[:mid])
            b = pdf_escape_literal(line[mid:])
            parts.append(b"[(" + a + b") -15 (" + b + b")] TJ\n")
        elif i % 3 == 0:
            parts.append(b"T* (" + pdf_escape_literal(line) + b") Tj\n")
        elif i % 3 == 1:
            parts.append(b"(" + pdf_escape_literal(line) + b") '\n")
        else:
            parts.append(b"0 -14 Td (" + pdf_escape_literal(line) + b") Tj\n")
    parts.append(b"ET\n")
    return b"".join(parts)


class PdfBuilder:
    def __init__(self, version: str = "1.4") -> None:
        self.version = version
        self.objects: list[bytes] = []  # index i -> obj (i + 1)

    def reserve(self) -> int:
        self.objects.append(b"")
        return len(self.objects)

    def set_obj(self, num: int, body: bytes) -> None:
        self.objects[num - 1] = body

    def add_obj(self, body: bytes) -> int:
        self.objects.append(body)
        return len(self.objects)

    def build(self, root_num: int, info_num: int | None = None) -> bytes:
        out = bytearray()
        out.extend(f"%PDF-{self.version}\n".encode("ascii"))
        out.extend(b"%\xe2\xe3\xcf\xd3\n")
        offsets: list[int] = [0]
        for idx, body in enumerate(self.objects, start=1):
            offsets.append(len(out))
            out.extend(f"{idx} 0 obj\n".encode("ascii"))
            out.extend(body)
            if not body.endswith(b"\n"):
                out.append(0x0A)
            out.extend(b"endobj\n")
        xref_off = len(out)
        size = len(self.objects) + 1
        out.extend(f"xref\n0 {size}\n".encode("ascii"))
        out.extend(b"0000000000 65535 f \n")
        for off in offsets[1:]:
            out.extend(f"{off:010d} 00000 n \n".encode("ascii"))
        trailer = f"<< /Size {size} /Root {root_num} 0 R"
        if info_num is not None:
            trailer += f" /Info {info_num} 0 R"
        trailer += " >>"
        out.extend(f"trailer\n{trailer}\nstartxref\n{xref_off}\n%%EOF\n".encode("ascii"))
        return bytes(out)


def build_balanced_pages_tree(
    b: PdfBuilder,
    page_nums: list[int],
    fanout: int,
    resources_num: int,
) -> tuple[int, dict[int, int]]:
    """Build a balanced /Pages tree with inherited /MediaBox and /Resources on the root."""
    parent_of: dict[int, int] = {}
    level: list[tuple[int, int]] = [(p, 1) for p in page_nums]
    while len(level) > fanout:
        next_level: list[tuple[int, int]] = []
        for i in range(0, len(level), fanout):
            chunk = level[i : i + fanout]
            node = b.reserve()
            kids = " ".join(f"{n} 0 R" for n, _ in chunk)
            count = sum(c for _, c in chunk)
            for n, _ in chunk:
                parent_of[n] = node
            # Parent placeholder filled once we know root
            next_level.append((node, count))
            b.set_obj(node, f"<< /Type /Pages /Kids [ {kids} ] /Count {count} >>".encode("ascii"))
        level = next_level

    root_pages = b.reserve()
    kids = " ".join(f"{n} 0 R" for n, _ in level)
    total = sum(c for _, c in level)
    for n, _ in level:
        parent_of[n] = root_pages
    b.set_obj(
        root_pages,
        (
            f"<< /Type /Pages /MediaBox [ 0 0 612 792 ] "
            f"/Resources {resources_num} 0 R "
            f"/Kids [ {kids} ] /Count {total} >>"
        ).encode("ascii"),
    )

    # Patch /Parent into internal intermediate /Pages nodes
    for node, parent in parent_of.items():
        body = b.objects[node - 1]
        if body.startswith(b"<< /Type /Pages "):
            patched = body[:-2] + f"/Parent {parent} 0 R >>".encode("ascii")
            b.set_obj(node, patched)

    return root_pages, parent_of


def generate_book(
    doc_tag: str,
    num_pages: int,
    lines_per_page: int,
    fanout: int = 16,
    version: str = "1.4",
    inherit_on_root: bool = True,
) -> tuple[bytes, bytes]:
    b = PdfBuilder(version=version)
    catalog = b.reserve()
    font = b.add_obj(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    resources = b.add_obj(f"<< /Font << /F1 {font} 0 R >> >>".encode("ascii"))
    info = b.add_obj(
        f"<< /Title (Synthetic Corpus {doc_tag}) /Author (pdf-toolkit) /Producer (gen_pdfs.py) >>".encode("ascii")
    )

    page_nums: list[int] = []
    content_nums: list[int] = []
    expected_chunks: list[bytes] = []

    for p in range(1, num_pages + 1):
        lines = make_page_lines(doc_tag, p, lines_per_page)
        expected_chunks.append(("\n".join(lines) + "\n\x0c").encode("ascii"))
        raw_stream = make_content_stream(lines, p)
        comp = zlib.compress(raw_stream, level=6)
        c_num = b.add_obj(
            f"<< /Length {len(comp)} /Filter /FlateDecode >>\nstream\n".encode("ascii")
            + comp
            + b"\nendstream"
        )
        p_num = b.reserve()
        page_nums.append(p_num)
        content_nums.append(c_num)

    root_pages, parent_of = build_balanced_pages_tree(b, page_nums, fanout, resources)
    for p_num, c_num in zip(page_nums, content_nums):
        parent = parent_of[p_num]
        if inherit_on_root:
            body = f"<< /Type /Page /Parent {parent} 0 R /Contents {c_num} 0 R >>"
        else:
            body = (
                f"<< /Type /Page /Parent {parent} 0 R "
                f"/MediaBox [ 0 0 612 792 ] /Resources {resources} 0 R "
                f"/Contents {c_num} 0 R >>"
            )
        b.set_obj(p_num, body.encode("ascii"))

    b.set_obj(catalog, f"<< /Type /Catalog /Pages {root_pages} 0 R >>".encode("ascii"))
    return b.build(catalog, info), b"".join(expected_chunks)


def append_incremental_update(base_pdf: bytes) -> bytes:
    """Append a valid incremental update that replaces /Info (obj 4) with a new dict."""
    idx = base_pdf.rfind(b"startxref\n")
    assert idx != -1
    rest = base_pdf[idx + len(b"startxref\n") :]
    prev_xref = int(rest.split(b"\n", 1)[0])
    size_marker = b"/Size "
    s_idx = base_pdf.rfind(size_marker)
    assert s_idx != -1
    size = int(base_pdf[s_idx + len(size_marker) :].split(b" ", 1)[0])

    out = bytearray(base_pdf)
    new_info_off = len(out)
    out.extend(
        b"4 0 obj\n<< /Title (Synthetic Corpus book200 updated) /Author (pdf-toolkit) /Subject (incremental) >>\nendobj\n"
    )
    xref_off = len(out)
    out.extend(b"xref\n4 1\n")
    out.extend(f"{new_info_off:010d} 00000 n \n".encode("ascii"))
    out.extend(
        f"trailer\n<< /Size {size} /Root 1 0 R /Info 4 0 R /Prev {prev_xref} >>\nstartxref\n{xref_off}\n%%EOF\n".encode("ascii")
    )
    return bytes(out)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    here = Path(__file__).resolve().parent
    out_dir = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else here / "generated"
    out_dir.mkdir(parents=True, exist_ok=True)
    merge_dir = out_dir / "merge_20"
    merge_dir.mkdir(parents=True, exist_ok=True)

    manifest: dict[str, dict[str, object]] = {}

    def write_item(rel: str, data: bytes) -> Path:
        p = out_dir / rel
        p.write_bytes(data)
        manifest[rel] = {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        return p

    # 1. book_200.pdf (200 pages, 16 lines/page, fanout 16)
    b200_pdf, b200_txt = generate_book("book200", 200, 16, fanout=16, version="1.4")
    b200_path = write_item("book_200.pdf", b200_pdf)
    write_item("book_200.expected.txt", b200_txt)

    # 2. book_2000.pdf (2,000 pages, 18 lines/page, fanout 16 -> depth 3)
    b2000_pdf, b2000_txt = generate_book("book2000", 2000, 18, fanout=16, version="1.4")
    write_item("book_2000.pdf", b2000_pdf)
    write_item("book_2000.expected.txt", b2000_txt)
    # Also save first 500 pages expected text for split verification
    b2000_pages = b2000_txt.split(b"\x0c")[:-1]
    write_item("book_2000_p1_500.expected.txt", b"\x0c".join(b2000_pages[:500]) + b"\x0c")

    # 3. merge_20/ (20 x 50-page PDFs = 1,000 pages total)
    merge_expected: list[bytes] = []
    for k in range(1, 21):
        tag = f"part{k:02d}"
        # Alternate inherited vs explicit page attributes across parts
        pdf_bytes, txt_bytes = generate_book(
            tag, 50, 14, fanout=10, version="1.4", inherit_on_root=(k % 2 == 1)
        )
        write_item(f"merge_20/part_{k:02d}.pdf", pdf_bytes)
        merge_expected.append(txt_bytes)
    write_item("merge_20.expected.txt", b"".join(merge_expected))

    # 4. Incremental update variant
    inc_pdf = append_incremental_update(b200_pdf)
    write_item("book_200_inc.pdf", inc_pdf)

    # 5. Compressed xref-stream + ObjStm variant via qpdf (if installed)
    qpdf = shutil.which("qpdf")
    if qpdf is not None:
        objstm_path = out_dir / "book_200_objstm.pdf"
        subprocess.run(
            [qpdf, "--deterministic-id", "--object-streams=generate", str(b200_path), str(objstm_path)],
            check=True,
        )
        manifest["book_200_objstm.pdf"] = {
            "bytes": objstm_path.stat().st_size,
            "sha256": sha256_file(objstm_path),
            "note": "Repacked with qpdf --deterministic-id --object-streams=generate",
        }

    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    for rel, info in sorted(manifest.items()):
        if not rel.startswith("merge_20/") or rel == "merge_20/part_01.pdf":
            print(f"{rel:32s} {info['bytes']:>10d} bytes  {str(info['sha256'])[:16]}")
    print(f"merge_20/*.pdf: 20 files generated (1,000 pages total)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())