#!/usr/bin/env python3
"""Generate deterministic float and URL benchmark corpora."""
import os
import random
import sys


def gen_floats(out_path: str, count: int = 2_000_000) -> None:
    rng = random.Random(20260012)
    randint = rng.randint
    rand = rng.random
    choice = rng.choice

    # Pre-built exponent pools for speed.
    sci_exps_common = [f"e{s}{e}" for s in ("-", "+") for e in range(1, 30)]
    sci_exps_wide = [f"e{s}{e}" for s in ("-", "+") for e in range(30, 306)]
    sci_exps_upper = [f"E{s}{e}" for s in ("-", "+") for e in range(1, 40)]

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    buf = []
    flush_every = 50_000
    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        for i in range(count):
            r = i % 20
            if r < 8:
                # 40%: Canada-like lat/lon (14-15 fractional digits, ~18 bytes)
                if r & 1 == 0:
                    whole = randint(41, 83)
                    frac = randint(0, 999_999_999_999_999)
                    buf.append(f"{whole}.{frac:015d}\n")
                else:
                    whole = randint(52, 141)
                    frac = randint(0, 999_999_999_999_999)
                    buf.append(f"-{whole}.{frac:015d}\n")
            elif r < 12:
                # 20%: Scientific notation (mix of 8-16 digits, common/wide/subnormal)
                sign = "-" if (i & 32) else ""
                lead = randint(1, 9)
                sub = i % 100
                if sub == 0:
                    # Subnormal or near-boundary
                    frac = randint(0, 999_999_999_999_999)
                    exp = f"e-{randint(308, 323)}"
                elif sub < 20:
                    frac = randint(0, 999_999_999_999_999)
                    exp = choice(sci_exps_wide)
                elif sub < 35:
                    frac = randint(0, 999_999_999)
                    exp = choice(sci_exps_upper)
                else:
                    frac = randint(0, 999_999_999_999_999)
                    exp = choice(sci_exps_common)
                buf.append(f"{sign}{lead}.{frac}{exp}\n")
            elif r < 17:
                # 25%: Short decimals (1-6 fractional digits, including -0.0)
                if i % 500 == 12:
                    buf.append("-0.0\n")
                else:
                    sign = "-" if (i & 64) else ""
                    whole = randint(0, 9999) if (i & 128) else randint(0, 99)
                    kind = i % 3
                    if kind == 0:
                        buf.append(f"{sign}{whole}.{randint(0, 99):02d}\n")
                    elif kind == 1:
                        buf.append(f"{sign}{whole}.{randint(0, 9999):04d}\n")
                    else:
                        buf.append(f"{sign}{whole}.{randint(1, 999999)}\n")
            else:
                # 15%: Integers (small to 53-bit)
                sign = "-" if (i & 16) else ""
                kind = i % 4
                if kind == 0:
                    buf.append(f"{randint(0, 999)}\n")
                elif kind == 1:
                    buf.append(f"{sign}{randint(0, 999_999)}\n")
                elif kind == 2:
                    buf.append(f"{sign}{randint(1_000_000, 999_999_999_999)}\n")
                else:
                    buf.append(f"{sign}{randint(1_000_000_000_000, 9_007_199_254_740_992)}\n")
            if len(buf) >= flush_every:
                f.writelines(buf)
                buf.clear()
        if buf:
            f.writelines(buf)


