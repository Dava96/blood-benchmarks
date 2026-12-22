#![forbid(unsafe_code)]

use prost::Message;
use std::env;
use std::fs;
use std::io::{self, Write};
use std::process;

const SEED: u64 = 0x5052_4f54_4f5f_4231;
const SEED_LONG: u64 = 0x5052_4f54_4f5f_4c31;
const FNV_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;

#[derive(Clone, PartialEq, Message)]
struct Source {
    #[prost(string, tag = "1")]
    service: String,
    #[prost(string, tag = "2")]
    host: String,
    #[prost(int32, tag = "3")]
    pid: i32,
    #[prost(uint32, tag = "4")]
    port: u32,
    #[prost(string, tag = "5")]
    region: String,
}

#[derive(Clone, PartialEq, Message)]
struct KeyValue {
    #[prost(string, tag = "1")]
    key: String,
    #[prost(string, tag = "2")]
    value: String,
    #[prost(int64, tag = "3")]
    num_value: i64,
    #[prost(bool, tag = "4")]
    is_sensitive: bool,
}

#[derive(Clone, PartialEq, Message)]
struct LogRecord {
    #[prost(uint64, tag = "1")]
    seq_id: u64,
    #[prost(uint64, tag = "2")]
    timestamp_ns: u64,
    #[prost(sint64, tag = "3")]
    clock_delta_ns: i64,
    #[prost(fixed64, tag = "4")]
    trace_id_hi: u64,
    #[prost(fixed64, tag = "5")]
    trace_id_lo: u64,
    #[prost(fixed32, tag = "6")]
    flags: u32,
    #[prost(int32, tag = "7")]
    severity: i32,
    #[prost(int32, tag = "8")]
    status_code: i32,
    #[prost(bool, tag = "9")]
    sampled: bool,
    #[prost(string, tag = "10")]
    logger: String,
    #[prost(string, tag = "11")]
    message: String,
    #[prost(bytes = "vec", tag = "12")]
    payload: Vec<u8>,
    #[prost(int32, repeated, tag = "13")]
    buckets: Vec<i32>,
    #[prost(double, repeated, tag = "14")]
    metrics: Vec<f64>,
    #[prost(message, optional, tag = "15")]
    source: Option<Source>,
    #[prost(message, repeated, tag = "16")]
    attrs: Vec<KeyValue>,
    #[prost(string, repeated, tag = "17")]
    tags: Vec<String>,
}

#[derive(Clone, PartialEq, Message)]
struct LogBatch {
    #[prost(uint64, tag = "1")]
    batch_id: u64,
    #[prost(string, tag = "2")]
    collector: String,
    #[prost(message, repeated, tag = "3")]
    records: Vec<LogRecord>,
}

#[inline(always)]
fn next_u64(state: &mut u64) -> u64 {
    *state = state.wrapping_add(0x9e37_79b9_7f4a_7c15);
    let mut z = *state;
    z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    z ^ (z >> 31)
}

const SERVICES: [&str; 8] = [
    "gateway", "auth-svc", "billing", "ingest-v2", "search", "indexer", "notify", "scheduler",
];
const HOSTS: [&str; 8] = [
    "node-01.us-east",
    "node-02.us-east",
    "node-03.us-west",
    "node-04.eu-west",
    "node-05.eu-cent",
    "node-06.ap-east",
    "node-07.ap-south",
    "node-08.sa-east",
];
const REGIONS: [&str; 4] = ["us-east-1", "us-west-2", "eu-west-1", "ap-northeast-1"];
const LOGGERS: [&str; 8] = [
    "http.server",
    "grpc.dispatch",
    "sql.pool",
    "cache.lru",
    "worker.queue",
    "tls.handshake",
    "auth.jwt",
    "metrics.flush",
];
const MESSAGES: [&str; 8] = [
    "request completed",
    "upstream retry scheduled after backoff",
    "cache miss, loaded record from primary",
    "token verified for session",
    "",
    "query latency 42μs (café)",
    "batch flush ✓ committed",
    "connection reset by peer while streaming",
];
const ATTR_KEYS: [&str; 8] = [
    "http.method",
    "http.route",
    "user.tier",
    "req.id",
    "db.system",
    "rpc.service",
    "env",
    "retry.count",
];
const ATTR_VALS: [&str; 8] = [
    "GET",
    "POST",
    "/v1/items",
    "pro",
    "postgres",
    "telemetry.Ingest",
    "prod",
    "",
];
const TAGS: [&str; 8] = [
    "edge", "canary", "v2", "internal", "tls", "grpc", "fast-path", "audit",
];

