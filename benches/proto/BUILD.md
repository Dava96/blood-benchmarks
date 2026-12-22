# Protobuf Wire-Format Suite (`proto`)

Benchmarks Blood's pure-Blood, zero-`unsafe`, zero-FFI `pkg/proto` (pinned to `anomalyco/blood@d55636d4ce536d48b0efaa3c3886f1fe924b7641`) against Rust `prost` `0.14.6` and Go `google.golang.org/protobuf` `v1.36.12` on canonical `proto3` decode, encode (reused and fresh buffers), and roundtrip workloads.

## Schema & Corpora

`schema/telemetry.proto` defines `LogBatch`, `LogRecord`, `Source`, `KeyValue`, and `Severity` exercising:

- Varints: `uint64`, `int32` (including negatives for 10-byte sign extension), `uint32`, `int64`, `enum`, `bool`
- Zigzag varints: `sint64` (positive/negative, small/medium/large)
- Fixed-width little-endian: `fixed64`, `fixed32`, `double`
- Length-delimited: UTF-8 `string` (including multi-byte `μs`, `café`, `✓`), raw `bytes` (`Vec<u8>` / `[]byte`)
- Packed repeated fields: `repeated int32 buckets`, `repeated double metrics`
- Nested submessages: optional `Source source` (tag 15, 1-byte key), `repeated KeyValue attrs` (tag 16, 2-byte key), `repeated string tags` (tag 17, 2-byte key)
- Proto3 default elision (`0`, `""`, empty `bytes`, `false`, `+0.0`, empty repeated fields, `SEVERITY_UNSPECIFIED`)
- Deterministic wire order (no `map` fields; `repeated KeyValue` preserves insertion order identically across all three rivals)

Each binary independently builds the identical `LogBatch` using an identical `SplitMix64` PRNG:

| Corpus | Records | Seed | Wire bytes | BLAKE3 | SHA-256 | Full decoded checksum |
|---|---:|---|---:|---|---|---|
| `telemetry` | 50,000 | `0x50524f544f5f4231` | `12,995,716` | `8b1262226785e3c7757326c7c33fcf0dcdc4779346a2262680b9e25dd7c37b33` | `b6332527003ecb2172670929494376bf6f1fa6dcfe251d29c7ff4d37b6a2cf0e` | `db8e2cd42ccdb5d4` |
| `longstr` | 20,000 | `0x50524f544f5f4c31` | `17,298,683` | `ce932d14180f8d0d233c01f7332aafb29619dd08c854b3c874408e283f18ff93` | `ac3a1c7f43f9c66c9ff8f0d1d95c5e4a521ed891593a210aac230a859608a533` | `c277bb7d7a76551a` |

