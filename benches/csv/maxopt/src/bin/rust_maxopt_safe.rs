use memchr::{memchr, memchr3};
use csv_maxopt::*;

fn unescape_memchr(src: &[u8], out: &mut Vec<u8>) {
    out.clear();
    let mut p = 0usize;
    let n = src.len();
    while let Some(rel) = memchr(b'"', &src[p..]) {
        let hit = p + rel;
        out.extend_from_slice(&src[p..=hit]);
        p = if hit + 1 < n && src[hit + 1] == b'"' { hit + 2 } else { hit + 1 };
    }
    if p < n {
        out.extend_from_slice(&src[p..]);
    }
}

fn parse_maxopt_safe(data: &[u8], mode: Mode, opts: BenchOpts) -> Result<PassOut, String> {
    let n = data.len();
    let mut i = 0usize;
    let mut rows = 0u64;
    let mut fields = 0u64;
    let mut unesc = 0u64;
    let mut h = init_hash(mode);
    let mut scratch = Vec::with_capacity(4096);

    while i < n {
        let mut nf = 0usize;
        loop {
            if nf >= opts.max_fields_per_row {
                return Err(format!("too many fields at line {}", line_at(data, i)));
            }
            if i < n && data[i] == b'"' {
                let cstart = i + 1;
                let cap_end = (cstart.saturating_add(opts.max_field_bytes).saturating_add(1)).min(n);
                let mut q = cstart;
                let mut has_esc = false;
                let close = loop {
                    match memchr(b'"', &data[q..cap_end]) {
                        None => {
                            if cap_end < n {
                                return Err(format!("field too large at line {}", line_at(data, cstart)));
                            }
                            return Err(format!("unclosed quote at line {}", line_at(data, n)));
                        }
                        Some(rel) => {
                            let hit = q + rel;
                            if hit + 1 < n && data[hit + 1] == b'"' {
                                has_esc = true;
                                q = hit + 2;
                                if q > cap_end {
                                    return Err(format!("field too large at line {}", line_at(data, cstart)));
                                }
                            } else {
                                break hit;
                            }
                        }
                    }
                };
                if close - cstart > opts.max_field_bytes {
                    return Err(format!("field too large at line {}", line_at(data, cstart)));
                }
                let f: &[u8] = if has_esc {
                    unescape_memchr(&data[cstart..close], &mut scratch);
                    &scratch
                } else {
                    &data[cstart..close]
                };
                nf += 1;
                unesc += f.len() as u64;
                h = fold_field(mode, h, f);
                i = close + 1;
                if i >= n {
                    break;
                }
                match data[i] {
                    b',' => i += 1,
                    b'\n' => { i += 1; break; }
                    b'\r' => {
                        i += if i + 1 < n && data[i + 1] == b'\n' { 2 } else { 1 };
                        break;
                    }
                    _ => return Err(format!("trailing after quote at line {}", line_at(data, i))),
                }
            } else {
                let start = i;
                let cap_end = (start.saturating_add(opts.max_field_bytes).saturating_add(1)).min(n);
                let stop = match memchr3(b',', b'\n', b'\r', &data[start..cap_end]) {
                    Some(rel) => start + rel,
                    None => cap_end,
                };
                if stop - start > opts.max_field_bytes {
                    return Err(format!("field too large at line {}", line_at(data, start)));
                }
                if nf == 0 && stop == start && stop < n && (data[stop] == b'\n' || data[stop] == b'\r') {
                    i = stop + if data[stop] == b'\r' && stop + 1 < n && data[stop + 1] == b'\n' { 2 } else { 1 };
                    break;
                }
                let f = &data[start..stop];
                nf += 1;
                unesc += f.len() as u64;
                h = fold_field(mode, h, f);
                i = stop;
                if i >= n {
                    break;
                }
                match data[i] {
                    b',' => i += 1,
                    b'\n' => { i += 1; break; }
                    b'\r' => {
                        i += if i + 1 < n && data[i + 1] == b'\n' { 2 } else { 1 };
                        break;
                    }
                    _ => unreachable!(),
                }
            }
        }
        rows += 1;
        fields += nf as u64;
        h = fold_row_end(mode, h, nf as u64);
    }
    Ok(PassOut { rows, fields, unesc, hash: h, line: 0 })
}

fn main() {
    run_cli(parse_maxopt_safe);
}
