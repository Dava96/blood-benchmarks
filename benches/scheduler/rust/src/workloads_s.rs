use crate::common::{cpu_ns, fold, join_fold, mix, numbers, spin, usage, Report, Tally, Timer};
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::{mpsc, Mutex};
use tokio::task::spawn_blocking;
use tokio::time;

pub async fn s1(arg: &str) -> Report {
    let [n] = numbers(arg);
    if !matches!(n, 16 | 64 | 128 | 256 | 512) {
        usage();
    }
    let sweep = async {
        let start = Timer::start();
        let jobs = (1..=n)
            .map(|i| {
                tokio::spawn(async move {
                    let mut x = i as u64;
                    for _ in 0..8 {
                        x = spin(x, 2048);
                        // A real blocking sleep exercises elastic blocking capacity.
                        spawn_blocking(|| std::thread::sleep(Duration::from_micros(500)))
                            .await
                            .expect("sleep failed");
                    }
                    x
                })
            })
            .collect();
        start.finish(n * 8, join_fold(0, jobs).await)
    };
    time::timeout(Duration::from_secs(5), sweep)
        .await
        .unwrap_or_else(|_| {
            eprintln!("status=TIMEOUT");
            std::process::exit(3)
        })
}

fn tree(depth: u64, seed: u64, balanced: bool) -> u64 {
    let (delta, tag, steps) = if balanced { (2, 1, 8) } else { (3, 3, 16) };
    if depth < delta {
        return spin(seed, steps);
    }
    // Rayon runs the first closure inline and offers the second for stealing.
    let (right, left) = rayon::join(
        || tree(depth - delta, mix(seed ^ tag), balanced),
        || tree(depth - 1, mix(seed), balanced),
    );
    mix(left ^ mix(right ^ depth))
}

fn fan4(depth: u64, seed: u64) -> u64 {
    if depth == 0 {
        return spin(seed, 8);
    }
    let mut children = [0; 4];
    rayon::scope(|scope| {
        let (first, last) = children.split_at_mut(3);
        for (k, slot) in first.iter_mut().enumerate() {
            scope.spawn(move |_| *slot = fan4(depth - 1, mix(seed ^ k as u64)));
        }
        last[0] = fan4(depth - 1, mix(seed ^ 3));
    });
    children.into_iter().fold(depth, fold)
}

// Each internal node runs one child inline: forks = leaves - 1.
fn forks(shape: &str, depth: usize) -> usize {
    let delta = match shape {
        "bal" => 2,
        "unbal" => 3,
        "fan4" => return 4usize.pow(depth as u32) - 1,
        _ => usage(),
    };
    let mut leaves = [1; 3];
    for d in delta..=depth {
        leaves[d % 3] = leaves[(d - 1) % 3] + leaves[(d - delta) % 3];
    }
    leaves[depth % 3] - 1
}

pub fn s2(arg: &str) -> Report {
    let (shape, value) = arg.split_once(':').unwrap_or_else(|| usage());
    let [depth] = numbers(value);
    let ops = forks(shape, depth);
    let start = Timer::start();
    let checksum = match shape {
        "bal" => tree(depth as u64, 1, true),
        "unbal" => tree(depth as u64, 7, false),
        "fan4" => fan4(depth as u64, 3),
        _ => usage(),
    };
    start.finish(ops, checksum)
}

#[derive(Default)]
struct Counter {
    n: u64,
    acc: u64,
}

pub async fn s3(arg: &str) -> Report {
    const ITERS: usize = 10_000;
    let [n, shards, steps] = numbers(arg);
    if n == 0 || shards == 0 {
        usage();
    }
    let counters: Vec<_> = (0..shards)
        .map(|_| Arc::new(Mutex::new(Counter::default())))
        .collect();
    let mut jobs = Vec::with_capacity(n);
    let start = Timer::start();
    for i in 0..n {
        let shard = counters[i % shards].clone();
        jobs.push(tokio::spawn(async move {
            for _ in 0..ITERS {
                let mut c = shard.lock().await;
                c.n += 1;
                c.acc ^= spin(c.n, steps);
            }
        }));
    }
    for job in jobs {
        job.await.expect("counter task failed");
    }
    let mut checksum = 0;
    for shard in counters {
        let c = shard.lock().await;
        checksum = fold(checksum, mix(c.acc ^ c.n));
    }
    start.finish(n * ITERS, checksum)
}

const TOTAL: usize = 40_000;

async fn produce(tx: mpsc::Sender<u64>, base: usize, count: usize) {
    for i in 1..=count {
        tx.send((base + i) as u64).await.expect("receiver dropped");
    }
}

async fn drain(mut rx: mpsc::Receiver<u64>) -> Tally {
    let mut tally = Tally::default();
    while let Some(v) = rx.recv().await {
        tally.add(v);
    }
    tally
}

