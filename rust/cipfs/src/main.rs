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
         \x20 cipfs run <repo-path> <command> [args...]\n\n         repo-path falls back to the IPFS_PATH env var (kubo convention);\n\n         \x20 cipfs nostr note --seckey <hex> --content <text> [--kind N]\n\n         \x20 [--tag k=v]... [--relay ws(s)://..]...\n\n\n         signs and prints a nostr event; publishes to each --relay",
        cipfs::version()
    );
    std::process::exit(2)
}

/// Repo path for verbs that take it: explicit argv first, then the
/// kubo-standard IPFS_PATH env (CI smoke and embedders rely on it).
fn repo_path(args: &[String], idx: usize) -> Option<String> {
    args.get(idx)
        .cloned()
        .or_else(|| std::env::var("IPFS_PATH").ok())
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
            let Some(path) = repo_path(&args, 1) else { usage() };
            cipfs::init_repo(std::path::Path::new(&path)).map(|_| {
                println!("initializing ipfs node at {path}");
                0
            })
        }
        "id" => {
            let Some(path) = repo_path(&args, 1) else { usage() };
            cipfs::Node::start(std::path::Path::new(&path), false).and_then(|n| {
                let id = n.peer_id();
                let _ = n.stop();
                id.map(|id| {
                    println!("{id}");
                    0
                })
            })
        }
        "add" => {
            let (Some(path), Some(file)) = (repo_path(&args, 1), args.get(2)) else {
                usage()
            };
            let data = match std::fs::read(file) {
                Ok(d) => d,
                Err(e) => {
                    eprintln!("error: {file}: {e}");
                    return ExitCode::FAILURE;
                }
            };
            cipfs::Node::start(std::path::Path::new(&path), false).and_then(|n| {
                let cid = n.add_bytes(&data);
                let _ = n.stop();
                cid.map(|cid| {
                    println!("{cid}");
                    0
                })
            })
        }
        "cat" => {
            let (Some(path), Some(cid)) = (repo_path(&args, 1), args.get(2)) else {
                usage()
            };
            cipfs::Node::start(std::path::Path::new(&path), false).and_then(|n| {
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
            // explicit repo path argv wins; with IPFS_PATH the command
            // starts at argv[1] instead of argv[2]
            let env_path = std::env::var("IPFS_PATH").ok();
            let (path, rest_idx): (String, usize) = match (args.get(1), env_path) {
                (Some(p), None) => (p.clone(), 2),
                (Some(p), Some(e)) => {
                    // ambiguous: a real directory argv is an explicit repo
                    // path; anything else is the command (env provides path)
                    if std::path::Path::new(p).is_dir() {
                        (p.clone(), 2)
                    } else {
                        (e, 1)
                    }
                }
                (None, Some(e)) => (e, 1),
                (None, None) => usage(),
            };
            let rest: Vec<&str> = args[rest_idx..].iter().map(|s| s.as_str()).collect();
            if rest.is_empty() {
                usage();
            }
            cipfs::Node::start(std::path::Path::new(&path), false).and_then(|n| {
                let out = n.run_command(std::path::Path::new(&path), &rest);
                let _ = n.stop();
                out.map(|o| {
                    print!("{o}");
                    0
                })
            })
        }
        "nostr" => {
            let Some(sub) = args.get(1) else { usage() };
            match sub.as_str() {
                "note" => {
                    // cipfs nostr note --seckey <hex> --content <text>
                    //   [--kind N] [--tag k=v]... [--relay ws(s)://..]...
                    // Signs (tags included in the id), prints the event
                    // JSON, then publishes to every --relay given. This
                    // is the surface CI announce jobs drive.
                    let mut sk: Option<&str> = None;
                    let mut content: Option<&str> = None;
                    let mut kind: i32 = 1;
                    let mut tags: Vec<Vec<String>> = Vec::new();
                    let mut relays: Vec<&str> = Vec::new();
                    let mut i = 2;
                    while i < args.len() {
                        match args[i].as_str() {
                            "--seckey" => {
                                sk = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--content" => {
                                content = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--kind" => {
                                kind = args.get(i + 1).and_then(|s| s.parse().ok()).unwrap_or(1);
                                i += 2;
                            }
                            "--tag" => {
                                if let Some(t) = args.get(i + 1) {
                                    let mut parts = t.splitn(2, '=');
                                    let k = parts.next().unwrap_or("");
                                    let v = parts.next().unwrap_or("");
                                    tags.push(vec![k.to_string(), v.to_string()]);
                                }
                                i += 2;
                            }
                            "--relay" => {
                                if let Some(r) = args.get(i + 1) {
                                    relays.push(r.as_str());
                                }
                                i += 2;
                            }
                            _ => i += 1,
                        }
                    }
                    let (Some(sk), Some(content)) = (sk, content) else {
                        eprintln!("nostr note: --seckey and --content required");
                        return ExitCode::FAILURE;
                    };
                    cipfs::nostr_note(sk, content, kind, &tags).and_then(|ev| {
                        println!("{ev}");
                        let mut rc = 0;
                        for relay in relays {
                            if let Err(e) = cipfs::nostr_publish(relay, &ev) {
                                eprintln!("nostr note: publish to {relay} failed: {e}");
                                rc = 1;
                            }
                        }
                        Ok(rc)
                    })
                }
                _ => usage(),
            }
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