const LONG_SERVICES: [&str; 4] = [
    "prod.edge.telemetry-gateway-service-v2",
    "prod.core.authentication-verifier-svc",
    "prod.fin.billing-ledger-processor-v3",
    "prod.data.stream-ingestion-pipeline-v4",
];
const LONG_HOSTS: [&str; 4] = [
    "compute-worker-001.az-a.us-east-1.internal.example",
    "compute-worker-002.az-b.us-west-2.internal.example",
    "compute-worker-003.az-c.eu-west-1.internal.example",
    "compute-worker-004.az-a.ap-northeast-1.example",
];
const LONG_REGIONS: [&str; 4] = [
    "cloud-region-north-america-us-east-1a",
    "cloud-region-north-america-us-west-2b",
    "cloud-region-europe-central-eu-west-1c",
    "cloud-region-asia-pacific-ap-northeast-1",
];
const LONG_LOGGERS: [&str; 4] = [
    "org.telemetry.http.server.request_handler",
    "org.telemetry.grpc.dispatch.unary_invoker",
    "org.telemetry.storage.sql.connection_pool",
    "org.telemetry.pipeline.batch.flush_worker",
];
const LONG_MESSAGES: [&str; 4] = [
    "completed downstream rpc call within deadline budget and emitted span",
    "scheduled exponential backoff retry after transient upstream timeout",
    "verified bearer token signature and refreshed session cache entry ✓",
    "flushed telemetry window latency 42μs for tenant café-eu-west-01",
];
const LONG_ATTR_KEYS: [&str; 4] = [
    "telemetry.http.request.route.template",
    "telemetry.rpc.grpc.service.full_name",
    "telemetry.database.statement.cluster",
    "telemetry.deployment.environment.tier",
];
const LONG_ATTR_VALS: [&str; 4] = [
    "/api/v2/organizations/items/collections",
    "acme.telemetry.v2.IngestLogBatchService",
    "postgres-primary-cluster-01.production",
    "enterprise-dedicated-production-canary",
];
const LONG_TAGS: [&str; 4] = [
    "routing-tier:public-edge-ingress",
    "release-channel:canary-rollout-02",
    "transport-security:mtls-strict-v13",
    "observability-class:audit-retained",
];

fn pick(idx: u64, short_pool: &[&str], long_pool: &[&str; 4], long_mode: bool) -> String {
    if long_mode {
        long_pool[(idx & 3) as usize].to_owned()
    } else {
        short_pool[(idx as usize) & (short_pool.len() - 1)].to_owned()
    }
}

