//! `cipfs` — the c-ipfs CLI subset in Rust, over the cipfs crate (FFI).
//! Aligned with the C `c-ipfs` binary: alignment tests compare outputs for
//! deterministic operations (see tests/alignment.rs). Argument parsing lives
//! in `cli.rs` (clap, feature `cli`).

mod cli;

use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::Parser;

use cli::{Cli, Commands, DmCommands, NostrCommands, TuiArgs};

/// Split a JSON array of objects into its top-level element strings
/// (string-aware, no serde). Elements are returned raw (unescaped not
/// decoded — fields are extracted with the helpers below).
fn json_array_elements(arr: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let b = arr.as_bytes();
    let mut depth = 0i32;
    let mut in_str = false;
    let mut esc = false;
    let mut start = None;
    for (i, &c) in b.iter().enumerate() {
        if in_str {
            if esc {
                esc = false;
            } else if c == b'\\' {
                esc = true;
            } else if c == b'"' {
                in_str = false;
            }
            continue;
        }
        match c {
            b'"' => in_str = true,
            b'{' | b'[' => {
                if depth == 0 {
                    start = Some(i);
                }
                depth += 1;
            }
            b'}' | b']' => {
                depth -= 1;
                if depth == 0 {
                    if let Some(s) = start.take() {
                        out.push(&arr[s..=i]);
                    }
                }
            }
            _ => {}
        }
    }
    out
}

/// Extract a flat string field's RAW value (no escape decoding) from a
/// JSON object string — sufficient for hex keys, b64 payloads, and the
/// p-tag substring gate.
fn json_str_field<'a>(json: &'a str, key: &str) -> Option<&'a str> {
    let pat = format!("\"{key}\":");
    let p = json.find(&pat)? + pat.len();
    let rest = json.get(p..)?;
    let rest = rest.trim_start();
    let rest = rest.strip_prefix('"')?;
    rest.find('"').map(|e| &rest[..e])
}

fn json_int_field(json: &str, key: &str) -> Option<i64> {
    let pat = format!("\"{key}\":");
    let p = json.find(&pat)? + pat.len();
    json.get(p..)?
        .trim_start()
        .chars()
        .take_while(|c| c.is_ascii_digit() || *c == '-')
        .collect::<String>()
        .parse()
        .ok()
}

/// Repo path for verbs that take it: explicit argv first, then the
/// kubo-standard IPFS_PATH env (CI smoke and embedders rely on it).
fn repo_or_env(repo: Option<PathBuf>) -> cipfs::Result<PathBuf> {
    repo.or_else(|| std::env::var_os("IPFS_PATH").map(PathBuf::from))
        .ok_or_else(|| cipfs::Error("missing <repo-path> (or IPFS_PATH)".into()))
}

fn parse_tags(raw: &[String]) -> Vec<Vec<String>> {
    raw.iter()
        .map(|t| {
            let mut parts = t.splitn(2, '=');
            let k = parts.next().unwrap_or("");
            let v = parts.next().unwrap_or("");
            vec![k.to_string(), v.to_string()]
        })
        .collect()
}

fn publish_all(relays: &[String], event_json: &str, label: &str) -> i32 {
    let mut rc = 0;
    for relay in relays {
        if let Err(e) = cipfs::nostr_publish(relay, event_json) {
            eprintln!("{label}: publish to {relay} failed: {e}");
            rc = 1;
        }
    }
    rc
}

fn run_tui(args: TuiArgs) -> cipfs::Result<i32> {
    #[cfg(feature = "tui")]
    {
        use cipfs::tui::{Tab, TuiOptions};
        let tab = match args.tab.as_deref() {
            None => None,
            Some(raw) => match raw.parse::<Tab>() {
                Ok(t) => Some(t),
                Err(msg) => {
                    eprintln!("error: {msg}");
                    return Ok(2);
                }
            },
        };
        let opts = TuiOptions {
            repo: args.repo,
            online: args.online,
            demo: args.demo,
            screenshot: args.screenshot,
            tab,
        };
        cipfs::tui::run(opts).map(|_| 0).map_err(|e| cipfs::Error(e.to_string()))
    }
    #[cfg(not(feature = "tui"))]
    {
        let _ = args;
        eprintln!("cipfs tui: built without the 'tui' feature (rebuild with --features tui)");
        Ok(2)
    }
}

