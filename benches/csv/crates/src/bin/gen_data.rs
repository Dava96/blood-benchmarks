use std::env;
use std::fs::{self, File};
use std::io::{BufWriter, Write};
use std::path::Path;

const TARGET_BYTES: usize = 48 * 1024 * 1024; // 50,331,648

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        x
    }
    fn pick<'a, T>(&mut self, xs: &'a [T]) -> &'a T {
        let i = (self.next() as usize) % xs.len();
        &xs[i]
    }
}

fn stats_and_write(dir: &Path, name: &str, buf: &[u8], rows: u64, fields: u64) {
    let p = dir.join(format!("{name}.csv"));
    let mut w = BufWriter::new(File::create(&p).unwrap());
    w.write_all(buf).unwrap();
    w.flush().unwrap();
    let mut quotes = 0u64;
    let mut lfs = 0u64;
    let mut crs = 0u64;
    let mut commas = 0u64;
    for &b in buf {
        match b {
            b'"' => quotes += 1,
            b'\n' => lfs += 1,
            b'\r' => crs += 1,
            b',' => commas += 1,
            _ => {}
        }
    }
    println!(
        "DATASET name={name} bytes={} rows={rows} fields={fields} quotes={quotes} lf={lfs} cr={crs} commas={commas}",
        buf.len()
    );
}

fn gen_plain_ascii(dir: &Path) {
    let mut rng = Rng(0x2026_1208_0001_u64);
    let mut out = Vec::with_capacity(TARGET_BYTES + 1024);
    let regions = ["us-east", "us-west", "eu-west", "ap-south", "eu-cent", "us-cent"];
    let statuses = ["ok", "pend", "fail", "skip", "done", "retry"];
    let mut rows = 0u64;
    let mut fields = 0u64;
    while out.len() < TARGET_BYTES {
        let id = 100000 + rows;
        let a = rng.next() % 100000;
        let b = (rng.next() % 99999) as i64 - 50000;
        let c = rng.next() % 10000;
        let d = rng.next() % 999;
        let reg = rng.pick(&regions);
        let st = rng.pick(&statuses);
        let e = rng.next() % 100;
        let f = rng.next() % 1000000;
        let g = rng.next() % 50;
        let r = rng.next() % 120;
        if r == 0 {
            writeln!(out, "{id},{a},{b},{c}.{d:03},{reg},{st},{e},{f}").unwrap();
            fields += 8;
        } else if r == 1 {
            writeln!(out, "{id},{a},{b},{c}.{d:03},{reg},{st},{e},{f},{g},t{g},x{e}").unwrap();
            fields += 11;
        } else {
            writeln!(out, "{id},{a},{b},{c}.{d:03},{reg},{st},{e},{f},{g},t{g}").unwrap();
            fields += 10;
        }
        rows += 1;
    }
    stats_and_write(dir, "plain_ascii", &out, rows, fields);
}

