#!/usr/bin/env python3
"""
compile-time: cross-language compile-time, incremental edit, peak compile RSS,
binary size, and single-core runtime benchmark runner for blood-benchmarks.

Compares Blood against Rust (rustc and cargo), C (clang), and Go with strict
per-variant, per-workload cache isolation and staged source copies so tracked
files under langs/ are never modified in place.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import platform
import shutil
import stat
import statistics
import subprocess
import sys
import time
from typing import Any, Callable

ROOT = os.path.dirname(os.path.abspath(__file__))
DEFAULT_OUT = os.path.join(ROOT, "out", "compile-time.json")
WORK_ROOT = os.path.join(ROOT, "out", "work")

ALL_LANGS = ("blood", "c", "go", "rust")
ALL_WORKLOADS = ("hello", "sieve", "mandelbrot", "nbody", "heapsort")
RUNTIME_WORKLOADS = ("sieve", "mandelbrot", "nbody", "heapsort")
ALL_WORKFLOWS = (
    "cold-dev",
    "cold-release",
    "check",
    "warm-noop",
    "warm-comment-edit",
    "warm-semantic-edit",
    "warm-check-build-lint",
)

GOLDEN = {
    "hello": "hello",
    "sieve": "664579 3203324994356",
    "mandelbrot": "1588053 18172482385931557598",
    "nbody": "-169075164 -169083134",
    "heapsort": "14304028541628899468",
}

IS_X86_64 = platform.machine().lower() in ("x86_64", "amd64")


def log(msg: str) -> None:
    print(msg, file=sys.stderr, flush=True)


def safe_rmtree(path: str) -> None:
    if not os.path.lexists(path):
        return
    if os.path.islink(path) or os.path.isfile(path):
        os.unlink(path)
        return
    for cur, dirs, files in os.walk(path, topdown=True):
        for name in dirs:
            dp = os.path.join(cur, name)
            try:
                os.chmod(dp, os.stat(dp).st_mode | stat.S_IRWXU)
            except OSError:
                pass
        for name in files:
            fp = os.path.join(cur, name)
            try:
                os.chmod(fp, os.stat(fp).st_mode | stat.S_IWUSR)
            except OSError:
                pass
    try:
        os.chmod(path, os.stat(path).st_mode | stat.S_IRWXU)
    except OSError:
        pass
    shutil.rmtree(path)


def has_gnu_time() -> bool:
    if not os.path.isfile("/usr/bin/time") or not os.access("/usr/bin/time", os.X_OK):
        return False
    try:
        r = subprocess.run(
            ["/usr/bin/time", "--version"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=5,
        )
        return r.returncode == 0 and "GNU" in r.stdout
    except Exception:
        return False


def sh_first_line(cmd: list[str], env: dict[str, str] | None = None) -> str:
    try:
        r = subprocess.run(
            cmd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=30,
        )
        lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
        return lines[0] if lines else ""
    except Exception:
        return ""


def timed_run(
    cmd: list[str],
    *,
    cwd: str | None = None,
    env: dict[str, str] | None = None,
    core: int | None = None,
    measure_rss: bool = False,
    gnu_time: bool = False,
    work_dir: str = WORK_ROOT,
) -> tuple[float, int | None, str]:
    full = list(cmd)
    if core is not None and shutil.which("taskset"):
        full = ["taskset", "-c", str(core)] + full
    rss_file = None
    if measure_rss and gnu_time:
        rss_file = os.path.join(work_dir, f".rss_{os.getpid()}_{time.monotonic_ns()}")
        full = ["/usr/bin/time", "-q", "-f", "%M", "-o", rss_file] + full
    t0 = time.perf_counter()
    r = subprocess.run(
        full,
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=300,
    )
    dt_ms = (time.perf_counter() - t0) * 1000.0
    rss_kib = None
    if rss_file and os.path.exists(rss_file):
        try:
            text = open(rss_file, "r", encoding="utf-8").read().strip()
            if text:
                rss_kib = int(text.splitlines()[-1])
        except Exception:
            rss_kib = None
        try:
            os.remove(rss_file)
        except OSError:
            pass
    if r.returncode != 0:
        raise RuntimeError(
            f"Command failed ({r.returncode}): {' '.join(cmd)}\n"
            f"STDERR:\n{r.stderr[:1200]}\nSTDOUT:\n{r.stdout[:600]}"
        )
    return dt_ms, rss_kib, r.stdout.strip()


def count_loc(path: str) -> int:
    if not os.path.isfile(path):
        return 0
    with open(path, "r", encoding="utf-8", errors="ignore") as fh:
        return sum(1 for line in fh if line.strip())


def strip_size(bin_path: str) -> tuple[int, int]:
    raw = os.path.getsize(bin_path)
    stripped = raw
    strip_bin = shutil.which("strip")
    if strip_bin:
        tmp = bin_path + ".strip_tmp"
        shutil.copy2(bin_path, tmp)
        r = subprocess.run([strip_bin, tmp], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0 and os.path.exists(tmp):
            stripped = os.path.getsize(tmp)
        if os.path.exists(tmp):
            os.remove(tmp)
    return raw, stripped


def resolve_tool(explicit: str | None, fallback: str) -> str | None:
    if explicit:
        expanded = os.path.expanduser(explicit)
        if os.path.sep in expanded:
            if os.path.isfile(expanded) and os.access(expanded, os.X_OK):
                return os.path.abspath(expanded)
            return None
        w = shutil.which(expanded)
        return os.path.abspath(w) if w else None
    w = shutil.which(fallback)
    return os.path.abspath(w) if w else None


def detect_tools(args: argparse.Namespace) -> dict[str, str | None]:
    blood = resolve_tool(args.blood or os.environ.get("BLOOD"), "blood")
    blood_std = None
    env_std = os.environ.get("BLOOD_STD_STORE", "")
    if args.blood_std:
        blood_std = os.path.abspath(os.path.expanduser(args.blood_std))
    elif env_std and env_std != "0":
        blood_std = os.path.abspath(os.path.expanduser(env_std))
    elif blood:
        for base in (os.path.dirname(blood), os.path.dirname(os.path.realpath(blood))):
            cand = os.path.join(base, "std-store")
            if os.path.isdir(cand) and os.path.isfile(os.path.join(cand, "sysroot.k2")):
                blood_std = cand
                break

    if args.blood and not blood:
        raise SystemExit(f"error: Blood compiler not found or not executable: {args.blood}")

    orig_home = os.path.expanduser("~")
    cargo_bin_dir = os.path.join(orig_home, ".cargo", "bin")
    rustc = resolve_tool(None, "rustc") or resolve_tool(os.path.join(cargo_bin_dir, "rustc"), "rustc")
    cargo = resolve_tool(None, "cargo") or resolve_tool(os.path.join(cargo_bin_dir, "cargo"), "cargo")
    clang = resolve_tool(None, "clang")
    go = resolve_tool(None, "go") or resolve_tool("/usr/local/bin/go", "go")

    return {
        "blood": blood,
        "blood_std": blood_std,
        "clang": clang,
        "rustc": rustc,
        "cargo": cargo,
        "go": go,
    }


def tool_versions(tools: dict[str, str | None]) -> dict[str, str | None]:
    return {
        "blood": sh_first_line([tools["blood"], "--version"]) if tools["blood"] else None,
        "clang": sh_first_line([tools["clang"], "--version"]) if tools["clang"] else None,
        "rustc": sh_first_line([tools["rustc"], "--version"]) if tools["rustc"] else None,
        "cargo": sh_first_line([tools["cargo"], "--version"]) if tools["cargo"] else None,
        "go": sh_first_line([tools["go"], "version"]) if tools["go"] else None,
    }


def scrubbed_base_env() -> tuple[dict[str, str], str]:
    orig_home = os.path.expanduser("~")
    env = os.environ.copy()
    for key in list(env.keys()):
        if key.startswith("BLOOD_") or key.startswith("B2_"):
            if key not in ("BLOOD_JOBS", "BLOOD_CC"):
                env.pop(key, None)
    for key in (
        "LD_PRELOAD",
        "DYLD_INSERT_LIBRARIES",
        "RUSTFLAGS",
        "CARGO_ENCODED_RUSTFLAGS",
        "RUSTC_WRAPPER",
        "CARGO_BUILD_RUSTC_WRAPPER",
        "GOFLAGS",
        "GOENV",
        "GOWORK",
        "GOAMD64",
    ):
        env.pop(key, None)
    return env, orig_home


def make_isolated_home(slot_dir: str, env: dict[str, str], orig_home: str, *, cold: bool) -> dict[str, str]:
    out = env.copy()
    out.setdefault("CARGO_HOME", os.path.join(orig_home, ".cargo"))
    out.setdefault("RUSTUP_HOME", os.path.join(orig_home, ".rustup"))
    home = os.path.join(slot_dir, "home")
    if cold:
        safe_rmtree(home)
    for sub in ("", ".cache", ".config", ".local/share", ".local/state"):
        os.makedirs(os.path.join(home, sub), exist_ok=True)
    out["HOME"] = home
    out["XDG_CACHE_HOME"] = os.path.join(home, ".cache")
    out["XDG_CONFIG_HOME"] = os.path.join(home, ".config")
    out["XDG_DATA_HOME"] = os.path.join(home, ".local", "share")
    out["XDG_STATE_HOME"] = os.path.join(home, ".local", "state")
    return out


def stage_workload(lang: str, workload: str, stage_dir: str, *, cold: bool) -> tuple[str, str]:
    """Copy a workload into stage_dir (on cold or if missing) and return (cwd, main_src)."""
    if cold:
        safe_rmtree(stage_dir)
    if lang == "c":
        os.makedirs(stage_dir, exist_ok=True)
        src_orig = os.path.join(ROOT, "langs", "c", f"{workload}.c")
        src_dst = os.path.join(stage_dir, f"{workload}.c")
        if cold or not os.path.isfile(src_dst):
            shutil.copy2(src_orig, src_dst)
        return stage_dir, src_dst
    if lang == "rust":
        pkg_orig = os.path.join(ROOT, "langs", "rust", workload)
        if cold or not os.path.isdir(stage_dir):
            shutil.copytree(pkg_orig, stage_dir)
        return stage_dir, os.path.join(stage_dir, "src", "main.rs")
    if lang == "go":
        pkg_orig = os.path.join(ROOT, "langs", "go", workload)
        if cold or not os.path.isdir(stage_dir):
            shutil.copytree(pkg_orig, stage_dir)
        return stage_dir, os.path.join(stage_dir, "main.go")
    if lang == "blood":
        pkg_orig = os.path.join(ROOT, "langs", "blood", workload)
        if cold or not os.path.isdir(stage_dir):
            shutil.copytree(pkg_orig, stage_dir)
        return stage_dir, os.path.join(stage_dir, "main.blood")
    raise ValueError(f"unknown language: {lang}")


def write_source_distinct_mtime(path: str, content: str) -> None:
    prev_mtime_ns = None
    prev_size = None
    if os.path.exists(path):
        st = os.stat(path)
        prev_mtime_ns = st.st_mtime_ns
        prev_size = st.st_size
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(content)
    if prev_mtime_ns is not None:
        st2 = os.stat(path)
        if st2.st_mtime_ns == prev_mtime_ns and st2.st_size == prev_size:
            os.utime(path, ns=(st2.st_atime_ns, prev_mtime_ns + 1_000_000))


def summarize_samples(samples: list[float]) -> dict[str, Any]:
    return {
        "median_ms": round(statistics.median(samples), 3),
        "min_ms": round(min(samples), 3),
        "max_ms": round(max(samples), 3),
        "samples_ms": [round(x, 3) for x in samples],
    }


def apply_semantic_edit(lang: str, orig: str, idx: int) -> tuple[str, str]:
    expected = f"hello-edit-{idx}"
    if lang == "blood":
        needle = '"hello\\n"'
        repl = f'"{expected}\\n"'
    else:
        needle = '"hello"'
        repl = f'"{expected}"'
    if orig.count(needle) != 1:
        raise RuntimeError(f"Expected single {needle} in {lang}/hello source, found {orig.count(needle)}")
    return orig.replace(needle, repl, 1), expected


class Runner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.langs = parse_csv(args.langs, ALL_LANGS, "--langs")
        self.workloads = parse_csv(args.workloads, ALL_WORKLOADS, "--workloads")
        self.workflows = parse_csv(args.workflows, ALL_WORKFLOWS, "--workflows")
        self.cpu_target = (
            args.cpu_target if args.cpu_target is not None else os.environ.get("BLOOD_CPU", "x86-64-v3")
        )
        self.explicit_cpu = args.cpu_target is not None or "BLOOD_CPU" in os.environ
        self.tools = detect_tools(args)
        self.base_env, self.orig_home = scrubbed_base_env()
        self.gnu_time = has_gnu_time()
        self.work_dir = os.path.abspath(args.work_dir)
        self.bins_dir = os.path.join(self.work_dir, "bins")
        self.caches_dir = os.path.join(self.work_dir, "caches")
        self.stage_dir = os.path.join(self.work_dir, "stage")
        os.makedirs(self.bins_dir, exist_ok=True)
        os.makedirs(self.caches_dir, exist_ok=True)
        os.makedirs(self.stage_dir, exist_ok=True)
        self.primed_slots: set[str] = set()

    def build_env_blood(self, slot_dir: str, *, cold: bool) -> tuple[dict[str, str], str]:
        env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=cold)
        db = os.path.join(slot_dir, "blood-db")
        bc = os.path.join(slot_dir, "blood-cache")
        bo = os.path.join(slot_dir, "blood-obj")
        if cold:
            safe_rmtree(db)
            safe_rmtree(bc)
            safe_rmtree(bo)
        os.makedirs(bc, exist_ok=True)
        os.makedirs(bo, exist_ok=True)
        env["BLOOD_CACHE_DIR"] = bc
        env["BLOOD_OBJ_CACHE"] = bo
        if self.tools["blood_std"]:
            env["BLOOD_STD_STORE"] = self.tools["blood_std"]
        if self.cpu_target and (IS_X86_64 or self.explicit_cpu):
            env["BLOOD_CPU"] = self.cpu_target
        return env, db

    def build_env_cargo(self, slot_dir: str, *, cold: bool, release: bool) -> tuple[dict[str, str], str]:
        env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=cold)
        tdir = os.path.join(slot_dir, "cargo-target")
        if cold:
            safe_rmtree(tdir)
        os.makedirs(tdir, exist_ok=True)
        env["CARGO_TARGET_DIR"] = tdir
        if release and IS_X86_64 and self.cpu_target:
            env["RUSTFLAGS"] = f"-C target-cpu={self.cpu_target}"
        return env, tdir

    def build_env_go(self, slot_dir: str, *, cold: bool) -> dict[str, str]:
        env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=cold)
        gcache = os.path.join(slot_dir, "go-cache")
        gpath = os.path.join(slot_dir, "go-path")
        gmcache = os.path.join(slot_dir, "go-modcache")
        if cold:
            safe_rmtree(gcache)
            safe_rmtree(gpath)
            safe_rmtree(gmcache)
        os.makedirs(gcache, exist_ok=True)
        os.makedirs(gpath, exist_ok=True)
        os.makedirs(gmcache, exist_ok=True)
        env["GOCACHE"] = gcache
        env["GOPATH"] = gpath
        env["GOMODCACHE"] = gmcache
        if IS_X86_64 and self.cpu_target == "x86-64-v3":
            env["GOAMD64"] = "v3"
        return env

    def variants(self) -> dict[str, dict[str, Any]]:
        specs: dict[str, dict[str, Any]] = {}
        t = self.tools

        if "c" in self.langs and t["clang"]:
            for mode in ("dev", "release"):
                flags = ["-O0"] if mode == "dev" else ["-O3", "-ffp-contract=off"]
                if mode == "release" and IS_X86_64 and self.cpu_target:
                    flags.append(f"-march={self.cpu_target}")
                specs[f"c-{mode}"] = {
                    "lang": "c",
                    "mode": mode,
                    "supports_warm": False,
                    "flags": flags,
                }

        if "rust" in self.langs and t["rustc"]:
            for mode in ("dev", "release"):
                flags = ["--edition=2024"] + ([] if mode == "dev" else ["-O"])
                if mode == "release" and IS_X86_64 and self.cpu_target:
                    flags.extend(["-C", f"target-cpu={self.cpu_target}"])
                specs[f"rustc-{mode}"] = {
                    "lang": "rust",
                    "mode": mode,
                    "supports_warm": False,
                    "flags": flags,
                }

        if "rust" in self.langs and t["cargo"]:
            for mode in ("dev", "release"):
                specs[f"cargo-{mode}"] = {
                    "lang": "rust",
                    "mode": mode,
                    "supports_warm": True,
                }

        if "go" in self.langs and t["go"]:
            specs["go"] = {
                "lang": "go",
                "mode": "release",
                "supports_warm": True,
            }

        if "blood" in self.langs and t["blood"]:
            for mode in ("dev", "release"):
                specs[f"blood-{mode}"] = {
                    "lang": "blood",
                    "mode": mode,
                    "supports_warm": True,
                }

        return specs

    def slot_paths(self, variant: str, workload: str) -> tuple[str, str, str, str]:
        slot_id = f"{variant}-{workload}"
        slot_dir = os.path.join(self.caches_dir, slot_id)
        stage_dir = os.path.join(self.stage_dir, slot_id)
        out_bin = os.path.join(self.bins_dir, f"{variant}_{workload}")
        return slot_id, slot_dir, stage_dir, out_bin

    def prepare_build(
        self, variant: str, spec: dict[str, Any], workload: str, *, cold: bool
    ) -> tuple[list[str], str, dict[str, str], Callable[[], None] | None, str, str]:
        slot_id, slot_dir, stage_dir, out_bin = self.slot_paths(variant, workload)
        os.makedirs(slot_dir, exist_ok=True)
        cwd, src = stage_workload(spec["lang"], workload, stage_dir, cold=cold)
        if cold and os.path.exists(out_bin):
            os.remove(out_bin)

        t = self.tools
        post: Callable[[], None] | None = None
        if variant.startswith("c-"):
            env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=cold)
            cmd = [t["clang"], *spec["flags"], src, "-lm", "-o", out_bin]
        elif variant.startswith("rustc-"):
            env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=cold)
            cmd = [t["rustc"], *spec["flags"], src, "-o", out_bin]
        elif variant.startswith("cargo-"):
            release = spec["mode"] == "release"
            env, tdir = self.build_env_cargo(slot_dir, cold=cold, release=release)
            cmd = [t["cargo"], "build", "--quiet", "--offline"] + (["--release"] if release else [])
            prof = "release" if release else "debug"
            produced = os.path.join(tdir, prof, workload)

            def _copy(p: str = produced, o: str = out_bin) -> None:
                shutil.copy2(p, o)

            post = _copy
        elif variant == "go":
            env = self.build_env_go(slot_dir, cold=cold)
            cmd = [t["go"], "build", "-o", out_bin, "."]
        elif variant.startswith("blood-"):
            env, db = self.build_env_blood(slot_dir, cold=cold)
            flag = "--release" if spec["mode"] == "release" else "--dev"
            cmd = [t["blood"], "--db", db, "build", f"{workload}.main", flag, "-o", out_bin]
        else:
            raise ValueError(f"unknown variant: {variant}")

        return cmd, cwd, env, post, src, out_bin

    def verify_golden(self, variant: str, workload: str, out_bin: str) -> None:
        _, _, stdout = timed_run([out_bin], core=self.args.core, work_dir=self.work_dir)
        want = GOLDEN[workload]
        if stdout != want:
            raise RuntimeError(f"GOLDEN MISMATCH {variant}/{workload}: got {stdout!r}, want {want!r}")

    def ensure_primed(self, variant: str, spec: dict[str, Any], workload: str) -> tuple[str, str]:
        slot_id, _, _, out_bin = self.slot_paths(variant, workload)
        if slot_id in self.primed_slots:
            _, _, _, _, src, _ = self.prepare_build(variant, spec, workload, cold=False)
            return src, out_bin
        cmd, cwd, env, post, src, out_bin = self.prepare_build(variant, spec, workload, cold=True)
        timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
        if post:
            post()
        self.verify_golden(variant, workload, out_bin)
        self.primed_slots.add(slot_id)
        return src, out_bin

    def run_cold_mode(self, specs: dict[str, dict[str, Any]], mode: str) -> dict[str, Any]:
        out: dict[str, Any] = {}
        n = self.args.compile_runs
        for variant, spec in specs.items():
            if spec["mode"] != mode:
                continue
            out[variant] = {}
            for w in self.workloads:
                samples: list[float] = []
                rss_list: list[int] = []
                out_bin = ""
                for _ in range(n):
                    cmd, cwd, env, post, _, out_bin = self.prepare_build(variant, spec, w, cold=True)
                    ms, rss, _ = timed_run(
                        cmd,
                        cwd=cwd,
                        env=env,
                        measure_rss=True,
                        gnu_time=self.gnu_time,
                        work_dir=self.work_dir,
                    )
                    if post:
                        post()
                    samples.append(ms)
                    if rss is not None:
                        rss_list.append(rss)
                self.verify_golden(variant, w, out_bin)
                slot_id, _, _, _ = self.slot_paths(variant, w)
                self.primed_slots.add(slot_id)
                raw_b, strip_b = strip_size(out_bin)
                entry = summarize_samples(samples)
                entry["rss_mib"] = round(statistics.median(rss_list) / 1024.0, 2) if rss_list else None
                entry["size_kb"] = round(raw_b / 1024.0, 1)
                entry["stripped_kb"] = round(strip_b / 1024.0, 1)
                out[variant][w] = entry
                rss_s = f"{entry['rss_mib']:.1f}MiB" if entry["rss_mib"] is not None else "n/a"
                log(
                    f"  cold-{mode:7s} {variant:14s} {w:10s} "
                    f"med={entry['median_ms']:8.2f}ms rss={rss_s:>8s} strip={entry['stripped_kb']:6.1f}KB"
                )
        return out

    def run_check(self) -> dict[str, Any]:
        out: dict[str, Any] = {}
        n = self.args.compile_runs
        t = self.tools
        checkers: list[tuple[str, str]] = []
        if "blood" in self.langs and t["blood"]:
            checkers.append(("blood", "blood"))
        if "rust" in self.langs and t["cargo"]:
            checkers.append(("cargo", "rust"))
        if "rust" in self.langs and t["rustc"]:
            checkers.append(("rustc", "rust"))
        if "c" in self.langs and t["clang"]:
            checkers.append(("clang", "c"))

        for tool_name, lang in checkers:
            out[tool_name] = {}
            for w in self.workloads:
                slot_dir = os.path.join(self.caches_dir, f"check-{tool_name}-{w}")
                stage_dir = os.path.join(self.stage_dir, f"check-{tool_name}-{w}")
                samples: list[float] = []
                rss_list: list[int] = []
                for _ in range(n):
                    os.makedirs(slot_dir, exist_ok=True)
                    cwd, src = stage_workload(lang, w, stage_dir, cold=True)
                    if tool_name == "blood":
                        env, db = self.build_env_blood(slot_dir, cold=True)
                        cmd = [t["blood"], "--db", db, "check"]
                    elif tool_name == "cargo":
                        env, _ = self.build_env_cargo(slot_dir, cold=True, release=False)
                        cmd = [t["cargo"], "check", "--quiet", "--offline"]
                    elif tool_name == "rustc":
                        env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=True)
                        rmeta = os.path.join(slot_dir, f"{w}.rmeta")
                        if os.path.exists(rmeta):
                            os.remove(rmeta)
                        cmd = [t["rustc"], "--edition=2024", "--emit=metadata", "-o", rmeta, src]
                    elif tool_name == "clang":
                        env = make_isolated_home(slot_dir, self.base_env, self.orig_home, cold=True)
                        cmd = [t["clang"], "-fsyntax-only", src]
                    else:
                        raise ValueError(tool_name)
                    ms, rss, _ = timed_run(
                        cmd,
                        cwd=cwd,
                        env=env,
                        measure_rss=True,
                        gnu_time=self.gnu_time,
                        work_dir=self.work_dir,
                    )
                    samples.append(ms)
                    if rss is not None:
                        rss_list.append(rss)
                entry = summarize_samples(samples)
                entry["rss_mib"] = round(statistics.median(rss_list) / 1024.0, 2) if rss_list else None
                out[tool_name][w] = entry
                rss_s = f"{entry['rss_mib']:.1f}MiB" if entry["rss_mib"] is not None else "n/a"
                log(f"  check        {tool_name:14s} {w:10s} med={entry['median_ms']:8.2f}ms rss={rss_s:>8s}")
        return out

    def run_warm_noop(self, specs: dict[str, dict[str, Any]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        n = self.args.compile_runs
        for variant, spec in specs.items():
            if not spec["supports_warm"]:
                continue
            out[variant] = {}
            for w in self.workloads:
                self.ensure_primed(variant, spec, w)
                samples: list[float] = []
                for _ in range(n):
                    cmd, cwd, env, _, _, _ = self.prepare_build(variant, spec, w, cold=False)
                    ms, _, _ = timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
                    samples.append(ms)
                entry = summarize_samples(samples)
                out[variant][w] = entry
                log(f"  warm-noop    {variant:14s} {w:10s} med={entry['median_ms']:8.2f}ms")
        return out

    def run_warm_comment_edit(self, specs: dict[str, dict[str, Any]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        n = self.args.compile_runs
        for variant, spec in specs.items():
            if not spec["supports_warm"]:
                continue
            out[variant] = {}
            for w in self.workloads:
                src, out_bin = self.ensure_primed(variant, spec, w)
                orig = open(src, "r", encoding="utf-8").read()
                samples: list[float] = []
                try:
                    for i in range(n):
                        write_source_distinct_mtime(src, orig + f"\n// bench-edit-{i}\n")
                        cmd, cwd, env, post, _, _ = self.prepare_build(variant, spec, w, cold=False)
                        ms, _, _ = timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
                        if post:
                            post()
                        samples.append(ms)
                finally:
                    write_source_distinct_mtime(src, orig)
                # Keep slot consistent with clean source after restoring.
                cmd, cwd, env, post, _, _ = self.prepare_build(variant, spec, w, cold=False)
                timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
                if post:
                    post()
                self.verify_golden(variant, w, out_bin)
                entry = summarize_samples(samples)
                out[variant][w] = entry
                log(f"  warm-comment {variant:14s} {w:10s} med={entry['median_ms']:8.2f}ms")
        return out

    def run_warm_semantic_edit(self, specs: dict[str, dict[str, Any]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        if "hello" not in self.workloads:
            return out
        n = self.args.compile_runs
        w = "hello"
        for variant, spec in specs.items():
            if not spec["supports_warm"]:
                continue
            src, out_bin = self.ensure_primed(variant, spec, w)
            orig = open(src, "r", encoding="utf-8").read()
            samples: list[float] = []
            verified: list[str] = []
            try:
                for i in range(n):
                    edited, expected = apply_semantic_edit(spec["lang"], orig, i)
                    write_source_distinct_mtime(src, edited)
                    cmd, cwd, env, post, _, _ = self.prepare_build(variant, spec, w, cold=False)
                    ms, _, _ = timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
                    if post:
                        post()
                    _, _, got = timed_run([out_bin], core=self.args.core, work_dir=self.work_dir)
                    if got != expected:
                        raise RuntimeError(
                            f"SEMANTIC EDIT MISMATCH {variant}/hello (iter {i}): got {got!r}, want {expected!r}"
                        )
                    samples.append(ms)
                    verified.append(expected)
            finally:
                write_source_distinct_mtime(src, orig)
            cmd, cwd, env, post, _, _ = self.prepare_build(variant, spec, w, cold=False)
            timed_run(cmd, cwd=cwd, env=env, work_dir=self.work_dir)
            if post:
                post()
            self.verify_golden(variant, w, out_bin)
            entry = summarize_samples(samples)
            entry["verified_outputs"] = verified
            out[variant] = {w: entry}
            log(f"  warm-sem     {variant:14s} {w:10s} med={entry['median_ms']:8.2f}ms (verified {len(verified)})")
        return out

    def run_warm_check_build_lint(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "note": "Blood-only hook (blood check -> blood build --dev -> blood lint); large multi-package workspace variant in benches/compile-scale/.",
        }
        if "blood" not in self.langs or not self.tools["blood"]:
            return out
        blood = self.tools["blood"]
        n = self.args.compile_runs
        rows: dict[str, Any] = {}
        for w in self.workloads:
            slot_dir = os.path.join(self.caches_dir, f"wcbl-blood-{w}")
            stage_dir = os.path.join(self.stage_dir, f"wcbl-blood-{w}")
            out_bin = os.path.join(self.bins_dir, f"wcbl_blood_{w}")
            os.makedirs(slot_dir, exist_ok=True)
            cwd, _ = stage_workload("blood", w, stage_dir, cold=True)
            env, db = self.build_env_blood(slot_dir, cold=True)
            if os.path.exists(out_bin):
                os.remove(out_bin)
            # Prime once outside timed samples.
            timed_run([blood, "--db", db, "check"], cwd=cwd, env=env, work_dir=self.work_dir)
            timed_run(
                [blood, "--db", db, "build", f"{w}.main", "--dev", "-o", out_bin],
                cwd=cwd,
                env=env,
                work_dir=self.work_dir,
            )
            timed_run([blood, "--db", db, "lint"], cwd=cwd, env=env, work_dir=self.work_dir)
            self.verify_golden("blood-dev", w, out_bin)

            c_ms, b_ms, l_ms, tot_ms = [], [], [], []
            for _ in range(n):
                t_c, _, _ = timed_run([blood, "--db", db, "check"], cwd=cwd, env=env, work_dir=self.work_dir)
                t_b, _, _ = timed_run(
                    [blood, "--db", db, "build", f"{w}.main", "--dev", "-o", out_bin],
                    cwd=cwd,
                    env=env,
                    work_dir=self.work_dir,
                )
                t_l, _, _ = timed_run([blood, "--db", db, "lint"], cwd=cwd, env=env, work_dir=self.work_dir)
                c_ms.append(t_c)
                b_ms.append(t_b)
                l_ms.append(t_l)
                tot_ms.append(t_c + t_b + t_l)

            rows[w] = {
                "check_ms": round(statistics.median(c_ms), 3),
                "build_ms": round(statistics.median(b_ms), 3),
                "lint_ms": round(statistics.median(l_ms), 3),
                "total_ms": round(statistics.median(tot_ms), 3),
                "samples": {
                    "check_ms": [round(x, 3) for x in c_ms],
                    "build_ms": [round(x, 3) for x in b_ms],
                    "lint_ms": [round(x, 3) for x in l_ms],
                    "total_ms": [round(x, 3) for x in tot_ms],
                },
            }
            log(
                f"  warm-cbl     {'blood-dev':14s} {w:10s} "
                f"check={rows[w]['check_ms']:7.2f}ms build={rows[w]['build_ms']:7.2f}ms "
                f"lint={rows[w]['lint_ms']:7.2f}ms total={rows[w]['total_ms']:7.2f}ms"
            )
        out["blood-dev"] = rows
        return out

    def run_runtime(self, specs: dict[str, dict[str, Any]]) -> dict[str, Any]:
        rt_workloads = [w for w in RUNTIME_WORKLOADS if w in self.workloads]
        if not rt_workloads or self.args.runs <= 0 or self.args.skip_runtime:
            return {}
        rt_keys = [
            k for k in ("c-release", "rustc-release", "go", "blood-release", "blood-dev") if k in specs
        ]
        if not rt_keys:
            return {}
        for k in rt_keys:
            sp = specs[k]
            for w in rt_workloads:
                _, out_bin = self.ensure_primed(k, sp, w)
                # 1 warmup run pinned to core.
                timed_run([out_bin], core=self.args.core, work_dir=self.work_dir)

        samples = {w: {k: [] for k in rt_keys} for w in rt_workloads}
        for r in range(self.args.runs):
            order = rt_keys if r % 2 == 0 else list(reversed(rt_keys))
            for w in rt_workloads:
                for k in order:
                    _, _, _, out_bin = self.slot_paths(k, w)
                    ms, _, _ = timed_run([out_bin], core=self.args.core, work_dir=self.work_dir)
                    samples[w][k].append(ms)

        out: dict[str, Any] = {}
        for w in rt_workloads:
            out[w] = {}
            for k in rt_keys:
                entry = summarize_samples(samples[w][k])
                out[w][k] = entry
                log(
                    f"  runtime      {k:14s} {w:10s} "
                    f"med={entry['median_ms']:8.2f}ms (min={entry['min_ms']:.2f}, max={entry['max_ms']:.2f})"
                )
        return out


def parse_csv(raw: str, allowed: tuple[str, ...], flag: str) -> list[str]:
    items = [x.strip() for x in raw.split(",") if x.strip()]
    if not items:
        raise SystemExit(f"error: {flag} must not be empty")
    seen: list[str] = []
    for item in items:
        if item not in allowed:
            raise SystemExit(f"error: unknown value {item!r} for {flag} (allowed: {', '.join(allowed)})")
        if item not in seen:
            seen.append(item)
    return seen


def read_loadavg() -> list[str]:
    if os.path.exists("/proc/loadavg"):
        return open("/proc/loadavg", "r", encoding="utf-8").read().strip().split()[:3]
    try:
        return [f"{v:.2f}" for v in os.getloadavg()]
    except OSError:
        return []


def detect_cpu_model() -> str:
    if shutil.which("lscpu"):
        model = sh_first_line(
            ["sh", "-c", "lscpu 2>/dev/null | awk -F: '/Model name/{gsub(/^ +/,\"\",$2); print $2; exit}'"]
        )
        if model:
            return model
    if platform.system() == "Darwin" and shutil.which("sysctl"):
        model = sh_first_line(["sysctl", "-n", "machdep.cpu.brand_string"])
        if model:
            return model
    return platform.processor() or "unknown"


def main() -> int:
    ap = argparse.ArgumentParser(description="Cross-language compile-time & workflow benchmark runner.")
    ap.add_argument("--runs", type=int, default=5, help="Interleaved runtime rounds (0 skips runtime; default: 5)")
    ap.add_argument("--compile-runs", type=int, default=3, help="Compile iterations per workflow (default: 3)")
    ap.add_argument("--core", type=int, default=2, help="CPU core for taskset during runtime runs (default: 2)")
    ap.add_argument("--blood", default=None, help="Path to blood compiler binary (default: $BLOOD or PATH)")
    ap.add_argument("--blood-std", default=None, help="Path to blood std-store directory")
    ap.add_argument("--cpu-target", default=None, help="Target CPU (default: $BLOOD_CPU or x86-64-v3)")
    ap.add_argument("--workflows", default=",".join(ALL_WORKFLOWS), help="Comma-separated workflows to run")
    ap.add_argument("--workloads", default=",".join(ALL_WORKLOADS), help="Comma-separated workloads to run")
    ap.add_argument("--langs", default=",".join(ALL_LANGS), help="Comma-separated languages (blood,c,go,rust)")
    ap.add_argument("--skip-runtime", action="store_true", help="Skip timed runtime execution phase")
    ap.add_argument("--out", default=DEFAULT_OUT, help="Output JSON path, or '-' for stdout")
    ap.add_argument("--work-dir", default=WORK_ROOT, help="Scratch directory for staged copies and caches")
    args = ap.parse_args()

    if args.compile_runs < 1:
        raise SystemExit("error: --compile-runs must be >= 1")
    if args.runs < 0:
        raise SystemExit("error: --runs must be >= 0")

    runner = Runner(args)
    specs = runner.variants()
    if not specs:
        raise SystemExit("error: no matching compilers found on PATH")

    load_before = read_loadavg()
    wf_results: dict[str, Any] = {}

    for wf in runner.workflows:
        log(f"=== WORKFLOW: {wf} ===")
        if wf == "cold-dev":
            wf_results[wf] = runner.run_cold_mode(specs, "dev")
        elif wf == "cold-release":
            wf_results[wf] = runner.run_cold_mode(specs, "release")
        elif wf == "check":
            wf_results[wf] = runner.run_check()
        elif wf == "warm-noop":
            wf_results[wf] = runner.run_warm_noop(specs)
        elif wf == "warm-comment-edit":
            wf_results[wf] = runner.run_warm_comment_edit(specs)
        elif wf == "warm-semantic-edit":
            wf_results[wf] = runner.run_warm_semantic_edit(specs)
        elif wf == "warm-check-build-lint":
            wf_results[wf] = runner.run_warm_check_build_lint()

    runtime_results: dict[str, Any] = {}
    if not args.skip_runtime and args.runs > 0:
        log("=== RUNTIME ===")
        runtime_results = runner.run_runtime(specs)

    load_after = read_loadavg()

    loc = {
        "blood": {w: count_loc(os.path.join(ROOT, "langs", "blood", w, "main.blood")) for w in ALL_WORKLOADS},
        "c": {w: count_loc(os.path.join(ROOT, "langs", "c", f"{w}.c")) for w in ALL_WORKLOADS},
        "go": {w: count_loc(os.path.join(ROOT, "langs", "go", w, "main.go")) for w in ALL_WORKLOADS},
        "rust": {w: count_loc(os.path.join(ROOT, "langs", "rust", w, "src", "main.rs")) for w in ALL_WORKLOADS},
    }

    payload = {
        "schema": "blood-compile-time.v1",
        "timestamp": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "system": {
            "os": platform.system(),
            "release": platform.release(),
            "arch": platform.machine(),
            "cpu": detect_cpu_model(),
            "cpu_count": os.cpu_count(),
            "cpu_target": runner.cpu_target,
            "load_before": load_before,
            "load_after": load_after,
            "gnu_time_rss": runner.gnu_time,
        },
        "config": {
            "runs": args.runs,
            "compile_runs": args.compile_runs,
            "core": args.core,
            "workflows": runner.workflows,
            "workloads": runner.workloads,
            "langs": runner.langs,
            "skip_runtime": args.skip_runtime,
        },
        "versions": tool_versions(runner.tools),
        "workflows": wf_results,
        "runtime": runtime_results,
        "loc": loc,
    }

    encoded = json.dumps(payload, indent=2, allow_nan=False) + "\n"
    if args.out == "-":
        sys.stdout.write(encoded)
    else:
        out_path = os.path.abspath(args.out)
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        with open(out_path, "w", encoding="utf-8") as fh:
            fh.write(encoded)
        log(f"=== WROTE {out_path} ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())