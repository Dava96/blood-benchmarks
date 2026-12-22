# wireguard (Wave 0 + Working Core)

Zero-`unsafe`, standalone (`deps: []`) sans-I/O WireGuard (`Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s`) state machine in Blood `0.0.12`, with deterministic Blood services for clock, entropy, and packet I/O.

## Environment

Mirrors `[environment]` in `bench.toml`:

| Field | Value |
| :--- | :--- |
| CPU target | `x86-64-v3` (`0 %zmm` in both Blood binaries and the `wg-c-openssl` wrapper) |
| Host CPU / OS | AMD EPYC 9554P 64-Core Processor (8 vCPU VM, Linux `7.0.0-linux-vm` `x86_64`, AVX-512 capable) |
| Blood compiler | `blood 0.0.12` (`#c289a641`, store vintage `#6d46aeab`), `BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3` |
| C compiler | `Ubuntu clang version 18.1.3 (1ubuntu1)` (`-O3 -march=x86-64-v3`) |
| OpenSSL | `OpenSSL 3.0.13 30 Jan 2024` (`libssl3t64` / `libssl-dev` `3.0.13-0ubuntu3.16`) |
| Go toolchain | `go1.27.4 linux/amd64`, `golang.org/x/crypto v0.62.0` (`GOAMD64=v3`) |
| libc | `glibc 2.39-0ubuntu8.9` |
| Allocators | Blood default (`libc.so.6`) vs glibc 2.39 `malloc` (C) vs Go runtime (Go) |
| PMU counters | Unavailable (`perf_event_paranoid = 4`) |

### OpenSSL 3.0.13 Runtime CPU Dispatch Disclosure

Although `c/main.c` is compiled with `-march=x86-64-v3` (`0 %zmm` instructions in `wg-c-openssl` itself), the dynamically linked `libcrypto.so.3` (`73,175 %zmm` instructions) uses runtime CPUID dispatch controlled by `OPENSSL_ia32cap` and may execute AVX-512 ChaCha20/Poly1305 routines on AVX-512 hosts (such as the AMD EPYC 9554P runner), whereas Blood is statically pinned to `x86-64-v3` (`0 %zmm`).

A 10-run ABBA control run (`warmup 3`, `--verify` PASS, `blake3=88c55400cdc99160`, host load `2.24`) on `100,000 × 1,420 B` confirms that OpenSSL 3.0.13 actively uses AVX-512 here:

| Control | `OPENSSL_ia32cap` (per `openssl version -c`) | Median ± MAD | Relative (vs default) |
| :--- | :--- | ---: | ---: |
| Default | `0xfffa3203078bffff:0x415fdef1bf07ab` (AVX2 + AVX-512) | 192.56 ± 1.21 ms | 1.00x |
| AVX-512 masked (`:~0x00005842d0230000`) | `0xfffa3203078bffff:0x41079c219c07ab` (AVX2 kept, AVX-512 bits cleared) | 214.66 ± 2.23 ms | 0.89x (1.12x slower, p < 0.001) |
| `~0x2000000000000000` | `0xdffa3203078bffff:0x0` (clears LV0 bit 61 **and** zeroes all of LV1, disabling AVX2 + AVX-512) | 315.89 ± 1.68 ms | 0.61x (1.64x slower, p < 0.001) |

Note the syntax nuance in OpenSSL 3.0.13: passing `OPENSSL_ia32cap=~0x2000000000000000` without a colon also zeroes the entire extended CPUID leaf-7 capability word (LV1), disabling AVX2 and BMI1/BMI2 alongside AVX-512; masking only the AVX-512 bits requires the leading colon (`:~0x00005842d0230000`). On this host, AVX-512 gives OpenSSL roughly `1.12x` over its own AVX2 path (`192.56` vs `214.66 ms`), narrowing the Blood `x86-64-v3` (`385.08 ms`) vs OpenSSL gap from `2.00x` (`1.98x` in the receipt) to `1.79x` when AVX-512 is disabled.

## Crypto Primitives in Blood `0.0.12`

