#!/usr/bin/env python3
"""Deterministic generator for realistic Ninja build workloads.

Generates:
  - 50k: 50,000-edge manifest (parse + `-t targets all` / `-n` benchmark)
  - 2k:  2,000-edge live tree (warm no-op `stat` + incremental benchmark)
  - 200: 200-edge live tree (incremental build parity test)
"""
import os
import sys


def write_file(path: str, content: str) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)


def gen_tree(out_dir: str, n_cc: int, n_ar: int, n_link: int, n_extra: int, n_mods: int,
             real_cmds: bool, create_sources: bool) -> None:
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(os.path.join(out_dir, "sub"), exist_ok=True)

    if real_cmds:
        common = """# Generated common rules (live tree)
builddir = build
srcdir = src
cflags = -O2 -Wall -Wextra -I$srcdir/common
defines = -DBUILD_MODE=1

pool link_pool
  depth = 4

rule gen_hdr
  command = cp $in $out
  description = GEN $out

rule cc
  command = cp $in $out
  description = CC $out

rule ar
  command = cat $in > $out
  description = AR $out

rule link
  command = cat $in > $out
  description = LINK $out
  pool = link_pool
"""
    else:
        common = """# Generated common rules (parse benchmark)
ninja_required_version = 1.5
builddir = build
srcdir = src
cc = clang
cxx = clang++
ar = ar
common_inc = -I$srcdir/common -I${builddir}/gen
cflags = -O3 -march=x86-64-v3 -Wall -Wextra -std=c11 $
    $common_inc -fvisibility=hidden
cxxflags = -O3 -march=x86-64-v3 -Wall -Wextra -std=c++17 $
    $common_inc -fno-exceptions -fno-rtti
ldflags = -O3 -march=x86-64-v3 -pthread
defines = -DBENCH_VERSION=1 -DNDEBUG

pool link_pool
  depth = 4

rule gen_hdr
  command = sed -e 's/@VER@/1/' $in > $out
  description = GEN $out

rule cc
  command = $cc $cflags $defines -MMD -MF $out.d -c $in -o $out
  description = CC $out

rule cxx
  command = $cxx $cxxflags $defines -MMD -MF $out.d -c $in -o $out
  description = CXX $out

rule ar
  command = rm -f $out && $ar rcs $out $in
  description = AR $out

rule link
  command = $cxx $ldflags $in -o $out
  description = LINK $out
  pool = link_pool
"""
    write_file(os.path.join(out_dir, "common.ninja"), common)

    extra_lines = [
        "# Scoped subninja module",
        "defines = -DEXTRA_MODULE=1 -DNDEBUG",
        "sub_dir = sub",
        "",
    ]
    extra_objs = []
    for i in range(n_extra):
        src = f"$sub_dir/extra_{i:02d}.c"
        obj = f"$builddir/obj/sub/extra_{i:02d}.o"
        extra_lines.append(f"build {obj}: cc {src} | $srcdir/common/defs.h || $builddir/gen/config.h")
        extra_objs.append(obj)
        if create_sources:
            write_file(os.path.join(out_dir, "sub", f"extra_{i:02d}.c"), f"int extra_{i}(void) {{ return {i}; }}\n")
    write_file(os.path.join(out_dir, "sub", "extra.ninja"), "\n".join(extra_lines) + "\n")

    if create_sources:
        write_file(os.path.join(out_dir, "src", "config.h.in"), "#define CONFIG_VER 1\n")
        write_file(os.path.join(out_dir, "src", "common", "defs.h"), "#define COMMON_OK 1\n")
        for m in range(n_mods):
            write_file(os.path.join(out_dir, "src", f"mod_{m:03d}", "mod.h"), f"#define MOD_{m} {m}\n")

    lines = [
        "# Generated top-level build.ninja",
        "include common.ninja",
        "",
        "build $builddir/gen/config.h: gen_hdr $srcdir/config.h.in",
        "",
    ]

    objs = []
    for i in range(n_cc):
        m = i % n_mods
        fidx = i // n_mods
        is_cxx = (not real_cmds) and (i % 5 == 0)
        ext = "cc" if is_cxx else "c"
        rule = "cxx" if is_cxx else "cc"
        src = f"$srcdir/mod_{m:03d}/unit_{fidx:04d}.{ext}"
        obj = f"$builddir/obj/mod_{m:03d}/unit_{fidx:04d}.o"
        lines.append(
            f"build {obj}: {rule} {src} | $srcdir/mod_{m:03d}/mod.h $srcdir/common/defs.h || $builddir/gen/config.h"
        )
        if i % 5 == 0:
            lines.append(f"  defines = -DMOD_ID={m} -DUNIT_ID={i}")
        objs.append(obj)
        if create_sources:
            write_file(
                os.path.join(out_dir, "src", f"mod_{m:03d}", f"unit_{fidx:04d}.{ext}"),
                f"int unit_{i}(void) {{ return {i}; }}\n",
            )

    lines.append("")
    libs = []
    base = len(objs) // n_ar
    rem = len(objs) % n_ar
    pos = 0
    for a in range(n_ar):
        cnt = base + (1 if a < rem else 0)
        chunk = objs[pos:pos + cnt]
        pos += cnt
        lib = f"$builddir/lib/libmod_{a:03d}.a"
        libs.append(lib)
        if len(chunk) <= 8:
            lines.append(f"build {lib}: ar " + " ".join(chunk))
        else:
            lines.append(f"build {lib}: ar $")
            for k in range(0, len(chunk), 8):
                part = " ".join(chunk[k:k + 8])
                if k + 8 < len(chunk):
                    lines.append(f"    {part} $")
                else:
                    lines.append(f"    {part}")

    lines.append("")
    bins = []
    lbase = len(libs) // n_link
    lrem = len(libs) % n_link
    lpos = 0
    for b in range(n_link):
        cnt = lbase + (1 if b < lrem else 0)
        chunk = libs[lpos:lpos + cnt]
        lpos += cnt
        exe = f"$builddir/bin/app_{b:02d}"
        bins.append(exe)
        if len(chunk) <= 8:
            lines.append(f"build {exe}: link " + " ".join(chunk))
        else:
            lines.append(f"build {exe}: link $")
            for k in range(0, len(chunk), 8):
                part = " ".join(chunk[k:k + 8])
                if k + 8 < len(chunk):
                    lines.append(f"    {part} $")
                else:
                    lines.append(f"    {part}")

    lines.append("")
    lines.append("subninja sub/extra.ninja")
    lines.append("")
    all_deps = bins + extra_objs
    lines.append("build all: phony " + " ".join(all_deps))
    lines.append("default all")
    lines.append("")

    write_file(os.path.join(out_dir, "build.ninja"), "\n".join(lines))


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("usage: gen_workload.py <50k|2k|200> <out_dir>\n")
        return 2
    mode, out_dir = sys.argv[1], sys.argv[2]
    if mode == "50k":
        # 1 + 49490 + 490 + 8 + 10 + 1 = 50,000
        gen_tree(out_dir, n_cc=49490, n_ar=490, n_link=8, n_extra=10, n_mods=100,
                 real_cmds=False, create_sources=False)
    elif mode == "2k":
        # 1 + 1900 + 85 + 3 + 10 + 1 = 2,000
        gen_tree(out_dir, n_cc=1900, n_ar=85, n_link=3, n_extra=10, n_mods=20,
                 real_cmds=True, create_sources=True)
    elif mode == "200":
        # 1 + 180 + 12 + 2 + 4 + 1 = 200
        gen_tree(out_dir, n_cc=180, n_ar=12, n_link=2, n_extra=4, n_mods=6,
                 real_cmds=True, create_sources=True)
    else:
        sys.stderr.write(f"unknown mode: {mode}\n")
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())