def gen_urls(out_path: str, count: int = 500_000) -> None:
    rng = random.Random(20260013)
    randint = rng.randint
    choice = rng.choice

    subdomains = [
        "", "", "", "www.", "api.", "cdn.", "static.", "docs.", "img.",
        "v2.api.", "us-east-1.s3.", "edge.assets.", "auth.internal.",
        "media.cdn.", "dl.releases.", "status.", "blog.", "shop.",
    ]
    domains = [
        "example.com", "github.com", "wikipedia.org", "cloudflare.net",
        "archive.org", "npmjs.org", "googleapis.com", "fastly.net",
        "mozilla.org", "kernel.org", "postgresql.org", "sqlite.org",
        "ietf.org", "w3.org", "rust-lang.org", "python.org",
        "golang.org", "llvm.org", "debian.org", "nixos.org",
    ]
    non_default_ports = [
        ":8080", ":8443", ":3000", ":4443", ":9090", ":5173",
        ":8000", ":8081", ":9200", ":8888", ":10443", ":5000",
    ]
    segs = [
        "api", "v1", "v2", "users", "repos", "releases", "download",
        "items", "search", "articles", "2026", "12", "19", "assets",
        "images", "files", "docs", "guide", "reference", "index.html",
        "data.json", "bundle.min.js", "style.css", "archive.tar.gz",
        "commits", "issues", "pull", "tree", "blob", "main",
        "src", "packages", "metrics", "health", "events", "webhooks",
    ]
    pct_segs = [
        "hello%20world", "my%20file%20name.pdf", "caf%C3%A9",
        "a%2Bb", "foo%3Abar", "report%202026-12.csv",
        "r%C3%A9sum%C3%A9", "100%25-done", "user%40name",
    ]
    qkeys = [
        "q", "page", "limit", "offset", "sort", "order", "filter",
        "lang", "ref", "tab", "id", "token", "format", "version",
        "utm_source", "utm_medium", "callback", "redirect", "tag",
    ]
    qvals = [
        "1", "2", "10", "50", "100", "asc", "desc", "en", "json",
        "true", "false", "latest", "main", "created_at", "updated",
        "abc123def", "hello%20world", "a%20b%20c", "https%3A%2F%2Fexample.com",
        "foo%3Dbar", "caf%C3%A9%20latte", "x-y-z", "v2.1.0",
    ]
    frags = [
        "#top", "#section-1", "#overview", "#examples", "#L42",
        "#L100-L150", "#installation", "#api-reference", "#changelog",
        "#user-content-notes", "#faq", "#license",
    ]

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    buf = []
    flush_every = 25_000
    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        for i in range(count):
            is_http = (i % 5 == 0)
            scheme = "http" if is_http else "https"
            host = choice(subdomains) + choice(domains)

            # ~2% uppercase scheme or host to verify case-folding parity
            if i % 50 == 7:
                scheme = scheme.upper()
                host = host.swapcase()

            # Ports: 20% non-default, 5% explicit default (tests WHATWG default-port omission)
            pr = i % 20
            if pr < 4:
                port = choice(non_default_ports)
            elif pr == 4:
                port = ":80" if is_http else ":443"
            else:
                port = ""

            # Path: 10% empty, 10% "/", 80% 1-5 segments (some percent-encoded)
            patr = i % 10
            if patr == 0:
                path = ""
            elif patr == 1:
                path = "/"
            else:
                nseg = (i % 5) + 1
                parts = []
                for s in range(nseg):
                    if s == nseg - 1 and (i % 5 == 3):
                        parts.append(choice(pct_segs))
                    elif s == nseg - 1 and (i % 7 == 0):
                        parts.append(str(randint(1, 9_999_999)))
                    else:
                        parts.append(choice(segs))
                path = "/" + "/".join(parts)

            # Query: 50% present, always non-empty
            if i & 1:
                nq = (i % 4) + 1
                qparts = [f"{choice(qkeys)}={choice(qvals)}" for _ in range(nq)]
                query = "?" + "&".join(qparts)
            else:
                query = ""

            # Fragment: 25% present
            frag = choice(frags) if (i % 4 == 2) else ""

            buf.append(f"{scheme}://{host}{port}{path}{query}{frag}\n")
            if len(buf) >= flush_every:
                f.writelines(buf)
                buf.clear()
        if buf:
            f.writelines(buf)


def _build_midpoint_pool(rng: random.Random, pool_size: int = 2_000) -> list[str]:
    """Build exact IEEE-754 binary64 halfway strings with >19 significant digits.

    For a 53-bit significand m in [2^52, 2^53) and negative binary exponent shift k,
    (2*m + 1) * 2^(-k) = ((2*m + 1) * 5^k) * 10^(-k) is an exact midpoint between two
    adjacent doubles, forcing arbitrary-precision tie-breaking past 19-digit truncation
    and Eisel-Lemire. Also appends ±1 ULP-tail perturbations (trailing 0...1 / 9...9).
    """
    pool: list[str] = []
    # Choose k in [24, 96] so decimal significand exceeds 19 digits while staying compact.
    while len(pool) < pool_size:
        m = rng.randint(1 << 52, (1 << 53) - 1)
        k = rng.randint(24, 96)
        digits = str((2 * m + 1) * (5 ** k))
        if len(digits) <= 20:
            continue
        exp10 = len(digits) - 1 - k
        sign = "-" if (len(pool) & 1) else ""
        # Exact midpoint, slightly above midpoint, and slightly below midpoint.
        lead, rest = digits[0], digits[1:]
        kind = len(pool) % 4
        if kind == 0:
            pool.append(f"{sign}{lead}.{rest}e{exp10:+d}\n")
        elif kind == 1:
            # Slightly above exact midpoint via trailing sticky 1 past 19 digits.
            pool.append(f"{sign}{lead}.{rest}00000001e{exp10:+d}\n")
        elif kind == 2:
            # Slightly below exact midpoint.
            below = str((2 * m + 1) * (5 ** k) * (10 ** 8) - 1)
            pool.append(f"{sign}{below[0]}.{below[1:]}e{exp10:+d}\n")
        else:
            # Fixed-point notation when exponent is near zero.
            if -6 <= exp10 <= 12:
                dot = exp10 + 1
                if dot <= 0:
                    pool.append(f"{sign}0.{'0' * (-dot)}{digits}\n")
                elif dot < len(digits):
                    pool.append(f"{sign}{digits[:dot]}.{digits[dot:]}\n")
                else:
                    pool.append(f"{sign}{lead}.{rest}e{exp10:+d}\n")
            else:
                pool.append(f"{sign}{lead}.{rest}e{exp10:+d}\n")
    return pool


