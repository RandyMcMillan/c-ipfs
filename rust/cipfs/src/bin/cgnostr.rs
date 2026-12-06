//! `cgnostr` — the c-gnostr event-generation subset in Rust, via the FFI
//! nostr functions. Aligned with cmd/c-gnostr for the shared flags
//! (--sec/--kind/--content); alignment tests compare structure (the FFI's
//! sign call stamps created_at itself, so ids match only within the same
//! second — structural equality + signature validity are the gate).
//!
//! Usage:
//!   cgnostr --sec <hex> --kind <n> --content <text>   (signed event JSON)
//!   cgnostr --version

use std::process::ExitCode;

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut sec: Option<String> = None;
    let mut kind: i32 = 1;
    let mut content: Option<String> = None;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--sec" if i + 1 < args.len() => {
                sec = Some(args[i + 1].clone());
                i += 2;
            }
            "--kind" if i + 1 < args.len() => {
                kind = args[i + 1].parse().unwrap_or(1);
                i += 2;
            }
            "--content" if i + 1 < args.len() => {
                content = Some(args[i + 1].clone());
                i += 2;
            }
            "--version" => {
                println!("cgnostr {}", cipfs::version());
                return ExitCode::SUCCESS;
            }
            other => {
                eprintln!("error: unknown or incomplete option '{other}'");
                return ExitCode::from(2);
            }
        }
    }

    let Some(content) = content else {
        eprintln!("error: --content required");
        return ExitCode::from(2);
    };
    let sk = match sec {
        Some(s) => s,
        None => match cipfs::nostr_generate_key() {
            Ok(k) => k,
            Err(e) => {
                eprintln!("{e}");
                return ExitCode::FAILURE;
            }
        },
    };

    match cipfs::nostr_event_sign(&sk, &content, kind) {
        Ok(json) => {
            println!("{json}");
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("{e}");
            ExitCode::FAILURE
        }
    }
}
