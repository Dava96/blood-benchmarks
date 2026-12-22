use csv_core::{ReadRecordResult, Reader, ReaderBuilder, Terminator};
use csv_common::*;

fn parse_csv_core(data: &[u8], mode: Mode, opts: BenchOpts) -> Result<PassOut, String> {
    let mut rdr: Reader = ReaderBuilder::new()
        .terminator(Terminator::CRLF)
        .build();
    let mut out = vec![0u8; 64 * 1024];
    let mut ends = vec![0usize; 1024];
    let mut in_pos = 0usize;
    let mut out_pos = 0usize;
    let mut ends_pos = 0usize;
    let mut rows = 0u64;
    let mut fields = 0u64;
    let mut unesc = 0u64;
    let mut h = init_hash(mode);

    loop {
        let (res, nin, nout, nend) = rdr.read_record(
            &data[in_pos..],
            &mut out[out_pos..],
            &mut ends[ends_pos..],
        );
        in_pos += nin;
        // csv_core::Reader records field end offsets relative to the record start across InputEmpty calls.
        let _ = out_pos;
        out_pos += nout;
        ends_pos += nend;

        match res {
            ReadRecordResult::InputEmpty => {
                if in_pos >= data.len() {
                    continue;
                }
            }
            ReadRecordResult::OutputFull => {
                if out_pos > opts.max_field_bytes * opts.max_fields_per_row.min(1024) {
                    return Err("field too large".to_string());
                }
                let new_len = out.len().saturating_mul(2);
                out.resize(new_len, 0);
            }
            ReadRecordResult::OutputEndsFull => {
                if ends_pos > opts.max_fields_per_row {
                    return Err("too many fields".to_string());
                }
                let new_len = ends.len().saturating_mul(2);
                ends.resize(new_len, 0);
            }
            ReadRecordResult::Record => {
                if ends_pos > opts.max_fields_per_row {
                    return Err("too many fields".to_string());
                }
                rows += 1;
                fields += ends_pos as u64;
                let mut prev = 0usize;
                for &end in &ends[..ends_pos] {
                    let f = &out[prev..end];
                    if f.len() > opts.max_field_bytes {
                        return Err("field too large".to_string());
                    }
                    unesc += f.len() as u64;
                    h = fold_field(mode, h, f);
                    prev = end;
                }
                h = fold_row_end(mode, h, ends_pos as u64);
                out_pos = 0;
                ends_pos = 0;
            }
            ReadRecordResult::End => break,
        }
    }
    Ok(PassOut { rows, fields, unesc, hash: h, line: 0 })
}

fn main() {
    run_cli(parse_csv_core);
}
