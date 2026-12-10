//! `cipfs-tui` — standalone alias over `cipfs::tui::run` (docs/PLAN_TUI.md).
//!
//! Canonical entry point is `cipfs tui`; this binary keeps the standalone
//! name without requiring the `cli` (clap) feature.

use std::path::PathBuf;

use cipfs::tui::{Tab, TuiOptions, USAGE};

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match parse(&args) {
        Ok(None) => {}
        Ok(Some(opts)) => {
            if let Err(e) = cipfs::tui::run(opts) {
                eprintln!("cipfs-tui: {e}");
                std::process::exit(1);
            }
        }
        Err(msg) => {
            eprintln!("cipfs-tui: {msg}\n{USAGE}");
            std::process::exit(2);
        }
    }
}

fn parse(args: &[String]) -> Result<Option<TuiOptions>, String> {
    if args.iter().any(|a| a == "--version" || a == "-V") {
        println!("cipfs-tui {}", cipfs::version());
        return Ok(None);
    }
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!("{USAGE}");
        return Ok(None);
    }
    let mut opts = TuiOptions::default();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--online" => {
                opts.online = true;
                i += 1;
            }
            "--demo" => {
                opts.demo = true;
                i += 1;
            }
            "--screenshot" => {
                let dir = args
                    .get(i + 1)
                    .ok_or("--screenshot requires a directory")?;
                opts.screenshot = Some(PathBuf::from(dir));
                i += 2;
            }
            "--tab" => {
                let raw = args.get(i + 1).ok_or("--tab requires 1-4 or a tab name")?;
                opts.tab = Some(raw.parse::<Tab>()?);
                i += 2;
            }
            flag if flag.starts_with('-') => return Err(format!("unknown flag {flag}")),
            repo => {
                if opts.repo.is_some() {
                    return Err(format!("unexpected extra argument {repo}"));
                }
                opts.repo = Some(PathBuf::from(repo));
                i += 1;
            }
        }
    }
    Ok(Some(opts))
}
