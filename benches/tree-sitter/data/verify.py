#!/usr/bin/env python3
"""Parity, TSPoint, persistent-COW, incremental-invariant, and malformed-.bstb v2 verifier."""
import hashlib
import os
import random
import re
import struct
import subprocess
import sys
import tempfile

def run(cmd, env=None, timeout=60):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=timeout)

def check_out(cmd, env=None, timeout=60):
    p = run(cmd, env=env, timeout=timeout)
    if p.returncode != 0:
        raise AssertionError(
            f"command failed (rc={p.returncode}): {cmd}\nstderr={p.stderr.decode(errors='replace')[:500]}"
        )
    return p.stdout

def parse_corpus(corpus_dir):
    cases = []
    for fname in sorted(os.listdir(corpus_dir)):
        if not fname.endswith(".txt"):
            continue
        text = open(os.path.join(corpus_dir, fname), "r", encoding="utf-8", errors="replace").read()
        lines = text.splitlines(True)
        i = 0
        while i < len(lines):
            m = re.match(r"^(={3,})(.*)$", lines[i].rstrip("\r\n"))
            if m and i + 2 < len(lines):
                sep, suffix = m.group(1), m.group(2)
                j = i + 1
                header_lines = []
                while j < len(lines) and lines[j].rstrip("\r\n") != sep + suffix:
                    header_lines.append(lines[j].rstrip("\r\n"))
                    j += 1
                if j >= len(lines):
                    break
                name = header_lines[0].strip() if header_lines else "?"
                is_err = any(h.strip() in (":error", ":skip", ":cst") for h in header_lines[1:])
                k = j + 1
                src_lines = []
                while k < len(lines):
                    rl = lines[k].rstrip("\r\n")
                    if rl.startswith("---") and rl.endswith(suffix) and set(rl[:len(rl) - len(suffix)]) == {"-"}:
                        break
                    src_lines.append(lines[k])
                    k += 1
                src = "".join(src_lines)
                if src.startswith("\n"):
                    src = src[1:]
                cases.append((f"{fname}:{name}", src, is_err))
                i = k + 1
            else:
                i += 1
    return cases

def check_edit(label, c_bin, b_bin, gram, old_bytes, new_bytes, start, old_end, new_end):
    with tempfile.NamedTemporaryFile("wb", delete=False) as f1, tempfile.NamedTemporaryFile("wb", delete=False) as f2:
        f1.write(old_bytes)
        f2.write(new_bytes)
        p1, p2 = f1.name, f2.name
    try:
        old_sx = check_out([b_bin, "sexp", gram, p1])
        fresh_sx = check_out([b_bin, "sexp", gram, p2])
        inc_sx = check_out([b_bin, "edit-sexp", gram, p1, str(start), str(old_end), str(new_end), p2])
        assert inc_sx == fresh_sx, f"{label}: inc_sx != fresh_sx"
        c_st = check_out([c_bin, "stats", label, p2])
        b_st = check_out([b_bin, "stats", gram, p2])
        assert (b"has_error=1" in c_st) == (b"has_error=1" in b_st), f"{label}: has_error mismatch"
        if b"has_error=0" in c_st:
            c_sx = check_out([c_bin, "sexp", label, p2])
            assert inc_sx == c_sx, f"{label}: inc_sx != c_sx"
            c_pt = check_out([c_bin, "points", label, p2])
            b_pt = check_out([b_bin, "edit-points", gram, p1, str(start), str(old_end), str(new_end), p2])
            assert b_pt == c_pt, f"{label}: edit-points != c points"
        # Persistent old-tree check: reading old_root after COW edit + reparse matches pre-edit sexp.
        pers = check_out([b_bin, "persist-edit", gram, p1, str(start), str(old_end), str(new_end), p2])
        lines = pers.splitlines(True)
        assert len(lines) == 2, f"{label}: expected 2 lines from persist-edit, got {len(lines)}"
        assert lines[0] == old_sx, f"{label}: persistent old_root mutated after edit!"
        assert lines[1] == fresh_sx, f"{label}: persistent new_root != fresh_sx!"
    finally:
        os.unlink(p1)
        os.unlink(p2)

