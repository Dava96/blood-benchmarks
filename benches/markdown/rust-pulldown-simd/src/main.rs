use std::env;
use std::fs;
use std::io::{self, Write};
use std::process::ExitCode;

use pulldown_cmark::{html, Options, Parser};

fn main() -> ExitCode {
    let mut args = env::args_os().skip(1);
    let (Some(mode), Some(path), None) = (args.next(), args.next(), args.next()) else {
        eprintln!("usage: md_pulldown <commonmark|gfm> <file>");
        return ExitCode::from(2);
    };
    let mode_str = mode.to_string_lossy();
    let opts = match mode_str.as_ref() {
        "commonmark" => Options::empty(),
        // Match pkg/md Options.gfm(): tables, strikethrough, tasklists.
        // Exclude ENABLE_GFM (GitHub blockquote alerts) and ENABLE_FOOTNOTES.
        // Note: pulldown-cmark 0.13.6 lacks GFM extended autolink literals and tagfilter.
        "gfm" => Options::ENABLE_TABLES | Options::ENABLE_STRIKETHROUGH | Options::ENABLE_TASKLISTS,
        _ => {
            eprintln!("usage: md_pulldown <commonmark|gfm> <file>");
            return ExitCode::from(2);
        }
    };
    let input = match fs::read_to_string(&path) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("md_pulldown: {}: {}", path.to_string_lossy(), e);
            return ExitCode::from(1);
        }
    };
    let mut out = String::with_capacity(input.len() + (input.len() >> 1) + 64);
    html::push_html(&mut out, Parser::new_ext(&input, opts));
    if let Err(e) = io::stdout().write_all(out.as_bytes()) {
        eprintln!("md_pulldown: stdout: {}", e);
        return ExitCode::from(1);
    }
    ExitCode::SUCCESS
}
