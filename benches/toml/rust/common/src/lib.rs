#![forbid(unsafe_code)]

use std::fs;
use std::io::Write;
use std::process::ExitCode;

#[derive(Default, Clone, Copy)]
pub struct Stats {
    pub tables: u64,
    pub arrays: u64,
    pub strings: u64,
    pub ints: u64,
    pub floats: u64,
    pub bools: u64,
    pub true_count: u64,
    pub datetimes: u64,
    pub key_bytes: u64,
    pub str_bytes: u64,
    pub int_sum: u64,
    pub float_bits: u64,
    pub hash: u64,
}

#[inline]
pub fn fnv1a(bytes: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in bytes {
        h = (h ^ (b as u64)).wrapping_mul(0x100000001b3);
    }
    h
}

#[inline]
pub fn splitmix64(z0: u64) -> u64 {
    let mut z = z0.wrapping_add(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
    z ^ (z >> 31)
}

impl Stats {
    #[inline]
    pub fn add_key(&mut self, key: &str, depth: u64) {
        let kb = key.as_bytes();
        self.key_bytes = self.key_bytes.wrapping_add(kb.len() as u64);
        self.hash = self
            .hash
            .wrapping_add(splitmix64(fnv1a(kb) ^ depth.wrapping_mul(0x9e3779b97f4a7c15)));
    }

    #[inline]
    pub fn add_str(&mut self, s: &str, depth: u64) {
        self.strings = self.strings.wrapping_add(1);
        let sb = s.as_bytes();
        self.str_bytes = self.str_bytes.wrapping_add(sb.len() as u64);
        self.hash = self.hash.wrapping_add(splitmix64(
            fnv1a(sb) ^ depth.wrapping_mul(0xbf58476d1ce4e5b9) ^ 1,
        ));
    }

    #[inline]
    pub fn add_int(&mut self, n: i64) {
        self.ints = self.ints.wrapping_add(1);
        self.int_sum = self.int_sum.wrapping_add(n as u64);
    }

    #[inline]
    pub fn add_float(&mut self, x: f64) {
        self.floats = self.floats.wrapping_add(1);
        let bits = if x.is_nan() {
            0x7ff8_0000_0000_0000
        } else if x == 0.0 {
            0
        } else {
            x.to_bits()
        };
        self.float_bits = self.float_bits.wrapping_add(bits);
    }

    #[inline]
    pub fn add_bool(&mut self, b: bool) {
        self.bools = self.bools.wrapping_add(1);
        if b {
            self.true_count = self.true_count.wrapping_add(1);
        }
    }

    #[inline]
    pub fn add_datetime(&mut self) {
        self.datetimes = self.datetimes.wrapping_add(1);
    }

    pub fn print(&self, files: Option<usize>, iters: u64) {
        let mut out = std::io::stdout().lock();
        if let Some(f) = files {
            let _ = write!(out, "ok files={f}");
        } else {
            let _ = write!(out, "ok");
        }
        let _ = writeln!(
            out,
            " iters={} tables={} arrays={} strings={} ints={} floats={} bools={} true={} datetimes={} key_bytes={} str_bytes={} int_sum={:016x} float_bits={:016x} hash={:016x}",
            iters,
            self.tables,
            self.arrays,
            self.strings,
            self.ints,
            self.floats,
            self.bools,
            self.true_count,
            self.datetimes,
            self.key_bytes,
            self.str_bytes,
            self.int_sum,
            self.float_bits,
            self.hash,
        );
    }
}

pub fn run_parse_cli<F>(name: &str, mut parse_one: F) -> ExitCode
where
    F: FnMut(&[u8], &mut Stats) -> Result<(), String>,
{
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.len() < 2 {
        eprintln!("usage: {name} <parse|parse-batch> <file> [iters]");
        return ExitCode::from(2);
    }
    let cmd = args[0].as_str();
    let iters: u64 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(1);
    match cmd {
        "parse" => {
            let data = match fs::read(&args[1]) {
                Ok(d) => d,
                Err(e) => {
                    eprintln!("io error reading {}: {e}", args[1]);
                    return ExitCode::from(2);
                }
            };
            let mut st = Stats::default();
            for _ in 0..iters {
                if let Err(e) = parse_one(&data, &mut st) {
                    eprintln!("parse error: {e}");
                    return ExitCode::from(1);
                }
            }
            st.print(None, iters);
            ExitCode::SUCCESS
        }
        "parse-batch" => {
            let list = match fs::read_to_string(&args[1]) {
                Ok(s) => s,
                Err(e) => {
                    eprintln!("io error reading {}: {e}", args[1]);
                    return ExitCode::from(2);
                }
            };
            let paths: Vec<&str> = list.lines().filter(|l| !l.is_empty()).collect();
            let mut blobs = Vec::with_capacity(paths.len());
            for &p in &paths {
                match fs::read(p) {
                    Ok(d) => blobs.push(d),
                    Err(e) => {
                        eprintln!("io error reading {p}: {e}");
                        return ExitCode::from(2);
                    }
                }
            }
            let mut st = Stats::default();
            for _ in 0..iters {
                for (p, b) in paths.iter().zip(blobs.iter()) {
                    if let Err(e) = parse_one(b, &mut st) {
                        eprintln!("parse error in {p}: {e}");
                        return ExitCode::from(1);
                    }
                }
            }
            st.print(Some(blobs.len()), iters);
            ExitCode::SUCCESS
        }
        _ => {
            eprintln!("unknown command: {cmd}");
            ExitCode::from(2)
        }
    }
}