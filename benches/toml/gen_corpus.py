#!/usr/bin/env python3
"""Deterministic TOML 1.0 corpus generator for benches/toml.

Produces:
  - rich-config.toml   (~3.2 MiB, exercises all 7 TOML 1.0 value types, comments,
                        inline tables, dotted keys, quoted keys, multiline strings,
                        escapes, Unicode, hex/oct/bin ints, finite floats, and all 4
                        RFC 3339 datetime kinds)
  - edit-config.toml   (~400 KiB subset of the same schema for CST edit benchmarks)
  - edit-1.ops         (1 surgical in-place set op)
  - edit-10.ops        (10 surgical in-place set ops)
  - edit-lock-1.ops    (1 surgical in-place set op on locks/zed.Cargo.lock)
  - edit-lock-10.ops   (10 surgical in-place set ops on locks/zed.Cargo.lock)
"""

import hashlib
import os
import random
import sys
from pathlib import Path

REGIONS = ["us-east-1", "us-west-2", "eu-central-1", "ap-northeast-1", "eu-west-1"]
LABELS = [
    "alpha",
    "bravo-node",
    "caf\\u00e9-edge",
    "delta_01",
    "tokyo-\\u6771\\u4eac",
    "rocket-\\U0001f680",
    "quoted\\\"val\\\"here",
    "tab\\tsep\\nline",
]
METHODS = ["GET", "POST", "PUT", "DELETE", "PATCH"]
LITERAL_PATHS = [
    r"C:\srv\cfg\default.toml",
    r"/var/lib/svc/data/shard",
    r"D:\logs\2026\access.log",
    r"/opt/runtime/bin/worker",
]


def gen_rich_toml(num_services: int, seed: int) -> str:
    rng = random.Random(seed)
    out = []
    out.append("# Generated deterministic TOML 1.0 configuration corpus\n")
    out.append("# Exercises tables, inline tables, arrays of tables, all 7 scalar types, and comments.\n\n")
    out.append('title = "Global Fleet Topology"\n')
    out.append("schema_version = 1_004\n")
    out.append("generated_at = 2026-12-19T07:30:00Z # UTC timestamp\n")
    out.append("local_snapshot = 2026-12-19T07:30:00.250000\n")
    out.append("effective_date = 2026-12-19\n")
    out.append("maintenance_time = 03:15:30.5\n")
    out.append("dry_run = false\n")
    out.append("max_i64 = 9_223_372_036_854_775_807\n")
    out.append("min_i64 = -9_223_372_036_854_775_808\n")
    out.append("neg_zero = -0.0\n")
    out.append("pos_zero = 0.0\n")
    out.append("global_ratio = 3.141592653589793\n")
    out.append("net.tls.min_version = \"1.3\"\n")
    out.append("net.tls.strict = true\n")
    out.append("\"dotted.root.key\" = \"value-with-dot-key\"\n")
    out.append("'literal.root.key' = 'raw\\\\no\\\\escape'\n\n")

    out.append("[defaults]\n")
    out.append("banner = \"\"\"\n")
    out.append("Fleet controller configuration (strict TOML 1.0).\n")
    out.append("Line two with \\\"quotes\\\" and unicode: caf\\u00e9.\n")
    out.append("\"\"\"\n")
    out.append("raw_script = '''\n")
    out.append("set -eu\n")
    out.append("grep -E '^\\[service' \"$1\"\n")
    out.append("'''\n")
    out.append("retry_backoff_ms = [10, 25, 50, 100, 250, 500, 1_000]\n")
    out.append("weights = [0.1, 0.25, 0.5, 1.0, 2.5e2, -3.75e-4]\n")
    out.append("flags = [true, false, true, true, false]\n\n")

    for i in range(num_services):
        reg = REGIONS[i % len(REGIONS)]
        lbl = LABELS[i % len(LABELS)]
        lit = LITERAL_PATHS[i % len(LITERAL_PATHS)]
        port = 8000 + (i % 2000)
        replicas = 1 + rng.randint(0, 31)
        mem_mb = 256 * (1 + rng.randint(0, 63))
        cpu = round(0.125 * rng.randint(1, 128), 6)
        err_rate = float(f"{rng.uniform(1e-5, 0.05):.6e}")
        enabled = "true" if (i + rng.randint(0, 1)) % 2 == 0 else "false"
        hex_mask = f"0x{rng.getrandbits(32):08x}"
        oct_mode = f"0o{0o600 + (i % 8) * 0o10 + (i % 8):03o}"
        bin_bits = f"0b{rng.getrandbits(12):012b}"
        neg_off = -rng.randint(1, 1_000_000)
        day = 1 + (i % 28)
        hour = i % 24
        minute = (i * 7) % 60
        sec = (i * 13) % 60

        out.append(f"# Service shard {i:04d} in {reg}\n")
        out.append(f"[svc.s{i:04d}]\n")
        out.append(f'name = "svc-{i:04d}-{reg}" # primary identifier\n')
        out.append(f'label = "{lbl}"\n')
        out.append(f"config_path = '{lit}'\n")
        out.append(f"port = {port} # listen port\n")
        out.append(f"replicas = {replicas}\n")
        out.append(f"memory_mb = {mem_mb:_d}\n")
        out.append(f"offset_ns = {neg_off}\n")
        out.append(f"mask = {hex_mask}\n")
        out.append(f"mode = {oct_mode}\n")
        out.append(f"caps_bits = {bin_bits}\n")
        out.append(f"cpu_cores = {cpu}\n")
        out.append(f"error_budget = {err_rate}\n")
        out.append(f"enabled = {enabled}\n")
        out.append(f"created = 2026-{(i % 12) + 1:02d}-{day:02d}T{hour:02d}:{minute:02d}:{sec:02d}+02:00\n")
        out.append(f"window_start = {hour:02d}:{minute:02d}:00\n")
        out.append(
            f'endpoint = {{ host = "10.{(i >> 8) & 255}.{i & 255}.10", port = {port}, tls = {enabled}, weight = {round(0.05 + (i % 20) * 0.05, 2)} }}\n'
        )
        out.append(f'tags = ["{reg}", "tier-{i % 4}", "gen-{i % 10}", "v{(i % 5) + 1}.0"]\n')
        out.append(f"limits = [{replicas}, {mem_mb}, {port}, {neg_off}]\n")
        out.append(f'"k.{i}.meta" = "meta-{i:04d}"\n')
        out.append(f"health.interval_s = {5 + (i % 55)}\n")
        out.append(f"health.timeout_ms = {200 + (i % 800)}\n\n")

        # 2 routes per service as [[svc.sXXXX.route]]
        for r in range(2):
            m = METHODS[(i + r) % len(METHODS)]
            out.append(f"[[svc.s{i:04d}.route]]\n")
            out.append(f'path = "/api/v{r + 1}/items/{i % 97}"\n')
            out.append(f'method = "{m}"\n')
            out.append(f"cache_ttl = {30 * (r + 1 + (i % 6))}\n")
            out.append(f"rate_limit = {{ rps = {100 * (r + 1)}, burst = {250 * (r + 1)} }}\n\n")

    return "".join(out)


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    h.update(p.read_bytes())
    return h.hexdigest()