def build_bstb_v2(
    *,
    name=b"t",
    symbol_count=2,
    token_count=1,
    state_count=2,
    large_state_count=2,
    large_rle=None,
    small_map=(),
    small_table=(),
    lex_modes=None,
    action_entries=((0, 0, 0),),
    actions=(),
    lex_states=((65535, 65535, 65535, 0, 0, 0, 0),),
    ascii_runs=(),
    lex_ranges=(),
    override_large_rle_len=None,
    header_only=False,
):
    if large_rle is None:
        cells = large_state_count * symbol_count
        rle = []
        rem = cells
        while rem > 0:
            chunk = min(rem, 65535)
            rle.extend((0, chunk))
            rem -= chunk
        large_rle = tuple(rle)
    rle_len = len(large_rle) if override_large_rle_len is None else override_large_rle_len
    if lex_modes is None:
        lex_modes = tuple((0, 0, 0) for _ in range(state_count))
    buf = bytearray(b"BSTB")
    buf.extend(struct.pack(
        "<27I",
        2, 14, symbol_count, 0, token_count, 0, 0,
        state_count, large_state_count, 0, 0, 0,
        len(lex_states), len(ascii_runs), len(lex_ranges),
        0, 0, 0, 0, 0, 0,
        len(action_entries), len(actions), 0,
        len(small_table), rle_len, 0,
    ))
    assert len(buf) == 112
    if header_only:
        return bytes(buf)
    buf.extend(struct.pack("<H", len(name)))
    buf.extend(name)
    if large_rle:
        buf.extend(struct.pack(f"<{len(large_rle)}H", *large_rle))
    if small_map:
        buf.extend(struct.pack(f"<{len(small_map)}I", *small_map))
    if small_table:
        buf.extend(struct.pack(f"<{len(small_table)}H", *small_table))
    buf.extend(b"\x00" * symbol_count)
    for i in range(symbol_count):
        s = f"s{i}".encode()
        buf.extend(struct.pack("<H", len(s)))
        buf.extend(s)
    buf.extend(struct.pack("<H", 0))  # field_names[0]
    for lm in lex_modes:
        buf.extend(struct.pack("<HHH", *lm))
    for ae in action_entries:
        buf.extend(struct.pack("<IBBH", ae[0], ae[1], ae[2], 0))
    for act in actions:
        buf.extend(struct.pack("<BBHHh", *act))
    for ls in lex_states:
        buf.extend(struct.pack("<HHHHIIII", ls[0], ls[1], ls[2], 0, ls[3], ls[4], ls[5], ls[6]))
    for ar in ascii_runs:
        buf.extend(struct.pack("<BBH", *ar))
    for lr in lex_ranges:
        buf.extend(struct.pack("<IIHH", lr[0], lr[1], lr[2], 0))
    return bytes(buf)

