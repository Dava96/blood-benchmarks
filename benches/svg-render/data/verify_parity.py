#!/usr/bin/env python3
"""Pure-Python RGBA8 PNG decoder and gated pixel parity checker (straight & premultiplied)."""
import argparse
import json
import math
import os
import struct
import sys
import zlib

# Per-scene minimum premultiplied PSNR (dB) and % pixels with max channel diff <= 4.
# Thresholds sit ~1.5-2 dB / ~1.5 percentage points below verified bsvg vs resvg 0.51.0 baselines.
SCENE_THRESHOLDS = {
    "tiger-1024": {"min_psnr_db": 39.5, "min_le4_pct": 94.5},
    "tiger-2048": {"min_psnr_db": 40.5, "min_le4_pct": 96.5},
    "icons-grid": {"min_psnr_db": 38.0, "min_le4_pct": 88.5},
    "curves-stress": {"min_psnr_db": 47.5, "min_le4_pct": 99.0},
    "tiger-style": {"min_psnr_db": 36.5, "min_le4_pct": 93.0},
}
DEFAULT_THRESHOLD = {"min_psnr_db": 35.0, "min_le4_pct": 85.0}


def infer_scene(path_a: str, path_b: str) -> str | None:
    joined = (os.path.basename(path_a) + " " + os.path.basename(path_b)).lower()
    for key in ("tiger-2048", "tiger-1024", "tiger-style", "icons-grid", "curves-stress"):
        if key in joined:
            return key
    return None


def paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png(path: str):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: invalid PNG signature")
    pos = 8
    w = h = bd = col = 0
    idat = bytearray()
    while pos + 12 <= len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        if length > 0x7FFF_FFFF or pos + 12 + length > len(data):
            raise ValueError(f"{path}: invalid chunk length {length} at offset {pos}")
        ctype = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        crc_got = struct.unpack(">I", data[pos + 8 + length:pos + 12 + length])[0]
        crc_exp = zlib.crc32(data[pos + 4:pos + 8 + length]) & 0xFFFFFFFF
        if crc_got != crc_exp:
            raise ValueError(f"{path}: CRC mismatch in chunk {ctype!r}")
        if ctype == b"IHDR":
            w, h, bd, col, comp, flt, inter = struct.unpack(">IIBBBBB", body)
            if bd != 8 or comp != 0 or flt != 0 or inter != 0:
                raise ValueError(f"{path}: unsupported IHDR ({bd},{col},{comp},{flt},{inter})")
        elif ctype == b"IDAT":
            idat.extend(body)
        elif ctype == b"IEND":
            break
        pos += 12 + length
    bpp = {2: 3, 6: 4}.get(col)
    if bpp is None:
        raise ValueError(f"{path}: unsupported color type {col}")
    raw = zlib.decompress(bytes(idat))
    stride = w * bpp
    expected = (stride + 1) * h
    if len(raw) != expected:
        raise ValueError(f"{path}: expected {expected} raw bytes, got {len(raw)}")
    out = bytearray(stride * h)
    prev = bytearray(stride)
    for y in range(h):
        row_start = y * (stride + 1)
        ftype = raw[row_start]
        src = raw[row_start + 1:row_start + 1 + stride]
        dst = bytearray(stride)
        if ftype == 0:
            dst[:] = src
        elif ftype == 1:
            for i in range(stride):
                left = dst[i - bpp] if i >= bpp else 0
                dst[i] = (src[i] + left) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                dst[i] = (src[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = dst[i - bpp] if i >= bpp else 0
                dst[i] = (src[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = dst[i - bpp] if i >= bpp else 0
                up = prev[i]
                ul = prev[i - bpp] if i >= bpp else 0
                dst[i] = (src[i] + paeth(left, up, ul)) & 0xFF
        else:
            raise ValueError(f"{path}: bad filter {ftype} at row {y}")
        out[y * stride:(y + 1) * stride] = dst
        prev = dst
    if bpp == 3:
        rgba = bytearray(w * h * 4)
        for i in range(w * h):
            rgba[i * 4:i * 4 + 3] = out[i * 3:i * 3 + 3]
            rgba[i * 4 + 3] = 255
        return w, h, bytes(rgba)
    return w, h, bytes(out)


def compare(
    path_a: str,
    path_b: str,
    as_json: bool = False,
    scene: str | None = None,
    min_psnr: float | None = None,
    min_le4: float | None = None,
) -> int:
    wa, ha, a = decode_png(path_a)
    wb, hb, b = decode_png(path_b)
    if (wa, ha) != (wb, hb):
        print(f"DIMENSION MISMATCH: {wa}x{ha} vs {wb}x{hb}", file=sys.stderr)
        return 1
    npix = wa * ha
    s_abs = s_sq = s_max = s_eq = s_le2 = s_le4 = 0
    p_abs = p_sq = p_max = p_eq = p_le2 = p_le4 = 0
    for i in range(0, npix * 4, 4):
        ra, ga, ba, aa = a[i], a[i + 1], a[i + 2], a[i + 3]
        rb, gb, bb, ab = b[i], b[i + 1], b[i + 2], b[i + 3]
        d0 = abs(ra - rb)
        d1 = abs(ga - gb)
        d2 = abs(ba - bb)
        d3 = abs(aa - ab)
        s_abs += d0 + d1 + d2 + d3
        s_sq += d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3
        md = max(d0, d1, d2, d3)
        if md > s_max:
            s_max = md
        if md == 0:
            s_eq += 1
        if md <= 2:
            s_le2 += 1
        if md <= 4:
            s_le4 += 1

        p0 = abs((ra * aa + 127) // 255 - (rb * ab + 127) // 255)
        p1 = abs((ga * aa + 127) // 255 - (gb * ab + 127) // 255)
        p2 = abs((ba * aa + 127) // 255 - (bb * ab + 127) // 255)
        p_abs += p0 + p1 + p2 + d3
        p_sq += p0 * p0 + p1 * p1 + p2 * p2 + d3 * d3
        mp = max(p0, p1, p2, d3)
        if mp > p_max:
            p_max = mp
        if mp == 0:
            p_eq += 1
        if mp <= 2:
            p_le2 += 1
        if mp <= 4:
            p_le4 += 1

    nch = npix * 4
    s_mae = s_abs / nch
    s_rmse = math.sqrt(s_sq / nch)
    s_psnr = 999.0 if s_rmse == 0.0 else 20.0 * math.log10(255.0 / s_rmse)
    p_mae = p_abs / nch
    p_rmse = math.sqrt(p_sq / nch)
    p_psnr = 999.0 if p_rmse == 0.0 else 20.0 * math.log10(255.0 / p_rmse)
    p_le4_pct = 100.0 * p_le4 / npix

    resolved_scene = scene or infer_scene(path_a, path_b) or "default"
    base_thr = SCENE_THRESHOLDS.get(resolved_scene, DEFAULT_THRESHOLD)
    req_psnr = base_thr["min_psnr_db"] if min_psnr is None else min_psnr
    req_le4 = base_thr["min_le4_pct"] if min_le4 is None else min_le4

    failures = []
    if p_psnr < req_psnr:
        failures.append(f"premul PSNR {p_psnr:.2f} dB < {req_psnr:.2f} dB")
    if p_le4_pct < req_le4:
        failures.append(f"premul le4 {p_le4_pct:.3f}% < {req_le4:.3f}%")
    passed = len(failures) == 0

    res = {
        "width": wa,
        "height": ha,
        "straight": {
            "mae": round(s_mae, 4),
            "rmse": round(s_rmse, 4),
            "psnr_db": round(s_psnr, 2),
            "max_diff": s_max,
            "exact_pct": round(100.0 * s_eq / npix, 3),
            "le2_pct": round(100.0 * s_le2 / npix, 3),
            "le4_pct": round(100.0 * s_le4 / npix, 3),
        },
        "premul": {
            "mae": round(p_mae, 4),
            "rmse": round(p_rmse, 4),
            "psnr_db": round(p_psnr, 2),
            "max_diff": p_max,
            "exact_pct": round(100.0 * p_eq / npix, 3),
            "le2_pct": round(100.0 * p_le2 / npix, 3),
            "le4_pct": round(p_le4_pct, 3),
        },
        "gate": {
            "scene": resolved_scene,
            "min_psnr_db": req_psnr,
            "min_le4_pct": req_le4,
            "passed": passed,
            "failures": failures,
        },
    }
    if as_json:
        print(json.dumps(res))
    else:
        status = "PASS" if passed else f"FAIL ({'; '.join(failures)})"
        print(
            f"[{status}] scene={resolved_scene} size={wa}x{ha} "
            f"straight[MAE={s_mae:.4f}/255 RMSE={s_rmse:.4f} PSNR={s_psnr:.2f}dB max={s_max} "
            f"exact={100.0*s_eq/npix:.3f}% le2={100.0*s_le2/npix:.3f}% le4={100.0*s_le4/npix:.3f}%] "
            f"premul[MAE={p_mae:.4f}/255 RMSE={p_rmse:.4f} PSNR={p_psnr:.2f}dB max={p_max} "
            f"exact={100.0*p_eq/npix:.3f}% le2={100.0*p_le2/npix:.3f}% le4={p_le4_pct:.3f}%] "
            f"gate[psnr>={req_psnr:.1f}dB le4>={req_le4:.1f}%]"
        )
    return 0 if passed else 1


def main() -> int:
    parser = argparse.ArgumentParser(description="Gated PNG pixel parity checker.")
    parser.add_argument("a", help="Candidate PNG path")
    parser.add_argument("b", help="Reference PNG path")
    parser.add_argument("--json", action="store_true", help="Emit JSON result")
    parser.add_argument("--scene", choices=sorted(SCENE_THRESHOLDS.keys()), help="Scene threshold preset")
    parser.add_argument("--min-psnr", type=float, default=None, help="Override minimum premul PSNR (dB)")
    parser.add_argument("--min-le4", type=float, default=None, help="Override minimum premul <=4 diff (%)")
    args = parser.parse_args()
    return compare(args.a, args.b, args.json, args.scene, args.min_psnr, args.min_le4)


if __name__ == "__main__":
    sys.exit(main())