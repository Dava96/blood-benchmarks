#!/usr/bin/env python3
"""Extract tree-sitter compiled parse and lex tables from parser.c into .bstb v2 binary format."""
import os
import re
import struct
import sys
from typing import Dict, List, Optional, Tuple

BSTB_VERSION = 2
UNICODE_MAX = 0x10FFFF
NO_TRANS = 0xFFFF
USE_RANGES = 0xFFFE
SKIP_FLAG = 0x8000
NO_ACCEPT = 0xFFFF

FLAG_HAS_PRIMARY_STATES = 1


def norm_ranges(rs: List[Tuple[int, int]]) -> List[Tuple[int, int]]:
    rs = [(max(0, lo), min(UNICODE_MAX, hi)) for lo, hi in rs if lo <= hi and hi >= 0 and lo <= UNICODE_MAX]
    if not rs:
        return []
    rs.sort()
    out = [rs[0]]
    for lo, hi in rs[1:]:
        plo, phi = out[-1]
        if lo <= phi + 1:
            out[-1] = (plo, max(phi, hi))
        else:
            out.append((lo, hi))
    return out


def union_ranges(a: List[Tuple[int, int]], b: List[Tuple[int, int]]) -> List[Tuple[int, int]]:
    return norm_ranges(a + b)


def complement_ranges(a: List[Tuple[int, int]]) -> List[Tuple[int, int]]:
    a = norm_ranges(a)
    out = []
    cur = 0
    for lo, hi in a:
        if cur < lo:
            out.append((cur, lo - 1))
        cur = hi + 1
    if cur <= UNICODE_MAX:
        out.append((cur, UNICODE_MAX))
    return out


def intersect_ranges(a: List[Tuple[int, int]], b: List[Tuple[int, int]]) -> List[Tuple[int, int]]:
    a = norm_ranges(a)
    b = norm_ranges(b)
    out = []
    i = j = 0
    while i < len(a) and j < len(b):
        lo = max(a[i][0], b[j][0])
        hi = min(a[i][1], b[j][1])
        if lo <= hi:
            out.append((lo, hi))
        if a[i][1] < b[j][1]:
            i += 1
        else:
            j += 1
    return out


def decode_c_char(s: str) -> int:
    assert s.startswith("'") and s.endswith("'"), f"bad char literal: {s}"
    inner = s[1:-1]
    if inner.startswith("\\"):
        esc = inner[1:]
        mapping = {
            "n": 10, "r": 13, "t": 9, "\\": 92, "'": 39, '"': 34,
            "0": 0, "a": 7, "b": 8, "f": 12, "v": 11,
        }
        if esc in mapping:
            return mapping[esc]
        if esc.startswith("x") or esc.startswith("u") or esc.startswith("U"):
            return int(esc[1:], 16)
        return int(esc, 8)
    return ord(inner)


def decode_c_string(s: str) -> bytes:
    assert s.startswith('"') and s.endswith('"'), f"bad string: {s}"
    inner = s[1:-1]
    out = bytearray()
    i = 0
    while i < len(inner):
        if inner[i] == "\\" and i + 1 < len(inner):
            c = inner[i + 1]
            mapping = {
                "n": 10, "r": 13, "t": 9, "\\": 92, "'": 39, '"': 34,
                "a": 7, "b": 8, "f": 12, "v": 11, "0": 0,
            }
            if c in mapping:
                out.append(mapping[c])
                i += 2
            elif c == "x":
                j = i + 2
                while j < len(inner) and j < i + 4 and inner[j] in "0123456789abcdefABCDEF":
                    j += 1
                out.append(int(inner[i + 2:j], 16))
                i = j
            elif c in "01234567":
                j = i + 1
                while j < len(inner) and j < i + 4 and inner[j] in "01234567":
                    j += 1
                out.append(int(inner[i + 1:j], 8))
                i = j
            else:
                out.extend(c.encode("utf-8"))
                i += 2
        else:
            out.extend(inner[i].encode("utf-8"))
            i += 1
    return bytes(out)


def parse_c_int(tok: str) -> int:
    tok = tok.strip().rstrip("uUlL")
    if tok.startswith("'"):
        return decode_c_char(tok)
    return int(tok, 0)


def find_balanced(text: str, start: int, open_ch: str, close_ch: str) -> int:
    assert text[start] == open_ch
    depth = 0
    i = start
    n = len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            q = c
            i += 1
            while i < n and text[i] != q:
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i)
            i = n if nl == -1 else nl + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ValueError(f"unbalanced {open_ch} at {start}")


def extract_brace_block(src: str, pattern: str) -> Optional[str]:
    m = re.search(pattern, src)
    if not m:
        return None
    brace = src.find("{", m.end() - 1)
    end = find_balanced(src, brace, "{", "}")
    return src[brace + 1:end]


TOK_RE = re.compile(
    r"""\s*(?:
        (?P<str>"(?:\\.|[^"\\])*")|
        (?P<chr>'(?:\\.|[^'\\])*')|
        (?P<op>&&|\|\||<=|>=|==|!=|[()!,<>])|
        (?P<hex>0[xX][0-9a-fA-F]+[uUlL]*)|
        (?P<num>\d+[uUlL]*)|
        (?P<id>[A-Za-z_][A-Za-z0-9_]*)
    )""",
    re.VERBOSE,
)


