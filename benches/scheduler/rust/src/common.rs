use std::time::Instant;
use tokio::task::JoinHandle;

#[inline]
pub fn mix(x: u64) -> u64 {
    let x = x.wrapping_add(0x9e3779b97f4a7c15);
    let x = (x ^ (x >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    let x = (x ^ (x >> 27)).wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

#[inline]
pub fn spin(mut x: u64, steps: usize) -> u64 {
    for i in 0..steps as u64 {
        x = mix(x ^ i);
    }
    x
}

#[inline]
pub fn fold(acc: u64, v: u64) -> u64 {
    mix(acc ^ v)
}

pub async fn join_fold(mut acc: u64, jobs: Vec<JoinHandle<u64>>) -> u64 {
    for job in jobs {
        acc = fold(acc, job.await.expect("worker failed"));
    }
    acc
}

#[derive(Default)]
pub struct Tally {
    sum: u64,
    xor: u64,
}

impl Tally {
    pub fn add(&mut self, value: u64) {
        let m = mix(value);
        self.sum = self.sum.wrapping_add(m);
        self.xor ^= m;
    }

    pub fn merge(&mut self, other: Self) {
        self.sum = self.sum.wrapping_add(other.sum);
        self.xor ^= other.xor;
    }

    pub fn checksum(self) -> u64 {
        mix(self.sum ^ mix(self.xor))
    }
}

pub fn pct(sorted: &[u64], permille: usize) -> u64 {
    if sorted.is_empty() {
        return 0;
    }
    let rank = (sorted.len() * permille).div_ceil(1000);
    sorted[rank.clamp(1, sorted.len()) - 1]
}

// Process CPU time is quantized to the OS accounting interval. Read the
// process totals so even workers which exited during a burst are counted.
#[cfg(target_os = "linux")]
pub fn cpu_ns() -> u64 {
    static HZ: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    let hz = HZ.get_or_init(|| clock_ticks().unwrap_or(100));
    let stat = std::fs::read_to_string("/proc/self/stat").expect("process CPU counters");
    // The command name (field 2) can contain spaces and parentheses.
    let mut fields = stat
        .rsplit_once(") ")
        .expect("process name")
        .1
        .split_whitespace();
    let user: u64 = fields.nth(11).expect("utime").parse().expect("utime ticks");
    let sys: u64 = fields.next().expect("stime").parse().expect("stime ticks");
    (user + sys) * 1_000_000_000 / hz
}

// The ELF auxiliary vector holds CLK_TCK in native words. Reading it in
// process also keeps child commands out of the benchmark's thread counts.
#[cfg(target_os = "linux")]
fn clock_ticks() -> Option<u64> {
    const AT_CLKTCK: usize = 17;
    const WORD: usize = std::mem::size_of::<usize>();
    let aux = std::fs::read("/proc/self/auxv").ok()?;
    for pair in aux.chunks_exact(2 * WORD) {
        let (key, value) = pair.split_at(WORD);
        if usize::from_ne_bytes(key.try_into().ok()?) == AT_CLKTCK {
            let hz = usize::from_ne_bytes(value.try_into().ok()?);
            return (hz > 0).then_some(hz as u64);
        }
    }
    None
}

#[cfg(target_os = "macos")]
pub fn cpu_ns() -> u64 {
    let out = std::process::Command::new("/bin/ps")
        .args(["-p", &std::process::id().to_string(), "-o", "time="])
        .output()
        .expect("process CPU counters");
    // Darwin ps prints [[hours:]minutes:]seconds.hundredths.
    let time = String::from_utf8(out.stdout).expect("process time");
    let (whole, fraction) = time.trim().split_once('.').expect("ps time");
    let seconds = whole.split(':').fold(0, |t, part| {
        t * 60 + part.parse::<u64>().expect("ps seconds")
    });
    seconds * 1_000_000_000 + fraction.parse::<u64>().expect("ps hundredths") * 10_000_000
}

#[cfg(not(any(target_os = "linux", target_os = "macos")))]
pub fn cpu_ns() -> u64 {
    0
}

pub struct Timer {
    cpu: u64,
    pub wall: Instant,
}

impl Timer {
    pub fn start() -> Self {
        Self {
            cpu: cpu_ns(),
            wall: Instant::now(),
        }
    }

    pub fn finish(self, ops: usize, checksum: u64) -> Report {
        let mut report = Report::new(ops, checksum);
        report.measure(self);
        report
    }
}

#[derive(Default)]
pub struct Report {
    pub ops: u64,
    pub checksum: u64,
    pub samples: Vec<u64>,
    pub elapsed_ns: u64,
    pub cpu_ns: u64,
    pub idle_cpu_ns: u64,
}

impl Report {
    pub fn new(ops: usize, checksum: u64) -> Self {
        Self {
            ops: ops as u64,
            checksum,
            ..Self::default()
        }
    }

    pub fn with_samples(mut self, samples: Vec<u64>) -> Self {
        self.samples = samples;
        self
    }

    pub fn measure(&mut self, timer: Timer) -> u64 {
        let wall = timer.wall.elapsed().as_nanos() as u64;
        self.elapsed_ns += wall;
        self.cpu_ns += cpu_ns().saturating_sub(timer.cpu);
        wall
    }
}

pub fn usage() -> ! {
    eprintln!("usage: scheduler-bench <s1..s6|r1..r4|steady> <threads|auto> [arg]");
    std::process::exit(2)
}

pub fn numbers<const N: usize>(arg: &str) -> [usize; N] {
    let mut fields = arg.split(':');
    let counts = std::array::from_fn(|_| {
        fields
            .next()
            .and_then(|s| s.parse().ok())
            .unwrap_or_else(|| usage())
    });
    if fields.next().is_some() {
        usage();
    }
    counts
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn nearest_rank_uses_permille() {
        let sorted: Vec<_> = (1..=1001).collect();
        assert_eq!(pct(&[], 500), 0);
        assert_eq!(pct(&[1, 2], 500), 1);
        assert_eq!(pct(&sorted, 500), 501);
        assert_eq!(pct(&sorted, 990), 991);
        assert_eq!(pct(&sorted, 999), 1000);
        assert_eq!(pct(&sorted, 1000), 1001);
    }

    #[test]
    fn channel_digest_survives_partitioning_and_reordering() {
        let mut even = Tally::default();
        let mut odd = Tally::default();
        for i in (1..=20_000).rev() {
            even.add(2 * i);
            odd.add(2 * i - 1);
        }
        even.merge(odd);
        assert_eq!(even.checksum(), 1_731_492_086_739_113_836);
    }
}
