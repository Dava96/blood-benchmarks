use csv::{ByteRecord, ReaderBuilder, Terminator, WriterBuilder};
use std::env;
use std::fs::File;
use std::io::{self, BufReader, BufWriter, Write};
use std::process;

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        eprintln!("usage: rust_csv_cli [--no-headers] count|select COLS|filter COL == VAL|to-tsv FILE");
        process::exit(2);
    }
    let mut i = 1usize;
    let mut no_headers = false;
    while i < args.len() && args[i].starts_with("--") {
        if args[i] == "--no-headers" {
            no_headers = true;
            i += 1;
        } else {
            eprintln!("unknown opt {}", args[i]);
            process::exit(2);
        }
    }
    let cmd = args[i].as_str();
    i += 1;
    let mut rdr_builder = ReaderBuilder::new();
    rdr_builder
        .has_headers(!no_headers)
        .flexible(true)
        .terminator(Terminator::CRLF)
        .buffer_capacity(256 * 1024);

    match cmd {
        "count" => {
            let path = &args[i];
            let f = File::open(path).unwrap_or_else(|e| { eprintln!("{e}"); process::exit(2); });
            let mut rdr = rdr_builder.from_reader(BufReader::with_capacity(256 * 1024, f));
            let mut rec = ByteRecord::new();
            let mut rows = 0u64;
            let mut cols = 0usize;
            while rdr.read_byte_record(&mut rec).unwrap_or_else(|e| { eprintln!("{e}"); process::exit(2); }) {
                if rows == 0 {
                    cols = rec.len();
                }
                rows += 1;
            }
            println!("{rows}\t{cols}");
        }
        "select" => {
            let cols_arg = &args[i];
            let path = &args[i + 1];
            let cols: Vec<usize> = cols_arg.split(',').map(|s| s.parse::<usize>().unwrap() - 1).collect();
            let f = File::open(path).unwrap();
            let mut rdr = rdr_builder.from_reader(BufReader::with_capacity(256 * 1024, f));
            let stdout = io::stdout();
            let mut wtr = WriterBuilder::new().flexible(true)
                .buffer_capacity(256 * 1024)
                .from_writer(BufWriter::with_capacity(256 * 1024, stdout.lock()));
            let mut rec = ByteRecord::new();
            let mut out = ByteRecord::new();
            while rdr.read_byte_record(&mut rec).unwrap() {
                out.clear();
                for &c in &cols {
                    out.push_field(rec.get(c).unwrap_or(b""));
                }
                wtr.write_byte_record(&out).unwrap();
            }
            wtr.flush().unwrap();
        }
        "filter" => {
            let col: usize = args[i].parse::<usize>().unwrap() - 1;
            let op = args[i + 1].as_str();
            let val = args[i + 2].as_bytes();
            let path = &args[i + 3];
            let f = File::open(path).unwrap();
            let mut rdr = rdr_builder.from_reader(BufReader::with_capacity(256 * 1024, f));
            let stdout = io::stdout();
            let mut wtr = WriterBuilder::new().flexible(true)
                .buffer_capacity(256 * 1024)
                .from_writer(BufWriter::with_capacity(256 * 1024, stdout.lock()));
            let mut rec = ByteRecord::new();
            while rdr.read_byte_record(&mut rec).unwrap() {
                let fv = rec.get(col).unwrap_or(b"");
                let keep = match op {
                    "==" => fv == val,
                    "!=" => fv != val,
                    _ => { eprintln!("bad op"); process::exit(2); }
                };
                if keep {
                    wtr.write_byte_record(&rec).unwrap();
                }
            }
            wtr.flush().unwrap();
        }
        "to-tsv" => {
            let path = &args[i];
            let f = File::open(path).unwrap();
            let mut rdr = rdr_builder.from_reader(BufReader::with_capacity(256 * 1024, f));
            let stdout = io::stdout();
            let mut wtr = WriterBuilder::new().flexible(true)
                .delimiter(b'\t')
                .buffer_capacity(256 * 1024)
                .from_writer(BufWriter::with_capacity(256 * 1024, stdout.lock()));
            let mut rec = ByteRecord::new();
            while rdr.read_byte_record(&mut rec).unwrap() {
                wtr.write_byte_record(&rec).unwrap();
            }
            wtr.flush().unwrap();
        }
        _ => {
            let _ = writeln!(io::stderr(), "unknown cmd {cmd}");
            process::exit(2);
        }
    }
}