def check_malformed_bstb_v2(b_bin, valid_bstb_path, sample_src):
    raw = open(valid_bstb_path, "rb").read()
    assert len(raw) >= 112 and raw[:4] == b"BSTB"

    def patch_u32(idx, val, base=raw):
        b = bytearray(base)
        struct.pack_into("<I", b, 4 + idx * 4, val)
        return bytes(b)

    cases = [
        ("empty", b"", b"bad table"),
        ("short-header", raw[:60], b"bad table"),
        ("bad-magic", b"NOPE" + raw[4:], b"bad table"),
        ("v1-version", patch_u32(0, 1), b"bad table"),
        ("v3-version", patch_u32(0, 3), b"bad table"),
        ("bad-abi-13", patch_u32(1, 13), b"bad table"),
        ("bad-abi-99", patch_u32(1, 99), b"bad table"),
        ("zero-symbols", patch_u32(2, 0), b"bad table"),
        ("tokens-gt-symbols", patch_u32(4, 999), b"bad table"),
        ("huge-aliases", patch_u32(3, 100000), b"bad table"),
        ("state-count-1", patch_u32(7, 1), b"bad table"),
        ("large-gt-state", patch_u32(8, 999), b"bad table"),
        ("zero-action-entries", patch_u32(21, 0), b"bad table"),
        ("huge-lex-states", patch_u32(12, 40000), b"bad table"),
        ("huge-kw-states", patch_u32(15, 40000), b"bad table"),
        ("bad-kw-capture", patch_u32(18, 999), b"bad table"),
        ("ext-without-states", patch_u32(5, 4), b"bad table"),
        ("unknown-flags", patch_u32(26, 0xFF), b"bad table"),
        ("truncated-body", raw[:-1], b"bad table"),
        ("truncated-half", raw[:len(raw) // 2], b"bad table"),
        ("trailing-byte", raw + b"\x00", b"bad table"),
        ("huge-large-rle", patch_u32(25, 0x7FFFFFFF), b"bad table"),
        ("huge-small-table", patch_u32(24, 0x7FFFFFFF), b"bad table"),
        ("zero-rle-run", bytearray(raw[:114 + struct.unpack_from("<H", raw, 112)[0]]) + b"\x00\x00\x00\x00" + raw[118 + struct.unpack_from("<H", raw, 112)[0]:], b"bad table"),
        ("overflow-name-len", raw[:112] + struct.pack("<H", 60000) + raw[114:], b"bad table"),
        # DoS / zero-RLE decompression bomb negative controls
        ("bomb-112-header-rle0", build_bstb_v2(
            symbol_count=50000, token_count=1, state_count=50000, large_state_count=50000,
            large_rle=(), header_only=True,
        ), b"exceeds size limit"),
        ("bomb-large-cap-4097x4096", build_bstb_v2(
            symbol_count=4096, token_count=1, state_count=4097, large_state_count=4097,
            large_rle=(), header_only=True,
        ), b"exceeds size limit"),
        ("bomb-rle0-under-cap", build_bstb_v2(
            symbol_count=500, token_count=1, state_count=500, large_state_count=500,
            large_rle=(),
        ), b"cannot expand"),
        ("bomb-rle-short-expansion", build_bstb_v2(
            symbol_count=1000, token_count=1, state_count=200, large_state_count=200,
            large_rle=(0, 65535),
        ), b"cannot expand"),
        # Empty non-EOF lex start state
        ("empty-non-eof-lex-start", build_bstb_v2(
            symbol_count=2, token_count=2,
            lex_states=((1, 65535, 65535, 0, 0, 0, 0),),
        ), b"empty non-EOF"),
        # ASCII run / Unicode range monotonicity & non-overlap
        ("overlapping-ascii-runs", build_bstb_v2(
            lex_states=((65535, 65535, 65535, 0, 0, 0, 2),),
            ascii_runs=((0, 10, 0), (5, 15, 0)),
        ), b"strictly increasing and non-overlapping"),
        ("unsorted-ascii-runs", build_bstb_v2(
            lex_states=((65535, 65535, 65535, 0, 0, 0, 2),),
            ascii_runs=((10, 20, 0), (0, 5, 0)),
        ), b"strictly increasing and non-overlapping"),
        ("too-many-ascii-runs", build_bstb_v2(
            lex_states=((65535, 65535, 65535, 0, 0, 0, 129),),
            ascii_runs=tuple((i % 128, i % 128, 0) for i in range(129)),
        ), b"ascii run count exceeds 128"),
        ("overlapping-unicode-ranges", build_bstb_v2(
            lex_states=((65535, 65535, 65534, 0, 2, 0, 0),),
            lex_ranges=((200, 300, 0), (250, 400, 0)),
        ), b"unicode ranges must be strictly increasing"),
        ("unsorted-unicode-ranges", build_bstb_v2(
            lex_states=((65535, 65535, 65534, 0, 2, 0, 0),),
            lex_ranges=((300, 400, 0), (200, 250, 0)),
        ), b"unicode ranges must be strictly increasing"),
        # Small parse table overlap & symbol-count cap
        ("overlapping-small-table-rows", build_bstb_v2(
            state_count=4, large_state_count=2,
            small_map=(0, 1),
            small_table=(1, 0, 1, 0),
        ), b"overlapping small_parse_table rows"),
        ("small-table-row-too-many-syms", build_bstb_v2(
            symbol_count=2, token_count=1, state_count=3, large_state_count=2,
            small_map=(0,),
            small_table=(1, 0, 3, 0, 0, 0),
        ), b"exceeds symbol_count"),
    ]
    ok = 0
    for name, payload, expected in cases:
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(bytes(payload))
            p = tf.name
        try:
            r = run([b_bin, "stats", p, sample_src], timeout=10)
            assert r.returncode == 1 and b"bad table" in r.stderr and expected in r.stderr, (
                f"malformed {name}: expected rc=1 + {expected!r}, got rc={r.returncode} stderr={r.stderr!r}"
            )
            ok += 1
        finally:
            os.unlink(p)
    print(f"[malformed .bstb v2] {ok}/{len(cases)} cleanly rejected with BadTable")

def check_dos_guards(b_bin):
    # Minimal empty input file
    with tempfile.NamedTemporaryFile("wb", delete=False) as sf:
        sf.write(b"")
        empty_src = sf.name
    try:
        # 1. Sanity: baseline minimal table accepts cleanly (proves build_bstb_v2 matches loader).
        ok_tbl = build_bstb_v2(
            symbol_count=2, token_count=1, state_count=2, large_state_count=2,
            large_rle=(0, 2, 1, 0, 1),  # state 1 on SYM_EOF -> action_entry 1 (Accept)
            action_entries=((0, 0, 0), (0, 1, 0)),
            actions=((2, 0, 0, 0, 0),),
        )
        # 2. Zero-width reduce cycle in deterministic fast path: state 1 on EOF -> Reduce(sym=1, cc=0), goto[1][1]=1.
        red_cycle = build_bstb_v2(
            symbol_count=2, token_count=1, state_count=2, large_state_count=2,
            large_rle=(0, 2, 1, 1),
            action_entries=((0, 0, 0), (0, 1, 0)),
            actions=((1, 0, 1, 0, 0),),
        )
        # 3. Zero-width shift cycle in deterministic fast path: state 1 on EOF -> Shift(state=1, extra=1).
        shift_cycle = build_bstb_v2(
            symbol_count=2, token_count=1, state_count=2, large_state_count=2,
            large_rle=(0, 2, 1, 0, 1),
            action_entries=((0, 0, 0), (0, 1, 0)),
            actions=((0, 1, 1, 0, 0),),
        )
        # 4. Shared small_parse_table offset bomb (expand == false: 2000 * 600 = 1.2M > 1M dense limit).
        #    Without visited deduplication, 1998 states x 600 syms would re-walk the same row 1998 times.
        sym_count = 600
        small_row = (1, 0, sym_count) + tuple(range(sym_count))
        shared_spt = build_bstb_v2(
            symbol_count=sym_count, token_count=1, state_count=2000, large_state_count=2,
            small_map=(0,) * 1998,
            small_table=small_row,
        )
        # 5. Deduplicated shared small_parse_table offset with expand == true (valid copy path).
        shared_spt_dense = build_bstb_v2(
            symbol_count=2, token_count=1, state_count=4, large_state_count=2,
            large_rle=(0, 2, 1, 0, 1),
            small_map=(0, 0),
            small_table=(1, 1, 1, 0),
            action_entries=((0, 0, 0), (0, 1, 0)),
            actions=((2, 0, 0, 0, 0),),
        )
        # 6. Exact empty-input EOF lex-action zero-width loop (state 1 -> lex state 0 -eof-> lex state 1 accepts sym 1).
        eof_lex_cycle = build_bstb_v2(
            symbol_count=2, token_count=2, state_count=2, large_state_count=2,
            large_rle=(0, 3, 1),  # state 1 on sym 1 -> action_entry 1
            action_entries=((0, 0, 0), (0, 1, 0)),
            actions=((0, 1, 1, 0, 0),),  # Shift extra=1 (stays in state 1)
            lex_states=(
                (65535, 1, 65535, 0, 0, 0, 0),
                (1, 65535, 65535, 0, 0, 0, 0),
            ),
        )
        for label, payload in [
            ("minimal-accept", ok_tbl),
            ("det-zero-width-reduce-cycle", red_cycle),
            ("det-zero-width-shift-cycle", shift_cycle),
            ("shared-spt-nondense", shared_spt),
            ("shared-spt-dense", shared_spt_dense),
            ("eof-lex-zero-width-cycle", eof_lex_cycle),
        ]:
            with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
                tf.write(payload)
                tp = tf.name
            try:
                r = run([b_bin, "stats", tp, empty_src], timeout=5)
                assert r.returncode == 0 and b"has_error=1" in r.stdout, (
                    f"dos guard {label}: expected rc=0 + has_error=1, got rc={r.returncode} stdout={r.stdout!r} stderr={r.stderr!r}"
                )
            finally:
                os.unlink(tp)
        print("[dos progress/linear guards] 6/6 bounded cleanly with has_error=1")
    finally:
        os.unlink(empty_src)

def verify_corpus(label, c_bin, b_bin, gram, corpus_dir):
    cases = parse_corpus(corpus_dir)
    passed = err_ok = 0
    for name, src, is_err in cases:
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(src.encode("utf-8"))
            p = tf.name
        try:
            c_st = check_out([c_bin, "stats", label, p])
            b_st = check_out([b_bin, "stats", gram, p])
            if b"has_error=1" in c_st or is_err:
                assert b"has_error=1" in b_st, f"{label}:{name}: expected has_error=1"
                err_ok += 1
                continue
            c_sx = check_out([c_bin, "sexp", label, p])
            b_sx = check_out([b_bin, "sexp", gram, p])
            c_pt = check_out([c_bin, "points", label, p])
            b_pt = check_out([b_bin, "points", gram, p])
            assert c_sx == b_sx, f"{label}:{name}: sexp mismatch"
            assert c_st == b_st, f"{label}:{name}: stats mismatch"
            assert c_pt == b_pt, f"{label}:{name}: points mismatch"
            passed += 1
        finally:
            os.unlink(p)
    print(f"[corpus {label}] {passed}/{passed} valid byte-identical (sexp+stats+points), {err_ok} error-flagged")
    return passed, err_ok

def verify_json_full(c_bin, b_bin, gram, corpus_dir, bench_1mb, package_lock=None):
    verify_corpus("json", c_bin, b_bin, gram, corpus_dir)

    tricky = [
        ("bom", b'\xef\xbb\xbf{"a": 1}\n'),
        ("unicode", '{"k": "caf\u00e9 \u2713 \U0001f600"}'.encode("utf-8")),
        ("all-escapes", br'"\"\\\/\b\f\n\r\t\u0041"'),
        ("comment-like-str", br'["/", "//", "/*", "*/", "/**/", "a /* b */ c", "  // x"]'),
        ("numbers", b'[0, -0, 0.0, -0.5, 1234567890, 1e0, 1E+99, -9.87e-12, 0e0]'),
        ("deep-array", b"[" * 80 + b"1" + b"]" * 80),
        ("deep-obj", b'{"a":' * 60 + b"null" + b"}" * 60),
        ("trailing-comments", b"// a\n/* b */\n[1 /* c */, /* d */ 2]\n// e"),
        ("multi-root", b"1 2 3 true false null [] {}"),
        ("empty-ws", b"   \t\r\n  "),
        ("only-comment", b"/* just a comment */"),
    ]
    for name, data in tricky:
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(data)
            p = tf.name
        try:
            assert check_out([c_bin, "sexp", "json", p]) == check_out([b_bin, "sexp", gram, p]), name
            assert check_out([c_bin, "stats", "json", p]) == check_out([b_bin, "stats", gram, p]), name
            assert check_out([c_bin, "points", "json", p]) == check_out([b_bin, "points", gram, p]), name
        finally:
            os.unlink(p)
    print(f"[json tricky] {len(tricky)}/{len(tricky)} PASS")

    files = [("bench_1mb.json", bench_1mb)]
    if package_lock and os.path.exists(package_lock):
        files.append(("package-lock.json", package_lock))
    for label, path in files:
        c_sx = check_out([c_bin, "sexp", "json", path])
        b_sx = check_out([b_bin, "sexp", gram, path])
        assert c_sx == b_sx, f"{label} sexp mismatch"
        c_st = check_out([c_bin, "stats", "json", path])
        b_st = check_out([b_bin, "stats", gram, path])
        assert c_st == b_st, f"{label} stats mismatch"
        c_pt = check_out([c_bin, "points", "json", path])
        b_pt = check_out([b_bin, "points", gram, path])
        assert c_pt == b_pt, f"{label} points mismatch"
        h = hashlib.sha256(b_sx).hexdigest()
        print(f"[json {label}] PASS (sexp={len(b_sx)} B, sha256={h}, {b_st.decode().strip()})")

    raw_1mb = open(bench_1mb, "rb").read()
    for tag, off in [
        ("start", raw_1mb.find(b'"stars": ') + 9),
        ("mid", raw_1mb.find(b'"stars": ', len(raw_1mb) // 2) + 9),
        ("end", raw_1mb.rfind(b'"stars": ') + 9),
    ]:
        mut = bytearray(raw_1mb)
        mut[off] = ord("9") if mut[off] != ord("9") else ord("8")
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(mut)
            pn = tf.name
        try:
            info = check_out([b_bin, "inc-info", gram, bench_1mb, str(off), str(off + 1), str(off + 1), pn]).decode().strip()
            assert check_out([b_bin, "edit-sexp", gram, bench_1mb, str(off), str(off + 1), str(off + 1), pn]) == check_out([c_bin, "sexp", "json", pn])
            print(f"[json 1mb inc {tag}] PASS ({info})")
        finally:
            os.unlink(pn)

    rng = random.Random(20261219)
    def make_doc():
        return (
            '{\n'
            '  "alpha": [1, 22, 333, -44, 5.5e2, true, false, null, "hello\\nworld", ""],\n'
            '  "beta": {"k1": "v1", "k2": "v2", "k3": [10, 20, 30, 40, 50, 60, 70, 80, 90, 100]},\n'
            '  /* block comment */\n'
            '  "gamma": "some text with // slashes and unicode \u00e9",\n'
            '  "items": [' + ', '.join(f'{{"id": {i}, "val": "s{i}", "ok": {"true" if i%2==0 else "false"}}}' for i in range(40)) + ']\n'
            '}\n'
        ).encode("utf-8")

    cur = make_doc()
    valid_pass = 0
    while valid_pass < 100:
        s = cur.decode("utf-8")
        cands = []
        for m in re.finditer(r"[0-9]+", s):
            a, b = len(s[:m.start()].encode()), len(s[:m.end()].encode())
            cands.append((a, b, rng.choice(["0", "7", "9999", "-12", "3.14", "1e+5"]).encode()))
        for m in re.finditer(r"\b(true|false|null)\b", s):
            a, b = len(s[:m.start()].encode()), len(s[:m.end()].encode())
            cands.append((a, b, rng.choice(["true", "false", "null", "0", "[]", "{}", '"x"']).encode()))
        for m in re.finditer(r'"([a-zA-Z0-9_ ]{1,12})"', s):
            a, b = len(s[:m.start(1)].encode()), len(s[:m.end(1)].encode())
            cands.append((a, b, rng.choice(["", "z", "abc\\ndef", "/*not*/", "long_str", "é"]).encode()))
        for m in re.finditer(r",", s):
            a = len(s[:m.end()].encode())
            cands.append((a, a, rng.choice([" ", "\n  ", " /* c */ ", "\t", " // note\n", "\n\n"]).encode()))
        start, old_end, repl = rng.choice(cands)
        nxt = cur[:start] + repl + cur[old_end:]
        new_end = start + len(repl)
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(nxt)
            p2 = tf.name
        c_st = check_out([c_bin, "stats", "json", p2])
        os.unlink(p2)
        if b"has_error=1" in c_st:
            continue
        check_edit("json", c_bin, b_bin, gram, cur, nxt, start, old_end, new_end)
        valid_pass += 1
        cur = nxt if len(nxt) < 20000 else make_doc()
    print(f"[json random valid edits] {valid_pass}/100 PASS (sexp+points+persist-edit)")

    # Negative controls (invalid JSON)
    negs = [b'{"a": }', b'[1, 2', b'{bad}', b'"unterminated', b'1.2.3', b'{"a": "\\x"}', b',', b'{1: 2}', b'tru']
    for neg in negs:
        with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
            tf.write(neg)
            p = tf.name
        try:
            assert b"has_error=1" in check_out([c_bin, "stats", "json", p])
            assert b"has_error=1" in check_out([b_bin, "stats", gram, p])
        finally:
            os.unlink(p)
    print(f"[json invalid negatives] {len(negs)}/{len(negs)} flagged has_error=1")

    # 25,000 chained 1-byte edits (exercises suffix compaction ~400 times!)
    mid_off = raw_1mb.find(b'"stars": ', len(raw_1mb) // 2) + 9
    c_fresh = check_out([c_bin, "fresh", "json", bench_1mb, "1"])
    b_fresh = check_out([b_bin, "fresh", gram, bench_1mb, "1"])
    assert c_fresh == b_fresh
    c_inc = check_out([c_bin, "inc", "json", bench_1mb, "25000", str(mid_off), "1", "2"])
    b_inc = check_out([b_bin, "inc", gram, bench_1mb, "25000", str(mid_off), "1", "2"])
    assert c_inc == b_inc
    b_inc_sx = check_out([b_bin, "inc-sexp", gram, bench_1mb, "25000", str(mid_off), "1", "2"])
    mut = bytearray(raw_1mb)
    mut[mid_off] = ord("1")  # i=24999 is odd -> byte_a='1'
    with tempfile.NamedTemporaryFile("wb", delete=False) as tf:
        tf.write(mut)
        pn = tf.name
    try:
        assert b_inc_sx == check_out([c_bin, "sexp", "json", pn])
    finally:
        os.unlink(pn)
    print("[json 25,000 chained edits] PASS (stdout + final sexp byte-identical)")

    # Persistent-edit fresh-fallback frozen-prefix checks (valid->invalid, invalid->valid, wide repeat array)
    wide = ("[" + ",".join(str(i) for i in range(256)) + "]").encode("utf-8")
    check_edit("json-persist-val-to-err", c_bin, b_bin, gram, wide, wide[:-1], len(wide) - 1, len(wide), len(wide) - 1)
    check_edit("json-persist-err-to-val", c_bin, b_bin, gram, wide[:-1], wide, len(wide) - 1, len(wide) - 1, len(wide))
    check_edit("json-persist-val-to-val", c_bin, b_bin, gram, wide, wide.replace(b",128,", b",99999,", 1), wide.index(b",128,") + 1, wide.index(b",128,") + 4, wide.index(b",128,") + 6)
    print("[json persist-edit fallback + frozen-prefix hash] 3/3 PASS")

    # Malformed .bstb v2 negative controls + DoS progress/linear guards
    check_malformed_bstb_v2(b_bin, gram, bench_1mb)
    check_dos_guards(b_bin)

    # BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1
    env = dict(os.environ, BLOOD_RT_SCRUB="1", BLOOD_RT_NOCACHE="1")
    assert check_out([b_bin, "fresh", gram, bench_1mb, "1"], env=env) == c_fresh
    assert b"has_error=0" in check_out([b_bin, "inc", gram, bench_1mb, "200", str(mid_off), "1", "2"], env=env)
    print("[json SCRUB+NOCACHE] PASS")

if __name__ == "__main__":
    if len(sys.argv) == 7 and sys.argv[1] == "corpus":
        verify_corpus(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6])
    elif len(sys.argv) == 5 and sys.argv[1] == "malformed":
        check_malformed_bstb_v2(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 3 and sys.argv[1] == "dos":
        check_dos_guards(sys.argv[2])
    elif len(sys.argv) >= 6 and sys.argv[1] not in ("corpus", "malformed"):
        verify_json_full(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6] if len(sys.argv) > 6 else None)
        print("ALL JSON + BSTB-V2 GATES PASSED!")
    else:
        print(
            "usage:\n"
            "  verify.py <c_bin> <b_bin> <json.bstb> <json_corpus_dir> <bench_1mb.json> [package-lock.json]\n"
            "  verify.py corpus <label> <c_bin> <b_bin> <gram.bstb> <corpus_dir>\n"
            "  verify.py malformed <b_bin> <gram.bstb> <sample_src>",
            file=sys.stderr,
        )
        sys.exit(2)