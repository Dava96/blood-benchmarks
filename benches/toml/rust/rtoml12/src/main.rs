#![forbid(unsafe_code)]

use common::{run_parse_cli, Stats};
use std::process::ExitCode;
use toml::Value;

fn walk_table(tbl: &toml::Table, depth: u64, st: &mut Stats) {
    st.tables = st.tables.wrapping_add(1);
    for (k, v) in tbl {
        st.add_key(k, depth);
        walk_val(v, depth + 1, st);
    }
}

fn walk_val(v: &Value, depth: u64, st: &mut Stats) {
    match v {
        Value::Table(t) => walk_table(t, depth, st),
        Value::Array(items) => {
            st.arrays = st.arrays.wrapping_add(1);
            for item in items {
                walk_val(item, depth + 1, st);
            }
        }
        Value::String(s) => st.add_str(s, depth),
        Value::Integer(n) => st.add_int(*n),
        Value::Float(x) => st.add_float(*x),
        Value::Boolean(b) => st.add_bool(*b),
        Value::Datetime(_) => st.add_datetime(),
    }
}

fn main() -> ExitCode {
    run_parse_cli("rtoml12", |data, st| {
        let s = std::str::from_utf8(data).map_err(|e| e.to_string())?;
        let tbl: toml::Table = s.parse().map_err(|e: toml::de::Error| e.to_string())?;
        walk_table(&tbl, 0, st);
        Ok(())
    })
}