#![forbid(unsafe_code)]

mod common;
mod workloads_r;
mod workloads_s;

use common::{numbers, pct, usage};
use std::thread::available_parallelism;

fn unavailable(reason: impl std::fmt::Display) -> ! {
    eprintln!("scheduler-bench: {reason}");
    std::process::exit(3)
}

fn main() {
    let args: Vec<_> = std::env::args().skip(1).collect();
    if !(2..=3).contains(&args.len()) {
        usage();
    }
    let workload = args[0].as_str();
    let threads = match args[1].as_str() {
        "auto" => 0,
        s => numbers::<1>(s)[0],
    };
    let width = if threads == 0 {
        available_parallelism().map_or(1, usize::from)
    } else {
        threads
    };
    let arg = args.get(2).map_or("", String::as_str);
    let default = match workload {
        "s1" => "128",
        "s2" => "bal:24",
        "s3" => "64:1:8",
        "s4" => "mpmc:64",
        "s5" => "200:3",
        "s6" => "99",
        "r1" => "256:8",
        "r2" => "64:4",
        "r3" => "4:15000000:16:50",
        "r4" => "50000",
        "steady" => "4000:4",
        _ => usage(),
    };
    let input = if arg.is_empty() { default } else { arg };

    // Each workload times its work after the scheduler is ready.
    let mut report = if matches!(workload, "s2" | "s6" | "r4") {
        let pool = rayon::ThreadPoolBuilder::new()
            .num_threads(width)
            .build()
            .unwrap_or_else(|e| unavailable(e));
        pool.install(|| match workload {
            "s2" => workloads_s::s2(input),
            "s6" => workloads_s::s6(input),
            "r4" => workloads_r::r4(input),
            _ => unreachable!(),
        })
    } else {
        let mut builder = tokio::runtime::Builder::new_multi_thread();
        builder.worker_threads(width).enable_time().enable_io();
        if workload == "r1" {
            // Limit blocking socket reads independently of the number of pairs.
            builder.max_blocking_threads(width);
        }
        let runtime = builder.build().unwrap_or_else(|e| unavailable(e));
        runtime.block_on(async {
            match workload {
                "s1" => workloads_s::s1(input).await,
                "s3" => workloads_s::s3(input).await,
                "s4" => workloads_s::s4(input).await,
                "s5" => workloads_s::s5(input).await,
                "r1" => workloads_r::r1(input)
                    .await
                    .unwrap_or_else(|e| unavailable(e)),
                "r2" => workloads_r::r2(input).await,
                "r3" => workloads_r::r3(input).await,
                "steady" => workloads_r::steady(input, width).await,
                _ => unreachable!(),
            }
        })
    };
    report.samples.sort_unstable();
    let rank = |p| pct(&report.samples, p);
    let (p99, p999) = if workload == "s5" {
        (0, 0)
    } else {
        (rank(990), rank(999))
    };
    println!(
        "RESULT workload={workload} runtime=rust_rt threads={threads} width={width} arg={arg} \
         elapsed_ns={} cpu_ns={} idle_cpu_ns={} ops={} p50_ns={} p99_ns={p99} \
         p999_ns={p999} max_ns={} checksum={}",
        report.elapsed_ns,
        report.cpu_ns,
        report.idle_cpu_ns,
        report.ops,
        rank(500),
        rank(1000),
        report.checksum
    );
}