- **`telemetry`** mirrors realistic OpenTelemetry log batches where most identifier strings (`service`, `host`, `region`, `logger`, `attr.key`, `attr.value`, `tag`) are `0..17` bytes (fitting Blood's 23-byte inline `str` SSO) while `message` spans `0..40` bytes.
- **`longstr`** uses the exact same schema with every string field `32..69` bytes (`0%` SSO hits in Blood, forcing a heap allocation on every string), `48..111` B payloads, `8..39` packed `int32`, and `4..19` packed `double`.

For `encode` fairness, all three harnesses materialize owned strings during setup (`own_str` via `std.bytes.to_str` in Blood, `.to_owned()` in Rust, `strings.Clone` in Go) so Blood and Go do not alias hot `.rodata` string literals against Rust's heap-allocated `String`s (Blood's setup matches `LogBatch.decode`'s exact `249,600` heap allocations on 50k `telemetry`).

## Parity Verification

1. **Raw wire-byte parity:** `dump` / `dump-long` outputs from all 6 binaries are byte-identical (`cmp`, `sha256sum`, and `bbench` stdout BLAKE3 over `12,995,716` B and `17,298,683` B).
2. **Official `protoc` decode:** `protoc -I schema --decode=bench.telemetry.LogBatch schema/telemetry.proto` accepts both full corpora with exit 0.
3. **Full decoded checksum + roundtrip:** `verify` folds every byte of every decoded field and asserts `reencoded == input` (`rt_eq=1`).
4. **Timed parity:** `bbench` asserts identical stdout BLAKE3 and exit code 0 across all 6 binaries on every timed run.
5. **Memory/runtime safety:** `0` non-comment `unsafe` tokens in `pkg/proto` and `blood/main.blood`; `blood lint` emits `0` findings; `pkg/proto` (`60/60`) and harness (`3/3`, including invalid UTF-8 rejection and decoded-string survival after overwriting the input buffer) pass, with `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1` verified on unit tests and CLI commands.

## Reference Toolchain & ISA

- **Host:** Linux `6.12.115` `x86_64`, Ubuntu `24.04.5 LTS`, AMD EPYC 9554P (8 vCPU VM, AVX-512 capable, 32 MiB L3), glibc `2.39-0ubuntu8.9`, `LC_ALL=C`, pinned via `taskset -c 2` wrapping `bbench 0.1.0`.
- **Blood:** `blood 0.0.13 (#23cf2d4e, store vintage #6d46aeab)`, `BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3`, bundled sealed `std-store`, `0 %zmm` in compiler and both built binaries (`--release`, `--release --lto=thin`).
- **Rust:** `rustc 1.100.1 (20ddd0171 2026-11-25)`, `cargo 1.100.1`, `prost =0.14.6` (`bytes 1.12.2`), `RUSTFLAGS="-C target-cpu=x86-64-v3"`, `#![forbid(unsafe_code)]` in harness, `0 %zmm` across all 3 variants (default release, `CARGO_PROFILE_RELEASE_LTO=thin`, `CARGO_PROFILE_RELEASE_OVERFLOW_CHECKS=true`).
- **Go:** `go1.27.4 linux/amd64`, `google.golang.org/protobuf v1.36.12`, `go/pb/telemetry.pb.go` generated with `protoc 3.21.12` + `protoc-gen-go v1.36.12`, `GOAMD64=v3`. The static binary contains `496` `%zmm` instructions strictly inside the Go runtime/stdlib (`421` `internal/runtime/gc/scan`, `64` `runtime.asyncPreempt.abi0`, `11` `hash/crc32`, runtime-dispatched via CPUID); `0 %zmm` in `google.golang.org/protobuf`.
- **Shared libc note:** system `libc.so.6` contains `654` runtime-dispatched IFUNC `%zmm` instructions (shared by Blood and Rust).

## Regenerating Go Protobuf Code

```sh
protoc -I schema --go_out=go/pb --go_opt=paths=source_relative schema/telemetry.proto
```

## `v0.1.0`+ Driver Prep & Parity Notes

- **Rust release profile:** `rust/Cargo.toml` sets `codegen-units = 1` in `[profile.release]` (previously `16`; `Cargo.lock` is unchanged and `--locked` remains enforced).
- **Payload hashing (full pre-timing vs. sampled timed loop):**
  - Pre-timing `dump` / `dump-long` compare the entire encoded wire buffers byte-for-byte with `cmp` (plus `sha256sum` and optional `protoc --decode`), and `verify` calls `checksum_batch(..., full=true)` (folding every byte of every `string`/`bytes` field plus every scalar and repeated element) and asserts `wire == data` (`rt_eq=1`).
  - During timed `decode`, all three drivers (`blood/main.blood`, `rust/src/main.rs`, `go/main.go`) call `checksum_batch(..., full=false)`: every scalar and repeated `int32`/`double` element is folded, while `mix_bytes` hashes each `string`/`bytes` field's length plus only 3 sampled bytes (`first`, `mid`, `last`).
  - During timed `encode`, `encode-long`, `encode-fresh`, and `roundtrip`, all three drivers call `checksum_wire_fast`, which hashes length plus 16 evenly spaced 8-byte little-endian words (128 bytes out of ~13–17 MB); `roundtrip` additionally asserts exact `buf == data` (`rt_eq=1`) on the final iteration.
  - Upgrading timed modes to hash full payload bytes is deferred to a synchronized Linux-verified pass across Blood, Rust, and Go.
- **C/C++ rivals (`libprotobuf` / `upb`):** Neither `libprotobuf` nor `upb` is present in `benches/proto/` yet. Adding them requires a live Linux compile pass (`protoc` / `protoc-gen-upb` codegen for `schema/telemetry.proto`, `-O3 -march=x86-64-v3 -DNDEBUG`, matching `SplitMix64` corpus generation and CLI modes, and exact `dump`/`verify` parity against Blood, Rust, and Go).

## Running

```sh
BLOOD_REPO=/path/to/blood ./run.sh
```