fn generate_batch(count: u64, long_mode: bool) -> LogBatch {
    let mut st = if long_mode { SEED_LONG } else { SEED };
    let mut records = Vec::with_capacity(count as usize);
    for i in 0..count {
        let seq_id = if (i & 15) == 0 { 0 } else { i + 1 };
        let r1 = next_u64(&mut st);
        let timestamp_ns = 1_766_200_000_000_000_000u64 + (r1 & 0x00ff_ffff_ffff);
        let r2 = next_u64(&mut st);
        let clock_delta_ns = match r2 & 7 {
            0 => 0i64,
            1 | 2 => ((r2 >> 3) & 0x3f) as i64,
            3 | 4 => 0i64 - (((r2 >> 3) & 0x3f) + 1) as i64,
            5 => ((r2 >> 3) & 0xffff_ffff) as i64,
            6 => 0i64 - (((r2 >> 3) & 0xffff_ffff) + 1) as i64,
            _ => 0i64 - ((r2 >> 3) & 0x00ff_ffff_ffff_ffff) as i64,
        };
        let trace_id_hi = next_u64(&mut st);
        let trace_id_lo = next_u64(&mut st);
        let r3 = next_u64(&mut st);
        let flags = if (r3 & 3) == 0 { 0 } else { (r3 >> 8) as u32 };
        let severity = (r3 % 6) as i32;
        let r4 = next_u64(&mut st);
        let status_code = match r4 & 7 {
            0 => 0i32,
            1 | 2 | 3 => 200i32,
            4 => 201i32,
            5 => 404i32,
            6 => 500i32,
            _ => 0i32 - (((r4 >> 8) & 15) as i32 + 1),
        };
        let sampled = (r4 & 16) != 0;
        let logger = pick(r4 >> 5, &LOGGERS, &LONG_LOGGERS, long_mode);
        let message = pick(r4 >> 8, &MESSAGES, &LONG_MESSAGES, long_mode);

        let r5 = next_u64(&mut st);
        let payload_len = if long_mode {
            48 + ((r5 >> 3) & 63)
        } else if (r5 & 7) == 0 {
            0
        } else {
            8 + ((r5 >> 3) & 31)
        };
        let mut payload = Vec::with_capacity(payload_len as usize);
        for j in 0..payload_len {
            let b = ((r5 ^ j.wrapping_mul(0x9e37_79b9_7f4a_7c15)) >> ((j & 7) * 8)) as u8;
            payload.push(b);
        }

        let r6 = next_u64(&mut st);
        let n_buckets = if long_mode { 8 + (r6 & 31) } else { r6 & 15 };
        let mut buckets = Vec::with_capacity(n_buckets as usize);
        for _ in 0..n_buckets {
            let rv = next_u64(&mut st);
            let v = if (rv & 15) == 0 {
                0i32 - (((rv >> 4) & 31) as i32 + 1)
            } else if (rv & 3) == 0 {
                ((rv >> 4) & 0x3fff) as i32
            } else {
                ((rv >> 4) & 127) as i32
            };
            buckets.push(v);
        }

        let n_metrics = if long_mode {
            4 + ((r6 >> 5) & 15)
        } else {
            (r6 >> 4) & 7
        };
        let mut metrics = Vec::with_capacity(n_metrics as usize);
        for _ in 0..n_metrics {
            let rv = next_u64(&mut st);
            let bits = if (rv & 15) == 0 {
                0u64
            } else {
                let sign = (rv & 1) << 63;
                let exp = (1020 + ((rv >> 1) & 15)) << 52;
                let mant = (rv >> 5) & 0x000f_ffff_ffff_ffff;
                sign | exp | mant
            };
            metrics.push(f64::from_bits(bits));
        }

        let r7 = next_u64(&mut st);
        let source = if long_mode || (r7 % 10) != 0 {
            Some(Source {
                service: pick(r7 >> 4, &SERVICES, &LONG_SERVICES, long_mode),
                host: pick(r7 >> 7, &HOSTS, &LONG_HOSTS, long_mode),
                pid: 1000 + ((r7 >> 10) & 32767) as i32,
                port: 8000 + ((r7 >> 25) & 1023) as u32,
                region: pick(r7 >> 35, &REGIONS, &LONG_REGIONS, long_mode),
            })
        } else {
            None
        };

        let n_attrs = if long_mode {
            2 + ((r7 >> 37) % 3)
        } else {
            (r7 >> 37) % 5
        };
        let mut attrs = Vec::with_capacity(n_attrs as usize);
        for _ in 0..n_attrs {
            let ra = next_u64(&mut st);
            attrs.push(KeyValue {
                key: pick(ra, &ATTR_KEYS, &LONG_ATTR_KEYS, long_mode),
                value: pick(ra >> 3, &ATTR_VALS, &LONG_ATTR_VALS, long_mode),
                num_value: if (ra & 64) == 0 {
                    0
                } else {
                    ((ra >> 7) & 0xfffff) as i64 - 50000
                },
                is_sensitive: (ra & 128) != 0,
            });
        }

        let n_tags = if long_mode {
            1 + ((r7 >> 40) & 3)
        } else {
            (r7 >> 40) & 3
        };
        let mut tags = Vec::with_capacity(n_tags as usize);
        for j in 0..n_tags {
            tags.push(pick(r7 >> (42 + j * 3), &TAGS, &LONG_TAGS, long_mode));
        }

        records.push(LogRecord {
            seq_id,
            timestamp_ns,
            clock_delta_ns,
            trace_id_hi,
            trace_id_lo,
            flags,
            severity,
            status_code,
            sampled,
            logger,
            message,
            payload,
            buckets,
            metrics,
            source,
            attrs,
            tags,
        });
    }
    LogBatch {
        batch_id: if long_mode {
            20_261_220_002
        } else {
            20_261_220_001
        },
        collector: if long_mode {
            "opentelemetry-collector-gateway-prod-01".to_owned()
        } else {
            "otel-collector-01".to_owned()
        },
        records,
    }
}

