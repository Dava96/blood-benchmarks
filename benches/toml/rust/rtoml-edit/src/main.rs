#![forbid(unsafe_code)]

use common::{fnv1a, run_parse_cli, Stats};
use std::fs;
use std::io::Write;
use std::process::ExitCode;
use toml_edit::{DocumentMut, Item, Table, TableLike, Value};

fn walk_table(tbl: &Table, depth: u64, st: &mut Stats) {
    st.tables = st.tables.wrapping_add(1);
    for (k, v) in tbl.iter() {
        st.add_key(k, depth);
        walk_item(v, depth + 1, st);
    }
}

fn walk_item(item: &Item, depth: u64, st: &mut Stats) {
    match item {
        Item::None => {}
        Item::Table(t) => walk_table(t, depth, st),
        Item::ArrayOfTables(aot) => {
            st.arrays = st.arrays.wrapping_add(1);
            for t in aot.iter() {
                walk_table(t, depth + 1, st);
            }
        }
        Item::Value(v) => walk_val(v, depth, st),
    }
}

fn walk_val(v: &Value, depth: u64, st: &mut Stats) {
    match v {
        Value::String(s) => st.add_str(s.value(), depth),
        Value::Integer(n) => st.add_int(*n.value()),
        Value::Float(x) => st.add_float(*x.value()),
        Value::Boolean(b) => st.add_bool(*b.value()),
        Value::Datetime(_) => st.add_datetime(),
        Value::Array(arr) => {
            st.arrays = st.arrays.wrapping_add(1);
            for elem in arr.iter() {
                walk_val(elem, depth + 1, st);
            }
        }
        Value::InlineTable(it) => {
            st.tables = st.tables.wrapping_add(1);
            for (k, elem) in it.iter() {
                st.add_key(k, depth);
                walk_val(elem, depth + 1, st);
            }
        }
    }
}

enum Seg {
    Key(String),
    Idx(usize),
}

fn parse_path(p: &str) -> Result<Vec<Seg>, String> {
    let mut segs = Vec::new();
    let bytes = p.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'.' {
            i += 1;
            continue;
        }
        if bytes[i] == b'[' {
            let start = i + 1;
            let end = p[start..]
                .find(']')
                .map(|k| start + k)
                .ok_or_else(|| format!("unclosed '[' in {p}"))?;
            let idx: usize = p[start..end]
                .parse()
                .map_err(|_| format!("bad index in {p}"))?;
            segs.push(Seg::Idx(idx));
            i = end + 1;
        } else {
            let start = i;
            while i < bytes.len() && bytes[i] != b'.' && bytes[i] != b'[' {
                i += 1;
            }
            segs.push(Seg::Key(p[start..i].to_string()));
        }
    }
    Ok(segs)
}

fn apply_set(doc: &mut DocumentMut, segs: &[Seg], raw_val: &str) -> Result<(), String> {
    let mut new_val: Value = raw_val
        .parse()
        .map_err(|e| format!("bad raw value {raw_val}: {e}"))?;
    let mut cur: &mut Item = doc.as_item_mut();
    for seg in segs {
        cur = match seg {
            Seg::Key(k) => cur
                .get_mut(k.as_str())
                .ok_or_else(|| format!("missing key {k}"))?,
            Seg::Idx(idx) => match cur {
                Item::ArrayOfTables(aot) => {
                    let t = aot
                        .get_mut(*idx)
                        .ok_or_else(|| format!("missing aot[{idx}]"))?;
                    // Navigate remaining segments via table directly
                    let rem_pos = segs
                        .iter()
                        .position(|s| std::ptr::eq(s, seg))
                        .unwrap()
                        + 1;
                    let mut sub: &mut dyn TableLike = t;
                    for (j, rseg) in segs[rem_pos..].iter().enumerate() {
                        let is_last = rem_pos + j + 1 == segs.len();
                        match rseg {
                            Seg::Key(rk) => {
                                if is_last {
                                    let slot = sub
                                        .get_mut(rk.as_str())
                                        .ok_or_else(|| format!("missing key {rk}"))?;
                                    if let Some(old_v) = slot.as_value() {
                                        let decor = old_v.decor().clone();
                                        *new_val.decor_mut() = decor;
                                    }
                                    *slot = Item::Value(new_val);
                                    return Ok(());
                                } else {
                                    sub = sub
                                        .get_mut(rk.as_str())
                                        .and_then(|it| it.as_table_like_mut())
                                        .ok_or_else(|| format!("missing table {rk}"))?;
                                }
                            }
                            Seg::Idx(_) => return Err("nested index unsupported".into()),
                        }
                    }
                    return Err("cannot replace whole aot table".into());
                }
                _ => return Err("index on non-aot item".into()),
            },
        };
    }
    if let Some(old_v) = cur.as_value() {
        let decor = old_v.decor().clone();
        *new_val.decor_mut() = decor;
    }
    *cur = Item::Value(new_val);
    Ok(())
}

