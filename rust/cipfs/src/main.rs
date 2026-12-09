//! `cipfs` — the c-ipfs CLI subset in Rust, over the cipfs crate (FFI).
//! Aligned with the C `c-ipfs` binary: alignment tests compare outputs for
//! deterministic operations (see tests/alignment.rs).
//!
//! Usage:
//!   cipfs version
//!   cipfs init <repo-path>
//!   cipfs id <repo-path>            (starts an offline node, prints peer id)
//!   cipfs add <repo-path> <file>    (prints the CID, one line)
//!   cipfs cat <repo-path> <cid>
//!   cipfs run <repo-path> <args...> (generic command dispatch)

use std::process::ExitCode;

fn usage() -> ! {
    eprintln!(
        "cipfs {} — c-ipfs CLI subset (Rust, via libipfs.a)\n\
         \n\
         USAGE:\n\
         \x20 cipfs version\n\
         \x20 cipfs init <repo-path>\n\
         \x20 cipfs id <repo-path>\n\
         \x20 cipfs add <repo-path> <file>\n\
         \x20 cipfs cat <repo-path> <cid>\n\
         \x20 cipfs run <repo-path> <command> [args...]",
        cipfs::version()
    );
    std::process::exit(2)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(cmd) = args.first() else { usage() };

    let result: cipfs::Result<i32> = match cmd.as_str() {
        "version" => {
            // Align with the C CLI's first line exactly.
            println!("c-ipfs version {}", cipfs::version());
            Ok(0)
        }
        "init" => {
            let Some(path) = args.get(1) else { usage() };
            cipfs::init_repo(std::path::Path::new(path)).map(|_| {
                println!("initializing ipfs node at {path}");
                0
            })
        }
        "id" => {
            let Some(path) = args.get(1) else { usage() };
            cipfs::Node::start(std::path::Path::new(path), false).and_then(|n| {
                let id = n.peer_id();
                let _ = n.stop();
                id.map(|id| {
                    println!("{id}");
                    0
                })
            })
        }
        "add" => {
            let (Some(path), Some(file)) = (args.get(1), args.get(2)) else {
                usage()
            };
            let data = match std::fs::read(file) {
                Ok(d) => d,
                Err(e) => {
                    eprintln!("error: {file}: {e}");
                    return ExitCode::FAILURE;
                }
            };
            cipfs::Node::start(std::path::Path::new(path), false).and_then(|n| {
                let cid = n.add_bytes(&data);
                let _ = n.stop();
                cid.map(|cid| {
                    println!("{cid}");
                    0
                })
            })
        }
        "cat" => {
            let (Some(path), Some(cid)) = (args.get(1), args.get(2)) else {
                usage()
            };
            cipfs::Node::start(std::path::Path::new(path), false).and_then(|n| {
                let data = n.cat(cid);
                let _ = n.stop();
                data.map(|d| {
                    use std::io::Write;
                    let _ = std::io::stdout().write_all(&d);
                    0
                })
            })
        }
        "run" => {
            let Some(path) = args.get(1) else { usage() };
            let rest: Vec<&str> = args[2..].iter().map(|s| s.as_str()).collect();
            if rest.is_empty() {
                usage();
            }
            cipfs::Node::start(std::path::Path::new(path), false).and_then(|n| {
                let out = n.run_command(std::path::Path::new(path), &rest);
                let _ = n.stop();
                out.map(|o| {
                    print!("{o}");
                    0
                })
            })
        }
        _ => usage(),
    };

    match result {
        Ok(code) => ExitCode::from(code as u8),
        Err(e) => {
            eprintln!("{e}");
            ExitCode::FAILURE
        }
    }
}