#[inline(always)]
fn mix(h: u64, v: u64) -> u64 {
    let x = h ^ v;
    x.rotate_left(13).wrapping_mul(0x9e37_79b9_7f4a_7c15) ^ (x >> 7)
}

#[inline(always)]
fn mix_bytes(h: u64, bs: &[u8], full: bool) -> u64 {
    let n = bs.len();
    let mut acc = mix(h, n as u64);
    if full {
        for &b in bs {
            acc = mix(acc, b as u64);
        }
    } else if n > 0 {
        acc = mix(acc, bs[0] as u64);
        acc = mix(acc, bs[n >> 1] as u64);
        acc = mix(acc, bs[n - 1] as u64);
    }
    acc
}

fn checksum_batch(b: &LogBatch, full: bool) -> u64 {
    let mut h = FNV_OFFSET;
    h = mix(h, b.batch_id);
    h = mix_bytes(h, b.collector.as_bytes(), full);
    h = mix(h, b.records.len() as u64);
    for r in &b.records {
        h = mix(h, r.seq_id);
        h = mix(h, r.timestamp_ns);
        h = mix(h, r.clock_delta_ns as u64);
        h = mix(h, r.trace_id_hi);
        h = mix(h, r.trace_id_lo);
        h = mix(h, r.flags as u64);
        h = mix(h, r.severity as u32 as u64);
        h = mix(h, r.status_code as u32 as u64);
        h = mix(h, if r.sampled { 1 } else { 0 });
        h = mix_bytes(h, r.logger.as_bytes(), full);
        h = mix_bytes(h, r.message.as_bytes(), full);
        h = mix_bytes(h, &r.payload, full);
        h = mix(h, r.buckets.len() as u64);
        for &v in &r.buckets {
            h = mix(h, v as u32 as u64);
        }
        h = mix(h, r.metrics.len() as u64);
        for &v in &r.metrics {
            h = mix(h, v.to_bits());
        }
        if let Some(s) = &r.source {
            h = mix(h, 1);
            h = mix_bytes(h, s.service.as_bytes(), full);
            h = mix_bytes(h, s.host.as_bytes(), full);
            h = mix(h, s.pid as u32 as u64);
            h = mix(h, s.port as u64);
            h = mix_bytes(h, s.region.as_bytes(), full);
        } else {
            h = mix(h, 0);
        }
        h = mix(h, r.attrs.len() as u64);
        for a in &r.attrs {
            h = mix_bytes(h, a.key.as_bytes(), full);
            h = mix_bytes(h, a.value.as_bytes(), full);
            h = mix(h, a.num_value as u64);
            h = mix(h, if a.is_sensitive { 1 } else { 0 });
        }
        h = mix(h, r.tags.len() as u64);
        for t in &r.tags {
            h = mix_bytes(h, t.as_bytes(), full);
        }
    }
    h
}

