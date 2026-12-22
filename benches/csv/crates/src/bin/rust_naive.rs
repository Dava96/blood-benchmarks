use csv_common::*;

fn parse_naive(data: &[u8], mode: Mode, opts: BenchOpts) -> Result<PassOut, String> {
    let mut i = 0usize;
    let n = data.len();
    let mut rows = 0u64;
    let mut fields = 0u64;
    let mut unesc = 0u64;
    let mut h = init_hash(mode);

    while i < n {
        let mut row: Vec<String> = Vec::new();
        loop {
            if row.len() >= opts.max_fields_per_row {
                return Err(format!("too many fields at line {}", line_at(data, i)));
            }
            let mut field_bytes: Vec<u8> = Vec::new();
            if i < n && data[i] == b'"' {
                i += 1;
                let mut closed = false;
                while i < n {
                    let b = data[i];
                    if b == b'"' {
                        if i + 1 < n && data[i + 1] == b'"' {
                            field_bytes.push(b'"');
                            i += 2;
                        } else {
                            i += 1;
                            closed = true;
                            break;
                        }
                    } else {
                        field_bytes.push(b);
                        i += 1;
                    }
                    if field_bytes.len() > opts.max_field_bytes {
                        return Err(format!("field too large at line {}", line_at(data, i)));
                    }
                }
                if !closed {
                    return Err(format!("unclosed quote at line {}", line_at(data, i)));
                }
                let s = String::from_utf8(field_bytes).map_err(|e| format!("utf8: {e}"))?;
                row.push(s);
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
                while i < n {
                    let b = data[i];
                    if b == b',' || b == b'\n' || b == b'\r' {
                        break;
                    }
                    field_bytes.push(b);
                    if field_bytes.len() > opts.max_field_bytes {
                        return Err(format!("field too large at line {}", line_at(data, i)));
                    }
                    i += 1;
                }
                if row.is_empty() && field_bytes.is_empty() && i < n && (data[i] == b'\n' || data[i] == b'\r') {
                    i += if data[i] == b'\r' && i + 1 < n && data[i + 1] == b'\n' { 2 } else { 1 };
                    break;
                }
                let s = String::from_utf8(field_bytes).map_err(|e| format!("utf8: {e}"))?;
                row.push(s);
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
        let nf = row.len() as u64;
        fields += nf;
        for f in &row {
            let fb = f.as_bytes();
            unesc += fb.len() as u64;
            h = fold_field(mode, h, fb);
        }
        h = fold_row_end(mode, h, nf);
    }
    Ok(PassOut { rows, fields, unesc, hash: h, line: 0 })
}

fn main() {
    run_cli(parse_naive);
}