def gen_floats_hard(out_path: str, count: int = 500_000) -> None:
    """Generate a deterministic hard float corpus (exact >19-digit tie-breakers + uniform 17-digit)."""
    rng = random.Random(20260014)
    randint = rng.randint
    pool = _build_midpoint_pool(rng, pool_size=2_000)
    pool_len = len(pool)

    # Classic hand-picked >19-digit exact halfways & subnormal boundary tie-breakers
    # (all non-zero entries stay >= 2^-1074 so C++17 fast_float::from_chars never
    # reports std::errc::result_out_of_range for underflow-to-zero).
    edge_cases = [
        "1.00000000000000011102230246251565404236316680908203125\n",
        "1.0000000000000001110223024625156540423631668090820312500001\n",
        "1.0000000000000001110223024625156540423631668090820312499999\n",
        "2.22507385850720113605740979670913197593481954635164564802342610972482222202107694551652952390813508e-308\n",
        "2.22507385850720113605740979670913197593481954635164564802342610972482222202107694551652952390813509e-308\n",
        "2.47032822920623272088284396434110686182529901307162382212792841250337753635104375932649918180817997e-324\n",
        "7.4109846876186981626485318930233205854758970392148714663837852375101326090531312779794975454245398e-324\n",
        "7.4109846876186981626485318930233205854758970392148714663837852375101326090531312779794975454245399e-324\n",
        "9007199254740993.000000000000000000000001\n",
        "18014398509481986.00000000000000000000000\n",
        "1.79769313486231570814527423731704356798070567525844996598917476803157260780028538760589558632766878e+308\n",
        "-0.000000000000000000000000000000\n",
        "5e-324\n",
    ]
    edge_idx = 0
    edge_len = len(edge_cases)

    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    buf: list[str] = []
    flush_every = 50_000
    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        for i in range(count):
            r = i % 10
            if r < 4:
                # 40%: >19-digit exact midpoint / near-midpoint tie-breakers
                if edge_idx < edge_len:
                    buf.append(edge_cases[edge_idx])
                    edge_idx += 1
                else:
                    buf.append(pool[(i * 7919) % pool_len])
            elif r < 6:
                # 20%: long >19-digit random decimals (20-38 significant digits)
                sign = "-" if (i & 16) else ""
                lead = randint(1, 9)
                hi = randint(0, 10**18 - 1)
                lo = randint(0, 10**18 - 1)
                exp = randint(-280, 280)
                if r == 4:
                    buf.append(f"{sign}{lead}.{hi:018d}{lo:018d}e{exp:+d}\n")
                else:
                    buf.append(f"{sign}{lead}.{hi:018d}{lo % 100000:05d}\n")
            else:
                # 40%: uniform random 17-digit floats in [0, 1) (classic uniform_01)
                buf.append(f"0.{randint(0, 10**17 - 1):017d}\n")
            if len(buf) >= flush_every:
                f.writelines(buf)
                buf.clear()
        if buf:
            f.writelines(buf)


def main() -> None:
    base = os.path.dirname(os.path.abspath(__file__))
    hard = False
    hard_count = 500_000
    out_dir = None
    args = sys.argv[1:]
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--hard":
            hard = True
            i += 1
        elif a == "--hard-count" and i + 1 < len(args):
            hard_count = int(args[i + 1])
            if hard_count <= 0:
                print("error: --hard-count must be >= 1", file=sys.stderr)
                sys.exit(2)
            i += 2
        elif a.startswith("-"):
            print(f"usage: {sys.argv[0]} [--hard] [--hard-count N] [out_dir]", file=sys.stderr)
            sys.exit(2)
        elif out_dir is None:
            out_dir = a
            i += 1
        else:
            print(f"usage: {sys.argv[0]} [--hard] [--hard-count N] [out_dir]", file=sys.stderr)
            sys.exit(2)

    if out_dir is None:
        out_dir = os.path.join(base, "generated")

    if hard:
        hard_path = os.path.join(out_dir, "floats_hard.txt")
        gen_floats_hard(hard_path, count=hard_count)
        print(f"wrote {hard_path} ({os.path.getsize(hard_path)} bytes)")
        return

    floats_path = os.path.join(out_dir, "floats.txt")
    urls_path = os.path.join(out_dir, "urls.txt")
    gen_floats(floats_path)
    gen_urls(urls_path)
    print(f"wrote {floats_path} ({os.path.getsize(floats_path)} bytes)")
    print(f"wrote {urls_path} ({os.path.getsize(urls_path)} bytes)")


if __name__ == "__main__":
    main()
