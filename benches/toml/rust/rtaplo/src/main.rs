#![forbid(unsafe_code)]

use common::{run_parse_cli, Stats};
use std::process::ExitCode;
use taplo::dom::node::IntegerValue;
use taplo::dom::Node;

fn walk(node: &Node, depth: u64, st: &mut Stats) {
    match node {
        Node::Table(t) => {
            st.tables = st.tables.wrapping_add(1);
            let entries = t.entries().read();
            for (k, v) in entries.iter() {
                st.add_key(k.value(), depth);
                walk(v, depth + 1, st);
            }
        }
        Node::Array(a) => {
            st.arrays = st.arrays.wrapping_add(1);
            let items = a.items().read();
            for item in items.iter() {
                walk(item, depth + 1, st);
            }
        }
        Node::Str(s) => st.add_str(s.value(), depth),
        Node::Integer(n) => {
            let v = match n.value() {
                IntegerValue::Negative(x) => x,
                IntegerValue::Positive(x) => x as i64,
            };
            st.add_int(v);
        }
        Node::Float(x) => st.add_float(x.value()),
        Node::Bool(b) => st.add_bool(b.value()),
        Node::Date(_) => st.add_datetime(),
        Node::Invalid(_) => {}
    }
}

fn main() -> ExitCode {
    run_parse_cli("rtaplo", |data, st| {
        let s = std::str::from_utf8(data).map_err(|e| e.to_string())?;
        let parsed = taplo::parser::parse(s);
        if !parsed.errors.is_empty() {
            return Err(format!("{} syntax error(s)", parsed.errors.len()));
        }
        let dom = parsed.into_dom();
        if let Err(errs) = dom.validate() {
            return Err(format!("{} dom error(s)", errs.count()));
        }
        walk(&dom, 0, st);
        Ok(())
    })
}