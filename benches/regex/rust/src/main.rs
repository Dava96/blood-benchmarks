use std::env;
use std::fs;
use std::hint::black_box;
use std::process;

fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.len() < 3 {
        eprintln!("usage: regex-bench-rust <mode> <pattern> <file> [iters]");
        process::exit(2);
    }
    let mode = &args[0];
    let pat = &args[1];
    let path = &args[2];
    let iters: u64 = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(1);

    let text = fs::read_to_string(path).unwrap_or_else(|e| {
        eprintln!("read error: {e}");
        process::exit(2);
    });

    let re = if mode == "bytes_find_all" || mode == "bytes_is_match" {
        regex::RegexBuilder::new(pat).unicode(false).build()
    } else {
        regex::Regex::new(pat)
    }
    .unwrap_or_else(|e| {
        eprintln!("regex error: {e}");
        process::exit(2);
    });

    let is_match = mode == "is_match" || mode == "bytes_is_match";
    let mut total_count: u64 = 0;
    let mut total_lo: u64 = 0;
    let mut total_hi: u64 = 0;

    for _ in 0..iters {
        let hay = black_box(text.as_str());
        if is_match {
            if re.is_match(hay) {
                total_count = total_count.wrapping_add(1);
            }
        } else {
            for m in re.find_iter(hay) {
                total_count = total_count.wrapping_add(1);
                total_lo = total_lo.wrapping_add(m.start() as u64);
                total_hi = total_hi.wrapping_add(m.end() as u64);
            }
        }
    }
    println!("{total_count} {total_lo} {total_hi}");
}
