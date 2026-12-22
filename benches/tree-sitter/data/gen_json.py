#!/usr/bin/env python3
"""Generate a deterministic ~1 MiB realistic JSON benchmark fixture."""
import json
import sys

def generate(target_bytes: int = 1_048_576) -> str:
    items = []
    # Deterministic mix of strings, escapes, numbers, floats, exponents, bools, nulls, nested arrays/objects
    tags_pool = [
        "parser", "compiler", "systems", "incremental", "syntax-tree",
        "benchmark", "unicode-\u00e9", "fast-path", "zero-copy", "lr1",
    ]
    langs = ["Blood", "C", "Rust", "Zig", "Go", "OCaml"]
    i = 0
    approx = 64
    while approx < target_bytes:
        rec = {
            "id": 100000 + i,
            "name": f"repo-entry-{i:05d}",
            "active": (i % 3) != 0,
            "archived": (i % 17) == 0,
            "parent": None if (i % 5) != 0 else 100000 + (i // 5),
            "language": langs[i % len(langs)],
            "stars": (i * 37 + 12345) % 99999,
            "ratio": round(((i * 13) % 1000) / 37.0, 4),
            "delta": -((i * 7) % 500),
            "tags": [tags_pool[(i + k) % len(tags_pool)] for k in range(3)],
            "meta": {
                "owner": f"org-{i % 41:02d}",
                "summary": f"Line one for item {i}.\nQuoted \"label\" and path a\\b\\c.",
                "score": float(f"{(i % 9) + 1}.{(i * 3) % 99:02d}e{(i % 5) - 2}"),
            },
        }
        s = json.dumps(rec, ensure_ascii=False, separators=(", ", ": "))
        items.append(s)
        approx += len(s.encode("utf-8")) + 4
        i += 1
    body = "{\n  \"version\": 1,\n  \"count\": " + str(len(items)) + ",\n  \"items\": [\n    "
    body += ",\n    ".join(items)
    body += "\n  ]\n}\n"
    return body

def main() -> None:
    out_path = sys.argv[1] if len(sys.argv) > 1 else "bench_1mb.json"
    target = int(sys.argv[2]) if len(sys.argv) > 2 else 1_048_576
    text = generate(target)
    data = text.encode("utf-8")
    with open(out_path, "wb") as f:
        f.write(data)
    # Find a good 1-byte edit target near the middle of the file (inside a "stars": value)
    mid = len(data) // 2
    marker = b'"stars": '
    pos = data.find(marker, mid)
    if pos == -1:
        pos = data.find(marker)
    edit_off = pos + len(marker)
    # Also find an edit near the end (for verifying balanced tree behavior)
    end_pos = data.rfind(marker)
    end_off = end_pos + len(marker)
    print(f"wrote {out_path}: bytes={len(data)} mid_edit_off={edit_off} byte={chr(data[edit_off])} end_edit_off={end_off} byte={chr(data[end_off])}")

if __name__ == "__main__":
    main()