def tokenize_expr(s: str) -> List[Tuple[str, str]]:
    out = []
    pos = 0
    while pos < len(s):
        if s[pos].isspace():
            pos += 1
            continue
        m = TOK_RE.match(s, pos)
        if not m:
            raise ValueError(f"unexpected token in expr at {pos}: {s[pos:]!r}")
        kind = m.lastgroup
        out.append((kind, m.group(kind)))
        pos = m.end()
    return out


class PredParser:
    def __init__(self, toks: List[Tuple[str, str]], char_sets: Dict[str, List[Tuple[int, int]]]):
        self.toks = toks
        self.i = 0
        self.char_sets = char_sets

    def peek(self) -> Optional[Tuple[str, str]]:
        return self.toks[self.i] if self.i < len(self.toks) else None

    def eat(self, val: Optional[str] = None) -> Tuple[str, str]:
        t = self.toks[self.i]
        if val is not None and t[1] != val:
            raise ValueError(f"expected {val!r}, got {t!r}")
        self.i += 1
        return t

    def parse_or(self):
        eof, rs = self.parse_and()
        while self.peek() == ("op", "||"):
            self.eat("||")
            eof2, rs2 = self.parse_and()
            eof = eof or eof2
            rs = union_ranges(rs, rs2)
        return eof, rs

    def parse_and(self):
        eof, rs = self.parse_unary()
        while self.peek() == ("op", "&&"):
            self.eat("&&")
            eof2, rs2 = self.parse_unary()
            eof = eof and eof2
            rs = intersect_ranges(rs, rs2)
        return eof, rs

    def parse_unary(self):
        if self.peek() == ("op", "!"):
            self.eat("!")
            eof, rs = self.parse_unary()
            return (not eof), complement_ranges(rs)
        if self.peek() == ("op", "("):
            self.eat("(")
            res = self.parse_or()
            self.eat(")")
            return res
        return self.parse_atom()

    def parse_val(self) -> Tuple[str, int]:
        t = self.eat()
        if t[0] == "id" and t[1] == "lookahead":
            return ("la", 0)
        if t[0] == "chr":
            return ("const", decode_c_char(t[1]))
        if t[0] in ("hex", "num"):
            return ("const", parse_c_int(t[1]))
        raise ValueError(f"unexpected val token: {t!r}")

    def parse_atom(self):
        t = self.peek()
        if t == ("id", "eof"):
            self.eat()
            return True, []
        if t == ("id", "set_contains"):
            self.eat()
            self.eat("(")
            name = self.eat()[1]
            self.eat(",")
            _len = self.eat()
            self.eat(",")
            self.eat("lookahead")
            self.eat(")")
            rs = self.char_sets[name]
            eof_hit = any(lo <= 0 <= hi for lo, hi in rs)
            return eof_hit, list(rs)
        lhs = self.parse_val()
        if self.peek() and self.peek()[0] == "op" and self.peek()[1] in ("==", "!=", "<", "<=", ">", ">="):
            op = self.eat()[1]
            rhs = self.parse_val()
            if lhs[0] == "la" and rhs[0] == "const":
                v = rhs[1]
            elif lhs[0] == "const" and rhs[0] == "la":
                v = lhs[1]
                flip = {"==": "==", "!=": "!=", "<": ">", "<=": ">=", ">": "<", ">=": "<="}
                op = flip[op]
            else:
                raise ValueError(f"unsupported comparison: {lhs} {op} {rhs}")
            if op == "==":
                return (0 == v), norm_ranges([(v, v)])
            if op == "!=":
                return (0 != v), norm_ranges([(0, v - 1), (v + 1, UNICODE_MAX)])
            if op == "<":
                return (0 < v), norm_ranges([(0, v - 1)])
            if op == "<=":
                return (0 <= v), norm_ranges([(0, v)])
            if op == ">":
                return (0 > v), norm_ranges([(v + 1, UNICODE_MAX)])
            if op == ">=":
                return (0 >= v), norm_ranges([(v, UNICODE_MAX)])
        elif lhs[0] == "la":
            return False, [(1, UNICODE_MAX)]
        raise ValueError(f"unsupported atom: {lhs} next={self.peek()}")


def parse_defines(src: str) -> Dict[str, int]:
    defs: Dict[str, int] = {}
    for m in re.finditer(r"^\s*#define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(0[xX][0-9a-fA-F]+|\d+)", src, re.M):
        defs[m.group(1)] = int(m.group(2), 0)
    return defs


def parse_enum(src: str, name: str) -> Dict[str, int]:
    body = extract_brace_block(src, rf"\benum\s+{name}\b\s*\{{")
    out: Dict[str, int] = {}
    if not body:
        return out
    cur = 0
    for part in body.split(","):
        part = part.strip()
        if not part:
            continue
        if "=" in part:
            k, v = part.split("=", 1)
            cur = parse_c_int(v)
            out[k.strip()] = cur
        else:
            out[part] = cur
        cur += 1
    return out