| Primitive | Status in `std` (`0.0.12`) | Used here |
| :--- | :--- | :--- |
| X25519 (RFC 7748) | Present (`std.crypto.x25519_public`, `x25519_shared`) | Reused directly (rejects low-order points via `X25519Error.LowOrderPoint`) |
| ChaCha20-Poly1305 (RFC 8439) | Present (`std.crypto.chacha20_poly1305_seal`, `_open`) | Reused directly with preallocated `std.bytes.Bytes` buffers (0 allocs in hot loop) |
| Constant-time compare / wipe | Present (`std.crypto.ct_eq`, `std.mem.volatile_zero`) | Reused directly |
| **BLAKE2s (RFC 7693)** | **Missing** (only BLAKE3, SHA-1/256/384/512, MD5, SipHash, XXH64) | Implemented in safe Blood in `blood/proto.blood` (keyed & unkeyed, 1–32 B digest, incremental `update`/`finish_into`), plus `HMAC-BLAKE2s` and `KDF1`/`KDF2`/`KDF3` |

Note on `std.crypto.chacha20_poly1305`: `chacha20_poly1305_seal` / `_open` use `cc_xor_spans` (8-block / 512 B SIMD batching) plus 4-way parallel radix-2^64 Poly1305, whereas `chacha20_poly1305_seal_into` uses scalar 1-block `cc_xor_slice`. The transport path therefore uses `seal`/`open` against reused `Bytes` buffers via `.clear()`.

## Layout

- `blood/package.blood` — standalone manifest (`deps: []`, no `ffi`, no `unsafe`).
- `blood/proto.blood` — protocol constants, `WgError`, services (`Clock`, `Rng`, `PacketIo`), host layers (`SystemClock`, `SystemRng`), deterministic layers (`SimClock`, `FixedClock`, `SimRng`, `QueueIo`), TAI64N helpers, BLAKE2s, HMAC-BLAKE2s, KDF1/2/3.
- `blood/replay.blood` — RFC 6479 sliding replay-window filter (64-bit packet counters, 32-word × 64-bit bitmap ring = 2,048 bits total, 1,984-packet guaranteed window, split `check` / `update` so unauthenticated packets never mutate window state).
- `blood/noise.blood` — `Noise_IKpsk2` initiation (148 B Type 1), response (92 B Type 2), transport key derivation, non-`Copy` `HandshakeState` (`HandshakePhase` + in-place `std.mem.volatile_zero` wipe), `defer`/`errdefer` secret and output zeroization across all early-return paths, `Session` / `Tunnel` state machine (`current`, `previous`, `next_unconfirmed`), session confirmation on first authenticated packet, seamless rekey rotation, Type 4 `encapsulate`/`decapsulate`, `tick` timers (`REKEY_TIMEOUT`, `REKEY_ATTEMPT_TIME`, `REKEY_AFTER_TIME`, `REJECT_AFTER_TIME`, `KEEPALIVE_TIMEOUT`), and `send_via_io`/`recv_via_io`.
- `blood/main.blood` — CLI (`bench <num_packets> <pkt_size>`, `kat`, `self-test`).
- `blood/wg_tests.blood` — 9 deterministic tests covering KATs, negative controls, replay edges, timers, `PacketIo`, seamless rekey, and crypto-hygiene wiping.
- `c/main.c` — Clang 18 + OpenSSL 3.0.13 rival executing the exact same `Noise_IKpsk2` handshake, RFC 6479 replay check, and Type 4 transport loop.
- `go/main.go` — Go 1.27 + `golang.org/x/crypto v0.62.0` rival (the same crypto package used by `wireguard-go`) executing the exact same workload.

## Parity & Verification

