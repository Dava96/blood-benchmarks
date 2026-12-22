use std::env;
use std::fs;
use std::io::{self, Write};
use std::process::ExitCode;

use comrak::{format_html, parse_document, Arena, Options};

fn main() -> ExitCode {
    let mut args = env::args_os().skip(1);
    let (Some(mode), Some(path), None) = (args.next(), args.next(), args.next()) else {
        eprintln!("usage: md_comrak <commonmark|gfm> <file>");
        return ExitCode::from(2);
    };
    let mut opts = Options::default();
    opts.render.r#unsafe = true;
    match mode.to_string_lossy().as_ref() {
        "commonmark" => {}
        // Match pkg/md Options.gfm(): tables, strikethrough, tasklists, extended autolinks.
        // Note: comrak removed tagfilter in 0.56.0; footnotes and alerts remain disabled.
        "gfm" => {
            opts.extension.table = true;
            opts.extension.strikethrough = true;
            opts.extension.tasklist = true;
            opts.extension.autolink = true;
        }
        _ => {
            eprintln!("usage: md_comrak <commonmark|gfm> <file>");
            return ExitCode::from(2);
        }
    }
    let input = match fs::read_to_string(&path) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("md_comrak: {}: {}", path.to_string_lossy(), e);
            return ExitCode::from(1);
        }
    };
    let arena = Arena::new();
    let root = parse_document(&arena, &input, &opts);
    let mut out = String::with_capacity(input.len() + (input.len() >> 1) + 64);
    if let Err(e) = format_html(root, &opts, &mut out) {
        eprintln!("md_comrak: format_html: {}", e);
        return ExitCode::from(1);
    }
    if let Err(e) = io::stdout().write_all(out.as_bytes()) {
        eprintln!("md_comrak: stdout: {}", e);
        return ExitCode::from(1);
    }
    ExitCode::SUCCESS
}