def parse_char_sets(src: str) -> Dict[str, List[Tuple[int, int]]]:
    sets: Dict[str, List[Tuple[int, int]]] = {}
    for m in re.finditer(r"static\s+(?:const\s+)?TSCharacterRange\s+([A-Za-z_][A-Za-z0-9_]*)\s*\[\s*\]\s*=\s*\{", src):
        name = m.group(1)
        brace = src.find("{", m.end() - 1)
        end = find_balanced(src, brace, "{", "}")
        body = src[brace + 1:end]
        rs = []
        for pm in re.finditer(r"\{\s*([^,]+?)\s*,\s*([^}]+?)\s*\}", body):
            lo = parse_c_int(pm.group(1))
            hi = parse_c_int(pm.group(2))
            rs.append((lo, hi))
        sets[name] = norm_ranges(rs)
    return sets


def compress_ascii_runs(ascii_tbl: List[int]) -> List[Tuple[int, int, int]]:
    runs: List[Tuple[int, int, int]] = []
    i = 0
    while i < 128:
        act = ascii_tbl[i]
        if act == NO_TRANS:
            i += 1
            continue
        j = i + 1
        while j < 128 and ascii_tbl[j] == act:
            j += 1
        runs.append((i, j - 1, act))
        i = j
    return runs


def parse_lex_fn(src: str, fn_name: str, sym_ids: Dict[str, int], char_sets: Dict[str, List[Tuple[int, int]]]):
    body = extract_brace_block(src, rf"\bstatic\s+bool\s+{fn_name}\s*\([^)]*\)\s*\{{")
    if body is None:
        return None
    case_matches = list(re.finditer(r"\bcase\s+(\d+)\s*:", body))
    max_state = max(int(m.group(1)) for m in case_matches) if case_matches else -1
    states = []
    for _ in range(max_state + 1):
        states.append({
            "accept": NO_ACCEPT,
            "eof": NO_TRANS,
            "ascii_runs": [],
            "non_ascii_default": NO_TRANS,
            "ranges": [],
        })
    for idx, m in enumerate(case_matches):
        st = int(m.group(1))
        start = m.end()
        end = case_matches[idx + 1].start() if idx + 1 < len(case_matches) else len(body)
        def_m = re.search(r"\bdefault\s*:", body[start:end])
        if def_m:
            end = start + def_m.start()
        chunk = body[start:end]
        accept = NO_ACCEPT
        am = re.search(r"\bACCEPT_TOKEN\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", chunk)
        if am:
            accept = sym_ids[am.group(1)]

        rules: List[Tuple[bool, List[Tuple[int, int]], int]] = []
        pos = 0
        while pos < len(chunk):
            m_am = re.search(r"\b(ADVANCE_MAP|if|ADVANCE|SKIP|END_STATE|ACCEPT_TOKEN)\b", chunk[pos:])
            if not m_am:
                break
            kw = m_am.group(1)
            kw_pos = pos + m_am.start()
            if kw == "END_STATE":
                break
            elif kw == "ACCEPT_TOKEN":
                semi = chunk.find(";", kw_pos)
                pos = len(chunk) if semi == -1 else semi + 1
            elif kw == "ADVANCE_MAP":
                lp = chunk.find("(", kw_pos)
                rp = find_balanced(chunk, lp, "(", ")")
                inner = chunk[lp + 1:rp]
                toks = tokenize_expr(inner)
                j = 0
                while j < len(toks):
                    if toks[j] == ("op", ","):
                        j += 1
                        continue
                    ch_t = toks[j]
                    cp = decode_c_char(ch_t[1]) if ch_t[0] == "chr" else parse_c_int(ch_t[1])
                    j += 1
                    assert toks[j] == ("op", ",")
                    j += 1
                    st_t = parse_c_int(toks[j][1])
                    j += 1
                    rules.append((cp == 0, [(cp, cp)], st_t))
                semi = chunk.find(";", rp)
                pos = rp + 1 if semi == -1 else semi + 1
            elif kw == "if":
                lp = chunk.find("(", kw_pos)
                rp = find_balanced(chunk, lp, "(", ")")
                cond_str = chunk[lp + 1:rp]
                rest = chunk[rp + 1:]
                m_act = re.match(r"\s*(ADVANCE|SKIP)\s*\(\s*(\d+)\s*\)\s*;", rest)
                if not m_act:
                    m_act = re.match(r"\s*\{\s*(ADVANCE|SKIP)\s*\(\s*(\d+)\s*\)\s*;?\s*\}", rest)
                if not m_act:
                    raise ValueError(f"{fn_name} state {st}: unsupported if body after ({cond_str}): {rest[:80]!r}")
                act_kind = m_act.group(1)
                target = int(m_act.group(2))
                if target >= 0x7FFE:
                    raise ValueError(f"lex state {target} exceeds 15-bit range")
                code = target | (SKIP_FLAG if act_kind == "SKIP" else 0)
                toks = tokenize_expr(cond_str)
                pp = PredParser(toks, char_sets)
                eof_hit, rs = pp.parse_or()
                assert pp.i == len(toks), f"{fn_name} state {st}: leftover tokens in {cond_str!r}: {toks[pp.i:]}"
                rules.append((eof_hit, rs, code))
                pos = rp + 1 + m_act.end()
            elif kw in ("ADVANCE", "SKIP"):
                m_act = re.match(r"\s*(ADVANCE|SKIP)\s*\(\s*(\d+)\s*\)\s*;", chunk[kw_pos:])
                assert m_act
                target = int(m_act.group(2))
                code = target | (SKIP_FLAG if kw == "SKIP" else 0)
                rules.append((True, [(0, UNICODE_MAX)], code))
                pos = kw_pos + m_act.end()

        eof_act = NO_TRANS
        for eof_hit, _, code in rules:
            if eof_hit:
                eof_act = code
                break

        ascii_tbl = [NO_TRANS] * 128
        for b in range(128):
            for _, rs, code in rules:
                if any(lo <= b <= hi for lo, hi in rs):
                    ascii_tbl[b] = code
                    break

        remaining = [(128, UNICODE_MAX)]
        assigned: List[Tuple[int, int, int]] = []
        for _, rs, code in rules:
            if not remaining:
                break
            hit = intersect_ranges(remaining, rs)
            if hit:
                for lo, hi in hit:
                    assigned.append((lo, hi, code))
                remaining = intersect_ranges(remaining, complement_ranges(hit))
        assigned.sort()
        merged: List[Tuple[int, int, int]] = []
        for lo, hi, code in assigned:
            if merged and merged[-1][1] + 1 == lo and merged[-1][2] == code:
                merged[-1] = (merged[-1][0], hi, code)
            else:
                merged.append((lo, hi, code))

        if not merged:
            non_ascii_default = NO_TRANS
            ranges_out = []
        elif len(merged) == 1 and merged[0][0] == 128 and merged[0][1] == UNICODE_MAX:
            non_ascii_default = merged[0][2]
            ranges_out = []
        else:
            non_ascii_default = USE_RANGES
            ranges_out = merged

        states[st] = {
            "accept": accept,
            "eof": eof_act,
            "ascii_runs": compress_ascii_runs(ascii_tbl),
            "non_ascii_default": non_ascii_default,
            "ranges": ranges_out,
        }
    return states


