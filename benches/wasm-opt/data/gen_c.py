#!/usr/bin/env python3
"""Generate a realistic C workload compiled with `clang --target=wasm32 -nostdlib -O2 -g`."""
import random

def main():
    rng = random.Random(42)
    lines = [
        "#include <stdint.h>",
        "uint32_t g_mem[4096];",
        "static uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }",
        "static uint32_t mix(uint32_t a, uint32_t b, uint32_t c) {",
        "    a ^= rotl32(b + c, 7); b ^= rotl32(c ^ a, 13); c ^= rotl32(a + b, 19);",
        "    return (a * 0x9e3779b1u) ^ (b * 0x85ebca77u) ^ c;",
        "}",
    ]
    for i in range(300):
        lines.append(f"__attribute__((noinline)) uint32_t k_{i}(uint32_t x, uint32_t y) {{")
        lines.append("    uint32_t acc = x ^ 0x12345678u;")
        lines.append("    for (uint32_t j = 0; j < (y & 31u); j++) {")
        k1 = rng.randint(1, 0xFFFF)
        k2 = rng.randint(1, 0xFFFF)
        lines.append("        switch ((acc + j) & 7u) {")
        for s in range(8):
            op = rng.choice(["+", "^", "-", "*"])
            c = rng.randint(1, 99999) | 1
            lines.append(f"            case {s}: acc = mix(acc {op} {c}u, g_mem[(j + {s}) & 4095u], j + {k1}u); break;")
        lines.append("        }")
        lines.append(f"        g_mem[(acc ^ j) & 4095u] = acc + {k2}u;")
        lines.append("    }")
        if 0 < i < 180 and i % 3 != 0:
            prev = max(0, i - rng.randint(1, 5))
            lines.append(f"    if (y > 1) acc ^= k_{prev}(acc, y >> 1);")
        lines.append("    return acc;")
        lines.append("}")
    lines.append('__attribute__((export_name("dispatch"))) uint32_t dispatch(uint32_t id, uint32_t x, uint32_t y) {')
    lines.append("    uint32_t r = x;")
    for i in range(0, 180, 3):
        lines.append(f"    if (id == {i}) return k_{i}(r, y);")
    lines.append("    return r ^ y;")
    lines.append("}")
    print("\n".join(lines))

if __name__ == "__main__":
    main()