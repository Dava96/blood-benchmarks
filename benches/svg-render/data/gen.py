#!/usr/bin/env python3
"""Deterministic SVG corpus generator for benches/svg-render.

Generates:
  - icons-grid.svg    : 20x20 = 400 rich icons at 1024x1024 (transforms, arcs,
                        rounded rects, circles, polygons, strokes, caps/joins,
                        opacity, inline style="", linear gradients, named colors)
  - curves-stress.svg : 5,000 overlapping cubic Bezier paths at 1024x1024 with
                        alternating evenodd/nonzero rules and semi-transparent fills
  - gradients-test.svg: small parity check scene for gradients, arcs, <use>, shapes
"""
import math
import os
import sys


class SplitMix64:
    def __init__(self, seed: int):
        self.state = seed & 0xFFFFFFFFFFFFFFFF

    def next_u64(self) -> int:
        self.state = (self.state + 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
        return z ^ (z >> 31)

    def uniform(self, lo: float, hi: float) -> float:
        return lo + (self.next_u64() / float(1 << 64)) * (hi - lo)

    def randint(self, lo: int, hi: int) -> int:
        return lo + (self.next_u64() % (hi - lo + 1))


PALETTE = [
    "#e63946", "#f4a261", "#e9c46a", "#2a9d8f", "#264653",
    "#3a86ff", "#8338ec", "#ff006e", "#fb5607", "#ffbe0b",
    "#06d6a0", "#118ab2", "#073b4c", "#ef476f", "#ffd166",
    "coral", "steelblue", "mediumseagreen", "slateblue", "tomato",
]


def gen_icons_grid(path: str) -> None:
    rng = SplitMix64(0xB576_1C04_2026)
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<!-- Deterministic 20x20 icon grid stress benchmark -->',
        '<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">',
        '  <defs>',
        '    <linearGradient id="bg0" x1="0%" y1="0%" x2="100%" y2="100%">',
        '      <stop offset="0%" stop-color="#1e293b"/>',
        '      <stop offset="100%" stop-color="#0f172a"/>',
        '    </linearGradient>',
        '    <linearGradient id="badge0" x1="0" y1="0" x2="1" y2="1">',
        '      <stop offset="0" stop-color="#38bdf8"/>',
        '      <stop offset="1" stop-color="#6366f1"/>',
        '    </linearGradient>',
        '    <linearGradient id="badge1" x1="0" y1="1" x2="1" y2="0">',
        '      <stop offset="0" stop-color="#fb7185"/>',
        '      <stop offset="0.5" stop-color="#fbbf24"/>',
        '      <stop offset="1" stop-color="#34d399"/>',
        '    </linearGradient>',
        '  </defs>',
        '  <rect x="0" y="0" width="1024" height="1024" fill="url(#bg0)"/>',
    ]
    cell = 1024.0 / 20.0
    caps = ["butt", "round", "square"]
    joins = ["miter", "round", "bevel"]
    for row in range(20):
        for col in range(20):
            cx = col * cell + cell * 0.5
            cy = row * cell + cell * 0.5
            rot = rng.uniform(-12.0, 12.0)
            sc = rng.uniform(0.82, 0.98)
            c1 = PALETTE[rng.randint(0, len(PALETTE) - 1)]
            c2 = PALETTE[rng.randint(0, len(PALETTE) - 1)]
            c3 = PALETTE[rng.randint(0, len(PALETTE) - 1)]
            op = rng.uniform(0.75, 1.0)
            kind = (row * 20 + col) % 8
            cap = caps[(row + col) % 3]
            join = joins[(row * 3 + col) % 3]
            grad_id = "badge0" if (row + col) % 2 == 0 else "badge1"
            lines.append(
                f'  <g transform="translate({cx:.2f},{cy:.2f}) rotate({rot:.2f}) scale({sc:.3f})">'
            )
            # Rounded card background
            lines.append(
                f'    <rect x="-21" y="-21" width="42" height="42" rx="8" ry="8" '
                f'fill="url(#{grad_id})" fill-opacity="0.22" stroke="{c1}" stroke-width="1.2" stroke-opacity="{op:.2f}"/>'
            )
            if kind == 0:
                # Gear-like star + inner circle
                pts = []
                for k in range(12):
                    ang = k * math.pi / 6.0
                    r = 14.0 if k % 2 == 0 else 8.5
                    pts.append(f"{r * math.cos(ang):.2f},{r * math.sin(ang):.2f}")
                lines.append(f'    <polygon points="{" ".join(pts)}" fill="{c1}" fill-opacity="{op:.2f}" stroke="#fff" stroke-width="1" stroke-linejoin="{join}"/>')
                lines.append(f'    <circle cx="0" cy="0" r="4.2" fill="#0f172a" stroke="{c2}" stroke-width="1.4"/>')
            elif kind == 1:
                # Arc gauge + needle
                lines.append(f'    <path d="M-12 6A13.5 13.5 0 1112 6" style="fill:none;stroke:{c1};stroke-width:3.2;stroke-linecap:{cap}"/>')
                lines.append(f'    <path d="M-12 6A13.5 13.5 0 014 -12.8" fill="none" stroke="{c2}" stroke-width="3.2" stroke-linecap="{cap}"/>')
                lines.append(f'    <line x1="0" y1="4" x2="6" y2="-6" stroke="#f8fafc" stroke-width="2" stroke-linecap="round"/>')
                lines.append(f'    <circle cx="0" cy="4" r="2.6" fill="{c3}"/>')
            elif kind == 2:
                # Cloud using cubic Beziers + arcs
                lines.append(
                    f'    <path d="M-11 9h21a6 6 0 001.2-11.88A8.5 8.5 0 00-5.2-5.5 6.8 6.8 0 00-11 9z" '
                    f'fill="{c2}" fill-opacity="{op:.2f}" stroke="{c1}" stroke-width="1.5" stroke-linejoin="{join}"/>'
                )
                lines.append(f'    <path d="M-5 13l-2 4m7-4l-2 4m7-4l-2 4" fill="none" stroke="{c3}" stroke-width="1.6" stroke-linecap="round"/>')
            elif kind == 3:
                # Shield with checkmark (inline style + smooth cubic)
                lines.append(
                    f'    <path d="M0-14L12-9v7c0 7.5-5.1 13.4-12 16-6.9-2.6-12-8.5-12-16v-7z" '
                    f'style="fill:{c1};fill-opacity:{op:.2f};stroke:{c2};stroke-width:1.4;stroke-linejoin:{join}"/>'
                )
                lines.append(f'    <polyline points="-5,0 -1,4 6,-4" fill="none" stroke="#fff" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/>')
            elif kind == 4:
                # Heart with smooth cubic curves
                lines.append(
                    f'    <path d="M0 12C-14 3-15-9-7.5-12.2-3.5-13.9 0-10.5 0-8c0-2.5 3.5-5.9 7.5-4.2C15-9 14 3 0 12z" '
                    f'fill="{c3}" fill-opacity="{op:.2f}" stroke="{c1}" stroke-width="1.3"/>'
                )
                lines.append(f'    <ellipse cx="-5" cy="-5" rx="2.2" ry="1.3" fill="#fff" fill-opacity="0.45"/>')
            elif kind == 5:
                # Lock icon (arc shackle + rounded rect + keyhole)
                lines.append(f'    <path d="M-6-2V-7a6 6 0 0112 0v5" fill="none" stroke="{c2}" stroke-width="2.6" stroke-linecap="round"/>')
                lines.append(f'    <rect x="-11" y="-2" width="22" height="15" rx="3" fill="{c1}" fill-opacity="{op:.2f}" stroke="#e2e8f0" stroke-width="1.1"/>')
                lines.append(f'    <circle cx="0" cy="4.5" r="2.2" fill="#0f172a"/>')
                lines.append(f'    <rect x="-1" y="6" width="2" height="4" fill="#0f172a"/>')
            elif kind == 6:
                # Concentric rings + quadratic wave
                lines.append(f'    <circle cx="0" cy="0" r="13" fill="none" stroke="{c1}" stroke-width="1.6"/>')
                lines.append(f'    <path d="M-11 0Q-5.5-9 0 0T11 0" fill="none" stroke="{c2}" stroke-width="2.4" stroke-linecap="{cap}"/>')
                lines.append(f'    <path d="M-8 6Q0 12 8 6" fill="none" stroke="{c3}" stroke-width="1.8" stroke-linecap="round"/>')
            else:
                # Folded paper plane + compass arcs
                lines.append(f'    <path d="M-13-1L13-11L6 12L0 4Z" fill="{c1}" fill-opacity="{op:.2f}" stroke="#fff" stroke-width="1.2" stroke-linejoin="{join}"/>')
                lines.append(f'    <path d="M13-11L0 4v7l4-4" fill="{c2}" fill-opacity="0.7" stroke="{c3}" stroke-width="1.1" stroke-linejoin="bevel"/>')
            lines.append("  </g>")
    lines.append("</svg>")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def gen_curves_stress(path: str) -> None:
    rng = SplitMix64(0xC047_E557_2026)
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">',
        '  <rect width="1024" height="1024" fill="#0b1020"/>',
    ]
    for i in range(5000):
        cx = rng.uniform(20.0, 1004.0)
        cy = rng.uniform(20.0, 1004.0)
        rad = rng.uniform(18.0, 110.0)
        lobes = 3 + (i % 4)
        base_ang = rng.uniform(0.0, math.tau)
        pts = []
        for k in range(lobes):
            a0 = base_ang + k * (math.tau / lobes)
            a1 = base_ang + (k + 1) * (math.tau / lobes)
            r0 = rad * (0.45 + 0.55 * ((k + i) % 2))
            r1 = rad * (0.45 + 0.55 * ((k + i + 1) % 2))
            x0, y0 = cx + r0 * math.cos(a0), cy + r0 * math.sin(a0)
            x3, y3 = cx + r1 * math.cos(a1), cy + r1 * math.sin(a1)
            am1 = a0 + (a1 - a0) * 0.35
            am2 = a0 + (a1 - a0) * 0.65
            rm = rad * 1.15
            x1, y1 = cx + rm * math.cos(am1), cy + rm * math.sin(am1)
            x2, y2 = cx + rm * math.cos(am2), cy + rm * math.sin(am2)
            if k == 0:
                pts.append(f"M{x0:.1f} {y0:.1f}")
            pts.append(f"C{x1:.1f} {y1:.1f} {x2:.1f} {y2:.1f} {x3:.1f} {y3:.1f}")
        pts.append("Z")
        color = PALETTE[i % len(PALETTE)]
        rule = "evenodd" if (i % 2 == 0) else "nonzero"
        op = 0.08 + 0.14 * ((i % 7) / 6.0)
        lines.append(
            f'  <path d="{" ".join(pts)}" fill="{color}" fill-opacity="{op:.3f}" fill-rule="{rule}"/>'
        )
    lines.append("</svg>")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def main() -> None:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "benches/svg-render/data/generated"
    os.makedirs(out_dir, exist_ok=True)
    icons_path = os.path.join(out_dir, "icons-grid.svg")
    curves_path = os.path.join(out_dir, "curves-stress.svg")
    gen_icons_grid(icons_path)
    gen_curves_stress(curves_path)
    print(f"generated {icons_path} ({os.path.getsize(icons_path)} bytes)")
    print(f"generated {curves_path} ({os.path.getsize(curves_path)} bytes)")


if __name__ == "__main__":
    main()