def pack_dfa(states):
    if not states:
        return [], [], []
    headers: List[Tuple[int, int, int, int, int, int, int]] = []
    ascii_runs: List[Tuple[int, int, int]] = []
    ranges: List[Tuple[int, int, int]] = []
    range_cache: Dict[Tuple[Tuple[int, int, int], ...], Tuple[int, int]] = {}
    run_cache: Dict[Tuple[Tuple[int, int, int], ...], Tuple[int, int]] = {}
    for st in states:
        rt = tuple(st["ranges"])
        if rt in range_cache:
            rstart, rlen = range_cache[rt]
        else:
            rstart = len(ranges)
            rlen = len(rt)
            ranges.extend(rt)
            range_cache[rt] = (rstart, rlen)
        at = tuple(st["ascii_runs"])
        if at in run_cache:
            astart, alen = run_cache[at]
        else:
            astart = len(ascii_runs)
            alen = len(at)
            ascii_runs.extend(at)
            run_cache[at] = (astart, alen)
        headers.append((st["accept"], st["eof"], st["non_ascii_default"], rstart, rlen, astart, alen))
    return headers, ascii_runs, ranges


def write_dfa(buf: bytearray, headers, ascii_runs, ranges) -> None:
    for acc, eof_a, na_def, rstart, rlen, astart, alen in headers:
        buf.extend(struct.pack("<HHHHIIII", acc, eof_a, na_def, 0, rstart, rlen, astart, alen))
    for lo, hi, act in ascii_runs:
        buf.extend(struct.pack("<BBH", lo, hi, act))
    for lo, hi, act in ranges:
        buf.extend(struct.pack("<IIHH", lo, hi, act, 0))


