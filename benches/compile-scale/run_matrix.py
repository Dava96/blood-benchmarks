#!/usr/bin/env python3
"""
Multi-scale compile-time, incremental edit, test, and lint runner (compile-scale).

Runs on Linux x86-64 with:
  - CLOCK_MONOTONIC timing (ns precision)
  - Per-invocation peak RSS via os.wait4 (KiB)
  - /proc/stat CPU steal jiffies delta per run & total
  - Load-average gate (load_1m <= 0.42) before every timed block
  - Strict cache isolation & unique constant edits per trial
  - Deterministic checksum parity checks across all arms
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from gen_matrix import BASE_BODY_SALT, BASE_SIG_SALT, MASK30, SCALES, generate_scale, pkg_name

BLOOD_BIN = os.environ.get("BLOOD_BIN", shutil.which("blood") or "blood")
BLOOD_STD = os.environ.get("BLOOD_STD_STORE", "")
CARGO_HOME = os.environ.get("CARGO_HOME", os.path.expanduser("~/.cargo"))
RUSTUP_HOME = os.environ.get("RUSTUP_HOME", os.path.expanduser("~/.rustup"))
MAX_LOAD = 0.42
LOAD_WAIT_CAP_S = 600.0
STEP_TIMEOUT_S = 900.0


def log(msg: str) -> None:
    ts = time.strftime("%H:%M:%S", time.gmtime())
    print(f"[{ts}] {msg}", file=sys.stderr, flush=True)


def read_steal_jiffies() -> int:
    with open("/proc/stat", "r", encoding="utf-8") as fh:
        line = fh.readline()
    parts = line.split()
    # cpu user nice system idle iowait irq softirq steal guest guest_nice
    return int(parts[8])


def read_load_1m() -> float:
    return os.getloadavg()[0]


def wait_for_load(label: str, max_load: float = MAX_LOAD, cap_s: float = LOAD_WAIT_CAP_S) -> tuple[float, float, bool]:
    t0 = time.monotonic()
    last_log = 0.0
    while True:
        ld = read_load_1m()
        waited = time.monotonic() - t0
        if ld <= max_load:
            return ld, waited, False
        if waited >= cap_s:
            log(f"WARN: load gate {max_load} exceeded after {waited:.1f}s (load_1m={ld:.2f}) for {label}; proceeding")
            return ld, waited, True
        if waited - last_log >= 20.0:
            log(f"wait load_1m <= {max_load:.2f} (now {ld:.2f}, waited {waited:.0f}s) before {label}")
            last_log = waited
        time.sleep(2.0)


def safe_rmtree(path: Path) -> None:
    if not path.exists():
        return
    for _ in range(3):
        try:
            shutil.rmtree(path)
            return
        except OSError:
            time.sleep(0.1)
    shutil.rmtree(path, ignore_errors=True)


def write_advance_mtime(path: Path, text: str) -> None:
    old_ns = path.stat().st_mtime_ns if path.exists() else 0
    path.write_text(text, encoding="utf-8")
    for _ in range(20):
        st = path.stat()
        if st.st_mtime_ns > old_ns:
            return
        time.sleep(0.01)
        os.utime(path, None)


def base_env() -> dict[str, str]:
    drop_prefixes = ("BLOOD_", "B2_")
    drop_exact = {
        "RUSTFLAGS", "RUSTC_WRAPPER", "RUSTC_WORKSPACE_WRAPPER",
        "CARGO_ENCODED_RUSTFLAGS", "CARGO_TARGET_DIR", "CARGO_BUILD_JOBS",
        "CARGO_INCREMENTAL", "GOFLAGS", "GOENV", "GOWORK", "GOCACHE",
        "GOPATH", "GOMODCACHE", "LD_PRELOAD", "DYLD_INSERT_LIBRARIES",
        "CC", "CXX", "LDFLAGS", "CFLAGS", "CXXFLAGS",
    }
    env = {
        k: v for k, v in os.environ.items()
        if not k.startswith(drop_prefixes) and k not in drop_exact
    }
    env["NO_COLOR"] = "1"
    env["LC_ALL"] = "C"
    return env


def make_env(arm: str, cache_dir: Path, release: bool = False) -> dict[str, str]:
    cache_dir = cache_dir.resolve()
    env = base_env()
    home = cache_dir / "home"
    for sub in (home, home / ".cache", home / ".config", home / ".local" / "share", home / ".local" / "state"):
        sub.mkdir(parents=True, exist_ok=True)
    env["HOME"] = str(home)
    env["XDG_CACHE_HOME"] = str(home / ".cache")
    env["XDG_CONFIG_HOME"] = str(home / ".config")
    env["XDG_DATA_HOME"] = str(home / ".local" / "share")
    env["XDG_STATE_HOME"] = str(home / ".local" / "state")

    if arm == "blood":
        bcache = cache_dir / "bcache"
        bobjs = cache_dir / "bobjs"
        bcache.mkdir(parents=True, exist_ok=True)
        bobjs.mkdir(parents=True, exist_ok=True)
        env.update(
            BLOOD_CPU="x86-64-v3",
            BLOOD_JOBS="8",
            BLOOD_THREADS="8",
            BLOOD_DAEMON="0",
            BLOOD_STD_STORE=BLOOD_STD,
            BLOOD_CACHE_DIR=str(bcache),
            BLOOD_OBJ_CACHE=str(bobjs),
        )
    elif arm in ("cargo", "cargo_gnuld"):
        target = cache_dir / "target"
        target.mkdir(parents=True, exist_ok=True)
        env.update(
            CARGO_BUILD_JOBS="8",
            CARGO_NET_OFFLINE="true",
            CARGO_HOME=CARGO_HOME,
            RUSTUP_HOME=RUSTUP_HOME,
            CARGO_TARGET_DIR=str(target),
        )
        flags = []
        if release:
            flags.append("-C target-cpu=x86-64-v3")
        if arm == "cargo_gnuld":
            flags.append("-C linker-features=-lld")
        if flags:
            env["RUSTFLAGS"] = " ".join(flags)
    elif arm == "go":
        gc = cache_dir / "gocache"
        gp = cache_dir / "gopath"
        gm = cache_dir / "gomodcache"
        for d in (gc, gp, gm):
            d.mkdir(parents=True, exist_ok=True)
        env.update(
            GOMAXPROCS="8",
            GOAMD64="v3",
            GOCACHE=str(gc),
            GOPATH=str(gp),
            GOMODCACHE=str(gm),
        )
    return env


def run_once(cmd: list[str], cwd: Path, env: dict[str, str], timeout_s: float = STEP_TIMEOUT_S) -> dict:
    with tempfile.NamedTemporaryFile(mode="w+b", delete=False) as f_out, \
         tempfile.NamedTemporaryFile(mode="w+b", delete=False) as f_err:
        out_path, err_path = f_out.name, f_err.name
    timed_out = False
    steal0 = read_steal_jiffies()
    t0 = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
    try:
        with open(out_path, "wb") as fo, open(err_path, "wb") as fe:
            proc = subprocess.Popen(
                cmd, cwd=str(cwd), env=env,
                stdout=fo, stderr=fe, start_new_session=True,
            )
            def _kill() -> None:
                nonlocal timed_out
                timed_out = True
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except OSError:
                    pass
            timer = threading.Timer(timeout_s, _kill)
            timer.daemon = True
            timer.start()
            try:
                _, status, ru = os.wait4(proc.pid, 0)
            finally:
                timer.cancel()
        dt_ns = time.clock_gettime_ns(time.CLOCK_MONOTONIC) - t0
        steal1 = read_steal_jiffies()
        rc = os.waitstatus_to_exitcode(status)
        rss_kib = int(ru.ru_maxrss)
        with open(out_path, "rb") as fo:
            stdout_b = fo.read(65536)
        with open(err_path, "rb") as fe:
            stderr_b = fe.read(65536)
        return {
            "ms": round(dt_ns / 1e6, 3),
            "s": round(dt_ns / 1e9, 6),
            "rss_kib": rss_kib,
            "exit_code": rc,
            "timed_out": timed_out,
            "steal_delta": steal1 - steal0,
            "stdout_head": stdout_b.decode("utf-8", errors="replace")[:4000],
            "stderr_head": stderr_b.decode("utf-8", errors="replace")[:4000],
            "stdout_tail": stdout_b.decode("utf-8", errors="replace")[-1000:],
        }
    finally:
        for p in (out_path, err_path):
            try:
                os.unlink(p)
            except OSError:
                pass


def summarize_samples(samples: list[dict], extra: dict | None = None) -> dict:
    if any(s["timed_out"] for s in samples):
        res = {
            "status": "timeout_900s",
            "runs": len(samples),
            "samples_ms": [s["ms"] for s in samples],
            "exit_codes": [s["exit_code"] for s in samples],
            "steal_jiffies": sum(s["steal_delta"] for s in samples),
        }
        if extra:
            res.update(extra)
        return res
    ms_list = [s["ms"] for s in samples]
    rss_list = [s["rss_kib"] for s in samples]
    res = {
        "status": "ok",
        "runs": len(samples),
        "median_ms": round(statistics.median(ms_list), 3),
        "min_ms": round(min(ms_list), 3),
        "max_ms": round(max(ms_list), 3),
        "mean_ms": round(statistics.mean(ms_list), 3),
        "samples_ms": ms_list,
        "peak_rss_kib_median": int(statistics.median(rss_list)),
        "peak_rss_kib_max": max(rss_list),
        "exit_codes": [s["exit_code"] for s in samples],
        "steal_jiffies": sum(s["steal_delta"] for s in samples),
    }
    if extra:
        res.update(extra)
    return res


def edit_file_path(ws: Path, lang: str, pn: str) -> Path:
    if lang == "blood":
        return ws / pn / "src" / "f00.blood"
    elif lang == "rust":
        return ws / pn / "src" / "lib.rs"
    else:
        return ws / pn / "f00.go"


def apply_comment_edit(text: str, seq: int) -> str:
    new_line = f"// bench-comment-edit-{seq:06d} // EDIT_COMMENT_MARKER"
    out, n = re.subn(r"^.*EDIT_COMMENT_MARKER.*$", new_line, text, count=1, flags=re.MULTILINE)
    assert n == 1, "EDIT_COMMENT_MARKER not found"
    return out


def apply_body_edit(text: str, lang: str, salt: int) -> str:
    if lang == "blood":
        new_line = f"    let salt: u64 = {salt}u64 // EDIT_BODY_MARKER"
    elif lang == "rust":
        new_line = f"    let salt: u64 = {salt}u64; // EDIT_BODY_MARKER"
    else:
        new_line = f"\tsalt := uint64({salt}) // EDIT_BODY_MARKER"
    out, n = re.subn(r"^.*EDIT_BODY_MARKER.*$", new_line, text, count=1, flags=re.MULTILINE)
    assert n == 1, "EDIT_BODY_MARKER not found"
    return out


def apply_sig_edit_def(text: str, lang: str, salt: int) -> str:
    if lang == "blood":
        repl = (
            "// SIG_DEF_BEGIN\n"
            "pub fn sig_probe(x: u64) -> i64 {\n"
            f"    (x & {MASK30}u64).wrapping_add({salt}u64).to_i64()\n"
            "}\n"
            "// SIG_DEF_END"
        )
    elif lang == "rust":
        repl = (
            "// SIG_DEF_BEGIN\n"
            "pub fn sig_probe(x: u64) -> i64 {\n"
            f"    (x & {MASK30}u64).wrapping_add({salt}u64) as i64\n"
            "}\n"
            "// SIG_DEF_END"
        )
    else:
        repl = (
            "// SIG_DEF_BEGIN\n"
            "func SigProbe(x uint64) int64 {\n"
            f"\treturn int64((x & {MASK30}) + {salt})\n"
            "}\n"
            "// SIG_DEF_END"
        )
    out, n = re.subn(r"// SIG_DEF_BEGIN.*?// SIG_DEF_END", repl, text, count=1, flags=re.DOTALL)
    assert n == 1, "SIG_DEF block not found"
    return out


def apply_sig_edit_call(text: str, lang: str, mid_pn: str) -> str:
    if lang == "blood":
        repl = (
            "// SIG_CALL_BEGIN\n"
            f"    let sp: u64 = {mid_pn}.sig_probe(acc).to_u64()\n"
            "    // SIG_CALL_END"
        )
    elif lang == "rust":
        repl = (
            "// SIG_CALL_BEGIN\n"
            f"    let sp: u64 = {mid_pn}::sig_probe(acc) as u64;\n"
            "    // SIG_CALL_END"
        )
    else:
        repl = (
            "// SIG_CALL_BEGIN\n"
            f"\tvar sp uint64 = uint64({mid_pn}.SigProbe(acc))\n"
            "\t// SIG_CALL_END"
        )
    out, n = re.subn(r"// SIG_CALL_BEGIN.*?// SIG_CALL_END", repl, text, count=1, flags=re.DOTALL)
    assert n == 1, "SIG_CALL block not found"
    return out


def run_binary_checksum(bin_path: Path, env: dict[str, str]) -> str:
    r = run_once([str(bin_path)], bin_path.parent, env, timeout_s=60.0)
    if r["timed_out"] or r["exit_code"] != 0:
        raise RuntimeError(f"binary failed: {r['exit_code']} {r['stderr_head']}")
    return r["stdout_head"].strip()


class Ledger:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.rows: list[dict] = []
        if path.exists():
            try:
                self.rows = json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                self.rows = []

    def has(self, scale: str, arm: str, workflow: str) -> bool:
        return any(r["scale"] == scale and r["arm"] == arm and r["workflow"] == workflow for r in self.rows)

    def get(self, scale: str, arm: str, workflow: str) -> dict | None:
        for r in self.rows:
            if r["scale"] == scale and r["arm"] == arm and r["workflow"] == workflow:
                return r
        return None

    def put(self, row: dict) -> None:
        self.rows = [
            r for r in self.rows
            if not (r["scale"] == row["scale"] and r["arm"] == row["arm"] and r["workflow"] == row["workflow"])
        ]
        self.rows.append(row)
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.rows, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, self.path)


def run_scale_arm(scale: str, arm: str, ws_base: Path, work_base: Path, ledger: Ledger, skip_load_gate: bool = False) -> None:
    cfg = SCALES[scale]
    P = cfg["packages"]
    mid_idx = P // 2
    leaf_idx = P - 1
    mid_pn = pkg_name(mid_idx)
    mid_next_pn = pkg_name(mid_idx + 1)
    leaf_pn = pkg_name(leaf_idx)
    lang = "rust" if arm in ("cargo", "cargo_gnuld") else arm
    ws = ws_base / lang
    cache_root = work_base / f"cache_{scale}_{arm}"
    bin_dir = work_base / f"bin_{scale}_{arm}"
    bin_dir.mkdir(parents=True, exist_ok=True)

    f_mid = edit_file_path(ws, lang, mid_pn)
    f_mid_next = edit_file_path(ws, lang, mid_next_pn)
    f_leaf = edit_file_path(ws, lang, leaf_pn)
    orig_mid = f_mid.read_text(encoding="utf-8")
    orig_mid_next = f_mid_next.read_text(encoding="utf-8")
    orig_leaf = f_leaf.read_text(encoding="utf-8")

    def restore_all() -> None:
        if f_mid.read_text(encoding="utf-8") != orig_mid:
            write_advance_mtime(f_mid, orig_mid)
        if f_mid_next.read_text(encoding="utf-8") != orig_mid_next:
            write_advance_mtime(f_mid_next, orig_mid_next)
        if f_leaf.read_text(encoding="utf-8") != orig_leaf:
            write_advance_mtime(f_leaf, orig_leaf)

    def plan_counts(kind: str, first_ms: float | None = None) -> tuple[int, int]:
        if scale == "small":
            return (1, 5) if kind == "cold" else (2, 5)
        if scale == "medium":
            if kind == "cold":
                if first_ms is not None and first_ms > 180_000:
                    return (0, 1)
                if first_ms is not None and first_ms > 60_000:
                    return (0, 2)
                return (1, 3)
            return (1, 3)
        # large
        if kind == "cold":
            if first_ms is None:
                return (0, 2)
            if first_ms < 15_000:
                return (0, 3)
            if first_ms <= 120_000:
                return (0, 2)
            return (0, 1)
        # large warm/edit
        if first_ms is not None and first_ms > 60_000:
            return (1, 1)
        if first_ms is not None and first_ms > 15_000:
            return (1, 2)
        return (1, 3)

    def cmd_for(kind: str, cache: Path, out_bin: Path | None = None) -> tuple[list[str], str]:
        if arm == "blood":
            db = str(cache / "db")
            if kind == "load":
                return ([BLOOD_BIN, "--db", db, "load", "."], "blood load .")
            if kind == "check":
                return ([BLOOD_BIN, "--db", db, "check"], "blood check")
            if kind == "check_json":
                return ([BLOOD_BIN, "--db", db, "--json", "check"], "blood --json check")
            if kind == "build_dev":
                return ([BLOOD_BIN, "--db", db, "build", "--dev", "app.main", "-o", str(out_bin)], "blood build --dev app.main -o <out>")
            if kind == "build_release":
                return ([BLOOD_BIN, "--db", db, "build", "--release", "app.main", "-o", str(out_bin)], "blood build --release app.main -o <out>")
            if kind == "test_all":
                return ([BLOOD_BIN, "--db", db, "test"], "blood test")
            if kind == "test_leaf":
                return ([BLOOD_BIN, "--db", db, "test", "-k", "leaf_t0"], "blood test -k 'leaf_t0'")
            if kind == "test_mid":
                return ([BLOOD_BIN, "--db", db, "test", "-k", "mid_t0"], "blood test -k 'mid_t0'")
            if kind == "lint_bare":
                return ([BLOOD_BIN, "--db", db, "lint"], "blood lint")
            if kind == "lint_mid":
                return ([BLOOD_BIN, "--db", db, "lint", f"{mid_pn}/"], f"blood lint {mid_pn}/")
        elif arm in ("cargo", "cargo_gnuld"):
            if kind == "check":
                return (["cargo", "check", "--quiet", "--offline", "--workspace"], "cargo check --workspace")
            if kind == "build_dev":
                return (["cargo", "build", "--quiet", "--offline", "--bin", "app"], "cargo build --bin app")
            if kind == "build_release":
                return (["cargo", "build", "--quiet", "--offline", "--release", "--bin", "app"], "cargo build --release --bin app")
            if kind == "test_all":
                return (["cargo", "test", "--quiet", "--offline", "--workspace"], "cargo test --workspace")
            if kind == "test_leaf":
                return (["cargo", "test", "--quiet", "--offline", "-p", leaf_pn, "--lib", "leaf_t0", "--", "--exact"], f"cargo test -p {leaf_pn} --lib leaf_t0 -- --exact")
            if kind == "test_mid":
                return (["cargo", "test", "--quiet", "--offline", "-p", mid_pn, "--lib", "mid_t0", "--", "--exact"], f"cargo test -p {mid_pn} --lib mid_t0 -- --exact")
        elif arm == "go":
            if kind == "build_dev":
                return (["go", "build", "-o", str(out_bin), "./cmd/app"], "go build -o <out> ./cmd/app")
            if kind == "test_all":
                return (["go", "test", "./..."], "go test ./...")
            if kind == "test_leaf":
                return (["go", "test", f"./{leaf_pn}", "-run", "TestLeaf0"], f"go test ./{leaf_pn} -run TestLeaf0")
            if kind == "test_mid":
                return (["go", "test", f"./{mid_pn}", "-run", "TestMid0"], f"go test ./{mid_pn} -run TestMid0")
        raise ValueError(f"unsupported ({arm}, {kind})")

    def built_bin_path(cache: Path, out_bin: Path, release: bool) -> Path:
        if arm in ("cargo", "cargo_gnuld"):
            return cache / "target" / ("release" if release else "debug") / "app"
        return out_bin

    def gate(label: str) -> tuple[float, float, bool]:
        if skip_load_gate:
            return read_load_1m(), 0.0, False
        return wait_for_load(label)

    # Helper to run a cold workflow
    def do_cold(wf: str, kind: str, release: bool = False, timeout_s: float = STEP_TIMEOUT_S, keep_as_warm: bool = False, want_checksum: bool = False) -> dict | None:
        if ledger.has(scale, arm, wf):
            return ledger.get(scale, arm, wf)
        restore_all()
        label = f"{scale}/{arm}/{wf}"
        ld_before, waited, gate_exc = gate(label)
        steal_blk0 = read_steal_jiffies()
        warmups, target_runs = plan_counts("cold")
        cold_cache = cache_root / "cold"
        warm_cache = cache_root / "warm"
        out_bin = bin_dir / ("app_rel" if release else "app_dev")

        # Optional warmup (small/medium only)
        if warmups > 0:
            safe_rmtree(cold_cache)
            cold_cache.mkdir(parents=True, exist_ok=True)
            env = make_env(arm, cold_cache, release=release)
            cmd, _ = cmd_for(kind, cold_cache, out_bin)
            if out_bin.exists():
                out_bin.unlink()
            log(f"  {label}: warmup...")
            wr = run_once(cmd, ws, env, timeout_s=timeout_s)
            if wr["timed_out"]:
                safe_rmtree(cold_cache)
                row = {
                    "scale": scale, "arm": arm, "workflow": wf, "command": cmd_for(kind, cold_cache, out_bin)[1],
                    "status": "timeout_900s", "timeout_s": timeout_s, "runs": 0, "warmups": 1,
                    "load_1m_before": round(ld_before, 3), "load_1m_after": round(read_load_1m(), 3),
                    "load_wait_s": round(waited, 1), "load_gate_exceeded": gate_exc,
                    "steal_jiffies": read_steal_jiffies() - steal_blk0,
                    "note": "timed out during warmup",
                }
                ledger.put(row)
                log(f"  {label}: TIMEOUT ({timeout_s}s) in warmup")
                return row
            if wr["exit_code"] != 0:
                safe_rmtree(cold_cache)
                row = {
                    "scale": scale, "arm": arm, "workflow": wf, "command": cmd_for(kind, cold_cache, out_bin)[1],
                    "status": "error", "exit_code": wr["exit_code"],
                    "stderr_head": wr["stderr_head"][:500], "stdout_head": wr["stdout_head"][:500],
                    "load_1m_before": round(ld_before, 3), "load_1m_after": round(read_load_1m(), 3),
                }
                ledger.put(row)
                log(f"  {label}: ERROR rc={wr['exit_code']} {wr['stderr_head'][:200]}")
                return row
            # Re-gate load if warmup was heavy (>5s)
            if wr["ms"] > 5000:
                ld_before, w2, ge2 = gate(label + " post-warmup")
                waited += w2
                gate_exc = gate_exc or ge2
            _, target_runs = plan_counts("cold", wr["ms"])

        samples = []
        checksum = None
        bin_bytes = None
        cmd_disp = cmd_for(kind, cold_cache, out_bin)[1]
        for r_idx in range(target_runs):
            if r_idx > 0 and samples[-1]["ms"] > 5000:
                gate(f"{label} r{r_idx+1}")
            safe_rmtree(cold_cache)
            cold_cache.mkdir(parents=True, exist_ok=True)
            if out_bin.exists():
                out_bin.unlink()
            env = make_env(arm, cold_cache, release=release)
            cmd, _ = cmd_for(kind, cold_cache, out_bin)
            log(f"  {label}: run {r_idx+1}/{target_runs}...")
            sr = run_once(cmd, ws, env, timeout_s=timeout_s)
            samples.append(sr)
            if sr["timed_out"]:
                log(f"  {label}: TIMEOUT ({timeout_s}s) on run {r_idx+1}")
                break
            if sr["exit_code"] != 0:
                log(f"  {label}: ERROR rc={sr['exit_code']} {sr['stderr_head'][:200]}")
                break
            log(f"  {label}: run {r_idx+1} -> {sr['ms']:.1f} ms, rss={sr['rss_kib']//1024} MiB, steal={sr['steal_delta']}")
            if want_checksum and r_idx == 0:
                bp = built_bin_path(cold_cache, out_bin, release)
                checksum = run_binary_checksum(bp, env)
                bin_bytes = bp.stat().st_size
            if r_idx == 0 and warmups == 0:
                _, new_target = plan_counts("cold", sr["ms"])
                target_runs = new_target

        # Keep last cold cache as warm cache if requested and succeeded
        if keep_as_warm and samples and all(s["exit_code"] == 0 and not s["timed_out"] for s in samples):
            safe_rmtree(warm_cache)
            shutil.move(str(cold_cache), str(warm_cache))
        else:
            safe_rmtree(cold_cache)

        extra = {
            "scale": scale, "arm": arm, "workflow": wf, "command": cmd_disp,
            "warmups": warmups, "timeout_s": timeout_s,
            "load_1m_before": round(ld_before, 3), "load_1m_after": round(read_load_1m(), 3),
            "load_wait_s": round(waited, 1), "load_gate_exceeded": gate_exc,
            "block_steal_jiffies": read_steal_jiffies() - steal_blk0,
        }
        if checksum is not None:
            extra["checksum"] = checksum
            extra["binary_bytes"] = bin_bytes
        if any(s["exit_code"] != 0 and not s["timed_out"] for s in samples):
            bad = next(s for s in samples if s["exit_code"] != 0)
            row = {**extra, "status": "error", "exit_code": bad["exit_code"], "stderr_head": bad["stderr_head"][:500], "stdout_head": bad["stdout_head"][:500], "runs": len(samples)}
        else:
            row = summarize_samples(samples, extra)
            if row["status"] == "timeout_900s" and timeout_s < 900.0:
                row["status"] = f"timeout_{int(timeout_s)}s"
        ledger.put(row)
        return row

    warm_cache = cache_root / "warm"
    dev_bin = bin_dir / "app_dev_warm"

    def ensure_warm_dev() -> bool:
        if warm_cache.exists() and any(warm_cache.iterdir()):
            return True
        restore_all()
        warm_cache.mkdir(parents=True, exist_ok=True)
        env = make_env(arm, warm_cache, release=False)
        cmd, _ = cmd_for("build_dev", warm_cache, dev_bin)
        log(f"  {scale}/{arm}: priming warm dev cache...")
        r = run_once(cmd, ws, env, timeout_s=STEP_TIMEOUT_S)
        return r["exit_code"] == 0 and not r["timed_out"]

    def prime_baseline(kind: str = "build_dev") -> None:
        restore_all()
        env = make_env(arm, warm_cache, release=False)
        cmd, _ = cmd_for(kind, warm_cache, dev_bin)
        r = run_once(cmd, ws, env, timeout_s=STEP_TIMEOUT_S)
        if r["exit_code"] != 0 or r["timed_out"]:
            log(f"  WARN: prime_baseline({scale}/{arm}/{kind}) rc={r['exit_code']} to={r['timed_out']}")

    seq_counter = {"n": 0}
    def next_seq() -> int:
        seq_counter["n"] += 1
        return seq_counter["n"]

    def do_warm(
        wf: str,
        kind: str,
        *,
        edit_mode: str = "none",  # none, comment_mid, body_leaf, body_mid, sig_mid_valid, sig_mid_break
        expect_rc: int = 0,
        prime_before_block: str | None = None,
        prime_between_trials: str | None = None,
        verify_checksum_trial0: bool = False,
        fixed_trial0_salt: int | None = None,
        verify_test_output: bool = False,
        timeout_s: float = STEP_TIMEOUT_S,
    ) -> dict | None:
        if ledger.has(scale, arm, wf):
            return ledger.get(scale, arm, wf)
        if not ensure_warm_dev():
            row = {"scale": scale, "arm": arm, "workflow": wf, "status": "skipped", "note": "warm dev cache prime failed"}
            ledger.put(row)
            return row
        restore_all()
        if prime_before_block:
            prime_baseline(prime_before_block)
        label = f"{scale}/{arm}/{wf}"
        env = make_env(arm, warm_cache, release=False)
        cmd, cmd_disp = cmd_for(kind, warm_cache, dev_bin)

        def apply_edit(salt_override: int | None = None) -> int:
            s = next_seq()
            salt = salt_override if salt_override is not None else (BASE_BODY_SALT + 2 * (1000 + s))
            if edit_mode == "comment_mid":
                write_advance_mtime(f_mid, apply_comment_edit(orig_mid, 1000 + s))
            elif edit_mode == "body_leaf":
                write_advance_mtime(f_leaf, apply_body_edit(orig_leaf, lang, salt))
            elif edit_mode == "body_mid":
                write_advance_mtime(f_mid, apply_body_edit(orig_mid, lang, salt))
            elif edit_mode == "sig_mid_valid":
                sig_salt = salt_override if salt_override is not None else (BASE_SIG_SALT + 2 * (1000 + s))
                write_advance_mtime(f_mid, apply_sig_edit_def(orig_mid, lang, sig_salt))
                write_advance_mtime(f_mid_next, apply_sig_edit_call(orig_mid_next, lang, mid_pn))
            elif edit_mode == "sig_mid_break":
                sig_salt = BASE_SIG_SALT + 2 * (1000 + s)
                write_advance_mtime(f_mid, apply_sig_edit_def(orig_mid, lang, sig_salt))
            return salt

        warmups, target_runs = plan_counts("warm")
        # Wait for load before block (after warmup if warmup runs)
        w_ms = None
        for w_i in range(warmups):
            if prime_between_trials:
                prime_baseline(prime_between_trials)
            if edit_mode != "none":
                apply_edit()
            log(f"  {label}: warmup {w_i+1}/{warmups}...")
            wr = run_once(cmd, ws, env, timeout_s=timeout_s)
            w_ms = wr["ms"]
            if wr["timed_out"]:
                restore_all()
                row = {"scale": scale, "arm": arm, "workflow": wf, "command": cmd_disp, "status": "timeout_900s", "runs": 0, "warmups": w_i + 1, "note": "timed out in warmup"}
                ledger.put(row)
                log(f"  {label}: TIMEOUT in warmup")
                return row
            if wr["exit_code"] != expect_rc:
                restore_all()
                row = {"scale": scale, "arm": arm, "workflow": wf, "command": cmd_disp, "status": "error", "expected_rc": expect_rc, "exit_code": wr["exit_code"], "stderr_head": wr["stderr_head"][:500], "stdout_head": wr["stdout_head"][:500]}
                ledger.put(row)
                log(f"  {label}: ERROR rc={wr['exit_code']} expected={expect_rc} {wr['stderr_head'][:200]}")
                return row
            if prime_between_trials:
                restore_all()
        if w_ms is not None:
            _, target_runs = plan_counts("warm", w_ms)

        if prime_between_trials:
            prime_baseline(prime_between_trials)

        ld_before, waited, gate_exc = gate(label)
        steal_blk0 = read_steal_jiffies()
        samples = []
        edit_checksum = None
        edit_salt_used = None
        test_tail = None
        for r_idx in range(target_runs):
            if r_idx > 0 and prime_between_trials:
                prime_baseline(prime_between_trials)
                if samples[-1]["ms"] > 3000:
                    gate(f"{label} r{r_idx+1}")
            salt_ov = fixed_trial0_salt if (r_idx == 0 and fixed_trial0_salt is not None) else None
            salt_used = apply_edit(salt_override=salt_ov) if edit_mode != "none" else 0
            sr = run_once(cmd, ws, env, timeout_s=timeout_s)
            samples.append(sr)
            if sr["timed_out"]:
                log(f"  {label}: TIMEOUT on run {r_idx+1}")
                break
            if sr["exit_code"] != expect_rc:
                log(f"  {label}: ERROR rc={sr['exit_code']} expected={expect_rc} {sr['stderr_head'][:200]}")
                break
            if r_idx == 0 and verify_checksum_trial0:
                bp = built_bin_path(warm_cache, dev_bin, False)
                edit_checksum = run_binary_checksum(bp, env)
                edit_salt_used = salt_used
            if r_idx == 0 and verify_test_output:
                test_tail = (sr["stdout_tail"] or sr["stderr_head"][-400:]).strip()
        restore_all()
        if prime_between_trials or edit_mode in ("sig_mid_valid", "sig_mid_break"):
            prime_baseline("build_dev")

        extra = {
            "scale": scale, "arm": arm, "workflow": wf, "command": cmd_disp,
            "warmups": warmups, "expected_rc": expect_rc,
            "load_1m_before": round(ld_before, 3), "load_1m_after": round(read_load_1m(), 3),
            "load_wait_s": round(waited, 1), "load_gate_exceeded": gate_exc,
            "block_steal_jiffies": read_steal_jiffies() - steal_blk0,
        }
        if edit_checksum is not None:
            extra["checksum_after_edit"] = edit_checksum
            extra["edit_salt"] = edit_salt_used
        if test_tail is not None:
            extra["test_output_tail"] = test_tail[-300:]
        if any(s["exit_code"] != expect_rc and not s["timed_out"] for s in samples):
            bad = next(s for s in samples if s["exit_code"] != expect_rc)
            row = {**extra, "status": "error", "exit_code": bad["exit_code"], "stderr_head": bad["stderr_head"][:500], "stdout_head": bad["stdout_head"][:500], "runs": len(samples)}
        else:
            row = summarize_samples(samples, extra)
            if row["status"] == "timeout_900s" and timeout_s < 900.0:
                row["status"] = f"timeout_{int(timeout_s)}s"
        ledger.put(row)
        log(f"  {label}: {row['status']} med={row.get('median_ms')} ms (rss={row.get('peak_rss_kib_median',0)//1024} MiB, steal={row.get('steal_jiffies')})")
        return row

    # Sequential check -> build --dev -> lint (Blood only)
    def do_blood_cbl(wf: str, lint_kind: str) -> dict | None:
        if ledger.has(scale, arm, wf):
            return ledger.get(scale, arm, wf)
        if not ensure_warm_dev():
            return None
        restore_all()
        prime_baseline("lint_bare")
        label = f"{scale}/{arm}/{wf}"
        env = make_env(arm, warm_cache, release=False)
        c_chk, d_chk = cmd_for("check", warm_cache, dev_bin)
        c_bld, d_bld = cmd_for("build_dev", warm_cache, dev_bin)
        c_lnt, d_lnt = cmd_for(lint_kind, warm_cache, dev_bin)

        def one_cbl() -> dict:
            s = next_seq()
            salt = BASE_BODY_SALT + 2 * (5000 + s)
            write_advance_mtime(f_mid, apply_body_edit(orig_mid, "blood", salt))
            r1 = run_once(c_chk, ws, env)
            if r1["exit_code"] != 0 or r1["timed_out"]:
                return {"ms": r1["ms"], "rss_kib": r1["rss_kib"], "exit_code": r1["exit_code"], "timed_out": r1["timed_out"], "steal_delta": r1["steal_delta"], "stages": [r1["ms"], 0, 0]}
            r2 = run_once(c_bld, ws, env)
            if r2["exit_code"] != 0 or r2["timed_out"]:
                return {"ms": r1["ms"] + r2["ms"], "rss_kib": max(r1["rss_kib"], r2["rss_kib"]), "exit_code": r2["exit_code"], "timed_out": r2["timed_out"], "steal_delta": r1["steal_delta"] + r2["steal_delta"], "stages": [r1["ms"], r2["ms"], 0]}
            r3 = run_once(c_lnt, ws, env)
            return {
                "ms": round(r1["ms"] + r2["ms"] + r3["ms"], 3),
                "rss_kib": max(r1["rss_kib"], r2["rss_kib"], r3["rss_kib"]),
                "exit_code": r3["exit_code"],
                "timed_out": r3["timed_out"],
                "steal_delta": r1["steal_delta"] + r2["steal_delta"] + r3["steal_delta"],
                "stages": [r1["ms"], r2["ms"], r3["ms"]],
            }

        warmups, target_runs = plan_counts("warm")
        w_ms = None
        for _ in range(warmups):
            wr = one_cbl()
            w_ms = wr["ms"]
            if wr["timed_out"] or wr["exit_code"] != 0:
                restore_all()
                row = {"scale": scale, "arm": arm, "workflow": wf, "command": f"{d_chk} && {d_bld} && {d_lnt}", "status": "timeout_900s" if wr["timed_out"] else "error", "exit_code": wr["exit_code"]}
                ledger.put(row)
                return row
        if w_ms is not None:
            _, target_runs = plan_counts("warm", w_ms)
        ld_before, waited, gate_exc = gate(label)
        steal_blk0 = read_steal_jiffies()
        samples = []
        for _ in range(target_runs):
            sr = one_cbl()
            samples.append(sr)
            if sr["timed_out"] or sr["exit_code"] != 0:
                break
        restore_all()
        extra = {
            "scale": scale, "arm": arm, "workflow": wf,
            "command": f"{d_chk} && {d_bld} && {d_lnt}",
            "warmups": warmups,
            "load_1m_before": round(ld_before, 3), "load_1m_after": round(read_load_1m(), 3),
            "load_wait_s": round(waited, 1), "load_gate_exceeded": gate_exc,
            "block_steal_jiffies": read_steal_jiffies() - steal_blk0,
            "stage_medians_ms": {
                "check": round(statistics.median([s["stages"][0] for s in samples]), 3),
                "build_dev": round(statistics.median([s["stages"][1] for s in samples]), 3),
                "lint": round(statistics.median([s["stages"][2] for s in samples]), 3),
            },
        }
        row = summarize_samples(samples, extra)
        ledger.put(row)
        log(f"  {label}: {row['status']} med={row.get('median_ms')} ms stages={extra['stage_medians_ms']}")
        return row

    # ---------------- Execute workflow list for this (scale, arm) ----------------
    log(f"=== START scale={scale} arm={arm} ===")

    if arm == "cargo_gnuld":
        # Comparison arm for GNU ld 2.42 vs default bundled rust-lld 23.1.5
        do_cold("cold_build_dev", "build_dev", release=False, keep_as_warm=(scale != "large"), want_checksum=True)
        if scale != "large":
            do_warm("body_edit_mid_build_dev", "build_dev", edit_mode="body_mid")
        safe_rmtree(cache_root)
        log(f"=== DONE scale={scale} arm={arm} ===")
        return

    if arm == "go":
        t_cap = 300.0 if scale == "large" else STEP_TIMEOUT_S
        cb = do_cold("cold_build_dev", "build_dev", release=False, timeout_s=t_cap, keep_as_warm=True, want_checksum=True)
        if cb and cb.get("status") != "ok":
            safe_rmtree(cache_root)
            log(f"=== DONE scale={scale} arm={arm} (stopped after cold_build_dev={cb.get('status')}) ===")
            return
        do_warm("warm_noop_build_dev", "build_dev", timeout_s=t_cap)
        do_warm("warm_noop_test", "test_all", prime_before_block="test_all", timeout_s=t_cap)
        do_warm("comment_edit_build_dev", "build_dev", edit_mode="comment_mid", timeout_s=t_cap)
        do_warm("body_edit_leaf_build_dev", "build_dev", edit_mode="body_leaf", verify_checksum_trial0=True, fixed_trial0_salt=200201, timeout_s=t_cap)
        do_warm("body_edit_leaf_test_one", "test_leaf", edit_mode="body_leaf", verify_test_output=True, timeout_s=t_cap)
        do_warm("body_edit_mid_build_dev", "build_dev", edit_mode="body_mid", verify_checksum_trial0=True, fixed_trial0_salt=200301, timeout_s=t_cap)
        do_warm("body_edit_mid_test_one", "test_mid", edit_mode="body_mid", verify_test_output=True, timeout_s=t_cap)
        do_warm("sig_edit_mid_build_dev", "build_dev", edit_mode="sig_mid_valid", prime_between_trials="build_dev", verify_checksum_trial0=True, fixed_trial0_salt=200401, timeout_s=t_cap)
        safe_rmtree(cache_root)
        log(f"=== DONE scale={scale} arm={arm} ===")
        return

    # Blood and Cargo (default rust-lld)
    if arm == "blood":
        do_cold("cold_load", "load", release=False)
    do_cold("cold_check", "check", release=False)
    do_cold("cold_build_release", "build_release", release=True, want_checksum=True)
    # Run cold_build_dev last among cold steps and retain its cache for warm steps!
    cb_dev = do_cold("cold_build_dev", "build_dev", release=False, keep_as_warm=True, want_checksum=True)
    if cb_dev and cb_dev.get("status") != "ok":
        safe_rmtree(cache_root)
        log(f"=== DONE scale={scale} arm={arm} (stopped after cold_build_dev={cb_dev.get('status')}) ===")
        return

    # Warm no-op
    do_warm("warm_noop_check", "check", prime_before_block="check")
    do_warm("warm_noop_build_dev", "build_dev")
    do_warm("warm_noop_test", "test_all", prime_before_block="test_all")
    if arm == "blood":
        do_warm("warm_noop_lint_bare", "lint_bare", prime_before_block="lint_bare")
        do_warm("warm_noop_lint_scoped", "lint_mid")

    # Comment edit
    do_warm("comment_edit_check", "check", edit_mode="comment_mid")
    do_warm("comment_edit_build_dev", "build_dev", edit_mode="comment_mid")

    # Body edit leaf
    do_warm("body_edit_leaf_check", "check", edit_mode="body_leaf")
    if arm == "blood":
        do_warm("body_edit_leaf_check_json", "check_json", edit_mode="body_leaf")
    do_warm("body_edit_leaf_build_dev", "build_dev", edit_mode="body_leaf", verify_checksum_trial0=True, fixed_trial0_salt=200201)
    do_warm("body_edit_leaf_test_one", "test_leaf", edit_mode="body_leaf", verify_test_output=True)

    # Body edit mid
    do_warm("body_edit_mid_check", "check", edit_mode="body_mid")
    if arm == "blood":
        do_warm("body_edit_mid_check_json", "check_json", edit_mode="body_mid")
    do_warm("body_edit_mid_build_dev", "build_dev", edit_mode="body_mid", verify_checksum_trial0=True, fixed_trial0_salt=200301)
    do_warm("body_edit_mid_test_one", "test_mid", edit_mode="body_mid", verify_test_output=True)
    if arm == "blood":
        do_warm("body_edit_mid_lint_bare", "lint_bare", edit_mode="body_mid")
        do_warm("body_edit_mid_lint_scoped", "lint_mid", edit_mode="body_mid")
        do_blood_cbl("body_edit_mid_cbl", "lint_bare")
        do_blood_cbl("body_edit_mid_cbl_scoped", "lint_mid")

    # Signature edit mid (valid 2-line u64->i64 + caller cast, exit 0)
    do_warm("sig_edit_mid_check", "check", edit_mode="sig_mid_valid", prime_between_trials="build_dev")
    do_warm("sig_edit_mid_build_dev", "build_dev", edit_mode="sig_mid_valid", prime_between_trials="build_dev", verify_checksum_trial0=True, fixed_trial0_salt=200401)
    # Signature edit mid (breaking 1-line u64->i64, exit 1/101 downstream error)
    break_rc = 1 if arm == "blood" else 101
    do_warm("sig_edit_mid_break_check", "check", edit_mode="sig_mid_break", expect_rc=break_rc, prime_between_trials="check")

    safe_rmtree(cache_root)
    log(f"=== DONE scale={scale} arm={arm} ===")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=Path("/tmp/bench-compile-scale"))
    ap.add_argument("--scales", default="small,medium,large")
    ap.add_argument("--arms", default="blood,cargo,cargo_gnuld,go")
    ap.add_argument("--ledger", type=Path, default=Path("/tmp/bench-compile-scale/ledger.json"))
    ap.add_argument("--skip-load-gate", action="store_true")
    ap.add_argument("--keep-ws", action="store_true")
    args = ap.parse_args()

    scales = [x.strip() for x in args.scales.split(",") if x.strip()]
    arms = [x.strip() for x in args.arms.split(",") if x.strip()]
    ledger = Ledger(args.ledger)

    for sc in scales:
        ws_dir = args.work / f"ws_{sc}"
        needed_langs = sorted({"rust" if a.startswith("cargo") else a for a in arms})
        if not (ws_dir / "manifest.json").exists():
            log(f"Generating scale={sc} langs={needed_langs}...")
            stats = generate_scale(sc, ws_dir, needed_langs)
            log(f"Generated scale={sc}: " + json.dumps({k: {kk: vv for kk, vv in v.items() if kk in ('packages','pkg_files','functions','unit_tests','loc')} for k, v in stats.items()}))
        for arm in arms:
            run_scale_arm(sc, arm, ws_dir, args.work, ledger, skip_load_gate=args.skip_load_gate)
        if not args.keep_ws:
            safe_rmtree(ws_dir)


if __name__ == "__main__":
    main()