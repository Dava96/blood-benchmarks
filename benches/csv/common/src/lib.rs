use std::env;
use std::fs;
use std::process;
use std::time::Instant;

pub const FNV_OFFSET: u64 = 14695981039346656037u64;
pub const FNV_PRIME: u64 = 1099511628211u64;
pub const MIX_ROW: u64 = 0x9e3779b97f4a7c15u64;
pub const MIX_SUM_ROW: u64 = 0x517cc1b727220a95u64;

#[derive(Copy, Clone, Eq, PartialEq, Debug)]
pub enum Mode {
    Parse,
    Fnv,
    Sum,
}

#[derive(Copy, Clone, Eq, PartialEq, Debug, Default)]
pub struct PassOut {
    pub rows: u64,
    pub fields: u64,
    pub unesc: u64,
    pub hash: u64,
    pub line: u64,
}

#[derive(Copy, Clone, Debug)]
pub struct BenchOpts {
    pub max_field_bytes: usize,
    pub max_fields_per_row: usize,
}

#[inline(always)]
pub fn fnv_boundary(h_in: u64, f: &[u8]) -> u64 {
    let n = f.len() as u64;
    let mut h = (h_in ^ n).wrapping_mul(FNV_PRIME);
    if !f.is_empty() {
        h = (h ^ (f[0] as u64)).wrapping_mul(FNV_PRIME);
        h = (h ^ (f[f.len() - 1] as u64)).wrapping_mul(FNV_PRIME);
    }
    h
}

#[inline(always)]
pub fn fnv_bytes(h_in: u64, f: &[u8]) -> u64 {
    let mut h = h_in;
    for &b in f {
        h = (h ^ (b as u64)).wrapping_mul(FNV_PRIME);
    }
    (h ^ 0xffu64).wrapping_mul(FNV_PRIME)
}

#[inline(always)]
pub fn sum_bytes(f: &[u8]) -> u64 {
    let mut s = 0u64;
    for &b in f {
        s = s.wrapping_add(b as u64);
    }
    s.wrapping_add((f.len() as u64).wrapping_mul(MIX_ROW))
}

#[inline(always)]
pub fn fold_field(mode: Mode, h: u64, f: &[u8]) -> u64 {
    match mode {
        Mode::Parse => fnv_boundary(h, f),
        Mode::Fnv => fnv_bytes(h, f),
        Mode::Sum => h.wrapping_add(sum_bytes(f)),
    }
}

#[inline(always)]
pub fn fold_row_end(mode: Mode, h: u64, nf: u64) -> u64 {
    match mode {
        Mode::Parse => (h ^ nf ^ MIX_ROW).wrapping_mul(FNV_PRIME),
        Mode::Fnv => (h ^ 0xfeu64).wrapping_mul(FNV_PRIME),
        Mode::Sum => h.wrapping_add(nf.wrapping_mul(MIX_SUM_ROW)),
    }
}

#[inline(always)]
pub fn init_hash(mode: Mode) -> u64 {
    match mode {
        Mode::Sum => 0u64,
        _ => FNV_OFFSET,
    }
}

pub fn run_cli<F>(mut run_pass: F)
where
    F: FnMut(&[u8], Mode, BenchOpts) -> Result<PassOut, String>,
{
    let args: Vec<String> = env::args().collect();
    if args.len() < 5 {
        eprintln!("usage: bench FILE MODE WARMUP PASSES [MAX_FIELD] [MAX_FIELDS]");
        process::exit(2);
    }
    let path = &args[1];
    let mode = match args[2].as_str() {
        "parse" => Mode::Parse,
        "fnv" => Mode::Fnv,
        "sum" => Mode::Sum,
        _ => {
            eprintln!("bad mode");
            process::exit(2);
        }
    };
    let warmup: usize = args[3].parse().unwrap_or_else(|_| process::exit(2));
    let passes: usize = args[4].parse().unwrap_or_else(|_| process::exit(2));
    let max_field_bytes: usize = if args.len() >= 6 {
        args[5].parse().unwrap_or_else(|_| process::exit(2))
    } else {
        16_777_216
    };
    let max_fields_per_row: usize = if args.len() >= 7 {
        args[6].parse().unwrap_or_else(|_| process::exit(2))
    } else {
        65_536
    };
    let data = fs::read(path).unwrap_or_else(|e| {
        eprintln!("io error: {path}: {e}");
        process::exit(2);
    });
    let opts = BenchOpts { max_field_bytes, max_fields_per_row };
    let mut ref_out: Option<PassOut> = None;

    for _ in 0..warmup {
        let po = run_pass(&data, mode, opts).unwrap_or_else(|e| {
            eprintln!("err: {e}");
            process::exit(2);
        });
        if let Some(r) = ref_out {
            if po.rows != r.rows || po.fields != r.fields || po.unesc != r.unesc || po.hash != r.hash {
                eprintln!("internal mismatch during warmup");
                process::exit(3);
            }
        } else {
            ref_out = Some(po);
        }
    }

    let mut times: Vec<u128> = Vec::with_capacity(passes);
    for _ in 0..passes {
        let t0 = Instant::now();
        let po = run_pass(&data, mode, opts).unwrap_or_else(|e| {
            eprintln!("err: {e}");
            process::exit(2);
        });
        let ns = t0.elapsed().as_nanos();
        std::hint::black_box(po.hash);
        if let Some(r) = ref_out {
            if po.rows != r.rows || po.fields != r.fields || po.unesc != r.unesc || po.hash != r.hash {
                eprintln!("internal mismatch during pass");
                process::exit(3);
            }
        } else {
            ref_out = Some(po);
        }
        times.push(ns);
    }

    let raw: Vec<String> = times.iter().map(|v| v.to_string()).collect();
    let mut sorted = times.clone();
    sorted.sort_unstable();
    let (med_ns, min_ns, max_ns) = if sorted.is_empty() {
        (0, 0, 0)
    } else {
        (sorted[sorted.len() / 2], sorted[0], sorted[sorted.len() - 1])
    };
    let r = ref_out.unwrap_or_default();
    println!(
        "RESULT bytes={} rows={} fields={} unesc={} hash={} line={} med_ns={} min_ns={} max_ns={} passes={}",
        data.len(), r.rows, r.fields, r.unesc, r.hash, r.line, med_ns, min_ns, max_ns, raw.join(",")
    );
}

#[inline]
pub fn line_at(data: &[u8], pos: usize) -> u64 {
    let mut line = 1u64;
    let mut i = 0usize;
    let end = pos.min(data.len());
    while i < end {
        let c = data[i];
        if c == b'\n' {
            line += 1;
        } else if c == b'\r' && (i + 1 >= end || data[i + 1] != b'\n') {
            line += 1;
        }
        i += 1;
    }
    line
}