def extract(parser_c_path: str, out_path: str) -> None:
    with open(parser_c_path, "r", encoding="utf-8") as f:
        src = f.read()

    defs = parse_defines(src)
    abi_version = defs["LANGUAGE_VERSION"]
    state_count = defs["STATE_COUNT"]
    large_state_count = defs["LARGE_STATE_COUNT"]
    symbol_count = defs["SYMBOL_COUNT"]
    alias_count = defs.get("ALIAS_COUNT", 0)
    token_count = defs["TOKEN_COUNT"]
    external_token_count = defs.get("EXTERNAL_TOKEN_COUNT", 0)
    field_count = defs.get("FIELD_COUNT", 0)
    max_alias_seq_len = defs.get("MAX_ALIAS_SEQUENCE_LENGTH", 0)
    production_id_count = defs.get("PRODUCTION_ID_COUNT", 1)
    max_reserved_word_set_size = defs.get("MAX_RESERVED_WORD_SET_SIZE", 0)

    sym_ids = {"ts_builtin_sym_end": 0}
    sym_ids.update(parse_enum(src, "ts_symbol_identifiers"))
    sym_ids.update(parse_enum(src, "ts_alias_identifiers"))
    field_ids = parse_enum(src, "ts_field_identifiers")
    field_ids["0"] = 0
    ext_sym_ids = parse_enum(src, "ts_external_scanner_symbol_identifiers")

    def resolve_sym(name: str) -> int:
        name = name.strip()
        if name in sym_ids:
            return sym_ids[name]
        if name in field_ids:
            return field_ids[name]
        if name in ext_sym_ids:
            return ext_sym_ids[name]
        return parse_c_int(name)

    # Grammar name from TSLanguage struct (fallback to tree_sitter_<name>)
    lang_block = extract_brace_block(src, r"static\s+const\s+TSLanguage\s+language\s*=\s*\{")
    lang_name = b""
    keyword_capture_token = 0
    has_keyword_lex_fn = False
    if lang_block:
        nm = re.search(r'\.name\s*=\s*"([^"]*)"', lang_block)
        if nm:
            lang_name = nm.group(1).encode("utf-8")
        kcm = re.search(r"\.keyword_capture_token\s*=\s*([A-Za-z_][A-Za-z0-9_]*|\d+)", lang_block)
        if kcm:
            keyword_capture_token = resolve_sym(kcm.group(1))
        klm = re.search(r"\.keyword_lex_fn\s*=\s*ts_lex_keywords\b", lang_block)
        if klm:
            has_keyword_lex_fn = True
    if not lang_name:
        fm = re.search(r"const\s+TSLanguage\s*\*\s*tree_sitter_([A-Za-z0-9_]+)\s*\(", src)
        lang_name = fm.group(1).encode("utf-8") if fm else os.path.splitext(os.path.basename(out_path))[0].encode("utf-8")

    # Symbol names
    total_syms = symbol_count + alias_count
    sym_names: List[bytes] = [b""] * total_syms
    sn_body = extract_brace_block(src, r"ts_symbol_names\s*\[\s*\]\s*=\s*\{")
    assert sn_body is not None
    for m in re.finditer(r'\[\s*([^\]]+)\s*\]\s*=\s*("(?:\\.|[^"\\])*")', sn_body):
        sid = resolve_sym(m.group(1))
        if sid < total_syms:
            sym_names[sid] = decode_c_string(m.group(2))

    # Symbol metadata
    sym_meta: List[int] = [0] * total_syms
    sm_body = extract_brace_block(src, r"ts_symbol_metadata\s*\[\s*\]\s*=\s*\{")
    assert sm_body is not None
    pos = 0
    while True:
        m = re.search(r"\[\s*([^\]]+)\s*\]\s*=\s*\{", sm_body[pos:])
        if not m:
            break
        sid = resolve_sym(m.group(1))
        brace = pos + m.end() - 1
        end = find_balanced(sm_body, brace, "{", "}")
        entry = sm_body[brace + 1:end]
        vis = bool(re.search(r"\.visible\s*=\s*true", entry))
        named = bool(re.search(r"\.named\s*=\s*true", entry))
        sup = bool(re.search(r"\.supertype\s*=\s*true", entry))
        if sid < total_syms:
            sym_meta[sid] = (1 if vis else 0) | (2 if named else 0) | (4 if sup else 0)
        pos = end + 1

    # Field names
    field_names: List[bytes] = [b""] * (field_count + 1)
    fn_body = extract_brace_block(src, r"ts_field_names\s*\[\s*\]\s*=\s*\{")
    if fn_body:
        for m in re.finditer(r'\[\s*([^\]]+)\s*\]\s*=\s*("(?:\\.|[^"\\])*"|NULL)', fn_body):
            fid = resolve_sym(m.group(1))
            val = m.group(2)
            field_names[fid] = b"" if val == "NULL" else decode_c_string(val)

    # Field map slices
    fms: List[Tuple[int, int]] = [(0, 0)] * production_id_count
    fms_body = extract_brace_block(src, r"ts_field_map_slices\s*\[[^\]]*\]\s*=\s*\{")
    if fms_body:
        pos = 0
        while True:
            m = re.search(r"\[\s*([^\]]+)\s*\]\s*=\s*\{", fms_body[pos:])
            if not m:
                break
            pid = parse_c_int(m.group(1))
            brace = pos + m.end() - 1
            end = find_balanced(fms_body, brace, "{", "}")
            entry = fms_body[brace + 1:end]
            im = re.search(r"\.index\s*=\s*(\d+)", entry)
            lm = re.search(r"\.length\s*=\s*(\d+)", entry)
            fms[pid] = (int(im.group(1)) if im else 0, int(lm.group(1)) if lm else 0)
            pos = end + 1

    # Field map entries
    fme: List[Tuple[int, int, int]] = []
    fme_body = extract_brace_block(src, r"ts_field_map_entries\s*\[\s*\]\s*=\s*\{")
    if fme_body:
        cur_idx = 0
        fme_map: Dict[int, Tuple[int, int, int]] = {}
        pos = 0
        while pos < len(fme_body):
            m = re.search(r"\[\s*(\d+)\s*\]\s*=|\{([^}]+)\}", fme_body[pos:])
            if not m:
                break
            if m.group(1) is not None:
                cur_idx = int(m.group(1))
            else:
                parts = [p.strip() for p in m.group(2).split(",") if p.strip()]
                if parts:
                    fid = field_ids[parts[0]]
                    cidx = parse_c_int(parts[1])
                    inh = 1 if (len(parts) > 2 and "true" in parts[2]) else 0
                    fme_map[cur_idx] = (fid, cidx, inh)
                    cur_idx += 1
            pos += m.end()
        if fme_map:
            n_fme = max(fme_map.keys()) + 1
            fme = [fme_map.get(k, (0, 0, 0)) for k in range(n_fme)]

    # Alias sequences
    alias_seqs = [0] * (production_id_count * max_alias_seq_len)
    if max_alias_seq_len > 0:
        as_body = extract_brace_block(src, r"ts_alias_sequences\s*\[[^\]]*\]\s*\[[^\]]*\]\s*=\s*\{")
        if as_body:
            pos = 0
            while True:
                m = re.search(r"\[\s*(\d+)\s*\]\s*=\s*\{", as_body[pos:])
                if not m:
                    break
                pid = int(m.group(1))
                brace = pos + m.end() - 1
                end = find_balanced(as_body, brace, "{", "}")
                entry = as_body[brace + 1:end]
                for em in re.finditer(r"\[\s*(\d+)\s*\]\s*=\s*([A-Za-z_][A-Za-z0-9_]*|\d+)", entry):
                    cidx = int(em.group(1))
                    alias_seqs[pid * max_alias_seq_len + cidx] = resolve_sym(em.group(2))
                pos = end + 1

    # Lex modes (lex_state, external_lex_state, reserved_word_set_id)
    lex_modes: List[Tuple[int, int, int]] = [(0, 0, 0)] * state_count
    lm_body = extract_brace_block(src, r"ts_lex_modes\s*\[[^\]]*\]\s*=\s*\{")
    assert lm_body is not None
    pos = 0
    while True:
        m = re.search(r"\[\s*(?:STATE\s*\(\s*)?(\d+)\s*\)?\s*\]\s*=\s*(?:(?P<br>\{)|(?P<end>END_STATE\(\)))", lm_body[pos:])
        if not m:
            break
        st = int(m.group(1))
        if m.group("end"):
            lex_modes[st] = (0xFFFF, 0, 0)
            pos += m.end()
        else:
            brace = pos + m.end() - 1
            end = find_balanced(lm_body, brace, "{", "}")
            entry = lm_body[brace + 1:end]
            ls_m = re.search(r"\.lex_state\s*=\s*(-\d+|\d+|\(uint16_t\)\(-1\))", entry)
            ext_m = re.search(r"\.external_lex_state\s*=\s*(\d+)", entry)
            rws_m = re.search(r"\.reserved_word_set_id\s*=\s*(\d+)", entry)
            if ls_m:
                v = ls_m.group(1)
                ls = 0xFFFF if "-1" in v else int(v)
            else:
                ls = 0
            ext = int(ext_m.group(1)) if ext_m else 0
            rws = int(rws_m.group(1)) if rws_m else 0
            lex_modes[st] = (ls, ext, rws)
            pos = end + 1

    # Parse actions
    pa_body = extract_brace_block(src, r"ts_parse_actions\s*\[\s*\]\s*=\s*\{")
    assert pa_body is not None
    raw_idx_to_entry: Dict[int, int] = {}
    action_entries: List[Tuple[int, int, int]] = []
    action_items: List[Tuple[int, int, int, int, int]] = []
    entry_matches = list(re.finditer(
        r"\[\s*(\d+)\s*\]\s*=\s*\{\s*\.entry\s*=\s*\{\s*\.count\s*=\s*(\d+)\s*,\s*\.reusable\s*=\s*(true|false)\s*\}\s*\}",
        pa_body,
    ))
    for i, m in enumerate(entry_matches):
        raw_idx = int(m.group(1))
        cnt = int(m.group(2))
        reus = 1 if m.group(3) == "true" else 0
        end = entry_matches[i + 1].start() if i + 1 < len(entry_matches) else len(pa_body)
        seg = pa_body[m.end():end]
        start_item = len(action_items)
        for am in re.finditer(r"\b(SHIFT_REPEAT|SHIFT_EXTRA|SHIFT|REDUCE|ACCEPT_INPUT|RECOVER)\s*\(([^)]*)\)", seg):
            kind_s = am.group(1)
            args = [a.strip() for a in am.group(2).split(",") if a.strip()]
            if kind_s == "SHIFT":
                action_items.append((0, 0, parse_c_int(args[0]), 0, 0))
            elif kind_s == "SHIFT_EXTRA":
                action_items.append((0, 1, 0, 0, 0))
            elif kind_s == "SHIFT_REPEAT":
                action_items.append((0, 2, parse_c_int(args[0]), 0, 0))
            elif kind_s == "REDUCE":
                sym = resolve_sym(args[0])
                cc = parse_c_int(args[1])
                prec = parse_c_int(args[2])
                pid = parse_c_int(args[3])
                action_items.append((1, cc, sym, pid, prec))
            elif kind_s == "ACCEPT_INPUT":
                action_items.append((2, 0, 0, 0, 0))
            elif kind_s == "RECOVER":
                action_items.append((3, 0, 0, 0, 0))
        assert len(action_items) - start_item == cnt, f"action count mismatch at raw {raw_idx}: got {len(action_items)-start_item}, expected {cnt}"
        eid = len(action_entries)
        raw_idx_to_entry[raw_idx] = eid
        action_entries.append((start_item, cnt, reus))
    assert raw_idx_to_entry.get(0) == 0

    # Large parse table
    large_table = [0] * (large_state_count * symbol_count)
    pt_body = extract_brace_block(src, r"ts_parse_table\s*\[[^\]]*\]\s*\[[^\]]*\]\s*=\s*\{")
    assert pt_body is not None
    pos = 0
    while True:
        m = re.search(r"\[\s*(?:STATE\s*\(\s*)?(\d+)\s*\)?\s*\]\s*=\s*\{", pt_body[pos:])
        if not m:
            break
        st = int(m.group(1))
        brace = pos + m.end() - 1
        end = find_balanced(pt_body, brace, "{", "}")
        row = pt_body[brace + 1:end]
        for em in re.finditer(r"\[\s*([^\]]+)\s*\]\s*=\s*(ACTIONS|STATE)\s*\(\s*(\d+)\s*\)", row):
            sym = resolve_sym(em.group(1))
            val = int(em.group(3))
            if em.group(2) == "ACTIONS":
                val = raw_idx_to_entry[val]
            large_table[st * symbol_count + sym] = val
        pos = end + 1

    # Small parse table
    small_count = state_count - large_state_count
    small_map = [0] * small_count
    small_table: List[int] = []
    if small_count > 0:
        spt_body = extract_brace_block(src, r"ts_small_parse_table\s*\[\s*\]\s*=\s*\{")
        assert spt_body is not None
        spt_dict: Dict[int, int] = {}
        cur = 0
        for m in re.finditer(r"\[\s*(\d+)\s*\]\s*=|(ACTIONS|STATE)\s*\(\s*(\d+)\s*\)|(\d+)|([A-Za-z_][A-Za-z0-9_]*)", spt_body):
            if m.group(1) is not None:
                cur = int(m.group(1))
            elif m.group(2) is not None:
                v = int(m.group(3))
                if m.group(2) == "ACTIONS":
                    v = raw_idx_to_entry[v]
                spt_dict[cur] = v
                cur += 1
            elif m.group(4) is not None:
                spt_dict[cur] = int(m.group(4))
                cur += 1
            elif m.group(5) is not None:
                spt_dict[cur] = resolve_sym(m.group(5))
                cur += 1
        spt_len = max(spt_dict.keys()) + 1 if spt_dict else 0
        small_table = [spt_dict.get(k, 0) for k in range(spt_len)]

        smm_body = extract_brace_block(src, r"ts_small_parse_table_map\s*\[\s*\]\s*=\s*\{")
        assert smm_body is not None
        for m in re.finditer(r"\[\s*SMALL_STATE\s*\(\s*(\d+)\s*\)\s*\]\s*=\s*(\d+)", smm_body):
            st = int(m.group(1))
            small_map[st - large_state_count] = int(m.group(2))

    # Lexer DFAs (main + optional keyword)
    char_sets = parse_char_sets(src)
    lex_states = parse_lex_fn(src, "ts_lex", sym_ids, char_sets)
    assert lex_states is not None
    lex_headers, lex_runs, lex_ranges = pack_dfa(lex_states)

    kw_states = parse_lex_fn(src, "ts_lex_keywords", sym_ids, char_sets) if has_keyword_lex_fn else None
    kw_headers, kw_runs, kw_ranges = pack_dfa(kw_states) if kw_states else ([], [], [])

    # External scanner metadata
    ext_symbol_map: List[int] = []
    ext_states_flat: List[int] = []
    ext_lex_state_count = 0
    if external_token_count > 0:
        ext_symbol_map = [0] * external_token_count
        esm_body = extract_brace_block(src, r"ts_external_scanner_symbol_map\s*\[[^\]]*\]\s*=\s*\{")
        assert esm_body is not None
        for m in re.finditer(r"\[\s*([^\]]+)\s*\]\s*=\s*([A-Za-z_][A-Za-z0-9_]*|\d+)", esm_body):
            eid = resolve_sym(m.group(1))
            ext_symbol_map[eid] = resolve_sym(m.group(2))

        ess_m = re.search(r"ts_external_scanner_states\s*\[\s*(\d+)\s*\]\s*\[[^\]]*\]\s*=\s*\{", src)
        assert ess_m is not None
        ext_lex_state_count = int(ess_m.group(1))
        brace = src.find("{", ess_m.end() - 1)
        end = find_balanced(src, brace, "{", "}")
        ess_body = src[brace + 1:end]
        ext_states_flat = [0] * (ext_lex_state_count * external_token_count)
        pos = 0
        while True:
            m = re.search(r"\[\s*(\d+)\s*\]\s*=\s*\{", ess_body[pos:])
            if not m:
                break
            row_id = int(m.group(1))
            rb = pos + m.end() - 1
            re_end = find_balanced(ess_body, rb, "{", "}")
            row_body = ess_body[rb + 1:re_end]
            for em in re.finditer(r"\[\s*([^\]]+)\s*\]\s*=\s*(true|false)", row_body):
                eid = resolve_sym(em.group(1))
                ext_states_flat[row_id * external_token_count + eid] = 1 if em.group(2) == "true" else 0
            pos = re_end + 1

    # Reserved word sets (ABI 15)
    reserved_word_set_count = 0
    reserved_words_flat: List[int] = []
    if max_reserved_word_set_size > 0:
        rw_m = re.search(r"ts_reserved_words\s*\[\s*(\d+)\s*\]\s*\[[^\]]*\]\s*=\s*\{", src)
        if rw_m:
            reserved_word_set_count = int(rw_m.group(1))
            brace = src.find("{", rw_m.end() - 1)
            end = find_balanced(src, brace, "{", "}")
            rw_body = src[brace + 1:end]
            reserved_words_flat = [0] * (reserved_word_set_count * max_reserved_word_set_size)
            pos = 0
            while True:
                m = re.search(r"\[\s*(\d+)\s*\]\s*=\s*\{", rw_body[pos:])
                if not m:
                    break
                set_id = int(m.group(1))
                rb = pos + m.end() - 1
                re_end = find_balanced(rw_body, rb, "{", "}")
                row_body = rw_body[rb + 1:re_end]
                k = 0
                for item in row_body.split(","):
                    item = item.strip()
                    if not item:
                        continue
                    reserved_words_flat[set_id * max_reserved_word_set_size + k] = resolve_sym(item)
                    k += 1
                pos = re_end + 1

    # Primary state IDs
    flags = 0
    primary_state_ids: List[int] = []
    psi_body = extract_brace_block(src, r"ts_primary_state_ids\s*\[[^\]]*\]\s*=\s*\{")
    if psi_body:
        flags |= FLAG_HAS_PRIMARY_STATES
        primary_state_ids = list(range(state_count))
        for m in re.finditer(r"\[\s*(?:STATE\s*\(\s*)?(\d+)\s*\)?\s*\]\s*=\s*(?:STATE\s*\(\s*)?(\d+)\s*\)?", psi_body):
            primary_state_ids[int(m.group(1))] = int(m.group(2))

    # Zero-RLE compress large_table (0 followed by u16 count 1..65535)
    large_rle: List[int] = []
    ri = 0
    while ri < len(large_table):
        v = large_table[ri]
        if v == 0:
            rj = ri + 1
            while rj < len(large_table) and large_table[rj] == 0 and (rj - ri) < 65535:
                rj += 1
            large_rle.append(0)
            large_rle.append(rj - ri)
            ri = rj
        else:
            large_rle.append(v)
            ri += 1

    # Pack binary .bstb v2
    buf = bytearray()
    buf.extend(b"BSTB")
    buf.extend(struct.pack(
        "<27I",
        BSTB_VERSION,
        abi_version,
        symbol_count,
        alias_count,
        token_count,
        external_token_count,
        ext_lex_state_count,
        state_count,
        large_state_count,
        field_count,
        production_id_count,
        max_alias_seq_len,
        len(lex_headers),
        len(lex_runs),
        len(lex_ranges),
        len(kw_headers),
        len(kw_runs),
        len(kw_ranges),
        keyword_capture_token,
        reserved_word_set_count,
        max_reserved_word_set_size,
        len(action_entries),
        len(action_items),
        len(fme),
        len(small_table),
        len(large_rle),
        flags,
    ))
    assert len(buf) == 112

    # Grammar name
    buf.extend(struct.pack("<H", len(lang_name)))
    buf.extend(lang_name)
    # Large parse table (zero-RLE)
    if large_rle:
        buf.extend(struct.pack(f"<{len(large_rle)}H", *large_rle))
    # Small parse table map & data
    if small_count > 0:
        buf.extend(struct.pack(f"<{small_count}I", *small_map))
    if small_table:
        buf.extend(struct.pack(f"<{len(small_table)}H", *small_table))
    # Symbol metadata
    buf.extend(bytes(sym_meta))
    # Symbol names
    for nm in sym_names:
        buf.extend(struct.pack("<H", len(nm)))
        buf.extend(nm)
    # Field names
    for nm in field_names:
        buf.extend(struct.pack("<H", len(nm)))
        buf.extend(nm)
    # Field map slices
    for idx, length in fms:
        buf.extend(struct.pack("<HH", idx, length))
    # Field map entries
    for fid, cidx, inh in fme:
        buf.extend(struct.pack("<HBB", fid, cidx, inh))
    # Alias sequences
    if alias_seqs:
        buf.extend(struct.pack(f"<{len(alias_seqs)}H", *alias_seqs))
    # Lex modes (6 bytes each)
    for ls, ext, rws in lex_modes:
        buf.extend(struct.pack("<HHH", ls, ext, rws))
    # Action entries
    for start_item, cnt, reus in action_entries:
        buf.extend(struct.pack("<IBBH", start_item, cnt, reus, 0))
    # Action items
    for kind, aflags, a, b, c in action_items:
        buf.extend(struct.pack("<BBHHh", kind, aflags, a, b, c))
    # Main lexer DFA
    write_dfa(buf, lex_headers, lex_runs, lex_ranges)
    # Keyword lexer DFA
    write_dfa(buf, kw_headers, kw_runs, kw_ranges)
    # External scanner metadata
    if external_token_count > 0:
        buf.extend(struct.pack(f"<{external_token_count}H", *ext_symbol_map))
        buf.extend(bytes(ext_states_flat))
    # Reserved words
    if reserved_words_flat:
        buf.extend(struct.pack(f"<{len(reserved_words_flat)}H", *reserved_words_flat))
    # Primary state IDs
    if primary_state_ids:
        buf.extend(struct.pack(f"<{len(primary_state_ids)}H", *primary_state_ids))

    with open(out_path, "wb") as f:
        f.write(buf)
    print(
        f"wrote {out_path}: {len(buf)} bytes "
        f"(v{BSTB_VERSION} name={lang_name.decode()} abi={abi_version} states={state_count} "
        f"large={large_state_count} syms={symbol_count} tokens={token_count} "
        f"lex={len(lex_headers)}/{len(lex_runs)}r/{len(lex_ranges)}u "
        f"kw={len(kw_headers)}/{len(kw_runs)}r/{len(kw_ranges)}u(cap={keyword_capture_token}) "
        f"ext={external_token_count}x{ext_lex_state_count} "
        f"rws={reserved_word_set_count}x{max_reserved_word_set_size} "
        f"acts={len(action_entries)}/{len(action_items)})"
    )


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <parser.c> <out.bstb>", file=sys.stderr)
        sys.exit(2)
    extract(sys.argv[1], sys.argv[2])