fn gen_mixed_quotes(dir: &Path) {
    let mut rng = Rng(0x2026_1208_0002_u64);
    let mut out = Vec::with_capacity(TARGET_BYTES + 1024);
    let streets = [
        "\"123 Main St, Apt 4B\"",
        "\"742 Evergreen Terrace, Suite 200\"",
        "\"10 Downing St, Westminster\"",
        "\"1600 Amphitheatre Pkwy, Bldg 40\"",
        "\"42 \"\"Old\"\" Mill Rd, Unit 9\"",
        "\"88 Market St, Floor 12, West\"",
    ];
    let items = [
        "\"Widget, \"\"Pro\"\" Edition\"",
        "\"Cable, USB-C, 2m\"",
        "\"Keyboard, Mechanical (65%)\"",
        "\"Adapter, \"\"Fast\"\" Charge\"",
        "\"Stand, Aluminum, Matte\"",
    ];
    let notes = [
        "\"leave at door, thanks\"",
        "none",
        "\"call \"\"Alex\"\" on arrival, ext 4\"",
        "rush",
        "standard",
        "\"fragile, handle w/ care\"",
    ];
    let cities = ["Portland", "Seattle", "Austin", "Denver", "Boston", "Chicago"];
    let states = ["OR", "WA", "TX", "CO", "MA", "IL"];
    let mut rows = 0u64;
    let mut fields = 0u64;
    while out.len() < TARGET_BYTES {
        let oid = 5000000 + rows;
        let uid = rng.next() % 200000;
        let qty = 1 + (rng.next() % 12);
        let cents = rng.next() % 99999;
        let street = rng.pick(&streets);
        let item = rng.pick(&items);
        let note = rng.pick(&notes);
        let ci = (rng.next() as usize) % cities.len();
        let zip = 10000 + (rng.next() % 89999);
        let code = rng.next() % 9999;
        writeln!(
            out,
            "{oid},{uid},{item},{qty},{cents},{street},{},{},{zip},USD,{note},v{code}",
            cities[ci], states[ci]
        ).unwrap();
        rows += 1;
        fields += 12;
    }
    stats_and_write(dir, "mixed_quotes", &out, rows, fields);
}

fn gen_heavy_escapes(dir: &Path) {
    let mut rng = Rng(0x2026_1208_0003_u64);
    let mut out = Vec::with_capacity(TARGET_BYTES + 2048);
    let titles = [
        "\"fix: \"\"foo\"\" vs \"\"bar\"\" on \"\"baz\"\"\"",
        "\"bug: quote \"\"\"\" inside \"\"key\"\"=\"\"val\"\"\"",
        "\"perf: \"\"fast\"\" path breaks \"\"a,b\"\"\"",
        "\"feat: parse \"\"x\"\", \"\"y\"\", \"\"z\"\" cleanly\"",
    ];
    let bodies = [
        "\"repro: run cmd \"\"a\"\" \"\"b\"\"\nexpected: \"\"ok\"\"\ngot: \"\"err, retry\"\"\"",
        "\"line1 \"\"alpha\"\" \"\"beta\"\"\r\nline2 \"\"gamma\"\" \"\"delta\"\"\nline3 \"\"end\"\"\"",
        "\"json: {\"\"id\"\":1,\"\"msg\"\":\"\"hi, \"\"world\"\"\"\",\"\"ok\"\":true}\ndone\"",
        "\"said \"\"wait, \"\"no\"\", \"\"yes\"\"\"\"\nnext: \"\"check \"\"all\"\"\"\"\r\nok\"",
        "\"diff:\n- \"\"old_a\"\", \"\"old_b\"\"\n+ \"\"new_a\"\", \"\"new_b\"\"\"",
    ];
    let labels = [
        "\"bug,\"\"p0\"\",\"\"parser\"\"\"",
        "\"perf,\"\"simd\"\",\"\"core\"\"\"",
        "\"docs,\"\"api\"\"\"",
        "\"\"\"needs-triage\"\",\"\"csv\"\"\"",
    ];
    let states = ["open", "closed", "triaged"];
    let mut rows = 0u64;
    let mut fields = 0u64;
    while out.len() < TARGET_BYTES {
        let id = 1 + rows;
        let t = rng.pick(&titles);
        let b = rng.pick(&bodies);
        let l = rng.pick(&labels);
        let s = rng.pick(&states);
        let u = rng.next() % 5000;
        writeln!(out, "{id},{s},u{u},{t},{l},{b}").unwrap();
        rows += 1;
        fields += 6;
    }
    stats_and_write(dir, "heavy_escapes", &out, rows, fields);
}