fn checksum_wire_fast(buf: &[u8]) -> u64 {
    let n = buf.len();
    let mut h = mix(FNV_OFFSET, n as u64);
    if n >= 8 {
        let span = n - 8;
        for i in 0..16usize {
            let pos = (i * span) / 15;
            let w = u64::from_le_bytes(buf[pos..pos + 8].try_into().unwrap());
            h = mix(h, w);
        }
        h
    } else {
        mix_bytes(FNV_OFFSET, buf, true)
    }
}

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.is_empty() {
        eprintln!("usage: proto-bench-rs <dump|dump-long|verify|decode|encode|encode-fresh|encode-long|roundtrip> ...");
        process::exit(2);
    }
    match args[0].as_str() {
        "dump" | "dump-long" if args.len() == 3 => {
            let long_mode = args[0] == "dump-long";
            let count: u64 = args[1].parse().unwrap();
            let batch = generate_batch(count, long_mode);
            let wire = batch.encode_to_vec();
            if args[2] == "-" {
                io::stdout().write_all(&wire).unwrap();
            } else {
                fs::write(&args[2], &wire).unwrap();
            }
        }
        "verify" if args.len() == 2 => {
            let data = fs::read(&args[1]).unwrap();
            let batch = LogBatch::decode(data.as_slice()).unwrap();
            let ck = checksum_batch(&batch, true);
            let wire = batch.encode_to_vec();
            if wire != data {
                eprintln!("roundtrip mismatch: in={} out={}", data.len(), wire.len());
                process::exit(1);
            }
            println!(
                "ok mode=verify records={} bytes={} checksum={:016x} rt_eq=1",
                batch.records.len(),
                data.len(),
                ck
            );
        }
        "decode" if args.len() == 3 => {
            let data = fs::read(&args[1]).unwrap();
            let iters: u64 = args[2].parse().unwrap();
            let mut acc = FNV_OFFSET;
            let mut n_rec = 0usize;
            for _ in 0..iters {
                let batch = LogBatch::decode(data.as_slice()).unwrap();
                n_rec = batch.records.len();
                acc = mix(acc, checksum_batch(&batch, false));
            }
            println!(
                "ok mode=decode records={} iters={} bytes={} checksum={:016x}",
                n_rec,
                iters,
                data.len(),
                acc
            );
        }
        "encode" | "encode-long" if args.len() == 3 => {
            let long_mode = args[0] == "encode-long";
            let count: u64 = args[1].parse().unwrap();
            let iters: u64 = args[2].parse().unwrap();
            let batch = generate_batch(count, long_mode);
            let mut buf = Vec::new();
            let mut acc = FNV_OFFSET;
            let mut last_len = 0usize;
            for _ in 0..iters {
                buf.clear();
                batch.encode(&mut buf).unwrap();
                last_len = buf.len();
                acc = mix(acc, checksum_wire_fast(&buf));
            }
            println!(
                "ok mode={} records={} iters={} bytes={} checksum={:016x}",
                args[0], count, iters, last_len, acc
            );
        }
        "encode-fresh" if args.len() == 3 => {
            let count: u64 = args[1].parse().unwrap();
            let iters: u64 = args[2].parse().unwrap();
            let batch = generate_batch(count, false);
            let mut acc = FNV_OFFSET;
            let mut last_len = 0usize;
            for _ in 0..iters {
                let wire = batch.encode_to_vec();
                last_len = wire.len();
                acc = mix(acc, checksum_wire_fast(&wire));
            }
            println!(
                "ok mode=encode-fresh records={} iters={} bytes={} checksum={:016x}",
                count, iters, last_len, acc
            );
        }
        "roundtrip" if args.len() == 3 => {
            let data = fs::read(&args[1]).unwrap();
            let iters: u64 = args[2].parse().unwrap();
            let mut buf = Vec::new();
            let mut acc = FNV_OFFSET;
            let mut n_rec = 0usize;
            for _ in 0..iters {
                let batch = LogBatch::decode(data.as_slice()).unwrap();
                n_rec = batch.records.len();
                buf.clear();
                batch.encode(&mut buf).unwrap();
                acc = mix(acc, checksum_wire_fast(&buf));
            }
            if buf != data {
                eprintln!("roundtrip mismatch");
                process::exit(1);
            }
            println!(
                "ok mode=roundtrip records={} iters={} bytes={} checksum={:016x} rt_eq=1",
                n_rec,
                iters,
                data.len(),
                acc
            );
        }
        "alloc-stats" => {
            println!(
                "sz_rec={} sz_src={} sz_kv={}",
                std::mem::size_of::<LogRecord>(),
                std::mem::size_of::<Source>(),
                std::mem::size_of::<KeyValue>()
            );
        }
        other => {
            eprintln!("unknown command or wrong arg count: {other}");
            process::exit(2);
        }
    }
}