- `blood check`: **pass** (0 errors).
- `blood lint`: **pass** (`ok: 0 lint findings`).
- `blood test wg_tests.blood`: **9/9 pass** (native AND `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`):
  1. BLAKE2s RFC 7693 (`"abc"`, `""`), keyed 16 B MAC, 64 B / 128 B / 200 B multi-block, HMAC-BLAKE2s (short & >64 B key) — matched against Python 3.12 `hashlib.blake2s` + `hmac`.
  2. X25519 RFC 7748 KAT + all-zero low-order public key rejection.
  3. ChaCha20-Poly1305 RFC 8439 §2.8.2 KAT.
  4. Full WireGuard `Noise_IKpsk2` handshake (with non-zero PSK): initial `ck` (`60e26dae...`) and `h` (`2211b361...`), byte-exact 148 B Type 1 initiation, byte-exact 92 B Type 2 response, derived `Tsend`/`Trecv`, byte-exact Type 4 packet 0, responder `next_unconfirmed` promotion, initiation replay rejection (`ReplayedTimestamp`), transport replay rejection (`ReplayedPacket`), bidirectional round-trip, and ciphertext tamper rejection (`BadTag`) without advancing the replay window — all matched against an independent Python `hashlib.blake2s` + `cryptography 41.0.7` oracle.
  5. Handshake negative controls: corrupted `mac1` rejected (`BadMac`), mismatched PSK rejected (`BadTag`).
  6. RFC 6479 replay window edges: counter 0, out-of-order, exact window boundary (`last - 1984` accepted, `last - 1985` rejected), `REJECT_AFTER_MESSAGES` limit, large forward jump ring clear.
  7. Deterministic timers (`SimClock`, `SimRng`, `QueueIo`): `REKEY_TIMEOUT` (5 s), `KEEPALIVE_TIMEOUT` (10 s), `REKEY_AFTER_TIME` (120 s), `REJECT_AFTER_TIME` (180 s wipe), and `PacketIo` send/recv.
  8. Seamless rekey: delayed in-flight packet encrypted under previous session still decrypts after session 2 promotes.
  9. Crypto hygiene: `Blake2s.finish_into` wipes `h`, `buf`, and counters; `wipe_handshake` (called on completion, overwrite, expiry, and `Tunnel.wipe`) zeroes `chaining_key`, `hash`, and `local_ephemeral_priv` in place via `std.mem.volatile_zero`; `open_session` / `decapsulate_at` clears and zeroizes `out` on `BadTag`.
- Cross-language parity: `bbench --verify` **PASS** on `100000 × 1420` (and smoke-verified on `100 × 0` and `100 × 64`). All 4 binaries emit `ok packets=100000 size=1420 key=cdcee11499fb6fe9 digest=6c5b0010c44b84bb` (BLAKE3 `88c55400cdc99160…`).
- Standalone `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`: verified on `wg-blood-rel bench 10000 1420` and `wg-blood-thin self-test`.
- Static safety: `0` occurrences of `unsafe` or `@intrinsic` in `blood/`. `0 %zmm` instructions in both Blood binaries (`BLOOD_CPU=x86-64-v3`).

### Remaining Holes (Not in Wave 0)

- **Type 3 Cookie Reply & `mac2` / DoS under-load mitigation** (XChaCha20-Poly1305 cookie decryption and 120 s cookie rotation); `mac2` is emitted as 16 zero bytes.
- **IP-header-aware 16-byte transport padding/unpadding** (no IPv4/IPv6 header parser; `encapsulate` encrypts the exact supplied payload length, and 0-byte payload produces a 32-byte keepalive).
- **TAI64N nanosecond whitening mask** (`0x00ffffff` timestamp-side-channel rounding used by `wireguard-go` is omitted so exact timestamps are preserved for KATs).
- **Multi-peer routing table / Cryptokey Routing / index map** (single-peer `Tunnel`).
- **UDP socket & TUN device integration** (intentionally sans-I/O; `PacketIo` provides the pluggable boundary).
- **Per-packet `SystemClock` / rekey-after-messages counter tests** at `2^60` (constant and check are wired, not looped to `2^60`).
- **Handshake rate limiting** (1 initiation per 20 ms per peer).
- **Hardware PMU counters (`instructions:u`)** were unavailable on the benchmark runner (`perf_event_paranoid = 4`).

## Benchmark Results (`100,000 × 1,420 B`)