fn gen_wide_50col(dir: &Path) {
    let mut rng = Rng(0x2026_1208_0004_u64);
    let mut out = Vec::with_capacity(TARGET_BYTES + 2048);
    let qvals = ["\"a,b\"", "\"x,y\"", "\"k\"", "\"1,2\"", "\"m,n\""];
    let mut rows = 0u64;
    let mut fields = 0u64;
    while out.len() < TARGET_BYTES {
        for c in 0..50usize {
            if c > 0 {
                out.push(b',');
            }
            if c % 10 == 3 {
                out.extend_from_slice(rng.pick(&qvals).as_bytes());
            } else {
                let r = rng.next();
                match r % 6 {
                    0 => {}
                    1 => write!(out, "{}", r % 10).unwrap(),
                    2 => write!(out, "{}", r % 1000).unwrap(),
                    3 => out.extend_from_slice(if (r & 8) == 0 { b"true" } else { b"false" }),
                    4 => write!(out, "{}", r % 99999).unwrap(),
                    _ => write!(out, "f{}", r % 99).unwrap(),
                }
            }
        }
        out.push(b'\n');
        rows += 1;
        fields += 50;
    }
    stats_and_write(dir, "wide_50col", &out, rows, fields);
}

fn gen_unicode_utf8(dir: &Path) {
    let mut rng = Rng(0x2026_1208_0005_u64);
    let mut out = Vec::with_capacity(TARGET_BYTES + 1024);
    let names = ["café", "naïve", "東京", "大阪", "Αθήνα", "Łódź", "Київ", "München", "São Paulo", "🚀fast"];
    let quoted = [
        "\"café, résumé\"",
        "\"東京, 日本\"",
        "\"Привет, мир!\"",
        "\"Αθήνα, Ελλάδα\"",
        "\"Zażółć, gęślą\"",
        "\"🚀, ✨, 🎉\"",
    ];
    let mut rows = 0u64;
    let mut fields = 0u64;
    while out.len() < TARGET_BYTES {
        let id = rows + 1;
        let n1 = rng.pick(&names);
        let n2 = rng.pick(&names);
        let q1 = rng.pick(&quoted);
        let q2 = rng.pick(&quoted);
        let v1 = rng.next() % 10000;
        let v2 = rng.next() % 1000;
        let s = format!("{id},{n1},{q1},{v1},{n2},{q2},{v2},ok,utf8,v1\r\n");
        out.extend_from_slice(s.as_bytes());
        rows += 1;
        fields += 10;
    }
    stats_and_write(dir, "unicode_utf8", &out, rows, fields);
}

fn gen_fixtures(dir: &Path) {
    let edge = b"a,b,c\n\"hello, world\",\"a\"\"b\",plain\n\"multi\nline\",\"cr\rinside\",\"crlf\r\nhere\"\r\n\"\"\"\"\"\",\"\",z\n1,2,3\nx,y,last_no_nl";
    fs::write(dir.join("edge_cases.csv"), edge).unwrap();

    let mut os = b"ok,".to_vec();
    os.resize(os.len() + 1200, b'a');
    os.extend_from_slice(b",end\n");
    fs::write(dir.join("oversize_field.csv"), &os).unwrap();

    let mut oq = b"ok,\"".to_vec();
    for _ in 0..120 {
        oq.extend_from_slice(b"abcdefghij\"\"");
    }
    oq.extend_from_slice(b"\",end\n");
    fs::write(dir.join("oversize_quoted.csv"), &oq).unwrap();

    let tmf = (1..=20).map(|i| format!("c{i}")).collect::<Vec<_>>().join(",") + "\n";
    fs::write(dir.join("too_many_fields.csv"), tmf.as_bytes()).unwrap();
}

fn main() {
    let dir_s = env::args().nth(1).expect("usage: gen_data OUT_DIR");
    let dir = Path::new(&dir_s);
    fs::create_dir_all(dir).unwrap();
    gen_plain_ascii(dir);
    gen_mixed_quotes(dir);
    gen_heavy_escapes(dir);
    gen_wide_50col(dir);
    gen_unicode_utf8(dir);
    gen_fixtures(dir);
}