fn dispatch(command: Commands) -> cipfs::Result<i32> {
    match command {
        Commands::Version => {
            // Align with the C CLI's first line exactly.
            println!("c-ipfs version {}", cipfs::version());
            Ok(0)
        }
        Commands::Init { repo } => {
            let path = repo_or_env(repo)?;
            // make_ipfs_repository prints "initializing ipfs node at <path>"
            cipfs::init_repo(&path).map(|_| 0)
        }
        Commands::Id { repo } => {
            let path = repo_or_env(repo)?;
            cipfs::Node::start(&path, false).and_then(|n| {
                let id = n.peer_id();
                let _ = n.stop();
                id.map(|id| {
                    println!("{id}");
                    0
                })
            })
        }
        Commands::Add { args } => {
            let (repo, file) = match args.as_slice() {
                [file] => (None, file),
                [repo, file] => (Some(repo.clone()), file),
                _ => return Ok(2),
            };
            let path = repo_or_env(repo)?;
            let data = match std::fs::read(file) {
                Ok(d) => d,
                Err(e) => {
                    eprintln!("error: {}: {e}", file.display());
                    return Ok(1);
                }
            };
            cipfs::Node::start(&path, false).and_then(|n| {
                let cid = n.add_bytes(&data);
                let _ = n.stop();
                cid.map(|cid| {
                    println!("{cid}");
                    0
                })
            })
        }
        Commands::Cat { args } => {
            let (repo, cid) = match args.as_slice() {
                [cid] => (None, cid),
                [repo, cid] => (Some(PathBuf::from(repo)), cid),
                _ => return Ok(2),
            };
            let path = repo_or_env(repo)?;
            cipfs::Node::start(&path, false).and_then(|n| {
                let data = n.cat(cid);
                let _ = n.stop();
                data.map(|d| {
                    use std::io::Write;
                    let _ = std::io::stdout().write_all(&d);
                    0
                })
            })
        }
        Commands::Run { args } => {
            // Explicit repo path argv wins when it names a directory (or
            // IPFS_PATH is unset); otherwise IPFS_PATH provides the repo and
            // every argv token belongs to the inner command.
            let env_path = std::env::var_os("IPFS_PATH").map(PathBuf::from);
            let (path, rest): (PathBuf, &[String]) = match (args.first(), env_path) {
                (Some(p), None) => (PathBuf::from(p), &args[1..]),
                (Some(p), Some(e)) => {
                    if Path::new(p).is_dir() {
                        (PathBuf::from(p), &args[1..])
                    } else {
                        (e, &args[..])
                    }
                }
                (None, Some(e)) => (e, &args[..]),
                (None, None) => return Ok(2),
            };
            if rest.is_empty() {
                eprintln!("error: missing <command>");
                return Ok(2);
            }
            let path = cipfs::canonical_repo_path(&path, false)?;
            let rest: Vec<&str> = rest.iter().map(String::as_str).collect();
            cipfs::Node::start(&path, false).and_then(|n| {
                let out = n.run_command(&path, &rest);
                let _ = n.stop();
                out.map(|o| {
                    print!("{o}");
                    0
                })
            })
        }
        Commands::Nostr { command } => match command {
            NostrCommands::Note {
                seckey,
                content,
                kind,
                tags,
                relays,
            } => {
                let tags = parse_tags(&tags);
                cipfs::nostr_note(&seckey, &content, kind, &tags).map(|ev| {
                    println!("{ev}");
                    publish_all(&relays, &ev, "nostr note")
                })
            }
            NostrCommands::Dm { command } => match command {
                DmCommands::Send {
                    seckey,
                    to,
                    text,
                    file,
                    kind,
                    relays,
                } => {
                    let body = match (text, file) {
                        (Some(t), _) => t,
                        (None, Some(f)) => match std::fs::read_to_string(&f) {
                            Ok(s) => s,
                            Err(e) => {
                                eprintln!("dm send: {}: {e}", f.display());
                                return Ok(1);
                            }
                        },
                        (None, None) => {
                            eprintln!("dm send: --text or --file required");
                            return Ok(1);
                        }
                    };
                    if kind == 1059 {
                        cipfs::nostr_giftwrap_send(&seckey, &to, &body)
                            .map(|ev| publish_all(&relays, &ev, "dm send"))
                    } else {
                        cipfs::nostr_dm_encrypt(&seckey, &to, &body, kind).and_then(|cipher| {
                            let ev = cipfs::nostr_note(
                                &seckey,
                                &cipher,
                                kind as i32,
                                &[vec!["p".to_string(), to.clone()]],
                            )?;
                            Ok(publish_all(&relays, &ev, "dm send"))
                        })
                    }
                }
                DmCommands::Recv {
                    seckey,
                    with_peer,
                    limit,
                    relays,
                } => {
                    let our_pub = cipfs::nostr_get_public_key(&seckey)?;
                    let filter = format!(
                        "{{\"kinds\":[4,44,1059],\"#p\":[\"{}\"],\"limit\":{limit}}}",
                        our_pub
                    );
                    let with = with_peer.as_deref();
                    let mut printed = 0usize;
                    for relay in &relays {
                        let arr = cipfs::nostr_relay_query(relay, &filter)?;
                        for ev in json_array_elements(&arr) {
                            // client-side p-tag gate: relays often ignore #p
                            // on kind 4
                            if !ev.contains(&format!("[\"p\",\"{our_pub}\"")) {
                                continue;
                            }
                            let Some(sender) = json_str_field(ev, "pubkey") else {
                                continue;
                            };
                            // NB: no --with check here — for kind 1059 the
                            // wrap-level pubkey is an EPHEMERAL key; the
                            // filter runs after unwrap on the rumor pubkey
                            let Some(content) = json_str_field(ev, "content") else {
                                continue;
                            };
                            let kind: i64 = json_int_field(ev, "kind").unwrap_or(4);
                            if kind == 1059 {
                                match cipfs::nostr_giftwrap_recv(&seckey, ev) {
                                    Ok(rumor) => {
                                        let rs =
                                            json_str_field(&rumor, "pubkey").unwrap_or(sender);
                                        if let Some(w) = with {
                                            if rs != w {
                                                continue;
                                            }
                                        }
                                        let rc = json_str_field(&rumor, "content").unwrap_or("");
                                        let esc: String = rc
                                            .chars()
                                            .map(|c| if c == '\n' { ' ' } else { c })
                                            .collect();
                                        println!("{rs} 1059 {esc}");
                                        printed += 1;
                                    }
                                    Err(_) => eprintln!("undecryptable giftwrap from {sender}"),
                                }
                                continue;
                            }
                            if let Some(w) = with {
                                if sender != w {
                                    continue;
                                }
                            }
                            match cipfs::nostr_dm_decrypt(&seckey, sender, content, kind) {
                                Ok(plain) => {
                                    let esc: String = plain
                                        .chars()
                                        .map(|c| if c == '\n' { ' ' } else { c })
                                        .collect();
                                    println!("{sender} {kind} {esc}");
                                    printed += 1;
                                }
                                Err(_) => eprintln!("undecryptable DM kind={kind} from {sender}"),
                            }
                        }
                    }
                    Ok(if printed > 0 { 0 } else { 1 })
                }
            },
        },
        Commands::Tui(args) => run_tui(args),
    }
}

fn main() -> ExitCode {
    let cli = Cli::parse();
    match dispatch(cli.command) {
        Ok(code) => ExitCode::from(code as u8),
        Err(e) => {
            eprintln!("{e}");
            ExitCode::FAILURE
        }
    }
}