1 full `Noise_IKpsk2` handshake + 100,000 Type 4 encrypt + decrypt packets (142 MB each direction, 284 MB total authenticated payload). Run via `bbench --hw --max-load 2.0 --lock --runs 10 --warmup 3 --order abba` on AMD EPYC 9554P (Linux `x86_64`, 8 cores, load 0.28).

| Target | Tier | Median ± MAD | 95% CI | CV | Total AEAD MB/s | Peak RSS | Stripped Bin | Relative (vs Blood rel) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `blood-0.0.12-release` | idiomatic-safe (`0 unsafe`, `0 %zmm`) | 385.88 ± 7.97 ms | 381.65..405.02 ms | 4.3% | 736 MB/s | 1.77 MiB | 260.4 KiB | 1.00x (baseline) |
| `blood-0.0.12-thin-lto` | idiomatic-safe (`0 unsafe`, `0 %zmm`, `--lto=thin`) | 399.36 ± 10.99 ms | 389.51..428.81 ms | 6.2% | 711 MB/s | 1.78 MiB | 270.6 KiB | 0.98x (p = 0.14) |
| `c-clang18-openssl3` | C + OpenSSL 3.0.13 `libcrypto` asm | 195.22 ± 5.23 ms | 189.79..200.25 ms | 4.8% | 1,455 MB/s | 5.64 MiB | 26.6 KiB (+`libcrypto`) | 1.98x faster (p < 0.001) |
| `go-1.27-xcrypto` | Go + `x/crypto` fused AVX2 asm | 134.66 ± 3.37 ms | 131.90..138.35 ms | 4.1% | 2,109 MB/s | 2.61 MiB | 1.93 MiB (static) | 2.93x faster (p < 0.001) |

- Note on `ratio`: `385.88 / 134.66 = 2.87x` median ratio (`2.93x` paired-median in `bbench`, 95% CI `2.84..3.01x`) vs Go's hand-written fused AVX2 assembly; `385.88 / 195.22 = 1.98x` vs OpenSSL 3.0.13's assembly.
- Note on Go `%zmm`: the Go binary contains 485 `%zmm` instructions, `0` of which are in `golang.org/x/crypto/{chacha20,internal/poly1305}` (they live in `internal/runtime/gc/scan`); disabling `avx512{f,vl,bw,dq}` via `GODEBUG` yields identical timing.
- Note on hardware counters: `--hw` reported `perf_event_open refused or unsupported` (`perf_event_paranoid = 4`), so `instructions:u` and `cycles:u` are `null` in `results/v0.0.12/wireguard.json`.
- Note on post-hardening verification: after adding non-`Copy` `HandshakeState`, in-place volatile wipes, `defer`/`errdefer` cleanup, and `Blake2s.h` wiping, a paired 10-run ABBA check (`warmup 3`, `--verify` PASS, load `2.13`) measured `385.08 ± 8.03 ms` (`blood-release`) vs `398.36 ± 16.53 ms` pre-change baseline (`1.03x`, 95% CI `0.98..1.10x`, p = 0.09; `-0.2%` vs the `385.88 ms` receipt above).

### Key Stdlib Bottleneck Found (1,420 B vs 1,536 B)

A 5-run diagnostic on `100,000 × 1,536 B` (exact 512 B multiple) reveals:

- `blood-0.0.12-release`: **296.87 ms** (1,035 MB/s — **23.1% faster** than 1,420 B despite **8.2% more payload**!)
- `c-clang18-openssl3`: 169.30 ms (1.75x)
- `go-1.27-xcrypto`: 136.83 ms (2.17x)

`std.crypto.cc_xor_span_step` only batches 8-block (512 B) SIMD chunks (`rem - rem % 512`) and falls back to scalar 1-block `cc_block_words` for the remainder. For WireGuard's standard 1,420 B MTU (`2 × 512 + 6 × 64 + 12`), **396 bytes (28%)** of every packet hit the scalar loop. Adding a 4-block (256 B) or padded 8-block tail in `std.crypto.chacha20_poly1305` should close roughly a quarter of the remaining gap to OpenSSL/Go with zero changes to this package.