def main() -> int:
    out_dir = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("data")
    out_dir.mkdir(parents=True, exist_ok=True)

    # ~4200 services -> ~3.3 MiB
    rich = gen_rich_toml(4200, seed=20261219)
    rich_path = out_dir / "rich-config.toml"
    rich_path.write_bytes(rich.encode("utf-8"))

    # ~500 services -> ~400 KiB for fast CST edit benchmarks
    edit_cfg = gen_rich_toml(500, seed=20261220)
    edit_path = out_dir / "edit-config.toml"
    edit_path.write_bytes(edit_cfg.encode("utf-8"))

    (out_dir / "edit-1.ops").write_text(
        "set\tsvc.s0250.port\t9443\n",
        encoding="utf-8",
    )
    ops10 = []
    for k in range(10):
        idx = 20 + k * 45
        ops10.append(f"set\tsvc.s{idx:04d}.port\t{19000 + k}\n")
    (out_dir / "edit-10.ops").write_text("".join(ops10), encoding="utf-8")

    (out_dir / "edit-lock-1.ops").write_text(
        'set\tpackage[500].version\t"99.0.0"\n',
        encoding="utf-8",
    )
    lock_ops10 = []
    for k in range(10):
        idx = 10 + k * 100
        lock_ops10.append(f'set\tpackage[{idx}].version\t"99.{k}.0"\n')
    (out_dir / "edit-lock-10.ops").write_text("".join(lock_ops10), encoding="utf-8")

    for name in [
        "rich-config.toml",
        "edit-config.toml",
        "edit-1.ops",
        "edit-10.ops",
        "edit-lock-1.ops",
        "edit-lock-10.ops",
    ]:
        p = out_dir / name
        print(f"{sha256_file(p)}  {name}  ({p.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())