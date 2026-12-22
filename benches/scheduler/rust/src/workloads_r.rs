use crate::common::{fold, join_fold, numbers, pct, spin, usage, Report, Tally, Timer};
use std::hint::black_box;
use std::io::{self, Write};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::time;

pub async fn r1(arg: &str) -> io::Result<Report> {
    let [n, rounds] = numbers(arg);
    if n == 0 || rounds == 0 {
        usage();
    }
    let listener = TcpListener::bind("127.0.0.1:0").await?;
    let addr = listener.local_addr()?;
    let mut writers = Vec::with_capacity(n);
    let mut readers = Vec::with_capacity(n);
    for _ in 0..n {
        let conn = tokio::spawn(TcpStream::connect(addr));
        let (reader, _) = listener.accept().await?;
        let writer = conn.await.map_err(io::Error::other)??;
        writer.set_nodelay(true)?;
        reader.set_nodelay(true)?;
        writers.push(writer);
        readers.push(reader);
    }
    drop(listener);

    let mut tally = Tally::default();
    let mut jobs = Vec::with_capacity(n);
    let start = Timer::start();
    for r in 0..rounds {
        for mut reader in readers.drain(..) {
            jobs.push(tokio::spawn(async move {
                let mut token = [0; 8];
                reader.read_exact(&mut token).await?;
                Ok::<_, io::Error>((reader, u64::from_le_bytes(token)))
            }));
        }
        for (i, writer) in writers.iter_mut().enumerate() {
            let token = (r * n + i + 1) as u64;
            writer.write_all(&token.to_le_bytes()).await?;
        }
        for job in jobs.drain(..) {
            let (reader, value) = job.await.map_err(io::Error::other)??;
            readers.push(reader);
            tally.add(value);
        }
    }
    Ok(start.finish(n * rounds, tally.checksum()))
}

pub async fn r2(arg: &str) -> Report {
    let [n, waves] = numbers(arg);
    if n == 0 || waves == 0 {
        usage();
    }
    let mut samples = Vec::with_capacity(n * waves);
    let mut checksum = 0;
    let start = Timer::start();
    for w in 0..waves {
        let mut jobs = Vec::with_capacity(n);
        for i in 0..n {
            jobs.push(tokio::spawn(async move {
                let start = Instant::now();
                let value = spin((w * 10_000 + i + 1) as u64, 2000);
                let micros = if (w * 31 + i) % 100 == 0 { 5000 } else { 500 };
                time::sleep(Duration::from_micros(micros)).await;
                (value, start.elapsed().as_nanos() as u64)
            }));
        }
        for job in jobs {
            let (value, latency) = job.await.expect("RPC task failed");
            checksum = fold(checksum, value);
            samples.push(latency);
        }
    }
    start.finish(n * waves, checksum).with_samples(samples)
}

const PERIOD: Duration = Duration::from_millis(1);

async fn probe_lag(due: Instant) -> u64 {
    if Instant::now() < due {
        time::sleep_until(due.into()).await;
    }
    Instant::now().saturating_duration_since(due).as_nanos() as u64
}

pub async fn r3(arg: &str) -> Report {
    let [hogs, hog_steps, probes, iters] = numbers(arg);
    if probes == 0 || iters == 0 {
        usage();
    }
    let mut compute = Vec::with_capacity(hogs);
    let start = Timer::start();
    let epoch = start.wall;
    for h in 0..hogs {
        compute.push(tokio::spawn(
            async move { spin(1000 + h as u64, hog_steps) },
        ));
    }
    let mut tasks = Vec::with_capacity(probes);
    for p in 0..probes {
        tasks.push(tokio::spawn(async move {
            let mut x = p as u64 + 1;
            let mut lags = Vec::with_capacity(iters);
            let mut due = epoch;
            for _ in 0..iters {
                due += PERIOD;
                lags.push(probe_lag(due).await);
                x = spin(x, 15_000);
            }
            (x, lags)
        }));
    }
    let mut checksum = join_fold(0, compute).await;
    let mut samples = Vec::with_capacity(probes * iters);
    for task in tasks {
        let (x, lags) = task.await.expect("probe task failed");
        checksum = fold(checksum, x);
        samples.extend(lags);
    }
    start.finish(probes * iters, checksum).with_samples(samples)
}

pub fn r4(arg: &str) -> Report {
    let [n] = numbers(arg);
    if n == 0 {
        usage();
    }
    let mut samples = Vec::with_capacity(n);
    let mut out = vec![0; n];
    let start = Timer::start();
    rayon::scope(|scope| {
        for (i, slot) in out.iter_mut().enumerate() {
            let start = Instant::now();
            scope.spawn(move |_| *slot = spin(i as u64 + 1, 32));
            samples.push(start.elapsed().as_nanos() as u64);
        }
    });
    start
        .finish(n, out.into_iter().fold(0, fold))
        .with_samples(samples)
}

pub async fn steady(arg: &str, width: usize) -> Report {
    let [duration_ms, workers] = numbers(arg);
    if duration_ms == 0 {
        usage();
    }
    let ops = Arc::new(AtomicU64::new(0));
    let lags = Arc::new(Mutex::new(Vec::new()));
    let mut tasks = Vec::with_capacity(workers + 4);
    let start = Timer::start();
    let epoch = start.wall;
    let deadline = epoch + Duration::from_millis(duration_ms as u64);
    for i in 0..workers {
        let ops = ops.clone();
        tasks.push(tokio::spawn(async move {
            let mut x = i as u64 + 1;
            while Instant::now() < deadline {
                x = spin(x, 50_000);
                ops.fetch_add(1, Ordering::Relaxed);
                // Give timers and probes a turn even with all workers busy.
                tokio::task::yield_now().await;
            }
            black_box(x);
        }));
    }
    for p in 1..=4 {
        let lags = lags.clone();
        tasks.push(tokio::spawn(async move {
            let mut due = epoch + PERIOD;
            while due <= deadline && Instant::now() < deadline {
                let lag = probe_lag(due).await;
                lags.lock().expect("probe lags").push(lag);
                black_box(spin(black_box(p), 5000));
                due += PERIOD;
            }
        }));
    }

    let mut previous = 0;
    let mut samples = Vec::new();
    let mut emit = |sec: usize| {
        let current = ops.load(Ordering::Relaxed);
        let mut window = std::mem::take(&mut *lags.lock().expect("probe lags"));
        window.sort_unstable();
        println!(
            "WINDOW sec={sec} ops={} width={width} lag_p50_ns={} lag_p99_ns={}",
            current - previous,
            pct(&window, 500),
            pct(&window, 990)
        );
        io::stdout().flush().expect("window output");
        previous = current;
        samples.extend(window);
    };
    for sec in 1..=(duration_ms - 1) / 1000 {
        time::sleep_until((epoch + Duration::from_secs(sec as u64)).into()).await;
        emit(sec);
    }
    for task in tasks {
        task.await.expect("steady task failed");
    }
    let report = start.finish(ops.load(Ordering::Relaxed) as usize, 0);
    // Include work that was in flight at the final full-second boundary.
    if duration_ms % 1000 == 0 {
        emit(duration_ms / 1000);
    } else {
        samples.append(&mut lags.lock().expect("probe lags"));
    }
    report.with_samples(samples)
}
