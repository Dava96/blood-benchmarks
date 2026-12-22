#![forbid(unsafe_code)]

use common::{run_parse_cli, Stats};
use std::process::ExitCode;
use toml::de::{DeTable, DeValue};

fn walk_table(tbl: &DeTable<'_>, depth: u64, st: &mut Stats) -> Result<(), String> {
    st.tables = st.tables.wrapping_add(1);
    for (k, v) in tbl {
        st.add_key(k.get_ref().as_ref(), depth);
        walk_val(v.get_ref(), depth + 1, st)?;
    }
    Ok(())
}

fn walk_val(v: &DeValue<'_>, depth: u64, st: &mut Stats) -> Result<(), String> {
    match v {
        DeValue::Table(t) => walk_table(t, depth, st)?,
        DeValue::Array(items) => {
            st.arrays = st.arrays.wrapping_add(1);
            for item in items {
                walk_val(item.get_ref(), depth + 1, st)?;
            }
        }
        DeValue::String(s) => st.add_str(s.as_ref(), depth),
        DeValue::Integer(n) => {
            // Matches toml::de::DeInteger::to_i64 + toml::Value's Deserialize range.
            let val = i64::from_str_radix(n.as_str(), n.radix())
                .map_err(|_| "integer number overflowed".to_string())?;
            st.add_int(val);
        }
        DeValue::Float(x) => {
            // Matches toml::de::DeFloat::to_f64 (rejects finite literals overflowing to inf).
            let raw = x.as_str();
            let val: f64 = raw.parse().map_err(|_| "invalid float".to_string())?;
            if val.is_infinite() && !raw.contains("inf") {
                return Err("floating-point number overflowed".to_string());
            }
            st.add_float(val);
        }
        DeValue::Boolean(b) => st.add_bool(*b),
        DeValue::Datetime(_) => st.add_datetime(),
    }
    Ok(())
}

fn main() -> ExitCode {
    run_parse_cli("rtoml12-detable", |data, st| {
        let s = std::str::from_utf8(data).map_err(|e| e.to_string())?;
        let tbl = DeTable::parse(s).map_err(|e: toml::de::Error| e.to_string())?;
        walk_table(tbl.get_ref(), 0, st)
    })
}