async fn pipeline(depth: usize) -> Report {
    let (tx, mut rx) = mpsc::channel(64);
    let start = Timer::start();
    let source = tokio::spawn(produce(tx, 0, TOTAL / 2));
    let mut stages = Vec::with_capacity(depth);
    for k in 0..depth {
        let (tx, next) = mpsc::channel(64);
        stages.push(tokio::spawn(async move {
            while let Some(v) = rx.recv().await {
                tx.send(mix(v ^ k as u64)).await.expect("stage dropped");
            }
        }));
        rx = next;
    }
    let sink = tokio::spawn(drain(rx));
    source.await.expect("producer failed");
    for stage in stages {
        stage.await.expect("pipeline stage failed");
    }
    start.finish(TOTAL / 2, sink.await.expect("sink failed").checksum())
}

pub async fn s4(arg: &str) -> Report {
    let (shape, value) = arg.split_once(':').unwrap_or_else(|| usage());
    let [size] = numbers(value);
    let (producers, consumers) = match shape {
        "pipe" => return pipeline(size).await,
        "spsc" => (1, 1),
        "mpsc" => (4, 1),
        "spmc" => (1, 4),
        "mpmc" => (4, 4),
        _ => usage(),
    };
    if size == 0 || size > tokio::sync::Semaphore::MAX_PERMITS {
        usage();
    }
    let (tx, rx) = mpsc::channel(size);
    let mut senders = Vec::with_capacity(producers);
    let start = Timer::start();
    for p in 0..producers {
        senders.push(tokio::spawn(produce(
            tx.clone(),
            p * 100_000,
            TOTAL / producers,
        )));
    }
    drop(tx);

    let mut receivers = Vec::with_capacity(consumers);
    if consumers == 1 {
        receivers.push(tokio::spawn(drain(rx)));
    } else {
        // Tokio has a single receiver. Serialize just the receive, tally locally.
        let shared = Arc::new(Mutex::new(rx));
        for _ in 0..consumers {
            let rx = shared.clone();
            receivers.push(tokio::spawn(async move {
                let mut tally = Tally::default();
                if producers == 4 {
                    for _ in 0..TOTAL / 4 {
                        let v = rx.lock().await.recv().await.expect("missing message");
                        tally.add(v);
                    }
                } else {
                    loop {
                        let Some(v) = rx.lock().await.recv().await else {
                            break;
                        };
                        tally.add(v);
                    }
                }
                tally
            }));
        }
    }
    for job in senders {
        job.await.expect("producer failed");
    }
    let mut tally = Tally::default();
    for job in receivers {
        tally.merge(job.await.expect("consumer failed"));
    }
    start.finish(TOTAL, tally.checksum())
}

pub async fn s5(arg: &str) -> Report {
    const TASKS: usize = 10_000;
    let [idle_ms, bursts] = numbers(arg);
    if bursts == 0 {
        usage();
    }
    let mut report = Report::new(TASKS * bursts, 0);
    for b in 0..bursts {
        let start = Timer::start();
        let jobs = (1..=TASKS)
            .map(|i| tokio::spawn(async move { spin((b * 100_000 + i) as u64, 64) }))
            .collect();
        report.checksum = join_fold(report.checksum, jobs).await;
        let wall = report.measure(start);
        report.samples.push(wall);
        if b + 1 < bursts {
            let before = cpu_ns();
            time::sleep(Duration::from_millis(idle_ms as u64)).await;
            report.idle_cpu_ns += cpu_ns().saturating_sub(before);
        }
    }
    report
}

// Spawn one job per index, including when all jobs would fit in a single
// parallel iterator chunk. The scope joins before the ordered reduction.
fn fork_fold(n: usize, work: impl Fn(usize) -> u64 + Sync) -> u64 {
    let mut out = vec![0; n];
    let work = &work;
    rayon::scope(|scope| {
        for (i, slot) in out.iter_mut().enumerate() {
            scope.spawn(move |_| *slot = work(i));
        }
    });
    out.into_iter().fold(0, fold)
}

pub fn s6(arg: &str) -> Report {
    let start = Timer::start();
    let checksum = match arg {
        "99" => fork_fold(1024, |i| {
            spin(i as u64 + 1, if i < 10 { 2_000_000 } else { 2_000 })
        }),
        "90" => fork_fold(1024, |i| {
            spin(i as u64 + 1, if i < 102 { 200_000 } else { 2_000 })
        }),
        "sp" => fork_fold(4096, |i| spin(i as u64 + 1, 4096)),
        "a2a" => fork_fold(16, |p| {
            fork_fold(256, |j| spin((p * 1000 + j + 1) as u64, 4096))
        }),
        _ => usage(),
    };
    let leaves = if matches!(arg, "sp" | "a2a") {
        4096
    } else {
        1024
    };
    start.finish(leaves, checksum)
}

#[cfg(test)]
mod tests {
    use super::forks;

    #[test]
    fn counts_only_forked_children() {
        assert_eq!(forks("bal", 1), 0);
        assert_eq!(forks("unbal", 2), 0);
        assert_eq!(forks("fan4", 1), 3);
        assert_eq!(forks("bal", 24), 75_024);
        assert_eq!(forks("unbal", 24), 5_895);
        assert_eq!(forks("fan4", 8), 65_535);
    }
}
