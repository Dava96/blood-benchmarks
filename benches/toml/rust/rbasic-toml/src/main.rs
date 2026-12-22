#![forbid(unsafe_code)]

use common::{run_parse_cli, Stats};
use serde::de::{self, MapAccess, SeqAccess, Visitor};
use serde::{Deserialize, Deserializer};
use std::collections::BTreeMap;
use std::fmt;
use std::process::ExitCode;

enum Val {
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(String),
    Array(Vec<Val>),
    Table(BTreeMap<String, Val>),
}

struct ValVisitor;

impl<'de> Visitor<'de> for ValVisitor {
    type Value = Val;

    fn expecting(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str("a TOML value")
    }

    fn visit_bool<E>(self, v: bool) -> Result<Val, E> {
        Ok(Val::Bool(v))
    }

    fn visit_i64<E>(self, v: i64) -> Result<Val, E> {
        Ok(Val::Int(v))
    }

    fn visit_u64<E: de::Error>(self, v: u64) -> Result<Val, E> {
        Ok(Val::Int(v as i64))
    }

    fn visit_f64<E>(self, v: f64) -> Result<Val, E> {
        Ok(Val::Float(v))
    }

    fn visit_str<E>(self, v: &str) -> Result<Val, E> {
        Ok(Val::Str(v.to_owned()))
    }

    fn visit_string<E>(self, v: String) -> Result<Val, E> {
        Ok(Val::Str(v))
    }

    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Val, A::Error> {
        let mut items = Vec::with_capacity(seq.size_hint().unwrap_or(0));
        while let Some(elem) = seq.next_element::<Val>()? {
            items.push(elem);
        }
        Ok(Val::Array(items))
    }

    fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Val, A::Error> {
        let mut tbl = BTreeMap::new();
        while let Some((k, v)) = map.next_entry::<String, Val>()? {
            tbl.insert(k, v);
        }
        Ok(Val::Table(tbl))
    }
}

impl<'de> Deserialize<'de> for Val {
    fn deserialize<D: Deserializer<'de>>(d: D) -> Result<Val, D::Error> {
        d.deserialize_any(ValVisitor)
    }
}

fn walk_table(tbl: &BTreeMap<String, Val>, depth: u64, st: &mut Stats) {
    st.tables = st.tables.wrapping_add(1);
    for (k, v) in tbl {
        st.add_key(k, depth);
        walk_val(v, depth + 1, st);
    }
}

fn walk_val(v: &Val, depth: u64, st: &mut Stats) {
    match v {
        Val::Table(t) => walk_table(t, depth, st),
        Val::Array(items) => {
            st.arrays = st.arrays.wrapping_add(1);
            for item in items {
                walk_val(item, depth + 1, st);
            }
        }
        Val::Str(s) => st.add_str(s, depth),
        Val::Int(n) => st.add_int(*n),
        Val::Float(x) => st.add_float(*x),
        Val::Bool(b) => st.add_bool(*b),
    }
}

fn main() -> ExitCode {
    run_parse_cli("rbasic-toml", |data, st| {
        let s = std::str::from_utf8(data).map_err(|e| e.to_string())?;
        let tbl: BTreeMap<String, Val> = basic_toml::from_str(s).map_err(|e| e.to_string())?;
        walk_table(&tbl, 0, st);
        Ok(())
    })
}