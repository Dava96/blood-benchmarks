use csv::{ByteRecord, ReaderBuilder, Terminator};
use csv_common::*;

fn parse_csv_crate(data: &[u8], mode: Mode, opts: BenchOpts) -> Result<PassOut, String> {
    let mut rdr = ReaderBuilder::new()
        .has_headers(false)
        .flexible(true)
        .terminator(Terminator::CRLF)
        .buffer_capacity(64 * 1024)
        .from_reader(data);
    let mut rec = ByteRecord::new();
    let mut rows = 0u64;
    let mut fields = 0u64;
    let mut unesc = 0u64;
    let mut h = init_hash(mode);
    while rdr.read_byte_record(&mut rec).map_err(|e| e.to_string())? {
        let nf = rec.len();
        if nf > opts.max_fields_per_row {
            return Err("too many fields".to_string());
        }
        rows += 1;
        fields += nf as u64;
        for f in rec.iter() {
            if f.len() > opts.max_field_bytes {
                return Err("field too large".to_string());
            }
            unesc += f.len() as u64;
            h = fold_field(mode, h, f);
        }
        h = fold_row_end(mode, h, nf as u64);
    }
    Ok(PassOut { rows, fields, unesc, hash: h, line: 0 })
}

fn main() {
    run_cli(parse_csv_crate);
}