fn run_edit(args: &[String], dump: bool) -> ExitCode {
    if args.len() < 3 {
        eprintln!("usage: rtoml-edit edit <file> <ops> [iters]");
        return ExitCode::from(2);
    }
    let data = match fs::read(&args[1]) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("io error: {e}");
            return ExitCode::from(2);
        }
    };
    let ops_text = match fs::read_to_string(&args[2]) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("io error: {e}");
            return ExitCode::from(2);
        }
    };
    let mut ops = Vec::new();
    for line in ops_text.lines().filter(|l| !l.is_empty()) {
        let parts: Vec<&str> = line.splitn(3, '\t').collect();
        if parts.len() == 3 && parts[0] == "set" {
            match parse_path(parts[1]) {
                Ok(segs) => ops.push((segs, parts[2].to_string())),
                Err(e) => {
                    eprintln!("ops error: {e}");
                    return ExitCode::from(2);
                }
            }
        }
    }
    let iters: u64 = if dump {
        1
    } else {
        args.get(3).and_then(|s| s.parse().ok()).unwrap_or(1)
    };
    let mut total_bytes: u64 = 0;
    let mut acc_hash: u64 = 0;
    for _ in 0..iters {
        let s = match std::str::from_utf8(&data) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("utf8 error: {e}");
                return ExitCode::from(1);
            }
        };
        let mut doc: DocumentMut = match s.parse() {
            Ok(d) => d,
            Err(e) => {
                eprintln!("parse error: {e}");
                return ExitCode::from(1);
            }
        };
        for (segs, raw_val) in &ops {
            if let Err(e) = apply_set(&mut doc, segs, raw_val) {
                eprintln!("edit error: {e}");
                return ExitCode::from(1);
            }
        }
        let rendered = doc.to_string();
        if dump {
            let _ = std::io::stdout().write_all(rendered.as_bytes());
            return ExitCode::SUCCESS;
        }
        let rb = rendered.as_bytes();
        total_bytes = total_bytes.wrapping_add(rb.len() as u64);
        acc_hash = acc_hash.wrapping_add(fnv1a(rb));
    }
    println!(
        "ok edit iters={} ops={} bytes={} hash={:016x}",
        iters,
        ops.len(),
        total_bytes,
        acc_hash
    );
    ExitCode::SUCCESS
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let Some(cmd) = args.first().map(|s| s.as_str()) {
        if cmd == "edit" {
            return run_edit(&args, false);
        }
        if cmd == "edit-dump" {
            return run_edit(&args, true);
        }
    }
    run_parse_cli("rtoml-edit", |data, st| {
        let s = std::str::from_utf8(data).map_err(|e| e.to_string())?;
        let doc: DocumentMut = s.parse().map_err(|e: toml_edit::TomlError| e.to_string())?;
        walk_table(doc.as_table(), 0, st);
        Ok(())
    })
}